// The /api/selftools routes (features/selftools.py) over HTTP, the audit's read rules, and the stored formats of
// selftools_prefs / selftools_audit / kv rows as Python writes and reads them.
#include "astrala/db/database.hpp"
#include "astrala/db/json.hpp"
#include "st_support.hpp"
#include "test.hpp"

using namespace astrala;
namespace st = astrala::feat_selftools;

namespace {
struct Http {
    std::uint16_t port;
    testing::HttpReply operator()(std::string_view who, std::string_view method, std::string_view path, const Json& body = Json()) const {
        std::string head = "Content-Type: application/json\r\n";
        if (!who.empty()) head += "X-Test-User: " + std::string(who) + "\r\n";
        return testing::http_request(port, method, path, body.is_null() ? std::string() : body.dump(), head);
    }
};
void add_key_principal(const std::string& id, app::Role role) {
    app::Principal p;
    p.id = id, p.role = role, p.via = app::Via::api_key, p.key = app::KeyScope{};
    std::lock_guard l(sttest::accounts().mu);
    sttest::accounts().by_id[id] = p;
}
}   // namespace

TEST(routes_state_prefs_admin_try_in_server_mode) {
    auto s = sttest::make_app(true, {}, "routes-server", false);
    REQUIRE(s.app->ok());
    const Http http{s.app->port()};
    sttest::person("r_admin", app::Role::admin);
    sttest::person("r_builder", app::Role::builder);
    sttest::person("r_user", app::Role::user);
    add_key_principal("r_keyuser", app::Role::admin);
    st::state_of(s.app->services())->feature_loaded = [](std::string_view) { return true; };

    // signed out: 401; the admin route is admin-only by POLICY
    CHECK_EQ(http("", "GET", "/api/selftools/state").status, 401);
    CHECK_EQ(http("r_builder", "PUT", "/api/selftools/admin", Json::object({{"limits", Json::object({{"per_run", 5}})}})).status, 403);
    // state: a user sees their caps but not the role table
    auto st_user = http("r_user", "GET", "/api/selftools/state").json();
    CHECK(st_user["roles"].is_null());
    CHECK_EQ(st_user["tools"].size(), std::size_t{72});
    CHECK(st_user["server"].truthy());
    CHECK(!st_user["admin"].truthy());
    CHECK_EQ(st_user["my_caps"]["create"].str(), "write");
    auto st_admin = http("r_admin", "GET", "/api/selftools/state").json();
    CHECK(st_admin["roles"].is_object());
    // prefs: interactive callers only; the role cap; destructive over MCP for admins only
    auto key = http("r_keyuser", "PUT", "/api/selftools/prefs", Json::object({{"app", Json::object({{"agents", "read"}})}}));
    CHECK_EQ(key.status, 403);   // the core refuses API keys on /api first; _interactive is the second line
    auto cap = http("r_user", "PUT", "/api/selftools/prefs", Json::object({{"app", Json::object({{"agents", "write"}})}}));
    CHECK_EQ(cap.status, 403);
    CHECK_EQ(cap.jstr("detail"), "Your role may use 'Agents' at most as 'off'.");
    auto des = http("r_builder", "PUT", "/api/selftools/prefs", Json::object({{"mcp_destructive", true}}));
    CHECK_EQ(des.status, 403);
    CHECK_EQ(des.jstr("detail"), "Only an administrator can allow destructive tools over MCP.");
    auto bad = http("r_builder", "PUT", "/api/selftools/prefs", Json::object({{"app", "x"}}));
    CHECK_EQ(bad.status, 400);
    auto good = http("r_builder", "PUT", "/api/selftools/prefs", Json::object({{"app", Json::object({{"agents", "write"}})}}));
    CHECK_EQ(good.status, 200);
    CHECK_EQ(good.json()["app"]["agents"].str(), "write");
    // admin: roles and limits with Python's texts
    auto lim = http("r_admin", "PUT", "/api/selftools/admin", Json::object({{"limits", Json::object({{"per_run", 500}})}}));
    CHECK_EQ(lim.status, 400);
    CHECK_EQ(lim.jstr("detail"), "per_run: a whole number from 1 to 100.");
    auto roles = http("r_admin", "PUT", "/api/selftools/admin", Json::object({{"roles", Json::object({{"user", Json::object({{"memory", "write"}})}})}}));
    CHECK_EQ(roles.status, 200);
    CHECK_EQ(roles.json()["roles"]["user"]["memory"].str(), "write");
    CHECK_EQ(http("r_keyuser", "PUT", "/api/selftools/admin", Json::object()).status, 403);
    // try: unknown tool 404; a change unconfirmed; a refusal is ok:false with the text
    CHECK_EQ(http("r_builder", "POST", "/api/selftools/try", Json::object({{"tool", "astrala_nope"}})).status, 404);
    auto t1 = http("r_user", "POST", "/api/selftools/try", Json::object({{"tool", "astrala_agent_create"}, {"args", Json::object({{"name", "x"}})}}));
    CHECK_EQ(t1.status, 200);
    CHECK(!t1.json()["ok"].truthy());
    CHECK_EQ(t1.json()["result"].str(), "Your role may not use this management tool.");
    auto t2 = http("r_builder", "POST", "/api/selftools/try", Json::object({{"tool", "astrala_memory_add"}, {"args", Json::object({{"text", "x"}})}}));
    CHECK_EQ(t2.json()["result"].str(), "Confirm the change first.");
    CHECK_EQ(http("r_keyuser", "POST", "/api/selftools/try", Json::object({{"tool", "astrala_help"}})).status, 403);
}

TEST(audit_is_readable_only_as_python_allows_and_cannot_be_edited) {
    auto s = sttest::make_app(true, {}, "routes-audit", false);
    REQUIRE(s.app->ok());
    const Http http{s.app->port()};
    sttest::person("a_admin", app::Role::admin);
    sttest::person("a_one", app::Role::builder);
    sttest::person("a_two", app::Role::builder);
    for (const auto* who : {"a_one", "a_two", "a_one"})
        (void)http(who, "POST", "/api/selftools/try", Json::object({{"tool", "astrala_status"}}));
    auto mine = http("a_one", "GET", "/api/selftools/audit").json();
    CHECK_EQ(mine["rows"].size(), std::size_t{2});
    CHECK(!mine["all_accounts"].truthy());
    for (const auto& r : mine["rows"].items()) CHECK_EQ(r["user_id"].str(), "a_one");
    // ?user= is ignored for non-admins
    CHECK_EQ(http("a_one", "GET", "/api/selftools/audit?user=a_two").json()["rows"].size(), std::size_t{2});
    auto all = http("a_admin", "GET", "/api/selftools/audit").json();
    CHECK_EQ(all["rows"].size(), std::size_t{3});
    CHECK(all["all_accounts"].truthy());
    CHECK_EQ(http("a_admin", "GET", "/api/selftools/audit?user=a_two").json()["rows"].size(), std::size_t{1});
    CHECK_EQ(http("a_admin", "GET", "/api/selftools/audit?tool=astrala_status&outcome=error&via=try&limit=1").json()["rows"].size(), std::size_t{1});
    CHECK_EQ(http("a_admin", "GET", "/api/selftools/audit?limit=abc").status, 422);
    // no route edits or deletes audit rows
    for (const auto* m : {"PUT", "DELETE", "POST", "PATCH"}) CHECK(http("a_admin", m, "/api/selftools/audit", Json::object()).status >= 404);
    CHECK_EQ(http("a_admin", "GET", "/api/selftools/audit").json()["rows"].size(), std::size_t{3});
    // the row's columns
    const Json row = all["rows"][0];
    for (std::string_view k : {"id", "ts", "user_id", "via", "agent_id", "session_id", "tool", "target", "outcome", "summary"})
        CHECK(row.contains(k));
}

TEST(stored_formats_match_python_both_ways) {
    auto s = sttest::make_app(false, {}, "formats", false);
    REQUIRE(s.app->ok());
    auto& db = s.app->services().db();
    // rows exactly as Python writes them (json.dumps default separators)
    REQUIRE(db.execute("INSERT INTO selftools_prefs (user_id, app, mcp, mcp_destructive, updated) VALUES ('py', ?, ?, 1, 1700000000.5)",
                       {db::Value(R"({"agents": "write", "memory": "read"})"), db::Value(R"({"models": "read"})")})
                .has_value());
    const Json p = st::prefs(db, "py");
    CHECK_EQ(p["app"]["agents"].str(), "write");
    CHECK_EQ(p["app"]["chats"].str(), "off");          // defaults fill the rest
    CHECK_EQ(p["mcp"]["agents"].str(), "read");        // DEFAULT_MCP
    CHECK(p["mcp_destructive"].truthy());
    // garbage in the row reads as the defaults (Python: json.loads failure -> {})
    REQUIRE(db.execute("UPDATE selftools_prefs SET app='{not json' WHERE user_id='py'", {}).has_value());
    CHECK_EQ(st::prefs(db, "py")["app"]["agents"].str(), "off");
    // C++ writes Python's text
    const Json lv = Json::object({{"agents", "read"}});
    REQUIRE(st::save_prefs(db, "cpp", &lv, nullptr, false, 2.0).has_value());
    auto row = db.one("SELECT app, mcp, mcp_destructive FROM selftools_prefs WHERE user_id='cpp'", {});
    REQUIRE(row && *row);
    const std::string* app_ptr = (*row)->find("app")->as_text();
    const std::string app_text = app_ptr ? *app_ptr : std::string();
    CHECK(app_text.starts_with(R"({"agents": "read", "knowledge": "off")"));
    REQUIRE(st::save_limits(db, Json::object({{"per_run", 7}})).has_value());
    auto kv = db.one("SELECT v FROM kv WHERE k='selftools_limits'", {});
    REQUIRE(kv && *kv);
    const std::string* v = (*kv)->find("v")->as_text();
    REQUIRE(v != nullptr);
    CHECK_EQ(*v, R"({"per_run": 7, "per_minute": 20, "creates_per_day": 20})");
}
