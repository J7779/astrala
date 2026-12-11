// The /api/flows routes over real HTTP with the real agent package (studio store): ownership on every route
// (table-driven: two builders, a plain user, an admin, nobody), a foreign id answers byte-identically to a missing
// one (X5), body checks and texts as Python, and the turn handler failing closed without the agent bridge.
#include <format>

#include "astrala/app/services.hpp"
#include "astrala/app/tool.hpp"
#include "astrala/db/database.hpp"
#include "astrala/feat_agent/studio.hpp"
#include "astrala/feat_flows/flows.hpp"
#include "astrala/feat_flows/bridge.hpp"
#include "astrala/feat_flows/service.hpp"
#include "support.hpp"
#include "test.hpp"

const astrala::app::Feature& astrala_feature_agent();
const astrala::app::Feature& astrala_feature_flows();

using namespace astrala;
using astrala::testing::TestApp;
using astrala::testing::TestAppOptions;

namespace {

app::Principal person(std::string id, app::Role role) {
    app::Principal p;
    p.id = std::move(id);
    p.name = p.id;
    p.role = role;
    p.via = app::Via::session;
    return p;
}

class SwitchAuth final : public app::AuthService {
public:
    Result<std::optional<app::Principal>> authenticate(const app::Context& ctx) override {
        auto h = ctx.header("x-test-user");
        if (!h) return std::optional<app::Principal>();
        if (*h == "alice") return std::optional(person("alice", app::Role::builder));
        if (*h == "bob") return std::optional(person("bob", app::Role::builder));
        if (*h == "carol") return std::optional(person("carol", app::Role::user));
        if (*h == "root") return std::optional(person("root", app::Role::admin));
        return std::optional<app::Principal>();
    }
    bool credential_checks_out(const app::Context& ctx) override { return ctx.header("x-test-user").has_value(); }
    Status check_csrf(const app::Context&, const app::Principal&) override { return {}; }
    std::string login_url(const app::Context&) const override { return "/login"; }
    Json describe(const app::Principal& p) const override { return Json::object({{"id", p.id}}); }
    Json quotas_for(const app::Principal&) const override { return Json::object(); }
    std::pair<bool, double> hit(std::string_view, std::int64_t, double) override { return {true, 0.0}; }
    Result<Json> api_key(std::string_view) const override { return fail("not_found", "no"); }
    bool owner_claimed() const override { return true; }
    Result<Json> create_admin(std::string_view, std::string_view) override { return fail("unavailable", "no"); }
    Json maintenance() override { return Json::object(); }
    void on_account_off(std::function<void(std::string_view)>) override {}
};

Json flow_age() {
    auto p = Json::parse(R"({"id": "age", "name": "Age check", "description": "Checks the user's age",
        "trigger": {"phrases": ["age check"]}, "start": "q",
        "nodes": [{"id": "q", "type": "question", "text": "How old are you?", "var": "age", "entity": "number",
                   "retry_text": "A number, please.", "next": "c"},
                  {"id": "c", "type": "condition", "branches": [{"expr": "age >= 18", "next": "adult"}], "else_next": "minor"},
                  {"id": "adult", "type": "message", "text": "Welcome, {age} is fine.", "next": "e"},
                  {"id": "minor", "type": "message", "text": "Sorry, {age} is too young.", "next": "e"},
                  {"id": "e", "type": "end"}]})");
    return *p;
}

struct Site {
    std::shared_ptr<SwitchAuth> auth = std::make_shared<SwitchAuth>();
    app::Feature plumbing;
    std::unique_ptr<TestApp> app;
    std::shared_ptr<feat_flows::FlowAgentBridge> bridge;
    explicit Site(bool server, std::string name, std::shared_ptr<feat_flows::FlowAgentBridge> b = nullptr) : bridge(std::move(b)) {
        plumbing.name = "test_plumbing";
        plumbing.order = -1;
        plumbing.install = [this, server](app::Routes&, app::Services& svc) -> Status {
            if (bridge) {
                if (auto st = svc.provide<feat_flows::FlowAgentBridge>(bridge); !st) return st;
            }
            if (server) return svc.provide<app::AuthService>(auth);
            return {};
        };
        TestAppOptions o;
        o.features = {&plumbing, &astrala_feature_agent(), &astrala_feature_flows()};
        o.scratch = ASTRALA_APP_SCRATCH;
        o.name = std::move(name);
        if (server) o.config = Json::object({{"mode", "server"}, {"server", Json::object({{"allow_insecure_http", true}})}});
        app = std::make_unique<TestApp>(o);
        if (!app->ok()) std::fprintf(stderr, "TestApp: %s\n", app->error().c_str());
    }
    std::string agent(std::string_view owner, std::string_view vis, std::string_view name) {
        auto studio = app->services().find<feat_agent::StudioStore>();
        auto r = studio->create(Json::object({{"name", std::string(name)}, {"visibility", std::string(vis)}}), std::string(owner));
        if (!r) return {};
        (void)studio->store(*r, std::string(owner), std::string(vis));
        return (*r)["id"].str();
    }
    static std::string as(std::string_view u) {
        return u.empty() ? std::string("Content-Type: application/json\r\n")
                         : std::format("X-Test-User: {}\r\nContent-Type: application/json\r\n", u);
    }
    testing::HttpReply call(std::string_view who, std::string_view method, const std::string& path, const Json& body = Json()) {
        if (method == "GET") return app->get(path, as(who));
        if (method == "PUT") return app->put(path, python_json_dumps(body), as(who));
        return app->post(path, python_json_dumps(body), as(who));
    }
};

}   // namespace

TEST(flows_routes_ownership_table) {
    Site s(true, "routes-server");
    REQUIRE(s.app->ok());
    const std::string mine = s.agent("alice", "private", "Mine");
    const std::string shared = s.agent("bob", "org", "Shared");
    REQUIRE(!mine.empty() && !shared.empty());
    const Json put_body = Json::object({{"flows", Json(Json::Array{flow_age()})}});
    REQUIRE(s.call("alice", "PUT", "/api/flows/" + mine, put_body).status == 200);

    struct Route {
        std::string method, suffix;
        Json body;
    };
    const std::vector<Route> routes = {{"GET", "", Json()},
                                       {"PUT", "", Json::object({{"flows", Json::array()}})},
                                       {"POST", "/validate", Json::object({{"flows", Json::array()}})},
                                       {"POST", "/match", Json::object({{"text", "age check"}})}};
    for (const auto& r : routes) {
        const std::string path = "/api/flows/" + mine + r.suffix;
        // another builder: exactly the answer for an id that does not exist
        auto foreign = s.call("bob", r.method, path, r.body);
        auto missing = s.call("bob", r.method, "/api/flows/nope123" + r.suffix, r.body);
        CHECK_EQ(foreign.status, 404);
        CHECK_EQ(foreign.body, missing.body);
        CHECK_EQ(foreign.jstr("detail"), std::string("No such agent"));
        // an org-shared agent of someone else is visible but not editable
        CHECK_EQ(s.call("alice", r.method, "/api/flows/" + shared + r.suffix, r.body).status, 404);
        // roles: a plain user and nobody are refused before the handler
        const int user_status = s.call("carol", r.method, path, r.body).status;
        CHECK(user_status == 401 || user_status == 403);
        const int anon_status = s.call("", r.method, path, r.body).status;
        CHECK(anon_status == 401 || anon_status == 403);
        // a malformed id answers like a missing one
        CHECK_EQ(s.call("alice", r.method, "/api/flows/..%2Fx" + r.suffix, r.body).status, 404);
    }
    // the owner's flows were not changed by anyone else (PUT with [] above was refused for bob)
    auto mine_get = s.call("alice", "GET", "/api/flows/" + mine);
    CHECK_EQ(mine_get.status, 200);
    CHECK_EQ(mine_get.json()["flows"].size(), std::size_t{1});
    CHECK_EQ(s.call("root", "GET", "/api/flows/" + mine).status, 200);   // admin may edit any agent
    // hand-off targets: never the agent itself, never another account's private agent; an org-shared one is
    // allowed with its own policy for narrowing
    feat_flows::HandoffCaller bob_caller;
    bob_caller.agent_id = shared;
    bob_caller.agent = Json::object({{"id", shared}});
    bob_caller.user = "bob";
    CHECK(feat_flows::resolve_handoff(s.app->services(), bob_caller, mine).is_null());
    CHECK(feat_flows::resolve_handoff(s.app->services(), bob_caller, shared).is_null());
    CHECK(feat_flows::resolve_handoff(s.app->services(), bob_caller, "nope123").is_null());
    feat_flows::HandoffCaller alice_caller;
    alice_caller.agent_id = mine;
    alice_caller.agent = Json::object({{"id", mine}});
    alice_caller.user = "alice";
    const Json got = feat_flows::resolve_handoff(s.app->services(), alice_caller, shared);   // org-shared: allowed
    CHECK(got.is_object() && got["id"] == Json(shared));
    CHECK(got.contains("_handoff_policy"));
}

TEST(flows_routes_store_validate_match_as_python) {
    Site s(false, "routes-local");
    REQUIRE(s.app->ok());
    const std::string aid = s.agent("owner", "private", "Gate");
    auto r = s.call("", "PUT", "/api/flows/" + aid, Json::object({{"flows", Json(Json::Array{flow_age()})}}));
    REQUIRE(r.status == 200);
    const Json body = r.json();
    CHECK(body["flows"][0]["id"] == Json("age"));
    std::size_t errors = 0;
    for (const auto& e : body["errors"].items())
        if (e["level"] == Json("error")) ++errors;
    CHECK_EQ(errors, std::size_t{0});
    CHECK(body["defaults"].contains("escalate"));
    CHECK(body["meta"]["node_types"][1] == Json("question"));
    CHECK(body["meta"]["max_steps"] == Json(50));
    // stored in the agent itself
    auto studio = s.app->services().find<feat_agent::StudioStore>();
    auto stored = studio->find(aid);
    REQUIRE(stored.has_value());
    CHECK((*stored)["flows"][0]["nodes"][0]["entity"] == Json("number"));
    // validate: a missing target
    Json cut = flow_age();
    Json nodes = Json::array();
    nodes.push_back(cut["nodes"][0]);
    nodes.push_back(cut["nodes"][1]);
    cut.set("nodes", nodes);
    auto v = s.call("", "POST", "/api/flows/" + aid + "/validate", Json::object({{"flows", Json(Json::Array{cut})}})).json();
    bool missing = false;
    for (const auto& e : v["errors"].items())
        if (e["message"].str().find("does not exist") != std::string::npos) missing = true;
    CHECK(missing);
    auto m = s.call("", "POST", "/api/flows/" + aid + "/match", Json::object({{"text", "run the AGE CHECK"}})).json();
    CHECK(m["flow"] == Json("age") && m["name"] == Json("Age check") && m["trigger"] == Json("age check"));
    auto none = s.call("", "POST", "/api/flows/" + aid + "/match", Json::object({{"text", 5}})).json();
    CHECK(none["flow"].is_null() && none.contains("trigger"));
    // body checks and texts
    auto bad = s.call("", "PUT", "/api/flows/" + aid, Json::object({{"flows", "x"}}));
    CHECK_EQ(bad.status, 400);
    CHECK_EQ(bad.jstr("detail"), std::string("Send {\"flows\": [...]}."));
    Json many = Json::array();
    for (int i = 0; i < 51; ++i) many.push_back(Json::object());
    auto too = s.call("", "PUT", "/api/flows/" + aid, Json::object({{"flows", many}}));
    CHECK_EQ(too.status, 400);
    CHECK_EQ(too.jstr("detail"), std::string("At most 50 flows per agent."));
    CHECK_EQ(s.app->put("/api/flows/" + aid, "[1]", "Content-Type: application/json\r\n").status, 422);
    CHECK_EQ(s.call("", "PUT", "/api/flows/" + aid, Json::object({{"flows", Json(Json::Array{Json::object({{"nodes", 5}})})}})).status, 500);
    CHECK_EQ(s.call("", "GET", "/api/flows/nope123").status, 404);
    // nothing of the refused calls was stored
    CHECK_EQ(s.call("", "GET", "/api/flows/" + aid).json()["flows"].size(), std::size_t{1});
}

namespace {

// A run of the agent loop as the turn handler sees it (no bridge from the agent package).
class FakeRun final : public app::RunContext {
public:
    explicit FakeRun(Json agent) : agent_(std::move(agent)) {}
    const std::string& session_id() const noexcept override { return session_; }
    const std::string& agent_id() const noexcept override { return id_; }
    const Json& agent() const noexcept override { return agent_; }
    const Json& settings() const noexcept override { return settings_; }
    std::string_view mode() const noexcept override { return "auto"; }
    const std::string& cwd() const noexcept override { return empty_; }
    const std::string& model_id() const noexcept override { return model_; }
    const std::string& user() const noexcept override { return user_; }
    const app::Principal* principal() const noexcept override { return nullptr; }
    const app::ToolPolicy* policy() const noexcept override { return nullptr; }
    const Json& channel() const noexcept override { return null_; }
    int depth() const noexcept override { return 0; }
    const std::string& parent() const noexcept override { return empty_; }
    bool temporary() const noexcept override { return false; }
    bool host_ok(std::string_view) const noexcept override { return true; }
    bool send(app::Event e) override {
        events.push_back(std::move(e));
        return true;
    }
    Result<std::string> ask_permission(const Json&, const Json&) override { return std::string("allow"); }
    std::stop_token stop_token() const noexcept override { return {}; }
    Json owner_columns() const override { return Json::object(); }
    std::string text() const {
        std::string out;
        for (const auto& e : events)
            if (e["type"] == Json("text")) out += e["text"].str();
        return out;
    }
    std::vector<Json> events;

private:
    Json agent_, settings_ = Json::object(), null_;
    std::string session_ = "sess1", id_ = "ag1", model_ = "fake::a", user_ = "alice", empty_;
};

}   // namespace

TEST(flows_turn_handler_fails_closed_without_agent_bridge) {
    Site s(false, "turn-nobridge");
    REQUIRE(s.app->ok());
    auto& svc = s.app->services();
    auto store = svc.find<feat_flows::StateStore>();
    REQUIRE(store != nullptr);
    auto flows = Json::parse(R"([
      {"id": "t", "name": "Tool", "trigger": {"phrases": ["run tool"]}, "start": "a",
       "nodes": [{"id": "a", "type": "tool", "tool": "run_command", "args": {"command": "touch /tmp/x"}}]},
      {"id": "h", "name": "Hand", "trigger": {"phrases": ["hand off"]}, "start": "a",
       "nodes": [{"id": "a", "type": "goto_agent", "agent": "ag2", "text": "Bye"}]},
      {"id": "g", "name": "Gen", "trigger": {"phrases": ["generate"]}, "start": "a",
       "nodes": [{"id": "a", "type": "generate", "instructions": "x"}]},
      {"id": "age", "name": "Age", "trigger": {"phrases": ["age check"]}, "start": "q",
       "nodes": [{"id": "q", "type": "question", "text": "How old are you?", "var": "age", "entity": "number", "next": "e"},
                 {"id": "e", "type": "end", "text": "Thanks {age}."}]}])");
    REQUIRE(flows.has_value());
    const Json agent = Json::object({{"id", "ag1"}, {"name", "Shop"}, {"flows", *feat_flows::clean_flows(*flows)}});
    auto turn = [&](std::string_view text) {
        FakeRun run(agent);
        const Json msgs = Json(Json::Array{Json::object({{"role", "user"}, {"content", std::string(text)}})});
        auto r = feat_flows::handle_turn(svc, store.get(), run, Json::object({{"messages", msgs}}), msgs);
        CHECK(r.has_value() && *r);
        return run.text();
    };
    const std::string sorry = "Sorry, something went wrong on my side. Could you say that again?";
    CHECK_EQ(turn("run tool"), sorry);         // no tool is available without the agent's checks
    CHECK_EQ(turn("hand off"), sorry);         // no hand-off without the agent's switch
    CHECK_EQ(turn("generate"), sorry);         // no model call outside the agent's limits
    CHECK_EQ(turn("age check"), std::string("How old are you?"));
    auto row = svc.db().one("SELECT data FROM flow_state WHERE user_id='alice' AND session_id='sess1' AND agent_id='ag1'");
    REQUIRE(row && *row);
    CHECK((*row)->text_or("data", "").find("\"awaiting\": \"q\"") != std::string::npos);
    CHECK_EQ(turn("42"), std::string("Thanks 42."));
    // the daily purge removes old rows only
    (void)svc.db().execute("INSERT INTO flow_state VALUES ('u', 's', 'a', '{}', 1.0)");
    CHECK(feat_flows::maintenance(svc) == Json::object({{"flow_states", 1}}));
}

namespace {

// The agent package's side: every model call and tool call of a flow goes through it (that is where the per-minute
// limit, the daily token quota, approvals and policy apply).
struct FakeBridge final : feat_flows::FlowAgentBridge {
    std::vector<Json> calls, generated, quiet_calls, switches;
    std::vector<std::string> tool_names(app::RunContext&) override { return {"lookup"}; }
    CallResult run_call(app::RunContext&, const Json& call) override {
        calls.push_back(call);
        return {"found ****", false, Json()};
    }
    std::optional<Json> generate(app::RunContext& run, const Json& messages, std::int64_t, std::string_view topic) override {
        generated.push_back(messages);
        (void)run.send(Json::object({{"type", "assistant_start"}, {"topic", std::string(topic)}}));
        (void)run.send(Json::object({{"type", "text"}, {"text", "generated"}}));
        return Json::object({{"role", "assistant"}, {"content", "generated"}});
    }
    Json knowledge(app::RunContext&, std::string_view) override { return Json(); }
    std::string quiet(app::RunContext&, const Json& messages) override {
        quiet_calls.push_back(messages);
        return R"({"flow": 1, "confidence": 0.9})";
    }
    bool switch_agent(app::RunContext&, const Json& target, const Json& policy, std::string_view mode, bool tools) override {
        switches.push_back(Json::object({{"target", target["id"]}, {"policy", policy}, {"mode", std::string(mode)}, {"tools", tools}}));
        return true;
    }
    void forget_topic_state(app::RunContext&) override {}
};

}   // namespace

TEST(flows_turn_handler_uses_the_agent_bridge_for_every_call) {
    auto bridge = std::make_shared<FakeBridge>();
    Site s(false, "turn-bridge", bridge);
    REQUIRE(s.app->ok());
    auto& svc = s.app->services();
    auto store = svc.find<feat_flows::StateStore>();
    const std::string target = s.agent("owner", "private", "Billing");
    REQUIRE(!target.empty());
    auto flows = Json::parse(std::format(R"([
      {{"id": "t", "name": "Tool", "trigger": {{"phrases": ["run tool"]}}, "start": "a",
       "nodes": [{{"id": "a", "type": "tool", "tool": "lookup", "args": {{"q": "{{sys.user_message}}"}}, "var": "r", "next": "m"}},
                 {{"id": "m", "type": "message", "text": "Tool said {{r}}"}}]}},
      {{"id": "g", "name": "Gen", "description": "Generating text", "trigger": {{"intent": true}}, "start": "a",
       "nodes": [{{"id": "a", "type": "generate", "instructions": "x"}}]}},
      {{"id": "h", "name": "Hand", "trigger": {{"phrases": ["hand off"]}}, "start": "a",
       "nodes": [{{"id": "a", "type": "goto_agent", "agent": "{}", "text": "Bye"}}]}}])", target));
    REQUIRE(flows.has_value());
    const Json agent = Json::object({{"id", "ag1"}, {"name", "Shop"}, {"flows", *feat_flows::clean_flows(*flows)}});
    auto turn = [&](std::string_view text, bool handled = true) {
        FakeRun run(agent);
        const Json msgs = Json(Json::Array{Json::object({{"role", "user"}, {"content", std::string(text)}})});
        auto r = feat_flows::handle_turn(svc, store.get(), run, Json::object({{"messages", msgs}}), msgs);
        CHECK(r.has_value() && *r == handled);
        return run.text();
    };
    CHECK_EQ(turn("run tool please"), std::string("Tool said found ****"));
    REQUIRE(bridge->calls.size() == 1);
    CHECK(bridge->calls[0]["name"] == Json("lookup"));
    CHECK(bridge->calls[0]["arguments"] == Json::object({{"q", "run tool please"}}));
    CHECK_EQ(turn("write me a poem"), std::string("generated"));
    CHECK_EQ(bridge->quiet_calls.size(), std::size_t{1});   // intent: one model call through the bridge
    CHECK_EQ(bridge->generated.size(), std::size_t{1});
    CHECK(turn("hand off now", false).starts_with("Bye"));   // the loop goes on with the new agent
    REQUIRE(bridge->switches.size() == 1);
    CHECK(bridge->switches[0]["target"] == Json(target));
    CHECK(bridge->switches[0]["mode"] == Json("ask"));   // FakeRun runs in auto; the target has no mode: ask
}
