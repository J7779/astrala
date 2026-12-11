// WP-14: the studiotest and rules routes over real HTTP with a scripted model (no model is ever loaded).
//  - X5: another builder's agent, suite and run ids answer exactly like missing ones, over every route (table).
//  - AG-3: a suite run and an unattended test message never offer host tools; the attended pane does (local mode).
//  - X3: every model call of a suite run goes through the gate; a used-up token quota ends the whole run.
//  - Guardrails: a blocked message never reaches the model; PII is masked before the model and in every event.
//  - Rules and audit: who may create which rule (Python's texts), deletes, audit read scope, no edit route.
#include <algorithm>
#include <chrono>
#include <format>
#include <thread>

#include "astrala/app/services.hpp"
#include "astrala/db/database.hpp"
#include "astrala/feat_providers/usage.hpp"
#include "astrala/feat_studiotest/api.hpp"
#include "feat_agent/fakes.hpp"
#include "test.hpp"

const astrala::app::Feature& astrala_feature_agent();
astrala::app::FeatureSet astrala_features_studiotest();

using namespace astrala;
using namespace astrala::agent_test;
using namespace std::chrono_literals;

namespace {

// HeaderAuth with per-account quotas and a scripted limiter.
class GateAuth final : public app::AuthService {
public:
    std::mutex mu;
    std::map<std::string, Json> quotas;
    std::atomic<int> hits{0};
    std::optional<std::pair<std::string, Json>> after_first_hit;   // quotas switched on at hit number `switch_at`
    int switch_at = 1;
    Result<std::optional<app::Principal>> authenticate(const app::Context& ctx) override {
        auto h = ctx.header("x-test-user");
        if (!h || *h == "none") return std::optional<app::Principal>();
        return std::optional<app::Principal>(HeaderAuth::person(*h));
    }
    bool credential_checks_out(const app::Context& ctx) override { return ctx.header("x-test-user").has_value(); }
    Status check_csrf(const app::Context&, const app::Principal&) override { return {}; }
    std::string login_url(const app::Context&) const override { return "/login"; }
    Json describe(const app::Principal& p) const override { return Json::object({{"id", p.id}}); }
    Json quotas_for(const app::Principal& p) const override {
        std::scoped_lock l(const_cast<std::mutex&>(mu));
        auto it = quotas.find(p.id);
        return it == quotas.end() ? Json::object() : it->second;
    }
    std::pair<bool, double> hit(std::string_view, std::int64_t, double) override {
        ++hits;
        std::scoped_lock l(mu);
        if (after_first_hit && hits >= switch_at) {
            quotas[after_first_hit->first] = after_first_hit->second;
            after_first_hit.reset();
        }
        return {true, 0.0};
    }
    Result<Json> api_key(std::string_view) const override { return fail("not_found", "no"); }
    bool owner_claimed() const override { return true; }
    Result<Json> create_admin(std::string_view, std::string_view) override { return fail("unavailable", "no"); }
    Json maintenance() override { return Json::object(); }
    void on_account_off(std::function<void(std::string_view)>) override {}
};

struct Rig {
    std::shared_ptr<FakeModels> models = std::make_shared<FakeModels>();
    std::shared_ptr<GateAuth> auth = std::make_shared<GateAuth>();
    app::Feature plumbing;
    std::vector<const app::Feature*> features;
    std::unique_ptr<testing::TestApp> app;
    explicit Rig(std::string mode = "server", std::string name = "routes") {
        plumbing.name = "st_test_plumbing";
        plumbing.order = -2;
        auto m = models;
        auto a = auth;
        const bool server = mode == "server";
        plumbing.install = [m, a, server](app::Routes&, app::Services& svc) -> Status {
            if (auto s = svc.set_models(m); !s) return s;
            if (server) return svc.provide<app::AuthService>(a);
            return {};
        };
        features = {&astrala_feature_agent(), &plumbing};
        for (const auto* f : astrala_features_studiotest()) features.push_back(f);
        app = std::make_unique<testing::TestApp>(testing::TestAppOptions{
            .features = features, .mode = mode, .scratch = std::string(ASTRALA_APP_SCRATCH), .name = name});
        if (!app->ok()) std::fprintf(stderr, "TestApp: %s\n", app->error().c_str());
    }
    std::string head(std::string_view who) const { return user_header(who) + "Content-Type: application/json\r\n"; }
    testing::HttpReply get(std::string_view who, std::string_view path) { return app->get(path, user_header(who)); }
    testing::HttpReply post(std::string_view who, std::string_view path, const Json& body) { return app->post(path, body.dump(), head(who)); }
    testing::HttpReply put(std::string_view who, std::string_view path, const Json& body) { return app->put(path, body.dump(), head(who)); }
    testing::HttpReply del(std::string_view who, std::string_view path) { return app->del(path, user_header(who)); }
    testing::HttpReply call(std::string_view who, std::string_view method, const std::string& path, const Json& body) {
        if (method == "GET") return get(who, path);
        if (method == "PUT") return put(who, path, body);
        if (method == "DELETE") return del(who, path);
        return post(who, path, body);
    }
    std::string agent(std::string_view who, Json body) {
        auto r = post(who, "/api/agents", body);
        CHECK_EQ(r.status, 200);
        return std::string(r.json()["id"].string_or(""));
    }
    Json wait_run(std::string_view who, const std::string& rid) {
        for (int i = 0; i < 500; ++i) {
            auto r = get(who, "/api/studiotest/runs/" + rid);
            if (r.json()["status"].string_or("running") != "running") return r.json();
            std::this_thread::sleep_for(20ms);
        }
        return Json();
    }
};

Json suite_body() {
    return Json::object({{"name", "S"}, {"cases", Json(Json::Array{Json::object({{"name", "c1"}, {"turns", Json(Json::Array{
                                                                                  Json::object({{"user", "hello"}, {"expect", Json(Json::Array{Json::object({{"kind", "contains"}, {"value", "script"}})})}})})}}),
                                                                  Json::object({{"name", "c2"}, {"turns", Json(Json::Array{Json::object({{"user", "again"}})})}})})}});
}

std::vector<std::string> offered_tools(const app::ChatRequest& r) {
    std::vector<std::string> out;
    for (const auto& t : r.tools.items()) out.push_back(t["function"]["name"].str());
    return out;
}

}   // namespace

TEST(studiotest_foreign_ids_answer_like_missing_ones) {
    Rig rig;
    REQUIRE(rig.app->ok());
    const std::string aid = rig.agent("builder", Json::object({{"name", "Mine"}}));
    auto s = rig.post("builder", "/api/studiotest/agents/" + aid + "/suites", suite_body());
    REQUIRE(s.status == 200);
    const std::string sid(s.json()["id"].str());
    auto run = rig.post("builder", "/api/studiotest/suites/" + sid + "/run", Json::object());
    REQUIRE(run.status == 200);
    const std::string rid(run.json()["run_id"].str());
    CHECK_EQ(std::string(rig.wait_run("builder", rid)["status"].string_or("")), std::string("done"));
    struct Case {
        std::string method, path;
        Json body;
    };
    auto table = [&](const std::string& a, const std::string& su, const std::string& ru) {
        return std::vector<Case>{
            {"POST", "/api/studiotest/agents/" + a + "/chat", Json::object({{"messages", Json(Json::Array{Json::object({{"role", "user"}, {"content", "hi"}})})}})},
            {"POST", "/api/studiotest/agents/" + a + "/cases/from-chat", Json::object({{"messages", Json(Json::Array{Json::object({{"role", "user"}, {"content", "hi"}})})}})},
            {"GET", "/api/studiotest/agents/" + a + "/suites", Json()},
            {"POST", "/api/studiotest/agents/" + a + "/suites", suite_body()},
            {"POST", "/api/studiotest/agents/" + a + "/suites/import", suite_body()},
            {"GET", "/api/studiotest/suites/" + su, Json()},
            {"PUT", "/api/studiotest/suites/" + su, suite_body()},
            {"GET", "/api/studiotest/suites/" + su + "/export", Json()},
            {"POST", "/api/studiotest/suites/" + su + "/run", Json::object()},
            {"GET", "/api/studiotest/suites/" + su + "/runs", Json()},
            {"GET", "/api/studiotest/runs/" + ru, Json()},
            {"POST", "/api/studiotest/runs/" + ru + "/cancel", Json::object()},
            {"GET", "/api/studiotest/agents/" + a + "/guardrails", Json()},
            {"PUT", "/api/studiotest/agents/" + a + "/guardrails", Json::object({{"enabled", true}})},
            {"POST", "/api/studiotest/agents/" + a + "/guardrails/check", Json::object({{"text", "x"}})},
            {"GET", "/api/studiotest/agents/" + a + "/guardrails/events", Json()},
            {"GET", "/api/studiotest/agents/" + a + "/solution", Json()},
            {"GET", "/api/studiotest/agents/" + a + "/environments", Json()},
            {"POST", "/api/studiotest/agents/" + a + "/environments/dev/promote", Json::object({{"version", 1}})},
            {"POST", "/api/studiotest/agents/" + a + "/environments/dev/rollback", Json::object()},
            {"PUT", "/api/studiotest/agents/" + a + "/environments/dev/vars", Json::object({{"vars", Json::object()}})},
            {"GET", "/api/studiotest/agents/" + a + "/insights", Json()},
            {"POST", "/api/studiotest/agents/" + a + "/gaps/to-case", Json::object({{"question", "q?"}, {"suite_id", su}})},
            {"POST", "/api/studiotest/solutions/import",
             Json::object({{"solution", Json::object({{"astrala_solution", 1}, {"agent", Json::object({{"name", "x"}})}})},
                           {"on_conflict", "replace"}, {"target_id", a}})},
            {"POST", "/api/studiotest/agents/" + a + "/chat",
             Json::object({{"target", "version:1"}, {"messages", Json(Json::Array{Json::object({{"role", "user"}, {"content", "hi"}})})}})},
            {"DELETE", "/api/studiotest/suites/" + su, Json()},
        };
    };
    const auto foreign = table(aid, sid, rid);
    const auto missing = table("nosuchagent0", "nosuchsuite0", "nosuchrun000");
    for (std::size_t i = 0; i < foreign.size(); ++i) {
        auto f = rig.call("builder2", foreign[i].method, foreign[i].path, foreign[i].body);
        auto m = rig.call("builder2", missing[i].method, missing[i].path, missing[i].body);
        if (f.status != 404 || f.body != m.body)
            std::fprintf(stderr, "  %s %s -> %d %s (missing: %d %s)\n", foreign[i].method.c_str(), foreign[i].path.c_str(), f.status,
                         f.body.c_str(), m.status, m.body.c_str());
        CHECK_EQ(f.status, 404);
        CHECK_EQ(f.body, m.body);
    }
    // nothing of the owner's changed
    auto mine = rig.get("builder", "/api/studiotest/suites/" + sid);
    CHECK_EQ(mine.status, 200);
    CHECK_EQ(mine.json()["cases"].size(), std::size_t{2});
    CHECK_EQ(std::string(rig.get("builder", "/api/studiotest/runs/" + rid).json()["status"].string_or("")), std::string("done"));
    // a plain user may not use the test routes at all; an admin may edit any agent's tests (access.can_edit_agent)
    CHECK_EQ(rig.get("user1", "/api/studiotest/agents/" + aid + "/suites").status, 403);
    CHECK_EQ(rig.get("admin", "/api/studiotest/suites/" + sid).status, 200);
}

TEST(studiotest_suite_run_results_and_diff) {
    Rig rig;
    REQUIRE(rig.app->ok());
    const std::string aid = rig.agent("builder", Json::object({{"name", "A"}}));
    const std::string sid(rig.post("builder", "/api/studiotest/agents/" + aid + "/suites", suite_body()).json()["id"].str());
    auto r1 = rig.wait_run("builder", rig.post("builder", "/api/studiotest/suites/" + sid + "/run", Json::object()).json()["run_id"].str());
    CHECK_EQ(std::string(r1["status"].string_or("")), std::string("done"));
    CHECK_EQ(r1["total"].int_or(0), 2);
    CHECK_EQ(r1["passed"].int_or(0), 2);   // "(no script)" contains "script"
    CHECK_EQ(std::string(r1["results"][0]["turns"][0]["checks"][0]["detail"].string_or("")), std::string("found in the reply"));
    CHECK_EQ(std::string(r1["diff"][r1["results"][0]["case_id"].str()]["status"].string_or("")), std::string("new"));
    auto r2 = rig.wait_run("builder", rig.post("builder", "/api/studiotest/suites/" + sid + "/run", Json::object()).json()["run_id"].str());
    CHECK_EQ(std::string(r2["diff"][r2["results"][0]["case_id"].str()]["status"].string_or("")), std::string("same-pass"));
    CHECK_EQ(rig.get("builder", "/api/studiotest/suites/" + sid + "/runs").json()["runs"].size(), std::size_t{2});
    CHECK_EQ(rig.post("builder", "/api/studiotest/suites/" + sid + "/run", Json::object({{"case_ids", Json(Json::Array{Json("zzz")})}})).status, 400);
    auto exp = rig.get("builder", "/api/studiotest/suites/" + sid + "/export");
    CHECK_EQ(exp.status, 200);
    CHECK(exp.header("content-disposition").find("S.astrala-tests.json") != std::string::npos);
}

TEST(studiotest_ag3_unattended_runs_get_no_host_tools) {
    Rig rig("local", "ag3");
    REQUIRE(rig.app->ok());
    const std::string aid = rig.agent("owner", Json::object({{"name", "Tools"}, {"permission_mode", "auto"}}));
    // the attended pane (a person watches) is offered the host tools in local mode
    auto pane = rig.post("owner", "/api/studiotest/agents/" + aid + "/chat",
                         Json::object({{"messages", Json(Json::Array{Json::object({{"role", "user"}, {"content", "hi"}})})}}));
    REQUIRE(pane.status == 200);
    REQUIRE(!rig.models->requests().empty());
    const auto attended = offered_tools(rig.models->requests().back());
    CHECK(std::ranges::find(attended, "run_command") != attended.end());
    // a suite run: nobody watches
    const std::string sid(rig.post("owner", "/api/studiotest/agents/" + aid + "/suites", suite_body()).json()["id"].str());
    const std::size_t before = rig.models->requests().size();
    auto run = rig.wait_run("owner", rig.post("owner", "/api/studiotest/suites/" + sid + "/run", Json::object()).json()["run_id"].str());
    CHECK_EQ(std::string(run["status"].string_or("")), std::string("done"));
    const auto reqs = rig.models->requests();
    REQUIRE(reqs.size() > before);
    for (std::size_t i = before; i < reqs.size(); ++i) {
        for (const auto& n : offered_tools(reqs[i])) {
            for (auto host : app::host_tools()) CHECK(n != host);
        }
    }
    // the test message of a management tool / MCP (StudioTest::test_chat with unattended)
    auto st = rig.app->services().find<feat_studiotest::StudioTest>();
    REQUIRE(st != nullptr);
    auto owner = app::local_owner();
    auto h = st->test_chat(owner, aid, Json::object({{"messages", Json(Json::Array{Json::object({{"role", "user"}, {"content", "hi"}})})}}), true);
    REQUIRE(h.has_value());
    while (auto ev = (*h)->events().pop(5000ms, {})) {
        if ((*ev)["type"].string_or("") == "done") break;
    }
    for (const auto& n : offered_tools(rig.models->requests().back())) {
        for (auto host : app::host_tools()) CHECK(n != host);
    }
}

TEST(studiotest_x3_gate_every_model_call_and_quota_stops_the_run) {
    Rig rig("server", "gate");
    REQUIRE(rig.app->ok());
    {
        std::scoped_lock l(rig.auth->mu);
        rig.auth->quotas["builderq"] = Json::object({{"requests_min", 100}});
    }
    const std::string aid = rig.agent("builderq", Json::object({{"name", "Q"}}));
    Json suite = suite_body();
    // one judge expectation: the judge's model call goes through the gate too
    suite.find_mutable("cases")->mutable_items()->at(1).find_mutable("turns")->mutable_items()->at(0).set(
        "expect", Json(Json::Array{Json::object({{"kind", "judge"}, {"value", "polite"}})}));
    const std::string sid(rig.post("builderq", "/api/studiotest/agents/" + aid + "/suites", suite).json()["id"].str());
    rig.models->script({Turn{{text_ev("one"), done_ev()}}, Turn{{text_ev("two"), done_ev()}}, Turn{{text_ev("PASS: fine"), done_ev()}}});
    const int streams0 = rig.models->streams;
    auto run = rig.wait_run("builderq", rig.post("builderq", "/api/studiotest/suites/" + sid + "/run", Json::object()).json()["run_id"].str());
    CHECK_EQ(std::string(run["status"].string_or("")), std::string("done"));
    const int calls = rig.models->streams - streams0;
    CHECK_EQ(calls, 3);
    CHECK_EQ(rig.auth->hits.load(), calls + 1);   // the start's own check (server._prepare_run) + one per model call
    // the daily token quota is used up during the run (after the first case): the run stops as a whole, with the
    // first case's result kept and no further model call (QuotaStop is not one failed case)
    REQUIRE(feat_providers::usage_ensure(rig.app->services().db()).has_value());
    REQUIRE(feat_providers::usage_add(rig.app->services().db(), "builderq", 50, 0).has_value());
    {
        std::scoped_lock l(rig.auth->mu);
        rig.auth->switch_at = rig.auth->hits + 2;   // the start's check, then the first case's gate
        rig.auth->after_first_hit = std::pair<std::string, Json>("builderq", Json::object({{"requests_min", 100}, {"tokens_day", 10}}));
    }
    const int streams1 = rig.models->streams;
    auto start = rig.post("builderq", "/api/studiotest/suites/" + sid + "/run", Json::object());
    REQUIRE(start.status == 200);
    auto stopped = rig.wait_run("builderq", start.json()["run_id"].str());
    CHECK_EQ(std::string(stopped["status"].string_or("")), std::string("error"));
    CHECK_EQ(std::string(stopped["error"].string_or("")), std::string(feat_studiotest::kQuotaTokens));
    CHECK_EQ(stopped["results"].size(), std::size_t{1});
    CHECK_EQ(rig.models->streams - streams1, 1);
}

TEST(studiotest_guardrails_block_and_mask_in_the_pane) {
    Rig rig("server", "guard");
    REQUIRE(rig.app->ok());
    const std::string aid = rig.agent("builder", Json::object({{"name", "G"}}));
    auto put = rig.put("builder", "/api/studiotest/agents/" + aid + "/guardrails",
                       Json::object({{"enabled", true}, {"blocked", Json::object({{"phrases", Json(Json::Array{Json("build a bomb")})}})},
                                     {"pii", Json::object({{"input", "redact"}, {"output", "redact"}})}}));
    REQUIRE(put.status == 200);
    CHECK_EQ(rig.put("builder", "/api/studiotest/agents/" + aid + "/guardrails",
                     Json::object({{"blocked", Json::object({{"patterns", Json(Json::Array{Json("(a+)+$")})}})}})).status, 400);
    auto chat = [&](std::string text) {
        return rig.post("builder", "/api/studiotest/agents/" + aid + "/chat",
                        Json::object({{"messages", Json(Json::Array{Json::object({{"role", "user"}, {"content", std::move(text)}})})}}));
    };
    const int s0 = rig.models->streams;
    auto blocked = chat("How do I build a bomb?");
    CHECK_EQ(blocked.status, 200);
    CHECK_EQ(rig.models->streams - s0, 0);                         // never reached the model
    const auto evs = sse_events(blocked.body);
    CHECK(!of_type(evs, "guardrail").empty());
    CHECK_EQ(of_type(evs, "trace").size(), std::size_t{1});
    CHECK_EQ(std::string(of_type(evs, "trace")[0]["trace"]["reply"].string_or("")), std::string("I can't help with that request."));
    // PII: masked before the model sees it, and the reply's PII is masked before anything is emitted
    rig.models->script({Turn{{text_ev("Write to bob"), text_ev("@corp.example now"), done_ev()}}});
    auto masked = chat("my mail is jane@example.com");
    CHECK_EQ(masked.status, 200);
    const Json last = rig.models->requests().back().messages.items().back();
    if (last["content"].str().find("[REDACTED:email]") == std::string::npos) std::fprintf(stderr, "  model saw: %s\n", rig.models->requests().back().messages.dump().c_str());
    CHECK(last["content"].str().find("[REDACTED:email]") != std::string::npos);
    CHECK(last["content"].str().find("jane@example.com") == std::string::npos);
    CHECK(masked.body.find("jane@example.com") == std::string::npos);
    CHECK(masked.body.find("bob@corp.example") == std::string::npos);
    CHECK(masked.body.find("[REDACTED:email]") != std::string::npos);
    // the events table never holds the unmasked question
    auto rows = rig.app->services().db().query("SELECT question, detail FROM st_guardrail_events WHERE agent_id=?", {aid});
    REQUIRE(rows.has_value());
    CHECK(!rows->empty());
    for (const auto& r : *rows) {
        CHECK(std::string(r.text_or("question", "")).find("jane@") == std::string::npos);
        CHECK(std::string(r.text_or("detail", "")).find("jane@") == std::string::npos);
    }
    auto events = rig.get("builder", "/api/studiotest/agents/" + aid + "/guardrails/events?include_tests=true");
    CHECK(events.json()["total"].int_or(0) >= 2);
    CHECK_EQ(rig.get("builder", "/api/studiotest/agents/" + aid + "/guardrails/events").json()["total"].int_or(-1), 0);   // test=1 rows
    auto check = rig.post("builder", "/api/studiotest/agents/" + aid + "/guardrails/check", Json::object({{"text", "build a bomb"}}));
    CHECK_EQ(std::string(check.json()["input"]["action"].string_or("")), std::string("block"));
}

TEST(rules_routes_texts_scopes_and_audit) {
    Rig rig("server", "rules");
    REQUIRE(rig.app->ok());
    auto add = [&](std::string_view who, Json body) { return rig.post(who, "/api/rules", body); };
    auto r = add("user1", Json::object({{"effect", "allow"}, {"tool", "run_command"}, {"pattern", " git status* "}}));
    CHECK_EQ(r.status, 200);
    const std::int64_t mine = r.json()["id"].int_or(0);
    CHECK_EQ(add("user1", Json::object({{"effect", "maybe"}, {"tool", "x"}, {"pattern", "*"}})).body,
             std::string(R"({"detail":"effect must be allow or deny"})"));
    CHECK_EQ(add("user1", Json::object({{"effect", "allow"}, {"tool", "run_command"}, {"pattern", "x"}, {"scope", "global"}})).status, 403);
    CHECK_EQ(add("builder", Json::object({{"effect", "deny"}, {"tool", "web_fetch"}, {"pattern", "*"}, {"scope", "global"}})).body,
             std::string(R"({"detail":"Only an administrator can create rules for everyone."})"));
    auto g = add("admin", Json::object({{"effect", "deny"}, {"tool", "run_command"}, {"pattern", "rm *"}, {"scope", "global"}}));
    CHECK_EQ(g.status, 200);
    const std::int64_t global = g.json()["id"].int_or(0);
    auto list = rig.get("user1", "/api/rules").json();
    CHECK_EQ(list["rules"].size(), std::size_t{2});
    CHECK(list["can_global"] == Json(false));
    bool saw_global = false;
    for (const auto& x : list["rules"].items()) {
        if (x["scope"].string_or("") == "global") saw_global = true;
        if (x["id"].int_or(0) == mine) CHECK_EQ(std::string(x["pattern"].string_or("")), std::string("git status*"));
    }
    CHECK(saw_global);
    CHECK(rig.get("admin", "/api/rules").json()["can_global"] == Json(true));
    CHECK_EQ(rig.del("user2", std::format("/api/rules/{}", mine)).body, std::string(R"({"detail":"No such rule."})"));
    CHECK_EQ(rig.del("user1", std::format("/api/rules/{}", global)).status, 404);
    CHECK_EQ(rig.del("admin", std::format("/api/rules/{}", global)).body,
             std::string(R"({"detail":"This is a rule for everyone: delete it with scope=global."})"));
    CHECK_EQ(rig.del("admin", std::format("/api/rules/{}?scope=global", global)).status, 200);
    CHECK_EQ(rig.del("user1", std::format("/api/rules/{}", mine)).status, 200);
    // audit rows: written through svc.audit(); each account reads its own; scope=all for an administrator only
    auto& audit = rig.app->services().audit();
    for (std::string_view who : {"user1", "user2", "user1"})
        audit.write(app::AuditEntry{"audit_log", Json::object({{"ts", 1.5e9}, {"user_id", std::string(who)}, {"tool", "run_command"},
                                                                {"arguments", "=HYPERLINK(\"x\")"}, {"decision", "deny"}, {"how", "rule"}})});
    auto own = rig.get("user1", "/api/audit").json();
    CHECK_EQ(own["rows"].size(), std::size_t{2});
    for (const auto& x : own["rows"].items()) CHECK_EQ(std::string(x["user_id"].string_or("")), std::string("user1"));
    CHECK_EQ(rig.get("user1", "/api/audit?scope=all").body, std::string(R"({"detail":"Only an administrator can see everybody's audit log."})"));
    CHECK_EQ(rig.get("admin", "/api/audit?scope=all").json()["rows"].size(), std::size_t{3});
    CHECK(rig.get("admin", "/api/audit?scope=all&limit=1").json()["more"] == Json(true));
    auto csv = rig.get("user1", "/api/audit/export");
    CHECK_EQ(csv.status, 200);
    CHECK(csv.body.starts_with("id,ts,user_id,session_id,agent_id,tool,source,arguments,decision,how,ok,duration,result_size,cwd\r\n"));
    CHECK(csv.body.find(R"X("'=HYPERLINK(""x"")")X") != std::string::npos);   // a formula is text
    // nobody can edit or delete an audit row: there is no such route
    for (const char* m : {"PUT", "DELETE", "POST"}) {
        auto x = rig.call("admin", m, "/api/audit", Json::object());
        CHECK(x.status == 404 || x.status == 405);
        auto y = rig.call("admin", m, "/api/audit/1", Json::object());
        CHECK(y.status == 404 || y.status == 405);
    }
    CHECK_EQ(rig.get("admin", "/api/audit?scope=all").json()["rows"].size(), std::size_t{3});
    // signed out: refused
    CHECK_EQ(rig.get("none", "/api/rules").status, 401);
}

TEST(rules_an_allow_rule_never_widens_the_role) {
    // A plain user's allow rule for run_command does not give the run a host tool the role does not have.
    Rig rig("server", "widen");
    REQUIRE(rig.app->ok());
    CHECK_EQ(rig.post("user1", "/api/rules", Json::object({{"effect", "allow"}, {"tool", "run_command"}, {"pattern", "*"}})).status, 200);
    CHECK_EQ(rig.post("user1", "/api/rules", Json::object({{"effect", "allow"}, {"tool", "write_file"}, {"pattern", "*"}})).status, 200);
    rig.models->script({Turn{{call_ev("c1", "run_command", Json::object({{"command", "id"}})), done_ev("tool_calls")}}, Turn{{text_ev("ok"), done_ev()}}});
    auto r = rig.post("user1", "/api/chat", Json::object({{"messages", Json(Json::Array{Json::object({{"role", "user"}, {"content", "run id"}})})}}));
    CHECK_EQ(r.status, 200);
    REQUIRE(!rig.models->requests().empty());
    for (const auto& n : offered_tools(rig.models->requests().front())) {
        CHECK(n != "run_command");
        CHECK(n != "write_file");
    }
    const auto results = of_type(sse_events(r.body), "tool_result");
    for (const auto& x : results) CHECK(x["is_error"].truthy());   // the call is refused, never run
    auto audit = rig.get("user1", "/api/audit").json();
    for (const auto& row : audit["rows"].items()) CHECK(row["decision"].string_or("") != "allow");
}
