// The principal of a run keeps its kind (app::Via, core item 31): a background run's principal (Via::run) stays a
// run principal through prepare_for -> the run, subagents, nested runs and compaction's parsing; a stored kind that is
// missing or out of range becomes Via::run (least privileged that still names the account), never session.
#include <mutex>
#include <set>

#include "../../src/feat_agent/internal.hpp"
#include "astrala/feat_agent/agent.hpp"
#include "astrala/feat_agent/run_seams.hpp"
#include "astrala/feat_agent/tools.hpp"
#include "fakes.hpp"
#include "service.hpp"
#include "test.hpp"

const astrala::app::Feature& astrala_feature_agent();

using namespace astrala;
using namespace astrala::feat_agent;
using namespace astrala::agent_test;

TEST(via_round_trips_and_fails_closed_to_run) {
    for (auto v : {app::Via::local, app::Via::session, app::Via::api_key, app::Via::web_key, app::Via::run}) {
        app::Principal p;
        p.id = "alice";
        p.role = app::Role::user;
        p.via = v;
        auto back = detail::principal_from(detail::principal_json(p));
        REQUIRE(back.has_value());
        CHECK(back->via == v);
    }
    CHECK(detail::principal_json([] { app::Principal p; p.id = "x"; p.via = app::Via::run; return p; }())["via"] == Json(std::int64_t{4}));
    const Json bad[] = {Json(std::int64_t{5}), Json(std::int64_t{-1}), Json(std::int64_t{255}), Json(std::int64_t{1} << 40),
                        Json(), Json("session"), Json("run"), Json(true), Json(1.0), Json::array(), Json::object()};
    for (const auto& b : bad) CHECK(detail::via_from(b) == app::Via::run);
    // A stored principal without "via" is not a session either.
    auto p = detail::principal_from(Json::object({{"id", "bob"}, {"role", "user"}}));
    REQUIRE(p.has_value());
    CHECK(p->via == app::Via::run);
}

namespace {
struct Rig {
    Plumbing plumbing{false};
    testing::TestApp app{{.features = {&astrala_feature_agent(), &plumbing.feature}, .mode = "local", .config = Json::object(),
                          .scratch = std::string(ASTRALA_APP_SCRATCH), .name = "via"}};
    app::Services& svc() { return app.services(); }
    AgentService& agent() { return *svc().find<AgentService>(); }
};
// Every RunContext the agent builds tools for (main run, subagents, nested runs): (depth, via or -1 for none).
struct Seen {
    std::mutex mu;
    std::set<std::pair<int, int>> kinds;
};
void add_probe(Rig& rig, Seen& seen) {
    app::ToolDef t;
    t.schema = function_schema("via_probe", "Probe.", Json::object(), {});
    t.read_only = true;
    t.available = [&seen](const app::RunContext& r) {
        std::scoped_lock l(seen.mu);
        seen.kinds.emplace(r.depth(), r.principal() != nullptr ? static_cast<int>(r.principal()->via) : -1);
        return true;
    };
    auto* svc = &rig.svc();
    t.handler = [svc](const Json& args, app::RunContext& run) -> Result<app::ToolResult> {
        if (args["agent"].is_string()) {
            auto r = svc->find<RunBridge>()->run_nested(run, NestedRun{args["agent"].str(), "hi", {}});
            return app::ToolResult{r ? r->text : r.error().message, Json(), !r};
        }
        return app::ToolResult{"ok", Json(), false};
    };
    REQUIRE(rig.svc().tools().add(std::move(t)).has_value());
}
std::vector<Json> drain(app::RunHandle& h) {
    std::vector<Json> out;
    for (int i = 0; i < 1200; ++i) {
        auto ev = h.events().pop(std::chrono::milliseconds(50), {});
        if (!ev) continue;
        out.push_back(*ev);
        if ((*ev)["type"] == Json("done")) break;
    }
    return out;
}
}   // namespace

TEST(run_principal_stays_a_run_principal_in_runs_subagents_and_nested_runs) {
    Rig rig;
    REQUIRE(rig.app.ok());
    Seen seen;
    add_probe(rig, seen);
    app::Principal runner;
    runner.id = "owner";
    runner.role = app::Role::admin;
    runner.via = app::Via::run;
    auto other = rig.agent().studio().save(runner, Json::object({{"name", "Other"}, {"tools", Json(Json::Array{"via_probe"})}}));
    REQUIRE(other.has_value());
    auto self = rig.agent().studio().save(runner, Json::object({{"name", "Self"}, {"tools", Json(Json::Array{"via_probe", "delegate"})}}));
    REQUIRE(self.has_value());
    // main run -> nested run (run_nested) -> back; then a delegate subagent.
    rig.plumbing.models->script({Turn{{call_ev("n1", "via_probe", Json::object({{"agent", (*other)["id"]}})), done_ev("tool_calls")}},
                                 Turn{{text_ev("nested"), done_ev()}},
                                 Turn{{call_ev("d1", "delegate", Json::object({{"agent", "explorer"}, {"task", "look"}})), done_ev("tool_calls")}},
                                 Turn{{text_ev("sub"), done_ev()}},
                                 Turn{{text_ev("end"), done_ev()}}});
    auto h = start_run(rig.svc(), runner, Json::object({{"messages", Json(Json::Array{Json::object({{"role", "user"}, {"content", "go"}})})},
                                                         {"agent_id", (*self)["id"]}, {"settings", Json::object({{"permission_mode", "auto"}})}}), {});
    REQUIRE(h.has_value());
    auto evs = drain(**h);
    std::scoped_lock l(seen.mu);
    CHECK(seen.kinds.contains({0, 4}));   // the main run
    CHECK(seen.kinds.contains({1, 4}));   // the nested run (and the subagent, also depth 1)
    for (const auto& [depth, via] : seen.kinds) CHECK_EQ(via, 4);   // never upgraded anywhere
    CHECK(!of_type(evs, "subagent_start").empty());
}

TEST(stored_principal_with_a_bad_kind_runs_as_a_run_principal) {
    Rig rig;
    REQUIRE(rig.app.ok());
    Seen seen;
    add_probe(rig, seen);
    for (const Json& via : {Json(std::int64_t{9}), Json(), Json("session")}) {
        app::Principal p;
        p.id = "owner";
        p.role = app::Role::admin;
        p.via = app::Via::session;
        auto prepared = rig.svc().agent().prepare_for(p, Json::object({{"messages", Json(Json::Array{Json::object({{"role", "user"}, {"content", "go"}})})}}));
        REQUIRE(prepared.has_value());
        Json pr = (*prepared)["_principal"];
        if (via.is_null()) pr.erase("via");
        else pr.set("via", via);
        prepared->set("_principal", pr);
        rig.plumbing.models->script({Turn{{text_ev("ok"), done_ev()}}});
        {
            std::scoped_lock l(seen.mu);
            seen.kinds.clear();
        }
        REQUIRE(rig.svc().agent().run(*prepared, [](app::Event) { return true; }, {}).has_value());
        std::scoped_lock l(seen.mu);
        REQUIRE(!seen.kinds.empty());
        for (const auto& [depth, v] : seen.kinds) CHECK_EQ(v, 4);
    }
}
