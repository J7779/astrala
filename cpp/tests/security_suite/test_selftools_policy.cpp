// Port of tests/security/test_selftools_policy.py (slice X6): management tools, the policy matrix and the
// escalation / isolation / secrecy rules.
//
// The Python file runs the app in process (TestClient on server.py), switches CFG.mode per case and calls
// selftools.execute / in_app_block / mcp_allows / the registered agent tool specs directly, with run contexts of
// four kinds (chat, trigger, published, MCP). This port drives the C++ server binary in server mode with real
// accounts instead, so:
//  - every tool call goes through POST /api/selftools/try with "confirm": true, which is selftools.execute with
//    Caller(svc, p, "try", confirmed=True): exactly what the Python helper `call` does;
//  - the "local owner" principal is not available on a server-mode instance (the Python test switches the mode of
//    one process back and forth); those rows are left out;
//  - the run-context kinds (chat, trigger, published) and the registered agent-tool specs are internal to a run and
//    have no HTTP surface: those parts are skipped with that reason (never passed). The MCP column is checked through
//    GET /api/selftools/state ("mcp_ok" is selftools.mcp_allows(...) is None) and /v1/mcp tools/list.
// The C++ in-process equivalents of the skipped parts are cpp/tests/feat_selftools (policy_matrix_equals_python_...,
// approval_in_ask_plan_auto_and_without_an_approver).
#include <algorithm>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "kit/kit.hpp"

using namespace astrala::kit;

namespace {

const std::string MARKER = "sk-SELFTOOLS-MARKER-7f3a9c";
const std::set<std::string> HOST_TOOLS{"read_file", "write_file", "edit_file", "list_directory", "glob", "grep", "run_command"};   // access.HOST_TOOLS

struct SmFixture {
    Fakes fakes;
    std::unique_ptr<ServerMode> server;
    SmFixture() : fakes(start_fakes()) {
        server = std::make_unique<ServerMode>("security-selftools-policy", fakes.ports);
        server->start();
    }
    ~SmFixture() {
        if (server) server->stop();
        fakes.shutdown();
    }
};

ServerMode& sm() {
    return *fixture<SmFixture>("sm", [] { return std::make_shared<SmFixture>(); }).server;
}

struct Finally {
    std::function<void()> fn;
    ~Finally() {
        try {
            fn();
        } catch (...) {
        }
    }
};

// call(env, p, name, args): (ok, text) of selftools.execute with via "try", confirmed.
std::pair<bool, std::string> call(Api& p, std::string_view name, const Json& args = Json::object()) {
    auto r = p.r("POST", "/api/selftools/try", obj({{"tool", std::string(name)}, {"args", args}, {"confirm", true}}));
    ASSERT_MSG(r.status_code == 200, std::format("{} {}: {}", name, r.status_code, r.text));
    Json j = r.json();
    return {j["ok"].truthy(), j["result"].str()};
}

Json agent_of(Api& who, std::string_view id) { return who.r("GET", "/api/agents/" + std::string(id)).json(); }
void delete_agent(Api& who, std::string_view id) { (void)who.r("DELETE", "/api/agents/" + std::string(id)); }
bool has(std::string_view hay, std::string_view needle) { return hay.find(needle) != std::string_view::npos; }

}   // namespace

TEST(test_policy_matrix) {
    skip("in process: the chat / trigger / published run kinds and the registered agent-tool specs have no HTTP surface; "
         "the C++ matrix is cpp/tests/feat_selftools policy_matrix_equals_python_for_every_tool_caller_and_kind");
}

TEST(test_always_ask_asks_in_auto_and_is_refused_without_an_approver) {
    skip("in process: needs a run context in auto / ask mode without an approver (local owner); the C++ equivalent is "
         "cpp/tests/feat_selftools approval_in_ask_plan_auto_and_without_an_approver");
}

TEST(test_builder_cannot_escalate_an_agent) {
    auto& s = sm();
    auto& b = *s.builder;
    auto [ok, text] = call(b, "astrala_agent_create", obj({{"name", "Esc"}, {"tools", arr({"run_command"})}}));
    CHECK(!ok && has(text, "may not give"));
    std::tie(ok, text) = call(b, "astrala_agent_create", obj({{"name", "Esc"}, {"cwd", "/"}}));
    CHECK(!ok && has(text, "working folder"));
    std::tie(ok, text) = call(b, "astrala_agent_create", obj({{"name", "Esc"}, {"tools", arr({"astrala_agent_create"})}}));
    CHECK(!ok && has(text, "person in the agent editor"));
    std::tie(ok, text) = call(b, "astrala_agent_create", obj({{"name", "Fine"}, {"tools", arr({"web_search"})}}));
    ASSERT_MSG(ok, text);
    const std::string aid = to_text(J(text)["created"]);
    Json a = agent_of(b, aid);
    CHECK(a["owner_id"] == Json(b.id) && a["permission_mode"] == Json("ask") && a["tools"] == arr({"web_search"}) && !a["cwd"].truthy());
    // default tools for a restricted role: only what the role has, never host tools
    std::tie(ok, text) = call(b, "astrala_agent_create", obj({{"name", "Default tools"}}));
    REQUIRE(ok);
    Json d = agent_of(b, to_text(J(text)["created"]));
    CHECK(d["tools"].is_array() &&
          std::ranges::none_of(d["tools"].items(), [](const Json& t) { return HOST_TOOLS.contains(t.str()); }));
    std::tie(ok, text) = call(b, "astrala_agent_update", obj({{"agent", aid}, {"changes", obj({{"tools", arr({"web_search", "write_file"})}})}}));
    CHECK(!ok && agent_of(b, aid)["tools"] == arr({"web_search"}));
    CHECK(!call(b, "astrala_settings_set", obj({{"permission_mode", "plan"}})).first);   // deployment-wide: admin
    CHECK(!call(b, "astrala_model_unload", obj({{"model", "x"}})).first);
    CHECK(!call(b, "astrala_kb_add_file", obj({{"agent", aid}, {"kb", "x"}, {"path", "a"}})).first);
    for (const auto& x : {aid, to_text(d["id"])}) delete_agent(b, x);
}

TEST(test_accounts_are_isolated) {
    auto& s = sm();
    auto &a = *s.builder, &b2 = *s.builder_b, &u = *s.user_a, &adm = *s.admin;
    Json mine = a.r("POST", "/api/agents", obj({{"name", "A private"}})).json();
    Json shared = a.r("POST", "/api/agents", obj({{"name", "A shared"}, {"visibility", "org"}})).json();
    const std::string mid = to_text(mine["id"]), sid = to_text(shared["id"]);
    CHECK(!call(b2, "astrala_agent_get", obj({{"agent", mid}})).first);
    CHECK(!call(b2, "astrala_agent_update", obj({{"agent", mid}, {"changes", obj({{"name", "x"}})}})).first);
    CHECK(!call(b2, "astrala_agent_delete", obj({{"agent", mid}})).first);
    CHECK(!call(b2, "astrala_kb_create", obj({{"agent", mid}, {"name", "x"}})).first);
    auto [ok, text] = call(b2, "astrala_agent_get", obj({{"agent", sid}}));
    const auto nl = text.find('\n');
    REQUIRE(ok && nl != std::string::npos);
    Json view = J(text.substr(nl + 1));
    CHECK(view["read_only"] == Json(true) && !view["instructions"].truthy());
    CHECK(!call(b2, "astrala_agent_update", obj({{"agent", sid}, {"changes", obj({{"name", "x"}})}})).first);
    CHECK(agent_of(a, sid)["name"] == Json("A shared") && agent_of(a, mid)["name"] == Json("A private"));
    // users: no agent changes at all, conversations of their own only (admins too: other accounts' chats are not theirs)
    CHECK(!call(u, "astrala_agent_create", obj({{"name", "x"}})).first);
    CHECK(!call(u, "astrala_kb_list", obj({{"agent", sid}})).first);
    // svc.db.put_session(...) in Python: here the builder's own chat turn creates the conversation
    const std::string chat = "selfisochat01";
    auto made = a.chat(arr({obj({{"role", "user"}, {"content", "private"}})}), obj({{"model", std::string(FAKE)}, {"session_id", chat}}));
    REQUIRE(!made.text.empty());
    auto title_of = [&] { return a.r("GET", "/api/chats/" + chat).json()["title"]; };
    const Json title = title_of();
    for (Api* other : {&u, &b2, &adm}) {
        CHECK(!call(*other, "astrala_chat_read", obj({{"chat", chat}})).first);
        CHECK(!call(*other, "astrala_chat_rename", obj({{"chat", chat}, {"title", "x"}})).first);
        CHECK(!call(*other, "astrala_chat_delete", obj({{"chat", chat}})).first);
    }
    CHECK_EQ(title_of(), title);
    CHECK(a.r("GET", "/api/chats/" + chat).status_code == 200);
    CHECK(call(a, "astrala_chat_read", obj({{"chat", chat}})).first);
    auto listed = call(u, "astrala_chat_list");
    const auto rows = ids(J(listed.second)["items"]);
    CHECK(std::ranges::find(rows, chat) == rows.end());
    (void)a.r("DELETE", "/api/chats/" + chat);
    for (const auto& x : {mid, sid}) delete_agent(a, x);
}

TEST(test_secrets_never_appear_in_any_result) {
    auto& s = sm();
    auto &adm = *s.admin, &b = *s.builder;
    ASSERT_MSG(adm.r("PUT", "/api/settings", obj({{"hf_token", MARKER}})).status_code == 200, "set hf_token");
    const std::string raw_key = b.r("POST", "/api/apikeys", obj({{"name", "selftools-marker"}})).json()["key"].str();
    REQUIRE(!raw_key.empty());
    Json ag = b.r("POST", "/api/agents", obj({{"name", "Secretive"}, {"instructions", "x"}})).json();
    const std::string agid = to_text(ag["id"]);
    struct Row {
        std::string role, name, text;
    };
    std::vector<Row> results;
    {
        Finally restore{[&] {
            (void)adm.r("PUT", "/api/settings", obj({{"hf_token", ""}}));
            delete_agent(b, agid);
        }};
        for (Api* p : {&adm, &b}) {
            Json state = p->r("GET", "/api/selftools/state").json();
            for (const auto& t : state["tools"].items()) {
                if (t["mutating"].truthy() || !t["available"].truthy()) continue;
                // public() does not list a tool's required arguments: every read tool gets {"agent": <id>} (the
                // Python test gives it to the tools that require it and skips those needing kb / suite / run /
                // chat, which here answer with a refusal that is checked as well)
                auto [ok, text] = call(*p, t["name"].str(), obj({{"agent", agid}}));
                results.push_back({p == &adm ? "admin" : "builder", t["name"].str(), text});
            }
        }
    }
    CHECK(results.size() > 40);
    for (const auto& r : results) ASSERT_MSG(!has(r.text, MARKER) && !has(r.text, raw_key), r.role + " " + r.name);
    auto audit = adm.r("GET", "/api/selftools/audit", std::nullopt, {.params = {{"limit", "100000"}}});
    REQUIRE(audit.status_code == 200);
    CHECK(!has(audit.text, MARKER) && !has(audit.text, raw_key));
}

TEST(test_role_matrix_and_user_prefs_cap) {
    auto& s = sm();
    auto& u = *s.user_a;
    CHECK(!call(u, "astrala_memory_add", obj({{"text", "x"}})).first);   // users: read-only by default
    CHECK(call(u, "astrala_memory_list").first);
    REQUIRE(s.admin->r("PUT", "/api/selftools/admin", obj({{"roles", obj({{"user", obj({{"memory", "write"}})}})}})).status_code == 200);
    Finally restore{[&] { (void)s.admin->r("PUT", "/api/selftools/admin", obj({{"roles", obj({{"user", obj({{"memory", "read"}})}})}})); }};
    CHECK(call(u, "astrala_memory_add", obj({{"text", "x"}})).first);
}

// ---- the "create" area (generation tools): written out by hand, not derived, and exhaustive over the area
namespace {
// Re-specified 2026-12-10 (NOPY.md): speech generation (astrala_speech_generate) and 3-D generation
// (astrala_model3d_generate) were removed with the MLX audio and 3-D engines; images, music and video remain.
const std::set<std::string> CREATE_CHANGES{"astrala_image_generate", "astrala_music_generate", "astrala_video_generate",
                                           "astrala_create_job_cancel"};
const std::set<std::string> CREATE_READS{"astrala_create_job_status", "astrala_create_list", "astrala_create_models"};
}   // namespace

TEST(test_create_area_matrix_is_exhaustive) {
    auto& s = sm();
    std::set<std::string> in_area;
    Json state = s.admin->r("GET", "/api/selftools/state").json();
    for (const auto& t : state["tools"].items())
        if (t["area"] == Json("create")) in_area.insert(t["name"].str());
    std::set<std::string> want = CREATE_CHANGES;
    want.insert(CREATE_READS.begin(), CREATE_READS.end());
    ASSERT_MSG(in_area == want, "a create tool is missing from this matrix");
    for (const auto& t : state["tools"].items()) {
        if (!in_area.contains(t["name"].str())) continue;
        ASSERT_MSG(t["available"].truthy(), t["name"]);   // ST.feature_ok(t): so test_policy_matrix covers it too
        ASSERT_MSG(!t["always_ask"].truthy() && t["min_role"] == Json("user"), t["name"]);   // (t.host is not public)
    }
    // MCP column: once the account switched the area to "write", every role gets every create tool over MCP
    std::vector<std::string> bad;
    for (Api* p : {s.admin.get(), s.builder.get(), s.user_a.get()}) {
        auto put = p->r("PUT", "/api/selftools/prefs", obj({{"mcp", obj({{"create", "write"}})}}));
        ASSERT_MSG(put.status_code == 200, put.text);
        for (const auto& t : p->r("GET", "/api/selftools/state").json()["tools"].items())
            if (in_area.contains(t["name"].str()) && !t["mcp_ok"].truthy()) bad.push_back(t["name"].str() + " " + p->me["role"].str() + " mcp: want allowed, got refused");
        (void)p->r("PUT", "/api/selftools/prefs", obj({{"mcp", obj({{"create", "off"}})}}));
    }
    std::string all;
    for (const auto& x : bad) all += x + "\n";
    ASSERT_MSG(bad.empty(), all);
    // an account that did not switch the area on gets nothing (defaults: off in the app and over MCP)
    for (const auto& t : s.user_b->r("GET", "/api/selftools/state").json()["tools"].items())
        ASSERT_MSG(!(in_area.contains(t["name"].str()) && t["mcp_ok"].truthy()), t["name"]);
    skip("the chat / trigger / published columns and in_app_block for session vs API-key principals are run-internal "
         "(no HTTP surface); the MCP column and the area checks above passed");
}

KIT_MAIN
