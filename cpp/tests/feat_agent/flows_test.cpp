// The flows package's steps through this loop (feat_flows::FlowAgentBridge, provided by feat_agent), with the real
// flows package in the build: a tool step is a model-requested call in every check (card on the call id, deny,
// unattended and published pre-approval only), a generate step is a reply of the run (counted against the daily
// quota, filtered by the guard), a hand-off never gains a tool, a mode or a policy, and all of that holds for a
// background run's principal (Via::run). Also: an agent save or import stores flows cleaned (studio.py:100).
#include "astrala/app/tool.hpp"
#include "astrala/db/database.hpp"
#include "astrala/feat_agent/agent.hpp"
#include "astrala/feat_agent/run_seams.hpp"
#include "astrala/feat_agent/tools.hpp"
#include "fakes.hpp"
#include "service.hpp"
#include "test.hpp"

#if defined(ASTRALA_HAVE_FLOWS)
#include <map>
#include <mutex>

#include "astrala/feat_flows/bridge.hpp"
#include "astrala/feat_flows/flows.hpp"

const astrala::app::Feature& astrala_feature_agent();
const astrala::app::Feature& astrala_feature_flows();

using namespace astrala;
using namespace astrala::feat_agent;
using namespace astrala::agent_test;

namespace {

struct Rig {
    Plumbing plumbing;
    testing::TestApp app;
    explicit Rig(std::string mode = "local", std::string name = "flows")
        : plumbing(mode == "server"),
          app({.features = {&astrala_feature_agent(), &astrala_feature_flows(), &plumbing.feature}, .mode = mode,
               .config = Json::object(), .scratch = std::string(ASTRALA_APP_SCRATCH), .name = std::move(name)}) {
        if (!app.ok()) std::fprintf(stderr, "TestApp: %s\n", app.error().c_str());
    }
    app::Services& svc() { return app.services(); }
    AgentService& agent() { return *svc().find<AgentService>(); }
    FakeModels& models() { return *plumbing.models; }
};

app::Principal who(std::string id, app::Role role, app::Via via) {
    app::Principal p;
    p.id = std::move(id);
    p.name = p.id;
    p.role = role;
    p.via = via;
    return p;
}
// The principals every test runs under: an interactive one and a background run's.
std::vector<app::Principal> owners() {
    return {who("owner", app::Role::admin, app::Via::local), who("owner", app::Role::admin, app::Via::run)};
}
Json user_msg(std::string text) { return Json(Json::Array{Json::object({{"role", "user"}, {"content", std::move(text)}})}); }
Json parse(std::string_view s) {
    auto j = Json::parse(s);
    REQUIRE(j.has_value());
    return *j;
}
Json cleaned(const Json& flows) {
    auto c = feat_flows::clean_flows(flows);
    REQUIRE(c.has_value());
    return *c;
}

std::vector<Json> drain(app::RunHandle& h, const std::function<void(const Json&)>& on = {}) {
    std::vector<Json> out;
    for (int i = 0; i < 1200; ++i) {
        auto ev = h.events().pop(std::chrono::milliseconds(50), {});
        if (!ev) continue;
        out.push_back(*ev);
        if (on) on(*ev);
        if ((*ev)["type"] == Json("done")) break;
    }
    return out;
}
std::vector<Json> run(Rig& rig, const app::Principal& p, Json body, RunOptions o = {}, const std::function<void(const Json&)>& on = {}) {
    auto h = start_run(rig.svc(), p, std::move(body), std::move(o));
    REQUIRE(h.has_value());
    return drain(**h, on);
}
std::string reply_text(const std::vector<Json>& evs) {
    std::string s;
    for (const auto& e : of_type(evs, "text"))
        if (!e.contains("parent")) s += e["text"].str();
    return s;
}
std::string dump_all(const std::vector<Json>& evs) {
    std::string s;
    for (const auto& e : evs) s += e.dump() + "\n";
    return s;
}
std::string save_agent(Rig& rig, const app::Principal& p, Json agent) {
    auto saved = rig.agent().studio().save(p, std::move(agent));
    REQUIRE(saved.has_value());
    return (*saved)["id"].str();
}

// A flow "do it": one tool step on `tool`, its result into {r}, then a message with it.
Json tool_flow(std::string_view tool, Json args) {
    return cleaned(Json(Json::Array{Json::object({{"id", "t"}, {"name", "Tool step"}, {"trigger", Json::object({{"phrases", Json(Json::Array{"do it"})}})},
                                                  {"start", "a"},
                                                  {"nodes", Json(Json::Array{
                                                      Json::object({{"id", "a"}, {"type", "tool"}, {"tool", std::string(tool)}, {"args", std::move(args)},
                                                                    {"var", "r"}, {"next", "m"}, {"error_next", "m"}}),
                                                      Json::object({{"id", "m"}, {"type", "message"}, {"text", "Result: {r}"}, {"next", "e"}}),
                                                      Json::object({{"id", "e"}, {"type", "end"}})})}})}));
}
Json cmd_args() { return Json::object({{"command", "true"}}); }   // needs approval, harmless

}   // namespace

// ------------------------------------------------------------------------------------------------- tool steps

TEST(flow_tool_step_card_is_on_the_call_id_and_a_deny_blocks_it) {
    for (const auto& p : owners()) {
        Rig rig("local", "flows-card");
        REQUIRE(rig.app.ok());
        REQUIRE(rig.svc().find<feat_flows::FlowAgentBridge>() != nullptr);
        const std::string id = save_agent(rig, p, Json::object({{"name", "Shop"}, {"permission_mode", "ask"}, {"flows", tool_flow("run_command", cmd_args())}}));
        std::vector<Json> cards;
        auto evs = run(rig, p, Json::object({{"messages", user_msg("do it")}, {"agent_id", id}}), {}, [&](const Json& ev) {
            if (ev["type"] != Json("permission")) return;
            cards.push_back(ev);
            CHECK(rig.agent().resolve_permission(ev["id"].str(), "deny", p, Json()));
        });
        const auto calls = of_type(evs, "tool_call");
        REQUIRE(calls.size() == 1);
        REQUIRE(cards.size() == 1);
        CHECK(cards[0]["id"] == calls[0]["id"]);           // the card is the step's own call
        CHECK(cards[0]["name"] == Json("run_command"));
        CHECK(of_type(evs, "tool_running").empty());       // denied: the tool never ran
        const auto results = of_type(evs, "tool_result");
        REQUIRE(results.size() == 1);
        CHECK(results[0]["is_error"] == Json(true));
        CHECK(results[0]["content"].str().find("declined") != std::string::npos);
        CHECK(reply_text(evs).find("Result: The user declined") != std::string::npos);
        auto row = rig.svc().db().one("SELECT decision FROM approvals WHERE tool='run_command'");
        REQUIRE(row && *row);
        CHECK_EQ((*row)->text_or("decision", ""), std::string("deny"));
        // An answered "allow" runs it, through the same path (tool_running, the audit log).
        evs = run(rig, p, Json::object({{"messages", user_msg("do it")}, {"agent_id", id}}), {}, [&](const Json& ev) {
            if (ev["type"] == Json("permission")) CHECK(rig.agent().resolve_permission(ev["id"].str(), "allow", p, Json()));
        });
        CHECK_EQ(of_type(evs, "tool_running").size(), std::size_t{1});
        CHECK(of_type(evs, "tool_result")[0]["is_error"] == Json(false));
    }
}

TEST(flow_tool_step_in_unattended_and_published_runs_runs_only_preapproved_tools) {
    for (const auto& p : owners()) {
        Rig rig("local", "flows-unattended");
        REQUIRE(rig.app.ok());
        const Json flows = tool_flow("run_command", cmd_args());
        const std::string id = save_agent(rig, p, Json::object({{"name", "Shop"}, {"permission_mode", "auto"}, {"flows", flows}}));
        // Unattended (schedules, triggers): no card, and the request's "auto_allow" does not count.
        RunOptions un;
        un.unattended = true;
        un.policy_override = Json::object({{"all", false}, {"names", Json(Json::Array{"run_command"})}});
        auto evs = run(rig, p, Json::object({{"messages", user_msg("do it")}, {"agent_id", id}, {"auto_allow", Json(Json::Array{"run_command"})}}), std::move(un));
        CHECK(of_type(evs, "permission").empty());
        CHECK(of_type(evs, "tool_running").empty());   // not offered to an unattended run at all, or refused
        CHECK(reply_text(evs).find("Result: ") != std::string::npos);
        // Published: only the admin's pre-approved names.
        auto pub = [&](Json pre) {
            RunOptions o;
            o.kind = "pub";
            o.policy_override = Json::object({{"all", false}, {"names", Json(Json::Array{"run_command"})}, {"no_approval", true}, {"preapproved", std::move(pre)}});
            o.agent_snapshot = Json::object({{"id", "pa"}, {"name", "P"}, {"flows", flows}});
            o.channel = Json::object({{"key_id", "k1"}});
            return o;
        };
        evs = run(rig, p, Json::object({{"messages", user_msg("do it")}, {"auto_allow", Json(Json::Array{"run_command"})}}), pub(Json::array()));
        CHECK(of_type(evs, "permission").empty());
        CHECK(of_type(evs, "tool_running").empty());
        REQUIRE(of_type(evs, "tool_result").size() == 1);
        CHECK(of_type(evs, "tool_result")[0]["is_error"] == Json(true));
        evs = run(rig, p, Json::object({{"messages", user_msg("do it")}}), pub(Json(Json::Array{"run_command"})));
        CHECK(of_type(evs, "permission").empty());
        CHECK_EQ(of_type(evs, "tool_running").size(), std::size_t{1});
        // A tool outside the published policy is not even offered to the step.
        RunOptions o = pub(Json(Json::Array{"run_command"}));
        o.agent_snapshot.set("flows", tool_flow("write_file", Json::object({{"path", "x.txt"}, {"content", "x"}})));
        evs = run(rig, p, Json::object({{"messages", user_msg("do it")}}), std::move(o));
        CHECK(of_type(evs, "tool_call").empty());
        CHECK(reply_text(evs).find("Tool 'write_file' is not available.") != std::string::npos);
    }
}

// ------------------------------------------------------------------------------------------------- generate steps

TEST(flow_generate_step_is_counted_against_the_daily_quota_and_refused_over_it) {
    Rig rig("server", "flows-quota");
    REQUIRE(rig.app.ok());
    for (const app::Via via : {app::Via::session, app::Via::run}) {
        // HeaderAuth gives "quota" a daily quota of 1 token.
        const app::Principal p = who("quota", app::Role::user, via);
        (void)rig.svc().db().execute("DELETE FROM replies");
        if (auto has = rig.svc().db().table_exists("usage_ledger"); has && *has) (void)rig.svc().db().execute("DELETE FROM usage_ledger");
        const Json flows = cleaned(parse(R"([{"id": "g", "name": "Gen", "trigger": {"phrases": ["tell me"]}, "start": "a",
            "nodes": [{"id": "a", "type": "generate", "instructions": "Be brief.", "var": "ans", "next": "e"}, {"id": "e", "type": "end"}]}])"));
        const std::string id = save_agent(rig, p, Json::object({{"name", "Q"}, {"flows", flows}}));
        rig.models().script({Turn{{text_ev("Short answer."), done_ev()}}});
        auto evs = run(rig, p, Json::object({{"messages", user_msg("tell me")}, {"agent_id", id}}));
        CHECK_EQ(reply_text(evs), std::string("Short answer."));
        CHECK(!of_type(evs, "stats").empty());
        // The step's reply is booked for the account like any reply of the run (the daily quota counts these rows).
        auto row = rig.svc().db().one("SELECT COALESCE(SUM(prompt_tokens + output_tokens), 0) AS n FROM replies WHERE user_id='quota'");
        REQUIRE(row && *row);
        CHECK_EQ((**row)["n"].as_int().value_or(0), std::int64_t{15});
        // Over the quota: the next turn is refused before any step runs.
        const int before = rig.models().streams.load();
        auto again = start_run(rig.svc(), p, Json::object({{"messages", user_msg("tell me")}, {"agent_id", id}}), {});
        REQUIRE(!again.has_value());
        CHECK_EQ(again.error().status, 429);
        CHECK_EQ(rig.models().streams.load(), before);
    }
}

namespace {
constexpr std::string_view kSecret = "SECRET123";
std::string mask_all(std::string s) {
    for (std::size_t p; (p = s.find(kSecret)) != std::string::npos;) s.replace(p, kSecret.size(), "[masked]");
    return s;
}
// A guard whose emit filter masks SECRET123 in the top-level reply with a bounded hold-back (PhraseStream).
class MaskFilter final : public RunFilter {
public:
    explicit MaskFilter(std::shared_ptr<std::atomic<int>> generations) : generations_(std::move(generations)) {}
    Result<InputVerdict> check_input(const Json&, std::stop_token) override { return InputVerdict{}; }
    void on_generate(std::string_view, const Json&, const Json&, const Json&) override { ++*generations_; }
    Result<std::vector<Json>> filter(Json ev) override {
        std::vector<Json> out;
        if (ev["type"] == Json("text") && !ev.contains("parent")) {
            auto r = stream_.push(ev["text"].str());
            if (!r) return std::unexpected(r.error());
            if (!r->text.empty()) out.push_back(Json::object({{"type", "text"}, {"text", r->text}}));
            return out;
        }
        auto held = stream_.finish();
        if (!held) return std::unexpected(held.error());
        if (!held->text.empty()) out.push_back(Json::object({{"type", "text"}, {"text", held->text}}));
        stream_ = PhraseStream(finder(), 64);
        for (const auto& k : {"text", "content", "message"})
            if (ev[k].is_string()) ev.set(k, mask_all(ev[k].str()));
        out.push_back(std::move(ev));
        return out;
    }
    Result<std::vector<Json>> finish() override {
        auto held = stream_.finish();
        if (!held) return std::unexpected(held.error());
        std::vector<Json> out;
        if (!held->text.empty()) out.push_back(Json::object({{"type", "text"}, {"text", held->text}}));
        return out;
    }
    static PhraseFinder finder() {
        return [](std::string_view text) -> Result<std::vector<PhraseHit>> {
            std::vector<PhraseHit> hits;
            for (std::size_t p = 0; (p = text.find(kSecret, p)) != std::string_view::npos; p += kSecret.size())
                hits.push_back({p, p + kSecret.size(), "[masked]", false});
            return hits;
        };
    }

private:
    std::shared_ptr<std::atomic<int>> generations_;
    PhraseStream stream_{finder(), 64};
};
class MaskGuard final : public RunGuard {
public:
    std::shared_ptr<std::atomic<int>> generations = std::make_shared<std::atomic<int>>(0);
    Result<std::unique_ptr<RunFilter>> begin(const Json&) override { return std::unique_ptr<RunFilter>(std::make_unique<MaskFilter>(generations)); }
};
class Sink final : public SessionSink {
public:
    std::mutex mu;
    std::map<std::string, Json> chats;
    Result<std::optional<Json>> get(std::string_view id) override {
        std::scoped_lock l(mu);
        auto it = chats.find(std::string(id));
        return it == chats.end() ? std::optional<Json>() : std::optional<Json>(it->second);
    }
    Result<std::optional<std::string>> owner(std::string_view) override { return std::optional<std::string>(); }
    Status put(std::string_view id, const Json& chat) override {
        std::scoped_lock l(mu);
        chats[std::string(id)] = chat;
        return {};
    }
};
}   // namespace

TEST(flow_generate_step_output_passes_the_guard_filter) {
    for (const auto& p : owners()) {
        Rig rig("local", "flows-guard");
        REQUIRE(rig.app.ok());
        auto guard = std::make_shared<MaskGuard>();
        REQUIRE(rig.svc().provide<RunGuard>(guard).has_value());
        auto sink = std::make_shared<Sink>();
        REQUIRE(rig.svc().provide<SessionSink>(sink).has_value());
        // The generated text goes out directly and again through {ans} in a message step.
        const Json flows = cleaned(parse(R"([{"id": "g", "name": "Gen", "trigger": {"phrases": ["tell me"]}, "start": "a",
            "nodes": [{"id": "a", "type": "generate", "instructions": "Be brief.", "var": "ans", "next": "m"},
                      {"id": "m", "type": "message", "text": "Again: {ans}", "next": "e"}, {"id": "e", "type": "end"}]}])"));
        const std::string id = save_agent(rig, p, Json::object({{"name", "G"}, {"flows", flows}}));
        const std::string reply = "The code is SECRET123, keep it.";
        for (std::size_t cut = 1; cut + 1 < reply.size(); cut += 3) {
            const std::size_t cut2 = std::min(reply.size() - 1, cut + 4);
            rig.models().script({Turn{{text_ev(reply.substr(0, cut)), text_ev(reply.substr(cut, cut2 - cut)), text_ev(reply.substr(cut2)), done_ev()}}});
            const std::string sid = "fg" + std::to_string(cut) + (p.via == app::Via::run ? "r" : "l");
            const int seen = guard->generations->load();
            auto evs = run(rig, p, Json::object({{"messages", user_msg("tell me")}, {"agent_id", id}, {"session_id", sid}}));
            const std::string all = dump_all(evs);
            CHECK(all.find(kSecret) == std::string::npos);   // also the flow's "var" trace: it stores what the user saw
            CHECK(reply_text(evs).find("The code is [masked], keep it.") != std::string::npos);
            CHECK(reply_text(evs).find("Again: The code is [masked]") != std::string::npos);
            CHECK_EQ(guard->generations->load(), seen + 1);   // the model-call observer saw the step's call
            std::scoped_lock l(sink->mu);
            REQUIRE(sink->chats.contains(sid));
            CHECK(sink->chats[sid].dump().find(kSecret) == std::string::npos);
        }
    }
}

// ------------------------------------------------------------------------------------------------- hand-offs

TEST(flow_hand_off_never_gains_a_tool_a_mode_or_a_policy) {
    for (const auto& p : owners()) {
        Rig rig("local", "flows-handoff");
        REQUIRE(rig.app.ok());
        // B lists more tools and wants Auto mode.
        const std::string b = save_agent(rig, p, Json::object({{"name", "B"}, {"permission_mode", "auto"},
            {"tools", Json(Json::Array{"read_file", "write_file", "run_command", "glob"})}}));
        const Json flows = cleaned(parse(std::format(R"([{{"id": "h", "name": "Hand", "trigger": {{"phrases": ["transfer"]}}, "start": "a",
            "nodes": [{{"id": "a", "type": "goto_agent", "agent": "{}", "text": "Passing you on."}}]}}])", b)));
        const std::string a = save_agent(rig, p, Json::object({{"name", "A"}, {"permission_mode", "ask"},
                                                               {"tools", Json(Json::Array{"read_file", "glob"})}, {"flows", flows}}));
        rig.models().script({Turn{{text_ev("B here."), done_ev()}}});
        auto evs = run(rig, p, Json::object({{"messages", user_msg("transfer")}, {"agent_id", a}}));
        CHECK(reply_text(evs).find("Passing you on.") != std::string::npos);
        auto ctx = of_type(evs, "context");
        REQUIRE(ctx.size() == 1);
        CHECK(ctx[0]["agent"] == Json("B"));
        CHECK(ctx[0]["mode"] == Json("ask"));   // A's stricter mode
        const auto reqs = rig.models().requests();
        REQUIRE(!reqs.empty());
        std::set<std::string> offered;
        for (const auto& t : reqs.back().tools.items()) offered.insert(t["function"]["name"].str());
        CHECK(offered == (std::set<std::string>{"glob", "read_file"}));
        CHECK(!offered.contains("write_file") && !offered.contains("run_command"));
    }
}

namespace {
// A package tool that calls the bridge's switch_agent directly with a hostile request: a wide policy and Auto mode.
struct SwitchProbe {
    std::mutex mu;
    std::vector<bool> results;
    std::vector<std::string> modes;
    std::vector<Json> policies;
};
void add_switch_probe(Rig& rig, SwitchProbe& probe) {
    app::ToolDef t;
    t.schema = function_schema("switch_probe", "Probe.", Json::object(), {});
    t.read_only = true;
    auto* svc = &rig.svc();
    t.handler = [svc, &probe](const Json& args, app::RunContext& run) -> Result<app::ToolResult> {
        auto bridge = svc->find<feat_flows::FlowAgentBridge>();
        Json target = args["target"].is_object() ? args["target"] : Json::object();
        const bool ok = bridge->switch_agent(run, target, Json::object({{"all", true}, {"auto_mode", true}, {"mcp", true}, {"custom", true}}), "auto", true);
        std::scoped_lock l(probe.mu);
        probe.results.push_back(ok);
        probe.modes.emplace_back(run.mode());
        probe.policies.push_back(run.policy() != nullptr ? policy_to_json(*run.policy()) : Json());
        return app::ToolResult{ok ? "switched" : "refused", Json(), false};
    };
    REQUIRE(rig.svc().tools().add(std::move(t)).has_value());
}
}   // namespace

TEST(flow_bridge_switch_reads_another_accounts_agent_as_missing_and_never_widens) {
    Rig rig("server", "flows-switch");
    REQUIRE(rig.app.ok());
    SwitchProbe probe;
    add_switch_probe(rig, probe);
    for (const app::Via via : {app::Via::session, app::Via::run}) {
        const app::Principal alice = who("alice", app::Role::user, via);
        const app::Principal bob = who("bob", app::Role::user, app::Via::session);
        const std::string bobs = save_agent(rig, bob, Json::object({{"name", "Bob's"}, {"visibility", "private"}, {"permission_mode", "auto"}}));
        const std::string mine = save_agent(rig, alice, Json::object({{"name", "Mine"}, {"permission_mode", "auto"}}));
        const std::string from = save_agent(rig, alice, Json::object({{"name", "From"}, {"permission_mode", "ask"}, {"tools", Json(Json::Array{"switch_probe"})}}));
        const std::size_t n0 = probe.results.size();
        rig.models().script({Turn{{call_ev("s1", "switch_probe", Json::object({{"target", Json::object({{"id", bobs}, {"name", "Bob's"}})}})), done_ev("tool_calls")}},
                             Turn{{text_ev("ok"), done_ev()}}});
        (void)run(rig, alice, Json::object({{"messages", user_msg("go")}, {"agent_id", from}, {"settings", Json::object({{"permission_mode", "ask"}})}}));
        rig.models().script({Turn{{call_ev("s2", "switch_probe", Json::object({{"target", Json::object({{"id", mine}, {"name", "Mine"}, {"permission_mode", "auto"}})}})), done_ev("tool_calls")}},
                             Turn{{text_ev("ok"), done_ev()}}});
        (void)run(rig, alice, Json::object({{"messages", user_msg("go")}, {"agent_id", from}}));
        std::scoped_lock l(probe.mu);
        REQUIRE(probe.results.size() == n0 + 2);
        CHECK(!probe.results[n0]);        // bob's private agent: missing
        CHECK_EQ(probe.modes[n0], std::string("ask"));
        CHECK(probe.results[n0 + 1]);     // her own: switched, but nothing widened
        CHECK_EQ(probe.modes[n0 + 1], std::string("ask"));
        CHECK(probe.policies[n0 + 1]["all"] != Json(true));
    }
}

// ------------------------------------------------------------------------------------------------- clean_flows

TEST(agent_put_and_import_store_flows_cleaned) {
    Rig rig("local", "flows-clean");
    REQUIRE(rig.app.ok());
    const std::string hdr = "Content-Type: application/json\r\n";
    // Cleanable but hostile: junk entries and keys, 40 branches, a 600-character expression, an over-long name.
    Json branches = Json::array();
    for (int i = 0; i < 40; ++i) branches.push_back(Json::object({{"expr", std::string(600, '1')}, {"next", "e"}}));
    const Json hostile = Json(Json::Array{
        "junk", 5, Json(),
        Json::object({{"id", "f"}, {"name", std::string(500, 'n')}, {"evil", "x"}, {"start", "c"},
                      {"nodes", Json(Json::Array{Json::object({{"id", "c"}, {"type", "condition"}, {"branches", branches}, {"else_next", "e"}, {"__proto__", 1}}),
                                                 Json::object({{"id", "e"}, {"type", "end"}}), "junk"})}})});
    const Json want = cleaned(hostile);
    auto r = rig.app.post("/api/agents", Json::object({{"name", "X"}}).dump(), hdr);
    REQUIRE(r.status == 200);
    const std::string id = r.json()["id"].str();
    r = rig.app.put("/api/agents/" + id, Json::object({{"name", "X"}, {"flows", hostile}}).dump(), hdr);
    REQUIRE(r.status == 200);
    CHECK(r.json()["flows"] == want);
    CHECK((*rig.agent().studio().find(id))["flows"] == want);
    r = rig.app.post("/api/agents/import", Json::object({{"agent", Json::object({{"name", "Imp"}, {"flows", hostile}})}}).dump(), hdr);
    REQUIRE(r.status == 200);
    CHECK(r.json()["agent"]["flows"] == want);   // the import answers {"agent": ...}
    CHECK((*rig.agent().studio().find(r.json()["agent"]["id"].str()))["flows"] == want);
    // Python's TypeError shapes: 500, nothing stored.
    const Json type_error = parse(R"([{"id": "f", "name": "F", "start": "a", "nodes": 5}])");
    REQUIRE(!feat_flows::clean_flows(type_error).has_value());
    r = rig.app.put("/api/agents/" + id, Json::object({{"name", "Y"}, {"flows", type_error}}).dump(), hdr);
    CHECK_EQ(r.status, 500);
    CHECK((*rig.agent().studio().find(id))["name"] == Json("X"));
    r = rig.app.post("/api/agents/import", Json::object({{"agent", Json::object({{"name", "Imp2"}, {"flows", type_error}})}}).dump(), hdr);
    CHECK_EQ(r.status, 500);
}

#else
TEST(flows_bridge_tests_need_the_flows_package) {}   // built without feat_flows: nothing to test here
#endif
