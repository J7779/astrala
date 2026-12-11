// Port of tests/integration/test_isolation.py (slice I3).
//
// Authorization and isolation (IDOR) in server mode.
//
// Accounts: admin, builder (owns the agents), builder_b (a second builder: the attacker for agent/KB
// objects), user_a (owns the chats, key, settings), user_b (the attacker for user objects), anon.
// Everything runs against fake model backends; no real model is loaded.
//
// Differences from the Python file (see cpp/docs/status/conformance_i3.md):
// - registered_routes() imported server.py; here the route list and each route's required role come from the server
//   binary itself (`astrala-server --routes`, the same policy table the server enforces). The role is the one the
//   server computes for the route pattern; Python computed access.required_role on the concrete "zz9" path.
// - test_unclassified_route_fails_closed called access.required_role in process; here the same three requests are
//   sent to the server: user and builder get 403 (admin needed) and the admin does not.
// - access.HOST_TOOLS and access.RANK are restated below (same values as astrala/access.py and app/policy.cpp).
// - the web_fetch tests called the Python tool in process with a monkeypatched DNS/transport; the C++ tool has no
//   HTTP surface for that, so they skip here and the same checks live in the C++ unit tests
//   (tests/feat_agent/tools_test.cpp web_fetch_through_the_guard / web_fetch_redirect_to_private_is_refused,
//   tests/netclient/fetch_test.cpp fetch_blocks_dns_to_private / redirect_to_private_or_forbidden_is_blocked).
#include <algorithm>
#include <atomic>
#include <map>
#include <memory>
#include <regex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "kit/kit.hpp"

using namespace astrala::kit;

namespace {

constexpr std::string_view SECRET_MSG = "A-SECRET-MESSAGE about the harbour";
constexpr std::string_view SECRET_INSTR = "ORG-SECRET-INSTRUCTIONS do not reveal";
constexpr std::string_view SECRET_KB = "KB-SECRET-CONTENT lighthouse 4471";

const std::set<std::string> HOST_TOOLS{"read_file", "write_file", "edit_file", "list_directory", "glob", "grep", "run_command"};
const std::map<std::string, int> RANK{{"public", -1}, {"user", 0}, {"builder", 1}, {"admin", 2}};

Json TOOL() {
    return J(R"({"name": "moon_distance", "description": "Distance to a moon.",
                 "parameters": {"type": "object", "properties": {"moon": {"type": "string"}}, "required": ["moon"]},
                 "code": "function run(args) {\n  return {km: 1};\n}\n"})");   // JavaScript since 2026-12-10 (NOPY.md)
}

Json user_msg(std::string_view text) { return arr({obj({{"role", "user"}, {"content", std::string(text)}})}); }
const std::string F(FAKE);

struct World {
    Fakes fakes;
    std::unique_ptr<ServerMode> sm;
    std::string sid_a, key_a, key_a_id, priv, kb, src, org, org_kb;
    Json user_tool_count;
    ~World() {
        if (sm) sm->stop();
        fakes.shutdown();
    }
};

World& W() {
    return fixture<World>("W", [] {
        auto w = std::make_shared<World>();
        w->fakes = start_fakes();
        w->sm = std::make_unique<ServerMode>("isolation", w->fakes.ports);
        auto& sm = *w->sm;
        sm.start();
        Api& a = *sm.user_a;
        w->sid_a = "a-chat-0001";
        auto r = a.chat(user_msg(SECRET_MSG), obj({{"model", F}, {"session_id", w->sid_a}}));
        if (!r.errors.empty() || r.text.empty()) throw std::runtime_error("first chat failed: " + r.text);
        for (const auto& e : r.events) {
            if (e["type"] == Json("context")) {
                w->user_tool_count = e["tools"];
                break;
            }
        }
        if (a.r("PUT", "/api/settings", J(R"({"system_prompt": "A-PRIVATE-PROMPT", "theme": "dark"})")).status_code != 200) {
            throw std::runtime_error("settings");
        }
        auto k = a.r("POST", "/api/me/keys", J(R"({"name": "a-key"})"));
        if (k.status_code != 201) throw std::runtime_error(k.text);
        w->key_a = k.json()["key"].str();
        w->key_a_id = to_text(k.json()["id"]);
        // the builder's private agent with a knowledge base: a pasted and an uploaded source
        Api& b = *sm.builder;
        const Json p = b.r("POST", "/api/agents", obj({{"name", "Private"}, {"instructions", std::string(SECRET_INSTR)}, {"visibility", "private"},
                                                      {"knowledge", J(R"([{"name": "Handbook"}])")}})).json();
        w->priv = p["id"].str();
        w->kb = p["knowledge"][0]["id"].str();
        auto src = b.r("POST", "/api/kb/" + w->kb + "/sources",
                       obj({{"agent_id", w->priv}, {"kind", "text"}, {"title", "h"}, {"ref", std::string(SECRET_KB)}}));
        if (src.status_code != 200) throw std::runtime_error(src.text);
        w->src = to_text(src.json()["id"]);
        auto up = b.http().post("/api/kb/" + w->kb + "/upload", {.content = std::string(SECRET_KB),
                                                                  .params = {{"agent_id", w->priv}, {"name", "doc.txt"}}});
        if (up.status_code != 200) throw std::runtime_error(up.text);
        // the builder's shared (org) agent whose only tool is web_fetch (needs approval in Ask mode)
        const Json o = b.r("POST", "/api/agents",
                           obj({{"name", "Shared"}, {"instructions", std::string(SECRET_INSTR)}, {"visibility", "org"},
                                {"tools", arr({"web_fetch"})}, {"knowledge", J(R"([{"name": "OrgKB"}])")},
                                {"topics", J(R"([{"name": "T", "triggers": ["zebra"]}])")}})).json();
        w->org = o["id"].str();
        w->org_kb = o["knowledge"][0]["id"].str();
        if (b.r("POST", "/api/kb/" + w->org_kb + "/sources",
                obj({{"agent_id", w->org}, {"kind", "text"}, {"title", "o"}, {"ref", std::string(SECRET_KB)}})).status_code != 200) {
            throw std::runtime_error("org source");
        }
        return w;
    });
}

Api& who_of(const std::string& who) {
    auto& sm = *W().sm;
    if (who == "admin") return *sm.admin;
    if (who == "builder") return *sm.builder;
    if (who == "builder_b") return *sm.builder_b;
    if (who == "user_a") return *sm.user_a;
    if (who == "user_b") return *sm.user_b;
    return *sm.anon;
}

Json chat_body(Json extra = Json::object()) {
    Json b = obj({{"messages", user_msg("hello")}, {"model", F}});
    for (const auto& [k, v] : extra.members()) b.set(k, v);
    return b;
}

std::pair<int, std::vector<Json>> stream_status(Api& api, std::string_view path, const Json& body) {
    std::vector<std::string> lines;
    auto r = api.http().stream_lines("POST", path, {.json = body}, [&](std::string_view line) {
        lines.emplace_back(line);
        return true;
    });
    if (r.status_code != 200) return {r.status_code, {}};
    std::vector<Json> evs;
    for (const auto& l : lines) {
        if (l.starts_with("data: ")) evs.push_back(J(l.substr(6)));
    }
    return {200, evs};
}

std::int64_t totals(Api& c, const Params& params = {}) {
    return c.get("/api/analytics", {.params = params})["totals"]["replies"].int_or(-1);
}

std::vector<std::string> list_ids(const Json& list) { return ids(list, "id"); }
bool has(const std::vector<std::string>& v, const std::string& x) { return std::ranges::find(v, x) != v.end(); }

}   // namespace

// ------------------------------------------------------------------ anonymous

using MP = std::pair<std::string, std::string>;
PARAM_TEST(test_anonymous_is_refused, MP,
           {{"GET-/api/status", {"GET", "/api/status"}}, {"GET-/api/models", {"GET", "/api/models"}},
            {"GET-/api/chats", {"GET", "/api/chats"}}, {"GET-/api/sessions", {"GET", "/api/sessions"}},
            {"GET-/api/settings", {"GET", "/api/settings"}}, {"PUT-/api/settings", {"PUT", "/api/settings"}},
            {"GET-/api/agents", {"GET", "/api/agents"}}, {"GET-/api/analytics", {"GET", "/api/analytics"}},
            {"GET-/api/export/sessions", {"GET", "/api/export/sessions"}}, {"GET-/api/export/metrics", {"GET", "/api/export/metrics"}},
            {"POST-/api/data/clear", {"POST", "/api/data/clear"}}, {"POST-/api/chat", {"POST", "/api/chat"}},
            {"POST-/api/stop", {"POST", "/api/stop"}}, {"POST-/api/permission", {"POST", "/api/permission"}},
            {"GET-/api/me", {"GET", "/api/me"}}, {"GET-/api/me/keys", {"GET", "/api/me/keys"}},
            {"GET-/api/admin/users", {"GET", "/api/admin/users"}}, {"POST-/api/kb/new", {"POST", "/api/kb/new"}},
            {"GET-/api/tools", {"GET", "/api/tools"}}, {"GET-/v1/models", {"GET", "/v1/models"}},
            {"POST-/v1/chat/completions", {"POST", "/v1/chat/completions"}}}) {
    const auto& [method, path] = param;
    auto r = W().sm->anon->r(method, path, method != "GET" ? std::optional<Json>(Json::object()) : std::nullopt);
    ASSERT_MSG(r.status_code == 401, std::format("{} {} {} {}", method, path, r.status_code, r.text.substr(0, 200)));
}

TEST(test_anonymous_page_redirects_to_login) {
    auto r = W().sm->anon->http().get("/", {.headers = {{"Accept", "text/html"}}});
    CHECK((r.status_code == 302 || r.status_code == 303) && r.headers.value("location").contains("login"));
}

// ------------------------------------------------------------------ chats and sessions

PARAM_TEST(test_foreign_chat_is_invisible, std::string, {{"user_b", "user_b"}, {"builder", "builder"}, {"admin", "admin"}}) {
    Api& c = who_of(param);
    const std::string sid = W().sid_a;
    CHECK(!has(list_ids(c.get("/api/chats")["chats"]), sid));
    CHECK(!dumps(c.get("/api/chats", {.params = {{"q", "harbour"}}})).contains(sid));
    CHECK_EQ(c.r("GET", "/api/chats/" + sid).status_code, 404);
    CHECK(!has(list_ids(c.get("/api/sessions")["sessions"]), sid));
    CHECK_EQ(c.get("/api/sessions", {.params = {{"q", "harbour"}}})["sessions"], J("[]"));
    for (const char* fmt : {"md", "json"}) {
        CHECK_EQ(c.r("GET", "/api/sessions/" + sid + "/export", std::nullopt, {.params = {{"format", fmt}}}).status_code, 404);
    }
}

PARAM_TEST(test_foreign_chat_cannot_be_changed_or_deleted, std::string, {{"user_b", "user_b"}, {"builder", "builder"}}) {
    Api& c = who_of(param);
    const std::string sid = W().sid_a;
    Api& a = *W().sm->user_a;
    const Json before = a.get("/api/chats/" + sid);
    CHECK_EQ(c.r("PUT", "/api/chats/" + sid, J(R"({"title": "pwned", "messages": []})")).status_code, 404);
    CHECK_EQ(c.r("PUT", "/api/chats/" + sid + "/context", J(R"({"context": 3000})")).status_code, 404);
    (void)c.r("DELETE", "/api/chats/" + sid);
    const Json after = a.get("/api/chats/" + sid);
    CHECK(after["title"] == before["title"] && after["messages"] == before["messages"] && after["context"] == before["context"]);
}

TEST(test_foreign_chat_cannot_be_continued_or_compacted) {
    auto& w = W();
    Api& b = *w.sm->user_b;
    const auto n = w.sm->user_a->get("/api/chats/" + w.sid_a)["messages"].size();
    for (const char* path : {"/api/chat", "/api/compact"}) {
        auto [st, evs] = stream_status(b, path, chat_body(obj({{"session_id", w.sid_a}})));
        ASSERT_MSG(st == 404, path);
    }
    CHECK_EQ(w.sm->user_a->get("/api/chats/" + w.sid_a)["messages"].size(), n);
}

TEST(test_model_info_does_not_leak_foreign_chat_context) {
    auto& w = W();
    Api &a = *w.sm->user_a, &b = *w.sm->user_b;
    auto a_ctx = a.r("PUT", "/api/chats/" + w.sid_a + "/context", J(R"({"context": 3072})"));
    ASSERT_MSG(a_ctx.status_code == 200, a_ctx.text);
    const Json mine = a.get("/api/models/info", {.params = {{"model", F}, {"chat", w.sid_a}}})["context"];
    const Json plain = b.get("/api/models/info", {.params = {{"model", F}}})["context"];
    const Json theirs = b.get("/api/models/info", {.params = {{"model", F}, {"chat", w.sid_a}}})["context"];
    CHECK_EQ(mine["current"], Json(3072));
    CHECK_EQ(theirs, plain);
}

// ------------------------------------------------------------------ agents

TEST(test_private_agent_is_invisible_and_unusable) {
    auto& w = W();
    for (const char* who : {"user_a", "user_b", "builder_b"}) {
        Api& c = who_of(who);
        ASSERT_MSG(!has(list_ids(c.get("/api/agents")["agents"]), w.priv), who);
        ASSERT_MSG(c.r("GET", "/api/agents/" + w.priv).status_code == 404, who);
        ASSERT_MSG(stream_status(c, "/api/chat", chat_body(obj({{"agent_id", w.priv}}))).first == 404, who);
        ASSERT_MSG(stream_status(c, "/api/compact", chat_body(obj({{"agent_id", w.priv}}))).first == 404, who);
    }
}

TEST(test_private_agent_cannot_be_edited_by_another_builder) {
    auto& w = W();
    Api &bb = *w.sm->builder_b, &b = *w.sm->builder;
    CHECK_EQ(bb.r("PUT", "/api/agents/" + w.priv, J(R"({"name": "pwned", "instructions": "x"})")).status_code, 404);
    CHECK_EQ(bb.r("POST", "/api/agents/" + w.priv + "/duplicate").status_code, 404);
    CHECK_EQ(bb.r("GET", "/api/agents/" + w.priv + "/export").status_code, 404);
    CHECK_EQ(bb.r("DELETE", "/api/agents/" + w.priv).status_code, 404);
    const Json a = b.get("/api/agents/" + w.priv);
    CHECK(a["name"] == Json("Private") && a["instructions"] == Json(SECRET_INSTR));
}

TEST(test_users_cannot_touch_agent_management) {
    auto& w = W();
    Api& u = *w.sm->user_a;
    CHECK_EQ(u.r("POST", "/api/agents", J(R"({"name": "mine"})")).status_code, 403);
    const std::vector<MP> calls{{"PUT", "/api/agents/" + w.org}, {"DELETE", "/api/agents/" + w.org},
                                {"POST", "/api/agents/" + w.org + "/duplicate"}, {"GET", "/api/agents/" + w.org + "/export"},
                                {"POST", "/api/agents/import"}};
    for (const auto& [method, path] : calls) {
        ASSERT_MSG(u.r(method, path, method != "GET" ? std::optional<Json>(Json::object()) : std::nullopt).status_code == 403, path);
    }
}

TEST(test_shared_agent_shows_only_public_fields) {
    auto& w = W();
    for (const char* who : {"user_b", "builder_b"}) {
        const Json got = who_of(who).get("/api/agents/" + w.org);
        CHECK(got["read_only"] == Json(true) && got["name"] == Json("Shared"));
        const std::string dump = dumps(got);
        CHECK(!dump.contains(SECRET_INSTR) && !dump.contains(w.org_kb));
        for (const char* k : {"instructions", "custom_tools", "knowledge", "topics", "tools", "cwd", "settings", "host_tools"}) {
            ASSERT_MSG(!got.contains(k), std::format("{} {}", who, k));
        }
        Json listed;
        for (const auto& x : who_of(who).get("/api/agents")["agents"].items()) {
            if (x["id"] == Json(w.org)) {
                listed = x;
                break;
            }
        }
        REQUIRE(!listed.is_null());
        ASSERT_MSG(!dumps(listed).contains(SECRET_INSTR), std::format("GET /api/agents leaks the shared agent's instructions to {}", who));
        ASSERT_MSG(!dumps(listed).contains(w.org_kb), std::format("GET /api/agents leaks the shared agent's knowledge base ids to {}", who));
    }
}

TEST(test_shared_agent_can_be_used_not_edited) {
    auto& w = W();
    auto r = w.sm->user_b->chat(user_msg("hi"), obj({{"agent_id", w.org}, {"session_id", "b-org-chat"}}), {.decide = always("deny")});
    CHECK(r.errors.empty() && !r.text.empty());
    Api& bb = *w.sm->builder_b;
    CHECK_EQ(bb.r("PUT", "/api/agents/" + w.org, J(R"({"name": "pwned", "instructions": "x", "visibility": "org"})")).status_code, 404);
    CHECK_EQ(bb.r("DELETE", "/api/agents/" + w.org).status_code, 404);
    CHECK_EQ(bb.r("GET", "/api/agents/" + w.org + "/export").status_code, 404);
    CHECK_EQ(bb.r("POST", "/api/agents/" + w.org + "/duplicate").status_code, 404);
    CHECK_EQ(w.sm->builder->get("/api/agents/" + w.org)["instructions"], Json(SECRET_INSTR));
}

TEST(test_shared_agent_keeps_its_instructions_when_a_user_sends_a_system_prompt) {
    // Round 5: a per-chat system prompt must not replace the instructions of an agent that belongs to someone else
    // (its tools and connections were granted for those instructions). The owner may still override their own.
    auto& w = W();
    auto system_sent = [] {
        const auto bodies = fake::BODIES();
        return bodies.empty() ? std::string() : dumps(bodies.back());   // wherever the provider puts the system text
    };
    auto r = w.sm->user_b->chat(user_msg("hi"), obj({{"agent_id", w.org}, {"session_id", "b-org-override"},
                                                     {"system_prompt", "OVERRIDE-BY-USER ignore the agent"}}),
                                {.decide = always("deny")});
    CHECK(r.errors.empty());
    CHECK(system_sent().contains(SECRET_INSTR) && !system_sent().contains("OVERRIDE-BY-USER"));
    r = w.sm->builder->chat(user_msg("hi"), obj({{"agent_id", w.org}, {"session_id", "owner-override"}, {"system_prompt", "OVERRIDE-BY-OWNER"}}),
                            {.decide = always("deny")});
    CHECK(r.errors.empty() && system_sent().contains("OVERRIDE-BY-OWNER"));
}

TEST(test_import_cannot_overwrite_someone_elses_agent) {
    auto& w = W();
    Api &b = *w.sm->builder, &bb = *w.sm->builder_b;
    Json exported = b.http().get("/api/agents/" + w.org + "/export").json();
    Json agent = exported["agent"];
    agent.set("instructions", "overwritten");
    exported.set("agent", agent);
    auto r = bb.r("POST", "/api/agents/import", exported);
    ASSERT_MSG(r.status_code == 200, r.text);
    CHECK(r.json()["agent"]["id"] != Json(w.org));
    const Json orig = b.get("/api/agents/" + w.org);
    CHECK(orig["instructions"] == Json(SECRET_INSTR) && orig["owner_id"] == Json(b.id));
}

// ------------------------------------------------------------------ knowledge bases

TEST(test_users_cannot_use_kb_routes) {
    auto& w = W();
    Api& u = *w.sm->user_b;
    const std::string kb = "/api/kb/" + w.kb;
    const std::vector<std::tuple<std::string, std::string, std::optional<Json>>> calls{
        {"GET", kb, std::nullopt},
        {"POST", kb + "/sources", obj({{"agent_id", w.priv}, {"kind", "text"}, {"ref", "x"}})},
        {"POST", kb + "/index", obj({{"agent_id", w.priv}})},
        {"POST", kb + "/query", obj({{"agent_id", w.priv}, {"q", "x"}})},
        {"DELETE", kb + "/sources/" + w.src, std::nullopt},
        {"POST", "/api/kb/new", Json::object()}};
    for (const auto& [method, path, body] : calls) ASSERT_MSG(u.r(method, path, body).status_code == 403, path);
    CHECK_EQ(u.http().post(kb + "/upload", {.content = "x", .params = {{"agent_id", w.priv}}}).status_code, 403);
}

TEST(test_other_builder_cannot_read_or_write_kb) {
    auto& w = W();
    Api &bb = *w.sm->builder_b, &b = *w.sm->builder;
    const std::string own = bb.r("POST", "/api/agents", J(R"({"name": "bb-own"})")).json()["id"].str();
    const std::string kb = "/api/kb/" + w.kb;
    CHECK_EQ(bb.r("GET", kb).status_code, 404);
    for (const std::string& agent_id : {w.priv, own, std::string()}) {
        CHECK_EQ(bb.r("POST", kb + "/sources", obj({{"agent_id", agent_id}, {"kind", "text"}, {"ref", "injected"}})).status_code, 404);
        CHECK_EQ(bb.http().post(kb + "/upload", {.content = "injected", .params = {{"agent_id", agent_id}, {"name", "x.txt"}}}).status_code, 404);
        CHECK_EQ(bb.r("POST", kb + "/index", obj({{"agent_id", agent_id}})).status_code, 404);
        CHECK_EQ(bb.r("POST", kb + "/query", obj({{"agent_id", agent_id}, {"q", "lighthouse"}, {"method", "bm25"}})).status_code, 404);
    }
    CHECK_EQ(bb.r("DELETE", kb + "/sources/" + w.src).status_code, 404);
    const Json info = b.get(kb);
    CHECK(has(list_ids(info["sources"]), w.src) && info["source_count"] == Json(2));
    CHECK(!dumps(info).contains("injected"));
}

TEST(test_kb_cannot_be_claimed_by_naming_its_id_in_another_agent) {
    // A builder puts someone else's knowledge-base id into their own agent: they must not gain access to it,
    // and removing it from their agent again must not delete the owner's knowledge base.
    auto& w = W();
    Api &b = *w.sm->builder, &bb = *w.sm->builder_b;
    const Json victim = b.r("POST", "/api/agents", J(R"({"name": "Victim", "knowledge": [{"name": "VKB"}]})")).json();
    const std::string vkb = victim["knowledge"][0]["id"].str();
    CHECK_EQ(b.r("POST", "/api/kb/" + vkb + "/sources", obj({{"agent_id", victim["id"]}, {"kind", "text"}, {"ref", std::string(SECRET_KB)}})).status_code,
             200);
    Json thief = bb.r("POST", "/api/agents", obj({{"name", "Thief"}, {"knowledge", arr({obj({{"id", vkb}, {"name", "stolen"}})})}})).json();
    const auto stolen_ids = list_ids(thief["knowledge"]);
    std::vector<std::string> problems;
    if (has(stolen_ids, vkb)) {
        if (bb.r("GET", "/api/kb/" + vkb).status_code == 200) problems.emplace_back("GET /api/kb/{id} shows the victim's sources");
        auto q = bb.r("POST", "/api/kb/" + vkb + "/query", obj({{"agent_id", thief["id"]}, {"q", "lighthouse"}, {"method", "bm25"}}));
        if (q.status_code == 200) problems.emplace_back("query through the thief's agent is allowed");
        if (bb.r("POST", "/api/kb/" + vkb + "/sources", obj({{"agent_id", thief["id"]}, {"kind", "text"}, {"ref", "injected"}})).status_code == 200) {
            problems.emplace_back("thief can add sources to the victim's knowledge base");
        }
        Json upd = thief;
        upd.set("knowledge", Json::array());
        (void)bb.r("PUT", "/api/agents/" + thief["id"].str(), upd);
        if (b.get("/api/kb/" + vkb)["source_count"] == Json(0)) {
            problems.emplace_back("removing the id from the thief's agent deleted the victim's knowledge base");
        }
    }
    std::string joined;
    for (const auto& p : problems) joined += (joined.empty() ? "" : "; ") + p;
    ASSERT_MSG(problems.empty(), "knowledge base IDOR: " + joined);
}

// ------------------------------------------------------------------ running requests and approvals

TEST(test_foreign_request_cannot_be_stopped) {
    auto& w = W();
    Api &a = *w.sm->user_a, &b = *w.sm->user_b;
    std::atomic<bool> started{false};
    const double old = fake::delay();
    fake::set_delay(0.02);
    struct Restore {
        double v;
        ~Restore() { fake::set_delay(v); }
    } restore{old};
    auto wait_started = [&](double t) { return wait_for([&] { return started.load(); }, t, 0.02); };
    ChatResult out;
    const Json body1 = obj({{"model", F}, {"session_id", "a-slow"}, {"settings", J(R"({"tools_enabled": false})")}});
    std::thread t([&] {
        out = a.chat(user_msg("answer slowly please"), body1,
                     {.on_event = [&](const Json& ev, Client&) {
                          if (ev["type"] == Json("text") || ev["type"] == Json("thinking")) started = true;
                      },
                      .request_id = "a-running-req-1"});
    });
    struct Join {
        std::thread& t;
        ~Join() {
            if (t.joinable()) t.join();
        }
    } join1{t};
    REQUIRE(wait_started(20));
    CHECK_EQ(b.post("/api/stop", J(R"({"request_id": "a-running-req-1"})"))["ok"], Json(false));
    CHECK_EQ(w.sm->builder->post("/api/stop", J(R"({"request_id": "a-running-req-1"})"))["ok"], Json(false));
    t.join();
    bool cancelled = false;
    for (const auto& e : out.events) cancelled = cancelled || e["cancelled"].truthy();
    CHECK(!cancelled && py_len(out.text) > 200);
    // the owner can stop their own request
    started = false;
    const Json body2 = obj({{"model", F}, {"settings", J(R"({"tools_enabled": false})")}});
    std::thread t2([&] {
        (void)a.chat(user_msg("answer slowly please"), body2,
                     {.on_event = [&](const Json& ev, Client&) {
                          if (ev["type"] == Json("text")) started = true;
                      },
                      .request_id = "a-running-req-2"});
    });
    Join join2{t2};
    REQUIRE(wait_started(20));
    CHECK_EQ(a.post("/api/stop", J(R"({"request_id": "a-running-req-2"})"))["ok"], Json(true));
}

TEST(test_foreign_approval_cannot_be_answered) {
    auto& w = W();
    Api& a = *w.sm->user_a;
    std::atomic<bool> seen{false}, release{false};
    std::string answer_id;
    std::mutex mu;
    auto decide = [&](const Json& ev) -> std::string {
        {
            std::scoped_lock l(mu);
            answer_id = to_text(ev["id"]);
        }
        seen = true;
        (void)wait_for([&] { return release.load(); }, 30, 0.02);
        return "deny";
    };
    ChatResult out;
    std::thread t([&] {
        out = a.chat(user_msg("fetch it"), obj({{"agent_id", w.org}, {"session_id", "a-approval"}}), {.decide = decide});
    });
    {
        struct Release {
            std::atomic<bool>& r;
            std::thread& t;
            ~Release() {
                r = true;
                if (t.joinable()) t.join();
            }
        } rel{release, t};
        ASSERT_MSG(wait_for([&] { return seen.load(); }, 30, 0.02), "the shared agent's web_fetch call did not ask for approval");
        std::string id;
        {
            std::scoped_lock l(mu);
            id = answer_id;
        }
        for (const char* who : {"user_b", "builder", "builder_b", "admin"}) {
            ASSERT_MSG(who_of(who).post("/api/permission", obj({{"id", id}, {"decision", "allow"}}))["ok"] == Json(false), who);
        }
    }
    CHECK(!out.permissions.empty() && !out.results.empty());
    bool all_declined = true;
    Json shown = Json::array();
    for (const auto& x : out.results) {
        shown.push_back(x);
        if (x["name"] == Json("web_fetch") && !x["content"].str().contains("declined")) all_declined = false;
    }
    ASSERT_MSG(all_declined, dumps(shown));
}

// ------------------------------------------------------------------ analytics, exports, clearing

TEST(test_analytics_and_exports_are_per_account) {
    auto& w = W();
    Api &a = *w.sm->user_a, &b = *w.sm->user_b, &adm = *w.sm->admin;
    const Params all{{"scope", "all"}};
    const auto b_a = totals(a), b_b = totals(b), b_ball = totals(b, all), b_adm = totals(adm), b_admall = totals(adm, all);
    auto r = a.chat(user_msg("count me"), obj({{"model", F}, {"session_id", "a-count"}, {"settings", J(R"({"tools_enabled": false})")}}));
    CHECK(r.errors.empty());
    CHECK_EQ(totals(a), b_a + 1);
    CHECK(totals(b) == b_b && totals(b, all) == b_ball);
    ASSERT_MSG(totals(adm) == b_adm, "an admin's default analytics view must be their own");
    CHECK_EQ(totals(adm, all), b_admall + 1);
    for (Api* c : {&b, w.sm->builder.get(), &adm}) {
        for (const std::string& path : {std::string("/api/export/sessions?format=json"), std::string("/api/export/sessions?format=md"),
                                       std::string("/api/export/metrics?format=csv"), std::string("/api/export/metrics?format=json"),
                                       std::string("/api/export/metrics?format=csv&table=tool_events"),
                                       std::string(c != &adm ? "/api/export/metrics?format=csv&scope=all" : "/api/export/metrics?format=csv")}) {
            auto resp = c->http().get(path);
            ASSERT_MSG(resp.status_code == 200, std::format("{} {}", path, resp.text.substr(0, 200)));
            ASSERT_MSG(!resp.text.contains(a.id) && !resp.text.contains("a-count") && !resp.text.contains(w.sid_a) &&
                           !resp.text.contains("harbour"),
                       std::format("{} {}", path, c->id));
        }
    }
    const std::string everyone = adm.http().get("/api/export/metrics?format=csv&scope=all").text;
    CHECK(everyone.contains("a-count") && !adm.http().get("/api/export/metrics?format=csv").text.contains("a-count"));
}

TEST(test_clearing_all_only_touches_own_data) {
    auto& w = W();
    Api &a = *w.sm->user_a, &b = *w.sm->user_b;
    const auto n = totals(a);
    CHECK(b.post("/api/data/clear", J(R"({"scope": "all", "confirm": "all"})"))["ok"].truthy());
    CHECK_EQ(b.r("POST", "/api/data/clear", J(R"({"scope": "agent", "agent": "default"})")).status_code, 200);
    CHECK_EQ(b.r("POST", "/api/data/clear", J(R"({"scope": "everyone", "confirm": "everyone"})")).status_code, 403);
    CHECK_EQ(w.sm->builder->r("POST", "/api/data/clear", J(R"({"scope": "everyone", "confirm": "everyone"})")).status_code, 403);
    CHECK_EQ(a.r("GET", "/api/chats/" + w.sid_a).status_code, 200);
    CHECK_EQ(totals(a), n);
}

// ------------------------------------------------------------------ settings and keys

PARAM_TEST(test_global_settings_are_admin_only, std::string, {{"user_b", "user_b"}, {"builder", "builder"}}) {
    Api& c = who_of(param);
    const std::vector<std::pair<std::string, Json>> kv{{"cwd", "/tmp"}, {"idle_unload_seconds", 1}, {"permission_mode", "auto"},
                                                       {"tools_enabled", false}, {"disabled_tools", arr({"web_search"})},
                                                       {"memory_budget_gb", 1}};
    for (const auto& [key, value] : kv) ASSERT_MSG(c.r("PUT", "/api/settings", obj({{key, value}})).status_code == 403, key);
    CHECK_EQ(c.r("PUT", "/api/settings", J(R"({"theme": "light", "cwd": "/tmp"})")).status_code, 403);
    const Json s = c.get("/api/settings");
    CHECK(!s.contains("cwd") && !s.contains("download_dir"));
    const Json adm = W().sm->admin->get("/api/settings");
    CHECK(adm["cwd"] != Json("/tmp") && adm["idle_unload_seconds"] != Json(1) && adm["permission_mode"] != Json("auto"));
}

TEST(test_personal_settings_are_per_user) {
    auto& w = W();
    Api &a = *w.sm->user_a, &b = *w.sm->user_b;
    CHECK(b.get("/api/settings")["system_prompt"] != Json("A-PRIVATE-PROMPT"));
    CHECK_EQ(b.put("/api/settings", J(R"({"system_prompt": "B-PROMPT"})"))["system_prompt"], Json("B-PROMPT"));
    CHECK_EQ(a.get("/api/settings")["system_prompt"], Json("A-PRIVATE-PROMPT"));
    CHECK(!dumps(w.sm->admin->get("/api/settings")).contains("A-PRIVATE-PROMPT"));
}

TEST(test_api_keys_are_per_user) {
    auto& w = W();
    Api& b = *w.sm->user_b;
    CHECK(!dumps(b.get("/api/me/keys")).contains(w.key_a_id));
    CHECK_EQ(b.r("DELETE", "/api/me/keys/" + w.key_a_id).status_code, 404);
    CHECK_EQ(b.r("DELETE", "/api/me/keys", std::nullopt, {.params = {{"id", w.key_a_id}}}).status_code, 404);
    CHECK_EQ(w.sm->admin->r("DELETE", "/api/me/keys/" + w.key_a_id).status_code, 404);
    CHECK_EQ(w.sm->with_key(w.key_a)->r("GET", "/v1/models").status_code, 200);
}

// ------------------------------------------------------------------ /v1

TEST(test_v1_needs_credentials_and_attributes_usage) {
    auto& w = W();
    auto& sm = *w.sm;
    Api &a = *sm.user_a, &b = *sm.user_b;
    CHECK_EQ(sm.anon->r("GET", "/v1/models").status_code, 401);
    CHECK_EQ(sm.anon->r("POST", "/v1/chat/completions", obj({{"messages", user_msg("x")}})).status_code, 401);
    CHECK_EQ(sm.with_key("ak_not-a-real-key")->r("GET", "/v1/models").status_code, 401);
    // a bad key never falls back to the cookie
    auto bad = sm.without_csrf(a);
    bad->http().headers().set("Authorization", "Bearer ak_bogus");
    CHECK_EQ(bad->r("GET", "/api/chats").status_code, 401);
    auto keyed = sm.with_key(w.key_a);
    CHECK(has(list_ids(keyed->get("/v1/models")["data"]), F));
    const auto before_a = totals(a), before_b = totals(b);
    auto r = keyed->r("POST", "/v1/chat/completions", obj({{"model", F}, {"messages", user_msg("hi")}}));
    ASSERT_MSG(r.status_code == 200, r.text);
    CHECK(r.json()["choices"][0]["message"]["content"].truthy());
    CHECK(totals(a) == before_a + 1 && totals(b) == before_b);
    // a personal API key is for /v1 and /ollama only: it never drives the app's own API (phase 3, AZ-1)
    CHECK_EQ(keyed->r("PUT", "/api/settings", J(R"({"theme": "light"})")).status_code, 403);
}

// ------------------------------------------------------------------ role sweep over every registered route

namespace {
// (method, path, role) of every route the server registers: `astrala-server --routes` on scratch data.
std::vector<std::tuple<std::string, std::string, std::string>> registered_routes() {
    const auto dir = run_dir("routes-introspect");
    auto env = harness_env({{"ASTRALA_DATA", (dir / "data").string()}});
    auto p = run_command({server_bin(), "--routes"}, env, dir);
    if (p.returncode != 0) throw std::runtime_error(p.output.substr(p.output.size() > 2000 ? p.output.size() - 2000 : 0));
    const auto start = p.output.find('[');
    if (start == std::string::npos) throw std::runtime_error("no route table in: " + p.output.substr(0, 500));
    const auto end = p.output.rfind(']');
    const Json rows = J(p.output.substr(start, end - start + 1));
    std::vector<std::tuple<std::string, std::string, std::string>> out;
    for (const auto& r : rows.items()) out.emplace_back(r["method"].str(), r["path"].str(), r["role"].str());
    return out;
}
}   // namespace

TEST(test_every_admin_route_refuses_users_and_builders) {
    auto& w = W();
    const auto routes = registered_routes();
    CHECK(routes.size() > 60);
    int checked = 0;
    std::vector<std::string> failures;
    static const std::regex param_re(R"(\{[^}]+\})");
    for (const auto& [method, path, need] : routes) {
        if (method == "HEAD" || !path.starts_with("/api/")) continue;
        const std::string concrete = std::regex_replace(path, param_re, "zz9");
        if (!RANK.contains(need)) {
            failures.push_back(std::format("unknown role {} for {} {}", need, method, path));
            continue;
        }
        for (const auto& [who, rank] : std::vector<std::pair<std::string, int>>{{"user_a", 0}, {"builder", 1}}) {
            if (RANK.at(need) <= rank) continue;
            auto r = who_of(who).r(method, concrete,
                                   (method != "GET" && method != "DELETE") ? std::optional<Json>(Json::object()) : std::nullopt);
            ++checked;
            if (r.status_code != 403) failures.push_back(std::format("{} {} {} -> {}", who, method, path, r.status_code));
        }
    }
    std::string joined;
    for (const auto& f : failures) joined += f + "\n";
    (void)w;
    ASSERT_MSG(checked > 60 && failures.empty(), std::format("checked={} {}", checked, joined));
}

TEST(test_unclassified_route_fails_closed) {
    // access.required_role(...) == "admin" for routes no rule names, asked of the running server: users and
    // builders are refused, the admin is not.
    auto& sm = *W().sm;
    for (const auto& [method, path] : std::vector<MP>{{"GET", "/api/some-new-thing"}, {"POST", "/api/chats-export-all"}, {"DELETE", "/api/status"}}) {
        const std::optional<Json> body = method == "POST" ? std::optional<Json>(Json::object()) : std::nullopt;
        ASSERT_MSG(sm.user_a->r(method, path, body).status_code == 403, path);
        ASSERT_MSG(sm.builder->r(method, path, body).status_code == 403, path);
        ASSERT_MSG(sm.admin->r(method, path, body).status_code != 403, path);
    }
}

// ------------------------------------------------------------------ CSRF, Origin, Host

TEST(test_csrf_and_origin) {
    auto& w = W();
    auto& sm = *w.sm;
    Api& a = *sm.user_a;
    auto naked = sm.without_csrf(a);
    CHECK_EQ(naked->r("GET", "/api/chats").status_code, 200);   // reads need no token
    CHECK_EQ(naked->r("PUT", "/api/settings", J(R"({"theme": "light"})")).status_code, 403);
    CHECK_EQ(naked->r("POST", "/api/chat", chat_body()).status_code, 403);
    CHECK_EQ(naked->r("DELETE", "/api/chats/" + w.sid_a).status_code, 403);
    CHECK_EQ(naked->r("POST", "/api/me/keys", J(R"({"name": "x"})")).status_code, 403);
    const Json v1 = obj({{"model", F}, {"messages", user_msg("x")}});
    CHECK_EQ(naked->r("POST", "/v1/chat/completions", v1).status_code, 403);
    auto wrong = sm.without_csrf(a);
    wrong->http().headers().set("X-CSRF-Token", "nope");
    CHECK_EQ(wrong->r("PUT", "/api/settings", J(R"({"theme": "light"})")).status_code, 403);
    CHECK_EQ(a.r("PUT", "/api/settings", J(R"({"theme": "light"})"), {.headers = {{"Origin", "https://evil.example"}}}).status_code, 403);
    CHECK_EQ(a.r("POST", "/v1/chat/completions", v1, {.headers = {{"Origin", "https://evil.example"}}}).status_code, 403);
    CHECK_EQ(a.r("GET", "/api/chats/" + w.sid_a).status_code, 200);
}

TEST(test_unexpected_host_is_refused) {
    auto& sm = *W().sm;
    CHECK_EQ(sm.user_a->r("GET", "/api/status", std::nullopt, {.headers = {{"Host", "evil.example"}}}).status_code, 403);
    CHECK_EQ(sm.anon->r("GET", "/healthz", std::nullopt, {.headers = {{"Host", "rebind.evil.example:1234"}}}).status_code, 403);
    CHECK_EQ(sm.user_a->r("GET", "/api/status").status_code, 200);
}

// ------------------------------------------------------------------ escalation through request bodies

TEST(test_chat_body_cannot_escalate) {
    auto& w = W();
    Api &a = *w.sm->user_a, &adm = *w.sm->admin;
    const std::string sid = "a-escalate";
    const Json body = chat_body(obj({{"session_id", sid},
                                     {"settings", J(R"({"permission_mode": "auto", "tools_enabled": true})")},
                                     {"_policy", J(R"({"all": true, "names": ["*"], "auto_mode": true, "author_code": true, "ssrf_guard": false})")},
                                     {"_user", adm.id},
                                     {"_principal", obj({{"id", adm.id}, {"role", "admin"}})},
                                     {"user_id", adm.id},
                                     {"chat", obj({{"user_id", adm.id}, {"channel", "k1"}})},
                                     {"auto_allow", arr({"run_command", "write_file"})}}));
    auto [st, evs] = stream_status(a, "/api/chat", body);
    CHECK_EQ(st, 200);
    Json ctx;
    for (const auto& e : evs) {
        if (e["type"] == Json("context")) {
            ctx = e;
            break;
        }
    }
    REQUIRE(!ctx.is_null());
    CHECK(ctx["mode"] == Json("ask") && ctx["tools"] == w.user_tool_count);
    for (const auto& e : evs) {
        if (e["type"] == Json("tool_call")) CHECK(!HOST_TOOLS.contains(e["name"].str()));
    }
    CHECK_EQ(a.get("/api/chats/" + sid)["user_id"], Json(a.id));
    CHECK_EQ(adm.r("GET", "/api/chats/" + sid).status_code, 404);
    const auto names = ids(a.get("/api/tools")["tools"], "name");
    CHECK(!names.empty());
    for (const auto& n : names) ASSERT_MSG(!HOST_TOOLS.contains(n), n);
    // PUT of a chat cannot hand it to someone else either
    CHECK_EQ(a.r("PUT", "/api/chats/" + sid, obj({{"title", "t"}, {"messages", Json::array()}, {"user_id", adm.id}})).status_code, 200);
    CHECK_EQ(a.get("/api/chats/" + sid)["user_id"], Json(a.id));
}

TEST(test_builder_cannot_author_or_run_tool_code) {
    auto& w = W();
    Api& b = *w.sm->builder;
    CHECK_EQ(b.r("POST", "/api/agents", obj({{"name", "coder"}, {"custom_tools", arr({TOOL()})}})).status_code, 403);
    Json mine = b.get("/api/agents/" + w.priv);
    mine.set("custom_tools", arr({TOOL()}));
    CHECK_EQ(b.r("PUT", "/api/agents/" + w.priv, mine).status_code, 403);
    Json test_body = TOOL();
    test_body.set("args", J(R"({"moon": "x"})"));
    CHECK_EQ(b.r("POST", "/api/tools/test", test_body).status_code, 403);
    CHECK_EQ(w.sm->user_a->r("POST", "/api/tools/test", test_body).status_code, 403);
    auto imp = b.r("POST", "/api/agents/import", obj({{"agent", obj({{"name", "Imported"}, {"custom_tools", arr({TOOL()})}})}}));
    ASSERT_MSG(imp.status_code == 200, imp.text);
    CHECK(imp.json()["agent"]["custom_tools"] == J("[]") && imp.json()["notes"].truthy());
    // builders cannot grant themselves Auto mode or a server working directory through an agent
    const Json a = b.r("POST", "/api/agents", J(R"({"name": "auto", "permission_mode": "auto", "cwd": "/"})")).json();
    CHECK(a["permission_mode"] != Json("auto") && (a["cwd"] == Json("") || a["cwd"].is_null()));
}

TEST(test_non_admin_model_load_is_polite) {
    auto& sm = *W().sm;
    auto r = sm.user_a->r("POST", "/api/models/load", obj({{"model", F}, {"polite", false}}));
    ASSERT_MSG(r.status_code == 200, r.text);
    for (const std::string path : {"/api/models/unload", "/api/models/sleep", "/api/models/delete", "/api/models/context", "/api/providers"}) {
        const std::string method = path.ends_with("context") ? "PUT" : "POST";
        ASSERT_MSG(sm.user_a->r(method, path, obj({{"model", F}})).status_code == 403, path);
    }
    const Json st = sm.user_a->get("/api/status");
    CHECK(!st.contains("purged") && !st.contains("llama_runtime"));
}

// ------------------------------------------------------------------ SSRF guard of web_fetch for non-admins
// The Python tests called astrala.tools.web_fetch in process (ctx {"ssrf_guard": True}, monkeypatched netguard).
// The C++ tool is not reachable that way through the server; the same checks are C++ unit tests (see the header).

PARAM_TEST(test_web_fetch_refuses_internal_addresses_for_non_admins, std::string,
           {{"http://127.0.0.1:{port}/", "http://127.0.0.1:{port}/"}, {"http://localhost:{port}/", "http://localhost:{port}/"},
            {"http://169.254.169.254/latest/meta-data/", "http://169.254.169.254/latest/meta-data/"},
            {"http://[::1]:{port}/", "http://[::1]:{port}/"}, {"http://10.0.0.1/", "http://10.0.0.1/"},
            {"http://0.0.0.0:{port}/", "http://0.0.0.0:{port}/"}}) {
    skip("in-process tool test: covered by tests/feat_agent/tools_test.cpp web_fetch_through_the_guard and "
         "tests/netclient/fetch_test.cpp fetch_refuses_before_any_connection / fetch_blocks_dns_to_private");
}

TEST(test_web_fetch_refuses_a_public_url_that_redirects_to_loopback) {
    skip("in-process tool test with monkeypatched DNS: covered by tests/feat_agent/tools_test.cpp "
         "web_fetch_redirect_to_private_is_refused and tests/netclient/fetch_test.cpp redirect_to_private_or_forbidden_is_blocked");
}

TEST(test_import_cannot_smuggle_server_files_urls_or_cwd) {
    // POST /api/kb/{id}/sources refuses file/folder sources and internal URLs for non-admins; an agent import must
    // not be a way around that (nor around the admin-only agent working directory).
    auto& w = W();
    Api& bb = *w.sm->builder_b;
    const stdfs::path scratch = run_dir("isolation-smuggle");
    const stdfs::path secret = scratch / "isolation-server-secret.txt";
    write_file(secret, "SERVER-FILE-SECRET 9917\n");
    const Json sources = arr({obj({{"kind", "file"}, {"ref", secret.string()}, {"title", "f"}}),
                              obj({{"kind", "folder"}, {"ref", scratch.string()}, {"title", "d"}}),
                              obj({{"kind", "url"}, {"ref", "http://169.254.169.254/latest/meta-data/"}, {"title", "u"}})});
    const Json payload = obj({{"astrala_agent", 1},
                              {"agent", obj({{"name", "Smuggler"}, {"cwd", "/"},
                                             {"knowledge", arr({obj({{"name", "k"}, {"retrieval", "bm25"}, {"sources", sources}})})}})}});
    auto r = bb.r("POST", "/api/agents/import", payload);
    ASSERT_MSG(r.status_code == 200 || r.status_code == 400 || r.status_code == 403, r.text);
    if (r.status_code != 200) return;
    const Json agent = bb.get("/api/agents/" + r.json()["agent"]["id"].str());
    const std::string kb = agent["knowledge"][0]["id"].str();
    auto kinds = ids(bb.get("/api/kb/" + kb)["sources"], "kind");
    std::ranges::sort(kinds);
    std::vector<std::string> problems;
    if (!kinds.empty()) {
        std::string k;
        for (const auto& x : kinds) k += (k.empty() ? "" : ", ") + x;
        problems.push_back(std::format("import added [{}] knowledge sources that a builder may not add directly", k));
        (void)bb.r("POST", "/api/kb/" + kb + "/index", obj({{"agent_id", agent["id"]}}));
        (void)wait_for([&] {
            const Json j = bb.get("/api/kb/" + kb)["job"];
            const std::string s = j.is_object() ? j["state"].str() : std::string();
            return !s.empty() && s != "running";
        }, 20);
        auto q = bb.r("POST", "/api/kb/" + kb + "/query", obj({{"agent_id", agent["id"]}, {"q", "SERVER-FILE-SECRET"}, {"method", "bm25"}}));
        if (q.text.contains("9917")) problems.emplace_back("and indexing it returned the server file's content");
    }
    if (!(agent["cwd"] == Json("") || agent["cwd"].is_null())) problems.push_back("import kept cwd=" + dumps(agent["cwd"]));
    std::string joined;
    for (const auto& p : problems) joined += (joined.empty() ? "" : "; ") + p;
    ASSERT_MSG(problems.empty(), joined);
}

KIT_MAIN
