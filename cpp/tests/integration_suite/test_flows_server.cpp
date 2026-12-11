// Port of tests/integration/test_flows_server.py: topic flows on a real server (fake model backends): a multi-turn
// flow with a question and a condition through /api/chat and through a published agent's web-key API; flows stored
// with the agent (agent PUT, export/import, published snapshot); the flows routes' ownership and role checks in
// server mode.
#include "i2_common.hpp"

using namespace i2;

namespace {

const Json FLOW = J(R"({"id": "age", "name": "Age check", "description": "Checks the user's age",
        "trigger": {"phrases": ["age check"]}, "start": "q",
        "nodes": [{"id": "q", "type": "question", "text": "How old are you?", "var": "age", "entity": "number",
                   "retry_text": "A number, please.", "next": "c"},
                  {"id": "c", "type": "condition", "branches": [{"expr": "age >= 18", "next": "adult"}], "else_next": "minor"},
                  {"id": "adult", "type": "message", "text": "Welcome, {age} is fine.", "next": "e"},
                  {"id": "minor", "type": "message", "text": "Sorry, {age} is too young.", "next": "e"},
                  {"id": "e", "type": "end"}]})");

Json flows(const Json& f) { return obj({{"flows", arr({f})}}); }

struct Site {
    std::unique_ptr<FakeHttpServer> backend;
    std::unique_ptr<Server> srv;
    std::unique_ptr<Http> c;
    std::unique_ptr<Api> api;
    Json agent;
    ~Site() {
        api.reset();
        c.reset();
        if (srv) srv->stop();
        if (backend) backend->shutdown();
    }
};

Site& site() {
    return fixture<Site>("site", [] {
        auto s = std::make_shared<Site>();
        const auto port = free_port();
        s->backend = fake::start("ollama", port);
        const auto data = make_data("flows-server", {.settings = obj({{"default_model", FAKE}}),
                                                     .providers = fake_provider_config({{"ollama", port}}),
                                                     .lfm = false});
        s->srv = std::make_unique<Server>(data);
        s->srv->start();
        s->c = std::make_unique<Http>(s->srv->base(), HttpOptions{.timeout = 60});
        s->agent = s->c->post("/api/agents", {.json = obj({{"name", "Gate"}, {"model", FAKE}, {"tools_enabled", false}})}).json();
        s->api = std::make_unique<Api>(*s->c);
        return s;
    });
}

ChatResult turn(Api& api, const Json& agent_id, Json& history, const std::string& text, const std::string& session) {
    history.push_back(obj({{"role", "user"}, {"content", text}}));
    auto out = api.chat(history, obj({{"agent_id", agent_id}, {"session_id", session}}));
    ASSERT_MSG(out.errors.empty(), join(out.errors));
    history.push_back(obj({{"role", "assistant"}, {"content", out.text}}));
    return out;
}

}   // namespace

TEST(test_flows_route_stores_flows_in_the_agent) {
    auto& s = site();
    auto& c = *s.c;
    const std::string aid = s.agent["id"].str();
    auto r = c.put("/api/flows/" + aid, {.json = flows(FLOW)});
    ASSERT_MSG(r.status_code == 200, r.text);
    const Json body = r.json();
    std::size_t errors = 0;
    for (const auto& e : body["errors"].items()) errors += e["level"].str() == "error";
    REQUIRE(col(body["flows"]) == std::vector<std::string>{"age"} && errors == 0);
    REQUIRE((body["defaults"].contains("escalate") || contains(body["defaults"], Json("escalate"))) &&
            (contains(body["meta"]["node_types"], Json("question")) || body["meta"]["node_types"].contains("question")));
    const Json agent = c.get("/api/agents/" + aid).json();
    REQUIRE(agent["flows"][0]["nodes"][0]["entity"] == Json("number"));
    // saving the whole agent from the editor keeps them
    const Json again = c.put("/api/agents/" + aid, {.json = merged(agent, J(R"({"description": "edited"})"))}).json();
    REQUIRE(again["flows"] == agent["flows"]);
    Json broken = FLOW;
    broken.set("nodes", arr({FLOW["nodes"][0], FLOW["nodes"][1]}));
    const Json bad = c.post("/api/flows/" + aid + "/validate", {.json = flows(broken)}).json();
    bool missing = false;
    for (const auto& e : bad["errors"].items()) missing = missing || e["message"].str().find("does not exist") != std::string::npos;
    REQUIRE(missing);
    REQUIRE(c.post("/api/flows/" + aid + "/match", {.json = J(R"({"text": "run the AGE CHECK"})")}).json()["flow"] == Json("age"));
    REQUIRE(c.put("/api/flows/" + aid, {.json = J(R"({"flows": "x"})")}).status_code == 400);
    REQUIRE(c.get("/api/flows/nope123").status_code == 404);
}

TEST(test_multi_turn_flow_through_api_chat) {
    auto& s = site();
    auto& api = *s.api;
    const Json aid = s.agent["id"];
    (void)s.c->put("/api/flows/" + aid.str(), {.json = flows(FLOW)});
    Json h = Json::array();
    auto out = turn(api, aid, h, "start the age check", "flowchat1");
    REQUIRE(out.text == "How old are you?");
    bool started = false;
    for (const auto& e : out.events) started = started || (e["type"].str() == "flow" && e["event"].str() == "started");
    REQUIRE(started);
    REQUIRE(turn(api, aid, h, "old enough", "flowchat1").text == "A number, please.");
    out = turn(api, aid, h, "I am 42", "flowchat1");
    REQUIRE(out.text == "Welcome, 42 is fine.");
    std::vector<Json> branch;
    for (const auto& e : out.events)
        if (e["type"].str() == "flow" && e["event"].str() == "branch") branch.push_back(e);
    REQUIRE(!branch.empty() && branch[0]["branch"] == Json(1));
    REQUIRE(turn(api, aid, h, "thanks", "flowchat1").text.find("Hello from fake-native") != std::string::npos);   // no flow: the model answers
    Json h2 = Json::array();
    (void)turn(api, aid, h2, "age check", "flowchat2");
    REQUIRE(turn(api, aid, h2, "12", "flowchat2").text == "Sorry, 12 is too young.");
    const Json saved = s.c->get("/api/chats/flowchat2").json();
    std::vector<std::string> said;
    for (const auto& m : saved["messages"].items())
        if (m["role"].str() == "assistant") said.push_back(m["content"].str());
    REQUIRE(said == (std::vector<std::string>{"How old are you?", "Sorry, 12 is too young."}));
}

TEST(test_published_agent_runs_the_flow_from_its_snapshot) {
    auto& s = site();
    auto& c = *s.c;
    const std::string aid = s.agent["id"].str();
    (void)c.put("/api/flows/" + aid, {.json = flows(FLOW)});
    REQUIRE(c.post("/api/publish/" + aid + "/publish", {.json = J(R"({"note": "flows"})")}).status_code == 200);
    const Json made = c.post("/api/publish/" + aid + "/keys", {.json = J(R"({"name": "site"})")}).json();
    const Header H{"Authorization", "Bearer " + made["secret"].str()};
    // a draft edit after publishing does not change what callers get
    Json draft = FLOW;
    Json q = FLOW["nodes"][0];
    q.set("text", "DRAFT question");
    Json nodes = arr({q});
    for (std::size_t i = 1; i < FLOW["nodes"].size(); ++i) nodes.push_back(FLOW["nodes"][i]);
    draft.set("nodes", nodes);
    (void)c.put("/api/flows/" + aid, {.json = flows(draft)});
    auto r = c.post("/api/pub/chat", {.json = J(R"({"message": "age check please", "stream": false, "user": "eu-1"})"), .headers = {H}});
    REQUIRE(r.status_code == 200 && r.json()["reply"] == Json("How old are you?"));
    const Json cid = r.json()["conversation_id"];
    r = c.post("/api/pub/chat", {.json = obj({{"message", "30"}, {"stream", false}, {"user", "eu-1"}, {"conversation_id", cid}}), .headers = {H}});
    REQUIRE(r.json()["reply"] == Json("Welcome, 30 is fine."));
    // the OpenAI-compatible surface is stateless: the question is asked, the conversation is the caller's business
    r = c.post("/v1/chat/completions", {.json = J(R"({"messages": [{"role": "user", "content": "age check"}]})"), .headers = {H}});
    REQUIRE(r.status_code == 200 && r.json()["choices"][0]["message"]["content"] == Json("How old are you?"));
}

TEST(test_export_and_import_carry_flows) {
    auto& s = site();
    auto& c = *s.c;
    const std::string aid = s.agent["id"].str();
    (void)c.put("/api/flows/" + aid, {.json = flows(FLOW)});
    const Json exported = c.get("/api/agents/" + aid + "/export").json();
    REQUIRE(exported["agent"]["flows"][0]["id"] == Json("age"));
    auto r = c.post("/api/agents/import", {.json = exported});
    ASSERT_MSG(r.status_code == 200 || r.status_code == 201, r.text);
    const Json rj = r.json();
    const Json fresh = rj["agent"].truthy() ? rj["agent"] : rj;
    const Json got = c.get("/api/flows/" + fresh["id"].str()).json();
    REQUIRE(col(got["flows"]) == std::vector<std::string>{"age"});
}

namespace {
struct Iso {
    Fakes fakes;
    std::unique_ptr<ServerMode> sm;
    ~Iso() {
        if (sm) sm->stop();
        fakes.shutdown();
    }
};
ServerMode& sm() {
    return *fixture<Iso>("sm", [] {
               auto w = std::make_shared<Iso>();
               w->fakes = start_fakes();
               w->sm = std::make_unique<ServerMode>("flows-iso", w->fakes.ports);
               w->sm->start();
               return w;
           }).sm;
}
bool refused(int st) { return st == 401 || st == 403; }
}   // namespace

TEST(test_ownership_and_roles_in_server_mode) {
    auto& s = sm();
    const Json agent = s.builder->r("POST", "/api/agents", obj({{"name", "Mine"}, {"model", FAKE}})).json();
    const std::string aid = agent["id"].str();
    REQUIRE(s.builder->r("PUT", "/api/flows/" + aid, flows(FLOW)).status_code == 200);
    for (auto* who : {s.builder_b.get()}) {
        REQUIRE(who->r("GET", "/api/flows/" + aid).status_code == 404);
        REQUIRE(who->r("PUT", "/api/flows/" + aid, J(R"({"flows": []})")).status_code == 404);
        REQUIRE(who->r("POST", "/api/flows/" + aid + "/validate", J(R"({"flows": []})")).status_code == 404);
        REQUIRE(who->r("POST", "/api/flows/" + aid + "/match", J(R"({"text": "age check"})")).status_code == 404);
    }
    for (auto* who : {s.user_a.get(), s.anon.get()}) {
        REQUIRE(refused(who->r("GET", "/api/flows/" + aid).status_code));
        REQUIRE(refused(who->r("PUT", "/api/flows/" + aid, J(R"({"flows": []})")).status_code));
    }
    REQUIRE(s.admin->r("GET", "/api/flows/" + aid).status_code == 200);
    REQUIRE(s.builder->r("GET", "/api/flows/" + aid).json()["flows"].size() == 1);   // nothing was changed by the others
    // in server mode the owner's own chat runs the flow
    auto out = s.builder->chat(J(R"([{"role": "user", "content": "age check"}])"), obj({{"agent_id", aid}, {"session_id", "iso-flow-1"}}));
    REQUIRE(out.text == "How old are you?");
}

KIT_MAIN
