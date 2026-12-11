// Port of tests/unit/test_access_policy.py test_required_role. Python asked access.required_role(method, path) of the
// full route table (core plus every feature package). The C++ table is assembled only inside the server, so each row
// is checked by behaviour against the real server in server mode: the guard answers "Sign in first." (401) to an
// anonymous request on a non-public route and "Your account is not allowed to do this." (403) to a signed-in account
// whose role ranks too low. Rows needing admin are checked by a builder being refused (no request is sent as admin,
// so nothing an admin route would do, such as a hub download, ever runs).
#include <format>
#include <fstream>
#include <string>

#include "test.hpp"
#include "uikit.hpp"

using namespace uikit;

namespace {

constexpr std::string_view kPassword = "access-ported-pass-123456";

struct Row {
    const char* method;
    const char* path;
    const char* need;
};

constexpr Row kRows[] = {
    {"GET", "/healthz", "public"}, {"GET", "/readyz", "public"}, {"GET", "/static/js/app.js", "public"},
    {"POST", "/auth/login", "public"}, {"GET", "/login", "public"}, {"POST", "/v1/chat/completions", "public"},
    {"GET", "/v1/models", "public"}, {"GET", "/a/xyz", "public"}, {"POST", "/api/pub/xyz/chat", "public"},
    {"GET", "/", "user"}, {"GET", "/api/me", "user"}, {"POST", "/api/me/keys", "user"}, {"GET", "/api/status", "user"},
    {"POST", "/api/chat", "user"}, {"POST", "/api/stop", "user"}, {"POST", "/api/permission", "user"},
    {"GET", "/api/chats/abc", "user"}, {"PUT", "/api/chats/abc/context", "user"}, {"GET", "/api/sessions/x/export", "user"},
    {"PUT", "/api/settings", "user"}, {"GET", "/api/agents", "user"}, {"GET", "/api/agents/abc", "user"},
    {"GET", "/api/analytics", "user"}, {"GET", "/api/export/metrics", "user"}, {"POST", "/api/data/clear", "user"},
    {"POST", "/api/models/load", "user"},
    {"POST", "/api/agents", "builder"}, {"PUT", "/api/agents/abc", "builder"}, {"DELETE", "/api/agents/abc", "builder"},
    {"GET", "/api/agents/abc/export", "builder"}, {"POST", "/api/agents/import", "builder"},
    {"POST", "/api/kb/abc/query", "builder"}, {"GET", "/api/kb/abc", "builder"}, {"GET", "/api/embeddings", "builder"},
    {"POST", "/api/topics/match", "builder"},
    {"GET", "/api/admin/users", "admin"}, {"POST", "/api/models/unload", "admin"}, {"POST", "/api/models/delete", "admin"},
    {"PUT", "/api/presets", "admin"}, {"GET", "/api/files", "admin"}, {"POST", "/api/mcp", "admin"},
    {"POST", "/api/tools/test", "admin"}, {"POST", "/api/hub/download", "admin"}, {"PUT", "/api/subagents", "admin"},
    {"POST", "/api/checkpoints/1/undo", "admin"}, {"GET", "/api/providers", "admin"},
    // unknown or new routes: admin (fail closed), also for odd methods on known paths
    {"GET", "/api/brand-new", "admin"}, {"DELETE", "/api/status", "admin"}, {"PUT", "/api/models/load", "admin"},
    {"POST", "/api/tools", "admin"}, {"GET", "/api/chatsx", "admin"}, {"GET", "/something", "admin"},
};

int rank(std::string_view need) { return need == "public" ? 0 : need == "user" ? 1 : need == "builder" ? 2 : 3; }

bool sign_in_refusal(const Reply& r) { return r.status == 401 && r.body.contains("Sign in first."); }
bool role_refusal(const Reply& r) { return r.status == 403 && r.body.contains("not allowed to do this"); }

}   // namespace

TEST(test_required_role) {
    const auto data = make_data("access-ported", Json::object(), Json());
    const std::uint16_t port = free_port();
    const auto toml = data / "astrala.toml";
    std::ofstream(toml) << std::format("mode = \"server\"\n[server]\nhost = \"127.0.0.1\"\nport = {}\n", port);
    auto env = base_env(data);
    env.push_back(std::format("ASTRALA_ADMIN_PASSWORD={}", kPassword));
    std::string out;
    REQUIRE(run_server_once({"--config", toml.string(), "--create-admin", "admin@example.com"}, env, out) == 0);
    Server srv(data, {"--config", toml.string()}, {}, port);
    REQUIRE(srv.start());
    Client admin(srv.port());
    REQUIRE(admin.post("/auth/login", Json::object({{"email", "admin@example.com"}, {"password", kPassword}})).status == 200);
    const std::string admin_csrf = admin.get("/api/me").json()["csrf"].str();
    for (const char* role : {"user", "builder"}) {
        const Reply r = admin.post("/api/admin/users",
                                   Json::object({{"email", std::format("{}@example.com", role)}, {"password", kPassword}, {"role", role}}),
                                   "X-CSRF-Token: " + admin_csrf + "\r\n");
        REQUIRE(r.status == 200 || r.status == 201);
    }
    Client user(srv.port()), builder(srv.port());
    REQUIRE(user.post("/auth/login", Json::object({{"email", "user@example.com"}, {"password", kPassword}})).status == 200);
    REQUIRE(builder.post("/auth/login", Json::object({{"email", "builder@example.com"}, {"password", kPassword}})).status == 200);
    const std::string user_hdr = "Accept: application/json\r\nX-CSRF-Token: " + user.get("/api/me").json()["csrf"].str() + "\r\n";
    const std::string builder_hdr = "Accept: application/json\r\nX-CSRF-Token: " + builder.get("/api/me").json()["csrf"].str() + "\r\n";
    const std::string body_for = "{}";
    for (const Row& row : kRows) {
        const int need = rank(row.need);
        const std::string body = std::string_view(row.method) == "GET" ? std::string() : body_for;
        const Reply anon = http(srv.port(), row.method, row.path, body, "Accept: application/json\r\nContent-Type: application/json\r\n");
        const bool anon_ok = need == 0 ? !sign_in_refusal(anon) : sign_in_refusal(anon);
        if (need >= 1 && std::string_view(row.path) != "/api/data/clear") {
            const Reply u = user.send(row.method, row.path, body, user_hdr + "Content-Type: application/json\r\n");
            const bool ok = need == 1 ? !role_refusal(u) && !sign_in_refusal(u) : role_refusal(u);
            if (!ok) std::fputs(std::format("  {} {} as user: {} {}\n", row.method, row.path, u.status, u.body.substr(0, 120)).c_str(), stderr);
            CHECK(ok);
        }
        if (need >= 2) {
            const Reply b = builder.send(row.method, row.path, body, builder_hdr + "Content-Type: application/json\r\n");
            const bool ok = need == 2 ? !role_refusal(b) && !sign_in_refusal(b) : role_refusal(b);
            if (!ok) std::fputs(std::format("  {} {} as builder: {} {}\n", row.method, row.path, b.status, b.body.substr(0, 120)).c_str(), stderr);
            CHECK(ok);
        }
        if (!anon_ok) std::fputs(std::format("  {} {} anonymous: {} {}\n", row.method, row.path, anon.status, anon.body.substr(0, 120)).c_str(), stderr);
        CHECK(anon_ok);
    }
    // POST /api/data/clear (user) last: it clears the signing-in account's data
    const Reply clear = user.send("POST", "/api/data/clear", "{}", user_hdr + "Content-Type: application/json\r\n");
    CHECK(!role_refusal(clear) && !sign_in_refusal(clear));
}
