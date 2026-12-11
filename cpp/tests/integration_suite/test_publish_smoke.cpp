// Port of tests/integration/test_publish_smoke.py (slice I5).
// Published agents, the parts that exist: publish a snapshot, create a web key, call the agent from "another
// project" (native and OpenAI-compatible API), CORS allow-list, sessions recorded under the agent.
// (The hosted page and the widget are not built yet: /a/<slug> answers 404.)
#include <memory>
#include <string>

#include "i5_util.hpp"

using namespace astrala::kit;
using namespace i5;

namespace {

struct Site {
    std::unique_ptr<FakeHttpServer> backend;
    std::unique_ptr<Server> srv;
    std::unique_ptr<Http> c;
    Json agent, state, key;
    std::string secret;
    ~Site() {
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
        const auto data = make_data("pub-smoke", {.providers = fake_provider_config({{"ollama", port}}), .lfm = false});
        s->srv = std::make_unique<Server>(data);
        s->srv->start();
        s->c = std::make_unique<Http>(s->srv->base(), HttpOptions{.timeout = 60});
        s->agent = s->c->post("/api/agents", {.json = J(R"({"name": "Helper", "model": "ollama::fake-native", "tools_enabled": false,
                                                    "tools": ["run_command", "read_file"], "instructions": "Be brief."})")})
                       .json();
        const std::string aid = key(s->agent, "id").str();
        s->state = s->c->post("/api/publish/" + aid + "/publish", {.json = J(R"({"note": "v1"})")}).json();
        auto made = s->c->post("/api/publish/" + aid + "/keys",
                               {.json = J(R"({"name": "site", "allowed_origins": ["https://app.example"]})")});
        ASSERT_MSG(made.status_code == 201, made.text);
        s->secret = key(made.json(), "secret").str();
        s->key = key(made.json(), "key");
        return s;
    });
}

TEST(test_publish_creates_a_live_version) {
    auto& s = site();
    const Json& st = s.state;
    PY_ASSERT(key(st, "published").truthy() && key(st, "live_version") == Json(1) && key(st, "slug") == Json("helper") &&
              key(st, "dirty") == Json(false));
    // str(site["key"]) holds the same strings as its JSON dump
    ASSERT_MSG(s.secret.starts_with("wk_") && !has(s.key.dump(), s.secret), "the secret is shown once, not stored");
}

TEST(test_chat_with_server_side_conversation_state) {
    auto& s = site();
    auto& c = *s.c;
    const auto H = bearer(s.secret);
    auto r = c.post("/api/pub/chat", {.json = J(R"({"message": "hi", "stream": false, "user": "eu-1"})"), .headers = H});
    PY_ASSERT(r.status_code == 200 && key(r.json(), "reply") == Json("Hello from fake-native on ollama."));
    const Json cid = key(r.json(), "conversation_id");
    auto again = c.post("/api/pub/chat", {.json = obj({{"message", Json("again")}, {"stream", Json(false)}, {"user", Json("eu-1")},
                                                       {"conversation_id", cid}}),
                                          .headers = H});
    PY_ASSERT(again.status_code == 200 && key(again.json(), "conversation_id") == cid);
    auto other = c.post("/api/pub/chat", {.json = obj({{"message", Json("x")}, {"stream", Json(false)}, {"user", Json("someone-else")},
                                                       {"conversation_id", cid}}),
                                          .headers = H});
    ASSERT_MSG(other.status_code == 404, "a conversation is bound to its end user");
    std::string body;
    auto sr = c.stream("POST", "/api/pub/chat", {.json = J(R"({"message": "hi", "user": "eu-1"})"), .headers = H},
                       [&](std::string_view chunk) {
                           body.append(chunk);
                           return true;
                       });
    std::string norm;
    for (std::size_t i = 0; i < body.size(); ++i) {   // body.replace('":"', '": "')
        if (body.compare(i, 3, "\":\"") == 0) {
            norm += "\": \"";
            i += 2;
        } else {
            norm += body[i];
        }
    }
    PY_ASSERT(sr.status_code == 200 && has(norm, "\"type\": \"start\"") && has(body, "Hello"));
}

TEST(test_a_web_key_is_required_and_only_listed_origins_may_call_from_a_browser) {
    auto& s = site();
    auto& c = *s.c;
    PY_ASSERT(c.post("/api/pub/chat", {.json = J(R"({"message": "hi"})")}).status_code == 401);
    PY_ASSERT(c.post("/api/pub/chat", {.json = J(R"({"message": "hi"})"), .headers = {{"Authorization", "Bearer wk_nope_nope"}}})
                  .status_code == 401);
    auto bad = c.post("/api/pub/chat", {.json = J(R"({"message": "hi", "stream": false})"),
                                        .headers = bearer(s.secret, {{"Origin", "https://evil.example"}})});
    auto good = c.post("/api/pub/chat", {.json = J(R"({"message": "hi", "stream": false})"),
                                         .headers = bearer(s.secret, {{"Origin", "https://app.example"}})});
    PY_ASSERT(bad.status_code == 403 && good.status_code == 200);
    PY_ASSERT(good.header("access-control-allow-origin") == std::optional<std::string>("https://app.example"));
}

TEST(test_openai_compatible_surface_uses_the_agent_as_the_model) {
    auto& s = site();
    auto& c = *s.c;
    const auto H = bearer(s.secret);
    auto r = c.post("/v1/chat/completions", {.json = J(R"({"messages": [{"role": "user", "content": "hi"}]})"), .headers = H});
    PY_ASSERT(r.status_code == 200);
    const Json out = r.json();
    PY_ASSERT(key(out, "object") == Json("chat.completion") && key(out, "model") == Json("helper"));
    PY_ASSERT(has(key(key(nth(key(out, "choices"), 0), "message"), "content").str(), "Hello from fake-native"));
    const Json models = c.get("/v1/models", {.headers = H}).json();
    ASSERT_MSG(ids(key(models, "data")) == std::vector<std::string>{"helper"}, "a web key sees its agent and nothing else");
}

TEST(test_conversations_are_recorded_under_the_agent_with_key_and_end_user) {
    auto& s = site();
    auto& c = *s.c;
    const std::string aid = key(s.agent, "id").str();
    const Json rows = c.get("/api/sessions?agent_id=" + aid + "&source=channels").json();
    bool all_channel = true;
    for (const auto& r : key(rows, "sessions").items())
        if (!key(r, "channel").truthy()) all_channel = false;
    PY_ASSERT(key(rows, "total").int_or(0) >= 1 && all_channel);
    const Json mine = c.get("/api/sessions?agent_id=" + aid + "&source=channels&end_user=eu-1").json();
    PY_ASSERT(key(mine, "total").int_or(0) >= 1 && str_set(key(mine, "sessions"), "end_user") == std::set<std::string>{"eu-1"});
    ASSERT_MSG(key(c.get("/api/chats").json(), "chats") == J("[]"),
               "channel conversations do not appear among the owner's own chats");
    PY_ASSERT(c.get("/api/publish/" + aid + "/overview").status_code == 200);
}

TEST(test_draft_edits_do_not_change_the_live_agent_until_republished) {
    auto& s = site();
    auto& c = *s.c;
    const std::string aid = key(s.agent, "id").str();
    (void)c.put("/api/agents/" + aid, {.json = merged(s.agent, obj({{"name", Json("Helper 2")}}))});
    const Json st = c.get("/api/publish/" + aid).json();
    PY_ASSERT(key(st, "dirty") == Json(true) && key(st, "live_version") == Json(1));
}

TEST(test_hosted_page_is_404_without_a_page_key) {
    auto r = site().c->get("/a/helper", {.headers = {{"accept", "text/html"}}});
    PY_ASSERT(r.status_code == 404);
}

}   // namespace

KIT_MAIN
