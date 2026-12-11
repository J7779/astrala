// Port of the parts of tests/unit/test_auth_routes.py that need the whole server (origin and Host guards, the
// invitation pages, TOTP enrolment and removal, registration modes). Python ran them in-process with a fake clock;
// here they run against the real astrala-server in server mode with the real clock, so the clock-driven halves
// (invitation expiry) stay with the service tests (cpp/tests/feat_auth/users_ported_test.cpp).
#include <format>
#include <fstream>
#include <regex>
#include <string>

#include "astrala/crypto/totp.hpp"
#include "test.hpp"
#include "uikit.hpp"

using namespace uikit;

namespace {

constexpr std::string_view kPw = "a perfectly fine passphrase";

struct Site {
    fs::path data;
    std::uint16_t port = 0;
    std::unique_ptr<Server> srv;
    bool ok = false;
    explicit Site(std::string_view name, std::string_view auth_toml = {}) {
        data = make_data(name, Json::object(), Json());
        port = free_port();
        std::ofstream(data / "astrala.toml") << std::format("mode = \"server\"\n[server]\nhost = \"127.0.0.1\"\nport = {}\n{}", port,
                                                            auth_toml.empty() ? std::string() : "[auth]\n" + std::string(auth_toml) + "\n");
        auto env = base_env(data);
        env.push_back(std::format("ASTRALA_ADMIN_PASSWORD={}", kPw));
        std::string out;
        if (run_server_once({"--config", (data / "astrala.toml").string(), "--create-admin", "admin@example.com"}, env, out) != 0) {
            std::fputs(out.c_str(), stderr);
            return;
        }
        srv = std::make_unique<Server>(data, std::vector<std::string>{"--config", (data / "astrala.toml").string()},
                                       std::vector<std::string>{}, port);
        ok = srv->start();
    }
    std::string origin() const { return std::format("http://127.0.0.1:{}", port); }
};

Reply login(Client& c, std::string_view email, std::string_view password = kPw, Json extra = Json::object()) {
    Json body = Json::object({{"email", Json(email)}, {"password", Json(password)}});
    for (const auto& [k, v] : extra.members()) body.set(k, v);
    return c.post("/auth/login", body);
}

std::string csrf(Client& c) { return "X-CSRF-Token: " + c.get("/api/me").json()["csrf"].str() + "\r\n"; }

std::string form_token_of(const std::string& html) {
    std::smatch m;
    static const std::regex re(R"re(name="form_token" value="([^"]+)")re");
    return std::regex_search(html, m, re) ? m[1].str() : std::string();
}

std::string urlenc(std::string_view s) {
    std::string out;
    for (const char ch : s) {
        const auto c = static_cast<unsigned char>(ch);
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out.push_back(ch);
        else out += std::format("%{:02X}", c);
    }
    return out;
}

Reply form(Client& c, std::string_view path, std::initializer_list<std::pair<std::string_view, std::string_view>> fields) {
    std::string body;
    for (const auto& [k, v] : fields) body += (body.empty() ? "" : "&") + urlenc(k) + "=" + urlenc(v);
    return c.send("POST", path, body, "Content-Type: application/x-www-form-urlencoded\r\n");
}

std::string header(const Reply& r, std::string_view name) {
    const auto v = r.headers_named(name);
    return v.empty() ? std::string() : v.front();
}

bool has_session_cookie(Client& c) { return c.get("/api/me").status == 200; }

std::string user_id_of(Client& admin, std::string_view email) {
    for (const auto& u : admin.get("/api/admin/users").json()["users"].items())
        if (u["email"].str() == email) return u["id"].str();
    return {};
}

}   // namespace

TEST(test_cross_origin_requests_are_refused) {
    Site s("auth-ported-origin");
    REQUIRE(s.ok);
    Client c(s.port);
    REQUIRE(login(c, "admin@example.com").status == 200);
    const std::string h = csrf(c);
    CHECK_EQ(c.put("/api/me/settings", Json::object({{"a", Json(1)}}), h + "Origin: https://evil.test\r\n").status, 403);
    CHECK_EQ(c.put("/api/me/settings", Json::object({{"a", Json(1)}}), h + "Origin: null\r\n").status, 403);
    CHECK_EQ(c.put("/api/me/settings", Json::object({{"a", Json(1)}}), h + "Origin: " + s.origin() + "\r\n").status, 200);
    CHECK_EQ(c.get("/api/me", "Host: evil.test\r\n").status, 403);   // DNS rebinding
}

TEST(test_api_key_of_disabled_user_stops_working) {
    Site s("auth-ported-key");
    REQUIRE(s.ok);
    Client admin(s.port);
    REQUIRE(login(admin, "admin@example.com").status == 200);
    const std::string ah = csrf(admin);
    REQUIRE(admin.post("/api/admin/users", Json::object({{"email", Json("alice@example.com")}, {"password", Json(kPw)}}), ah).status / 100 == 2);
    Client alice(s.port);
    REQUIRE(login(alice, "alice@example.com").status == 200);
    const std::string key = alice.post("/api/me/keys", Json::object(), csrf(alice)).json()["key"].str();
    REQUIRE(!key.empty());
    CHECK_EQ(http(s.port, "GET", "/v1/models", {}, "Authorization: Bearer " + key + "\r\n").status, 200);
    const std::string id = user_id_of(admin, "alice@example.com");
    CHECK_EQ(admin.put("/api/admin/users/" + id, Json::object({{"disabled", Json(true)}}), ah).status, 200);
    CHECK_EQ(http(s.port, "GET", "/v1/models", {}, "Authorization: Bearer " + key + "\r\n").status, 401);
}

TEST(test_admin_created_user_gets_a_setup_link_and_reset_flow) {
    Site s("auth-ported-setup");
    REQUIRE(s.ok);
    Client admin(s.port);
    REQUIRE(login(admin, "admin@example.com").status == 200);
    const std::string h = csrf(admin);
    const Json r = admin.post("/api/admin/users", Json::object({{"email", Json("carol@example.com")}}), h).json();
    const Json carol = r["user"], setup = r["setup"];
    const std::string path = setup["path"].str();
    CHECK(carol["has_password"] == Json(false) && path.starts_with("/auth/invite/") && setup["url"].str().ends_with(path));
    Client visitor(s.port);
    const Reply page = visitor.get(path);
    CHECK(page.status == 200 && page.body.contains("Choose a new password") && page.body.contains("carol@example.com"));
    CHECK(header(page, "referrer-policy") == "same-origin" && header(page, "cache-control") == "no-store");
    const std::string token = form_token_of(page.body);
    const Reply bad = form(visitor, path, {{"password", kPw}, {"confirm", std::string(kPw) + "x"}, {"form_token", token}});
    CHECK(bad.status == 400 && bad.body.contains("do not match"));
    const Reply weak = form(visitor, path, {{"password", "short"}, {"confirm", "short"}, {"form_token", token}});
    CHECK(weak.status == 400 && weak.body.contains("at least 10"));
    CHECK_EQ(form(visitor, path, {{"password", kPw}, {"confirm", kPw}}).status, 403);   // form token
    const Reply done = form(visitor, path, {{"password", kPw}, {"confirm", kPw}, {"form_token", token}});
    CHECK(done.status == 303 && header(done, "location") == "/login?notice=password_set");
    CHECK(!has_session_cookie(visitor));   // a reset never signs in
    CHECK(visitor.get("/login?notice=password_set").body.contains("password has been set"));
    CHECK_EQ(visitor.get(path).status, 404);   // single use
    CHECK_EQ(login(visitor, "carol@example.com").status, 200);
    // admin reset: the old password and every session die immediately
    const Reply rr = admin.post("/api/admin/users/" + carol["id"].str() + "/reset-password", Json::object(), h);
    const Json link = rr.json();
    CHECK(rr.status == 200 && !link["token"].str().empty() && link["path"].str() == "/auth/invite/" + link["token"].str());
    CHECK(visitor.get("/api/me").status == 401 && login(visitor, "carol@example.com").status == 401);
    const Reply set = visitor.post(link["path"].str(), Json::object({{"password", Json("a completely new passphrase")}}));
    CHECK(set.status == 200 && set.json() == Json::object({{"ok", Json(true)}, {"next", Json("/login")}}));
    CHECK_EQ(login(visitor, "carol@example.com", "a completely new passphrase").status, 200);
}

TEST(test_open_invite_lets_invitee_choose_email_and_registration_modes) {
    Site s("auth-ported-invite");
    REQUIRE(s.ok);
    Client admin(s.port);
    REQUIRE(login(admin, "admin@example.com").status == 200);
    const Json open_inv = admin.post("/api/admin/invitations", Json::object({{"role", Json("user")}}), csrf(admin)).json();
    Client guest(s.port);
    CHECK(guest.get(open_inv["path"].str()).body.contains(R"(name="email")"));
    const Reply r = guest.post(open_inv["path"].str(),
                               Json::object({{"email", Json("chosen@example.com")}, {"name", Json("C")}, {"password", Json(kPw)}}));
    CHECK(r.status == 200 && r.json()["user"]["email"].str() == "chosen@example.com" && r.json()["user"]["email_verified"] == Json(false));
    // test_registration_modes: the default is invite only
    Client anon(s.port);
    CHECK_EQ(anon.get("/auth/register").status, 404);
    CHECK_EQ(anon.post("/auth/register", Json::object({{"email", Json("x@example.com")}, {"password", Json(kPw)}})).status, 404);
    CHECK(!anon.get("/login").body.contains("/auth/register"));
}

TEST(test_closed_registration_refuses_invitations) {
    Site s("auth-ported-closed", "registration = \"closed\"");
    REQUIRE(s.ok);
    Client admin(s.port);
    REQUIRE(login(admin, "admin@example.com").status == 200);
    const std::string h = csrf(admin);
    const Reply r = admin.post("/api/admin/invitations", Json::object({{"email", Json("x@example.com")}}), h);
    CHECK(r.status == 403 && r.json()["code"].str() == "registration_closed");
    CHECK_EQ(admin.post("/api/admin/users", Json::object({{"email", Json("x@example.com")}}), h).status, 201);
}

TEST(test_totp_enrol_and_removal) {
    Site s("auth-ported-totp");
    REQUIRE(s.ok);
    Client c(s.port);
    REQUIRE(login(c, "admin@example.com").status == 200);
    const std::string h = csrf(c);
    const Json begin = c.post("/api/me/totp", Json::object(), h).json();
    const std::string secret = begin["secret"].str();
    CHECK(begin["uri"].str().starts_with("otpauth://totp/Astrala:admin@example.com?"));
    CHECK(c.get("/api/me").json()["totp_enabled"] == Json(false));
    const auto now = [] { return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count(); };
    const std::string good = astrala::crypto::totp_code_at(secret, now()).value_or("");
    const std::string wrong = std::format("{:06d}", (std::stoi(good) + 500000) % 1000000);
    CHECK_EQ(c.post("/api/me/totp", Json::object({{"secret", Json(secret)}, {"code", Json(wrong)}, {"password", Json(kPw)}}), h).json()["code"].str(),
             std::string("invalid_totp"));
    CHECK_EQ(c.post("/api/me/totp", Json::object({{"secret", Json(secret)}, {"code", Json(good)}, {"password", Json("bad bad bad")}}), h).status, 403);
    CHECK_EQ(c.post("/api/me/totp", Json::object({{"secret", Json("short")}, {"code", Json("123456")}, {"password", Json(kPw)}}), h).status, 400);
    const Reply on = c.post("/api/me/totp", Json::object({{"secret", Json(secret)}, {"code", Json(astrala::crypto::totp_code_at(secret, now()).value_or(""))},
                                                         {"password", Json(kPw)}}), h);
    CHECK(on.json() == Json::object({{"ok", Json(true)}, {"totp_enabled", Json(true)}}));
    CHECK(c.get("/api/me").json()["totp_enabled"] == Json(true));
    CHECK_EQ(c.post("/api/me/totp", Json::object(), h).status, 409);
    Client phone(s.port);
    const Reply need = login(phone, "admin@example.com");
    CHECK(need.status == 401 && need.json()["totp_required"] == Json(true));
    // removing it needs the password
    CHECK_EQ(c.send("DELETE", "/api/me/totp", Json::object({{"password", Json("wrong wrong wrong")}}).dump(), h + "Content-Type: application/json\r\n").status, 403);
    const Reply off = c.send("DELETE", "/api/me/totp", Json::object({{"password", Json(kPw)}}).dump(), h + "Content-Type: application/json\r\n");
    CHECK(off.json() == Json::object({{"ok", Json(true)}, {"totp_enabled", Json(false)}}));
    Client later(s.port);
    CHECK_EQ(login(later, "admin@example.com").status, 200);
}

TEST(test_totp_can_be_switched_off_globally) {
    Site s("auth-ported-nototp", "totp = false");
    REQUIRE(s.ok);
    Client c(s.port);
    REQUIRE(login(c, "admin@example.com").status == 200);
    CHECK_EQ(c.post("/api/me/totp", Json::object(), csrf(c)).status, 404);
}
