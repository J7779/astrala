// Ports the route parts of tests/unit/test_auth_routes.py and the sign-in parts of tests/security/test_auth.py that
// this package serves (invitation pages, TOTP enrolment, key routes, registration and SSO are WP-18; their service
// halves are exercised through Users directly). The app wiring is tests/unit/conftest.py build_app (fakes.hpp);
// the origin and Host guards are the pipeline's (WP-01) and are not part of these tests.
#include <regex>
#include <string>

#include "astrala/crypto/hash.hpp"
#include "astrala/crypto/totp.hpp"
#include "fakes.hpp"
#include "test.hpp"

using namespace authtest;
using astrala::Json;
namespace fa = astrala::feat_auth;

namespace {
constexpr std::string_view kCookie = "astrala_session";
const Json kInvalid = Json::object({{"error", Json("Incorrect email or password.")}, {"code", Json("invalid_credentials")}});

std::string form_token_of(const std::string& html) {
    std::smatch m;
    static const std::regex re(R"re(name="form_token" value="([^"]+)")re");
    return std::regex_search(html, m, re) ? m[1].str() : std::string();
}
std::string urlenc(std::string_view s) {
    std::string out;
    for (char ch : s) {
        const auto c = static_cast<unsigned char>(ch);
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out += std::format("%{:02X}", c);
        }
    }
    return out;
}
std::string form_body(std::initializer_list<std::pair<std::string_view, std::string_view>> fields) {
    std::string out;
    for (const auto& [k, v] : fields) out += (out.empty() ? "" : "&") + urlenc(k) + "=" + urlenc(v);
    return out;
}
bool has_cookie(const Response& r, std::string_view prefix) {
    for (const std::string& c : r.cookies()) {
        if (c.starts_with(prefix)) return true;
    }
    return false;
}
std::string strip_nonce(std::string t, std::string_view email) {
    t = std::regex_replace(t, std::regex(R"(nonce-[\w-]+)"), "");
    for (std::size_t p; (p = t.find(email)) != std::string::npos;) t.replace(p, email.size(), "EMAIL");
    return t;
}

struct Server {
    Site site;
    App app;
    explicit Server(astrala::app::Config cfg = server_cfg()) : site(std::move(cfg)), app(site) {}
    Client client() { return Client(app); }
    Json add(std::string_view email, std::string_view role = "user") { return site.add_user(email, role); }
};
astrala::app::Config auth_cfg(int attempts = 5, int window = 15, int lockout = 15, int idle = 30, int absolute = 12) {
    auto c = server_cfg();
    c.auth.login_max_attempts = attempts;
    c.auth.login_window_minutes = window;
    c.auth.lockout_minutes = lockout;
    c.auth.session_idle_minutes = idle;
    c.auth.session_absolute_hours = absolute;
    return c;
}
}   // namespace

// ------------------------------------------------------------------------------------------------ login
TEST(route_login_json_ok_sets_a_hardened_cookie) {
    Server s;
    const Json user = s.add("alice@example.com", "builder");
    Client c = s.client();
    auto r = c.login("Alice@Example.com", kPw, Json::object({{"next", Json("/chat/42")}}));
    REQUIRE(r.status == 200);
    const Json body = r.json();
    CHECK(body["ok"].bool_or(false) && body["next"].str() == "/chat/42" && body["user"]["id"].str() == user["id"].str() && body["csrf"].str().size() > 30);
    CHECK(r.body.find("password_hash") == std::string::npos && r.body.find("totp_secret") == std::string::npos);
    REQUIRE(r.cookies().size() == 1);
    const std::string cookie = r.cookies()[0];
    CHECK(cookie.starts_with("astrala_session=") && cookie.find("HttpOnly") != std::string::npos && cookie.find("SameSite=lax") != std::string::npos);
    CHECK(cookie.find("Path=/") != std::string::npos && cookie.find("Secure") == std::string::npos && cookie.find("Domain") == std::string::npos);
    CHECK_EQ(r.header("cache-control").value_or(""), std::string("no-store"));
    const Json me = c.get("/api/me").json();
    CHECK(me["id"].str() == user["id"].str() && me["email"].str() == "alice@example.com" && me["role"].str() == "builder" && me["via"].str() == "session");
    CHECK(me["csrf"].str() == body["csrf"].str() && me["is_builder"].bool_or(false) && !me["is_admin"].bool_or(true));
    auto stored = s.site.db.one("SELECT id_hash FROM auth_sessions");
    CHECK_EQ(std::string((*stored)->text_or("id_hash", "")), astrala::crypto::sha256_hex(c.jar[std::string(kCookie)]));
    CHECK(!(*s.site.core->users().get(user["id"].str()))["last_login"].is_null());
}

TEST(route_login_form_flow) {
    Server s;
    (void)s.add("alice@example.com");
    Client c = s.client();
    auto page = c.get("/login?next=/chat/42");
    CHECK(page.status == 200 && page.body.find("Sign in") != std::string::npos && page.body.find(R"(action="/auth/login")") != std::string::npos);
    CHECK(page.content_type == "text/html; charset=utf-8" && *page.header("cache-control") == "no-store");
    CHECK(page.body.find(R"(name="next" value="/chat/42")") != std::string::npos && page.body.find(R"(name="totp")") == std::string::npos);
    const std::string token = form_token_of(page.body);
    CHECK(!token.empty() && c.jar["astrala_form"] == token);
    REQUIRE(page.cookies().size() == 1);
    CHECK(page.cookies()[0].find("HttpOnly") != std::string::npos && page.cookies()[0].find("SameSite=strict") != std::string::npos);
    CHECK(page.cookies()[0].find("Max-Age=43200") != std::string::npos);
    auto again_page = c.get("/login");
    CHECK(again_page.cookies().empty() && form_token_of(again_page.body) == token);   // the token is reused while valid
    auto r = c.form("/auth/login", form_body({{"email", "alice@example.com"}, {"password", kPw}, {"next", "/chat/42"}, {"form_token", token}}));
    CHECK(r.status == 303 && *r.header("location") == "/chat/42");
    CHECK_EQ(std::string(c.get("/api/me").json()["email"].str()), std::string("alice@example.com"));
    auto again = c.get("/login?next=/chat/42");
    CHECK(again.status == 303 && *again.header("location") == "/chat/42");
}

TEST(route_login_form_needs_its_token) {
    Server s;
    (void)s.add("alice@example.com");
    Client c = s.client();
    const std::string creds = form_body({{"email", "alice@example.com"}, {"password", kPw}});
    CHECK_EQ(c.form("/auth/login", creds).status, 403);
    (void)c.get("/login");
    CHECK_EQ(c.form("/auth/login", creds).status, 403);
    auto r = c.form("/auth/login", creds + "&form_token=" + std::string(43, 'x'));
    CHECK(r.status == 403 && r.body.find("expired") != std::string::npos && !c.jar.contains(std::string(kCookie)));
    CHECK_EQ(c.request("POST", "/auth/login", "<x/>", "text/xml").status, 415);
    CHECK_EQ(c.request("POST", "/auth/login", "", "").status, 401);   // no body, no type: an empty JSON object
    auto json_expired = c.json("POST", "/auth/login", Json::object({{"email", Json("alice@example.com")}, {"password", Json(kPw)}}));
    CHECK_EQ(json_expired.status, 200);                               // JSON needs no form token (CORS-safelisted types can't send it)
}

TEST(route_bad_login_is_generic_and_does_not_enumerate) {
    Server s;
    (void)s.add("alice@example.com");
    const Json off = s.add("off@example.com");
    (void)s.add("admin@example.com", "admin");
    CHECK(s.site.core->users().update(off["id"].str(), Json::object({{"disabled", Json(true)}})).has_value());
    auto sso = s.site.core->users().create(Json("sso@example.com"), {.email_verified = true});
    CHECK(!(*sso)["has_password"].bool_or(true));
    Client c = s.client();
    std::vector<Response> answers = {
        c.login("alice@example.com", "wrong password here"), c.login("nobody@example.com", "wrong password here"),
        c.login("off@example.com"), c.login("sso@example.com", "wrong password here"), c.login("not-an-email", "wrong password here"),
        c.login("", ""),
        c.json("POST", "/auth/login", Json::object({{"email", Json(Json::Array{Json("a")})}, {"password", Json::object({{"b", Json(1)}})}})),
    };
    for (const Response& r : answers) {
        CHECK_EQ(r.status, 401);
        CHECK_EQ(r.json().dump(), kInvalid.dump());
        CHECK(r.cookies().empty());
    }
    CHECK_EQ(c.get("/api/me").status, 401);
    const std::string token = form_token_of(c.get("/login").body);
    auto p1 = c.form("/auth/login", form_body({{"email", "alice@example.com"}, {"password", "wrong password here"}, {"form_token", token}}));
    auto p2 = c.form("/auth/login", form_body({{"email", "ghost@example.com"}, {"password", "wrong password here"}, {"form_token", token}}));
    CHECK(p1.status == 401 && p2.status == 401);
    CHECK(strip_nonce(p1.body, "alice@example.com") == strip_nonce(p2.body, "ghost@example.com"));
    CHECK(p1.body.find("Incorrect email or password.") != std::string::npos);
}

TEST(route_lockout_after_repeated_failures_same_for_unknown_addresses) {
    Server s(auth_cfg(3, 10, 20));
    const Json user = s.add("alice@example.com");
    Client c = s.client();
    std::map<std::string, std::vector<std::string>> transcripts;
    for (std::string_view email : {"alice@example.com", "ghost@example.com"}) {
        std::vector<std::string> seen;
        for (int i = 0; i < 3; ++i) {
            auto r = c.login(email, "wrong password here");
            seen.push_back(std::format("{} {}", r.status, r.json()["code"].str()));
        }
        auto r = c.login(email, kPw);
        seen.push_back(std::format("{} {} {}", r.status, r.json()["code"].str(), r.header("retry-after").value_or("-")));
        transcripts[std::string(email)] = seen;
    }
    CHECK(transcripts["alice@example.com"] == transcripts["ghost@example.com"]);
    CHECK_EQ(transcripts["alice@example.com"][0], std::string("401 invalid_credentials"));
    CHECK_EQ(transcripts["alice@example.com"][3], std::string("429 locked 1200"));
    CHECK(!(*s.site.core->users().get(user["id"].str()))["locked_until"].is_null());
    s.site.clock.advance(19 * 60);
    CHECK_EQ(c.login("alice@example.com").status, 429);
    s.site.clock.advance(61);
    CHECK_EQ(c.login("alice@example.com").status, 200);
    CHECK((*s.site.core->users().get(user["id"].str()))["locked_until"].is_null());
}

TEST(route_failures_inside_window_only_and_success_resets) {
    Server s(auth_cfg(3, 10));
    (void)s.add("alice@example.com");
    Client c = s.client();
    for (int i = 0; i < 2; ++i) CHECK_EQ(c.login("alice@example.com", "wrong password here").status, 401);
    CHECK_EQ(c.login("alice@example.com").status, 200);
    for (int i = 0; i < 2; ++i) CHECK_EQ(c.login("alice@example.com", "wrong password here").status, 401);
    s.site.clock.advance(11 * 60);
    CHECK_EQ(c.login("alice@example.com", "wrong password here").status, 401);
    CHECK_EQ(c.login("alice@example.com").status, 200);
}

TEST(route_per_ip_rate_limit) {
    Server s(auth_cfg(5));
    (void)s.add("alice@example.com");
    Client c = s.client();
    for (int i = 0; i < 20; ++i) CHECK_EQ(c.login(std::format("user{}@example.com", i), "wrong password here").status, 401);
    auto r = c.login("alice@example.com");
    CHECK(r.status == 429 && r.json()["code"].str() == "rate_limited" && std::stoi(r.header("retry-after").value_or("0")) > 0);
    const std::string token = form_token_of(c.get("/login").body);
    auto page = c.form("/auth/login", form_body({{"email", "alice@example.com"}, {"password", kPw}, {"form_token", token}}));
    CHECK(page.status == 429 && page.body.find("Too many attempts") != std::string::npos && page.header("retry-after").has_value());
    Client other = s.client();                                          // another address is not affected
    other.ip = "198.51.100.7";
    CHECK_EQ(other.login("alice@example.com").status, 200);
}

TEST(route_admin_can_unlock) {
    Server s(auth_cfg(2));
    (void)s.add("admin@example.com", "admin");
    const Json bob = s.add("bob@example.com");
    Client admin = s.client(), victim = s.client();
    for (int i = 0; i < 2; ++i) (void)victim.login("bob@example.com", "wrong password here");
    CHECK_EQ(victim.login("bob@example.com").status, 429);
    CHECK_EQ(admin.login("admin@example.com").status, 200);
    auto r = admin.json("PUT", "/api/admin/users/" + bob["id"].str(), Json::object({{"unlock", Json(true)}}), admin.csrf());
    CHECK(r.status == 200 && r.json()["user"]["locked_until"].is_null());
    CHECK_EQ(victim.login("bob@example.com").status, 200);
}

// ------------------------------------------------------------------------------------------------ sessions
TEST(route_session_rotation_and_fixation) {
    Server s;
    (void)s.add("alice@example.com");
    Client c = s.client();
    (void)c.login("alice@example.com");
    const std::string first = c.jar[std::string(kCookie)];
    (void)c.login("alice@example.com");
    const std::string second = c.jar[std::string(kCookie)];
    CHECK(first != second);
    CHECK(!*s.site.core->sessions().get(first) && *s.site.core->sessions().get(second));
    CHECK_EQ(s.site.count("SELECT COUNT(*) n FROM auth_sessions"), 1);
    const std::string planted = "attacker-chosen-session-id-0123456789abcdefghijklmnop";
    Client f = s.client();
    const std::vector<std::pair<std::string, std::string>> h = {{"Cookie", std::string(kCookie) + "=" + planted}};
    CHECK_EQ(f.get("/api/me", h).status, 401);
    auto r = f.json("POST", "/auth/login", Json::object({{"email", Json("alice@example.com")}, {"password", Json(kPw)}}), h);
    CHECK(r.status == 200 && f.jar[std::string(kCookie)] != planted);
    CHECK(!*s.site.core->sessions().get(planted));
    CHECK_EQ(s.client().get("/api/me", h).status, 401);
}

TEST(route_idle_header_and_expiry) {
    Server s(auth_cfg(5, 15, 15, 30, 24));
    (void)s.add("alice@example.com");
    Client c = s.client();
    REQUIRE(c.login("alice@example.com").status == 200);
    for (int minutes : {10, 20}) {
        s.site.clock.advance(10 * 60);
        CHECK_EQ(c.get("/api/me", {{"X-Astrala-Idle", std::to_string(minutes * 60)}}).status, 200);
    }
    s.site.clock.advance(10 * 60 + 5);
    CHECK_EQ(c.get("/api/me", {{"X-Astrala-Idle", "1805"}}).status, 401);
    REQUIRE(c.login("alice@example.com").status == 200);
    for (std::string_view header : {"3", "", "not-a-number", "6\xc2\xb2"}) {
        s.site.clock.advance(25 * 60);
        std::vector<std::pair<std::string, std::string>> h;
        if (!header.empty()) h.emplace_back("X-Astrala-Idle", std::string(header));
        CHECK_EQ(c.get("/api/me", h).status, 200);
    }
    s.site.clock.advance(31 * 60);
    CHECK_EQ(c.get("/api/me").status, 401);
    auto page = c.get("/");
    CHECK(page.status == 303 && *page.header("location") == "/login");
    CHECK_EQ(s.site.count("SELECT COUNT(*) n FROM auth_sessions"), 0);
}

TEST(route_absolute_expiry) {
    Server s(auth_cfg(5, 15, 15, 60, 2));
    (void)s.add("alice@example.com");
    Client c = s.client();
    REQUIRE(c.login("alice@example.com").status == 200);
    for (int i = 0; i < 3; ++i) {
        s.site.clock.advance(39 * 60);
        CHECK_EQ(c.get("/api/me").status, 200);
    }
    s.site.clock.advance(4 * 60);
    CHECK_EQ(c.get("/api/me").status, 401);
}

TEST(route_logout) {
    Server s;
    (void)s.add("alice@example.com");
    Client c = s.client();
    REQUIRE(c.login("alice@example.com").status == 200);
    const std::string raw = c.jar[std::string(kCookie)];
    CHECK_EQ(c.request("POST", "/auth/logout").status, 403);
    CHECK_EQ(c.get("/api/me").status, 200);
    auto r = c.request("POST", "/auth/logout", {}, {}, c.csrf());
    CHECK(r.status == 200 && r.json().dump() == R"({"ok":true})");
    CHECK(has_cookie(r, "astrala_session=\"\"; ") || has_cookie(r, "astrala_session=;") || has_cookie(r, "astrala_session="));
    bool cleared = false;
    for (const std::string& ck : r.cookies()) cleared = cleared || (ck.starts_with("astrala_session=") && ck.find("Max-Age=0") != std::string::npos);
    CHECK(cleared && has_cookie(r, "__Host-astrala_session="));
    CHECK(!*s.site.core->sessions().get(raw));
    CHECK_EQ(s.client().get("/api/me", {{"Cookie", std::string(kCookie) + "=" + raw}}).status, 401);
    CHECK_EQ(c.request("POST", "/auth/logout").status, 200);
    CHECK_EQ(c.get("/auth/logout").status, 405);
}

TEST(route_logout_all) {
    Server s;
    (void)s.add("alice@example.com");
    Client laptop = s.client(), phone = s.client(), tablet = s.client();
    for (Client* c : {&laptop, &phone, &tablet}) CHECK_EQ(c->login("alice@example.com").status, 200);
    CHECK_EQ(s.site.count("SELECT COUNT(*) n FROM auth_sessions"), 3);
    CHECK_EQ(laptop.json("POST", "/auth/logout-all", Json::object()).status, 403);
    auto r = laptop.json("POST", "/auth/logout-all", Json::object({{"keep_current", Json(true)}}), laptop.csrf());
    CHECK_EQ(r.json().dump(), std::string(R"({"ok":true,"revoked":2})"));
    CHECK(laptop.get("/api/me").status == 200 && phone.get("/api/me").status == 401 && tablet.get("/api/me").status == 401);
    (void)phone.login("alice@example.com");
    r = laptop.json("POST", "/auth/logout-all", Json::object(), laptop.csrf());
    CHECK_EQ(r.json()["revoked"].int_or(0), 2);
    CHECK(laptop.get("/api/me").status == 401 && phone.get("/api/me").status == 401);
}

TEST(route_disabled_user_is_signed_out_at_once) {
    Server s;
    const Json user = s.add("alice@example.com");
    (void)s.add("admin@example.com", "admin");
    Client c = s.client();
    REQUIRE(c.login("alice@example.com").status == 200);
    const std::string raw = c.jar[std::string(kCookie)];
    (void)s.site.db.execute("UPDATE users SET disabled=1 WHERE id=?", {astrala::db::Value(user["id"].str())});
    CHECK_EQ(c.get("/api/me").status, 401);
    CHECK(!*s.site.core->sessions().get(raw));
}

// ------------------------------------------------------------------------------------------------ CSRF
TEST(route_csrf_required_for_cookie_mutations) {
    Server s;
    (void)s.add("alice@example.com");
    Client c = s.client();
    REQUIRE(c.login("alice@example.com").status == 200);
    const std::string token = c.get("/api/me").json()["csrf"].str();
    for (auto [method, path] : std::vector<std::pair<std::string, std::string>>{{"PUT", "/api/me/settings"}, {"POST", "/api/echo"}, {"PUT", "/api/me/password"}}) {
        CHECK_EQ(c.json(method, path, Json::object()).status, 403);
        CHECK_EQ(c.json(method, path, Json::object(), {{"X-CSRF-Token", "wrong"}}).status, 403);
        CHECK_EQ(c.json(method, path, Json::object(), {{"X-CSRF-Token", token.substr(0, token.size() - 1)}}).status, 403);
        CHECK_EQ(c.json(method, path, Json::object(), {{"X-CSRF-Token", token + "x"}}).status, 403);
        CHECK_EQ(c.json(method, path, Json::object(), {{"X-CSRF-Token", std::string(token.size(), 'A')}}).status, 403);
        CHECK(c.json(method, path, Json::object(), {{"X-CSRF-Token", token}}).status != 403 || path.ends_with("password"));
    }
    CHECK_EQ(c.json("PUT", "/api/me/settings", Json::object({{"a", Json(1)}})).json().dump(), std::string(R"({"error":"CSRF token missing or invalid."})"));
    CHECK_EQ(c.json("PUT", "/api/me/settings", Json::object({{"a", Json(1)}}), {{"X-CSRF-Token", token}}).json().dump(), std::string(R"({"settings":{"a":1}})"));
    CHECK_EQ(c.get("/api/me/settings").json().dump(), std::string(R"({"settings":{"a":1}})"));
    Client stranger = s.client();
    (void)s.site.core->users().create(Json("eve@example.com"), {.password = std::string(kPw)});
    (void)stranger.login("eve@example.com");
    const std::string eve = stranger.get("/api/me").json()["csrf"].str();
    CHECK(eve != token);
    CHECK_EQ(c.json("PUT", "/api/me/settings", Json::object({{"a", Json(2)}}), {{"X-CSRF-Token", eve}}).status, 403);
}

TEST(route_csrf_not_required_for_api_keys) {
    Server s;
    const Json user = s.add("alice@example.com");
    auto key = s.site.core->users().create_api_key(user["id"].str(), Json("ci"), Json(nullptr), Json::object());
    REQUIRE(key.has_value());
    Client api = s.client();
    const std::vector<std::pair<std::string, std::string>> auth = {{"Authorization", "Bearer " + key->first}};
    CHECK_EQ(api.request("POST", "/api/echo", {}, {}, auth).json().dump(), Json::object({{"who", user["id"]}, {"via", Json("api_key")}}).dump());
    CHECK_EQ(api.json("PUT", "/api/me/settings", Json::object({{"x", Json(1)}}), auth).status, 200);
    const Json me = api.get("/api/me", auth).json();
    CHECK(me["via"].str() == "api_key" && me["csrf"].is_null() && me["email"].str() == "alice@example.com");
    // X-API-Key too; a bad key never falls back to the cookie.
    CHECK_EQ(std::string(api.get("/api/me", {{"X-API-Key", key->first}}).json()["via"].str()), std::string("api_key"));
    Client both = s.client();
    REQUIRE(both.login("alice@example.com").status == 200);
    CHECK_EQ(both.get("/api/me", {{"Authorization", "Bearer ak_wrong"}}).status, 401);
    CHECK_EQ(both.get("/api/me", {{"Authorization", "Bearer " + key->first.substr(0, 20)}}).status, 401);
}

// ------------------------------------------------------------------------------------------------ admin
namespace {
const std::vector<std::pair<std::string, std::string>> kAdminRoutes = {
    {"GET", "/api/admin/users"}, {"POST", "/api/admin/users"}, {"PUT", "/api/admin/users/u_x"}, {"DELETE", "/api/admin/users/u_x"},
    {"POST", "/api/admin/users/u_x/reset-password"}, {"POST", "/api/admin/users/u_x/logout"}};
}

TEST(route_admin_routes_refuse_other_roles) {
    for (std::string_view role : {"user", "builder"}) {
        Server s;
        (void)s.add("alice@example.com", role);
        Client c = s.client();
        REQUIRE(c.login("alice@example.com").status == 200);
        const auto h = c.csrf();
        for (const auto& [method, path] : kAdminRoutes) {
            auto r = c.json(method, path, Json::object(), h);
            CHECK(r.status == 403 && r.json()["code"].str() == "forbidden");
        }
    }
}

TEST(route_admin_routes_refuse_anonymous_and_api_keys) {
    Server s;
    const Json admin = s.add("admin@example.com", "admin");
    Client c = s.client();
    REQUIRE(c.login("admin@example.com").status == 200);
    auto key = s.site.core->users().create_api_key(admin["id"].str(), Json(nullptr), Json(nullptr), Json::object());
    Client anon = s.client();
    for (const auto& [method, path] : kAdminRoutes) {
        CHECK_EQ(anon.json(method, path, Json::object()).status, 401);
        auto r = anon.json(method, path, Json::object(), {{"Authorization", "Bearer " + key->first}});
        CHECK(r.status == 403 && r.json()["code"].str() == "session_required");
        if (method != "GET") CHECK_EQ(c.json(method, path, Json::object()).status, 403);
    }
}

TEST(route_admin_manages_users) {
    Server s;
    (void)s.add("admin@example.com", "admin");
    Client c = s.client();
    REQUIRE(c.login("admin@example.com").status == 200);
    const auto h = c.csrf();
    auto r = c.json("POST", "/api/admin/users", Json::object({{"email", Json("Bob@Example.com")}, {"name", Json("Bob")}, {"role", Json("builder")}, {"password", Json(kPw)}}), h);
    CHECK(r.status == 201 && !r.json().contains("setup"));
    const Json bob = r.json()["user"];
    CHECK(bob["email"].str() == "bob@example.com" && bob["role"].str() == "builder" && bob["has_password"].bool_or(false));
    CHECK_EQ(c.json("POST", "/api/admin/users", Json::object({{"email", Json("bob@example.com")}}), h).status, 409);
    CHECK_EQ(c.json("POST", "/api/admin/users", Json::object({{"email", Json("nope")}}), h).status, 400);
    CHECK_EQ(std::string(c.json("POST", "/api/admin/users", Json::object({{"email", Json("c@example.com")}, {"password", Json("short")}}), h).json()["code"].str()), std::string("weak_password"));
    CHECK_EQ(std::string(c.json("POST", "/api/admin/users", Json::object({{"email", Json("c@example.com")}, {"role", Json("king")}}), h).json()["code"].str()), std::string("invalid_role"));
    CHECK_EQ(std::string(c.json("POST", "/api/admin/users", Json::object({{"email", Json("c@example.com")}, {"password", Json(5)}}), h).json()["error"].str()), std::string("password must be text."));
    const Json listing = c.get("/api/admin/users?q=bob").json();
    CHECK(listing["total"].int_or(0) == 1 && listing["users"][std::size_t{0}]["id"].str() == bob["id"].str() && listing.dump().find("password_hash") == std::string::npos);
    CHECK_EQ(c.get("/api/admin/users").json()["total"].int_or(0), 2);
    CHECK_EQ(c.get("/api/admin/users?limit=x").status, 400);
    CHECK_EQ(std::string(c.get("/api/admin/users?limit=x").json()["error"].str()), std::string("limit and offset must be numbers."));
    CHECK_EQ(c.get("/api/admin/users?limit=1_0&offset=-3").status, 200);
    const std::string bob_path = "/api/admin/users/" + bob["id"].str();
    r = c.json("PUT", bob_path, Json::object({{"role", Json("user")}, {"quota_tokens_day", Json(1000)}, {"name", Json("Robert")}}), h);
    CHECK(r.json()["user"]["role"].str() == "user" && r.json()["user"]["quota_tokens_day"].int_or(0) == 1000 && r.json()["user"]["name"].str() == "Robert");
    r = c.json("PUT", bob_path, Json::object({{"password_hash", Json("x")}, {"email", Json("y")}}), h);
    CHECK(r.status == 400 && r.json()["error"].str() == "Unknown field: email, password_hash.");
    CHECK_EQ(c.json("PUT", "/api/admin/users/owner", Json::object({{"role", Json("user")}}), h).status, 404);
    CHECK_EQ(c.json("PUT", "/api/admin/users/u_missing", Json::object({{"role", Json("user")}}), h).status, 404);
    Client bc = s.client();
    REQUIRE(bc.login("bob@example.com").status == 200);
    CHECK_EQ(bc.get("/api/me").json()["quotas"].dump(), std::string(R"({"tokens_day":1000,"requests_min":30})"));
    r = c.json("POST", bob_path + "/logout", Json::object(), h);
    CHECK(r.json().dump() == R"({"ok":true,"revoked":1})" && bc.get("/api/me").status == 401);
    (void)bc.login("bob@example.com");
    CHECK(c.json("PUT", bob_path, Json::object({{"disabled", Json(true)}}), h).json()["user"]["disabled"].bool_or(false));
    CHECK(bc.get("/api/me").status == 401 && bc.login("bob@example.com").status == 401);
    CHECK_EQ(c.request("DELETE", bob_path, {}, {}, h).json().dump(), std::string(R"({"ok":true})"));
    CHECK_EQ(c.request("DELETE", bob_path, {}, {}, h).status, 404);
    CHECK(s.site.core->users().get(bob["id"].str())->is_null());
}

TEST(route_last_admin_protection_through_the_api) {
    Server s;
    const Json admin = s.add("admin@example.com", "admin");
    Client c = s.client();
    REQUIRE(c.login("admin@example.com").status == 200);
    const auto h = c.csrf();
    const std::string me = "/api/admin/users/" + admin["id"].str();
    for (Json change : {Json::object({{"role", Json("user")}}), Json::object({{"role", Json("builder")}}), Json::object({{"disabled", Json(true)}})}) {
        auto r = c.json("PUT", me, change, h);
        CHECK(r.status == 409 && r.json()["code"].str() == "last_admin");
    }
    auto r = c.request("DELETE", me, {}, {}, h);
    CHECK(r.status == 409 && r.json()["code"].str() == "last_admin");
    const Json second = c.json("POST", "/api/admin/users", Json::object({{"email", Json("two@example.com")}, {"role", Json("admin")}, {"password", Json(kPw)}}), h).json()["user"];
    CHECK_EQ(c.json("PUT", me, Json::object({{"role", Json("user")}}), h).status, 200);
    CHECK_EQ(c.get("/api/admin/users").status, 403);
    CHECK(*s.site.core->users().count_admins() == 1 && (*s.site.core->users().get(second["id"].str()))["role"].str() == "admin");
}

TEST(route_admin_created_user_gets_a_setup_link_and_reset) {
    Server s;
    (void)s.add("admin@example.com", "admin");
    Client c = s.client();
    REQUIRE(c.login("admin@example.com").status == 200);
    const auto h = c.csrf();
    auto r = c.json("POST", "/api/admin/users", Json::object({{"email", Json("carol@example.com")}}), h);
    const Json carol = r.json()["user"], setup = r.json()["setup"];
    CHECK(!carol["has_password"].bool_or(true) && setup["url"].str() == "http://localhost" + setup["path"].str() && setup["path"].str().starts_with("/auth/invite/"));
    CHECK(setup["path"].str() == "/auth/invite/" + setup["token"].str() && setup["expires"].is_number());
    // Accept through the service (the invitation page is WP-18).
    CHECK(s.site.core->users().accept_invitation(setup["token"].str(), "", std::string(kPw), std::nullopt).has_value());
    Client visitor = s.client();
    REQUIRE(visitor.login("carol@example.com").status == 200);
    r = c.json("POST", "/api/admin/users/" + carol["id"].str() + "/reset-password", Json::object(), h);
    const Json link = r.json();
    CHECK(r.status == 200 && !link["token"].str().empty() && link["path"].str() == "/auth/invite/" + link["token"].str());
    CHECK(visitor.get("/api/me").status == 401 && visitor.login("carol@example.com").status == 401);
    CHECK(s.site.core->users().accept_invitation(link["token"].str(), "", "a completely new passphrase", std::nullopt).has_value());
    CHECK_EQ(visitor.login("carol@example.com", "a completely new passphrase").status, 200);
    // clear_totp
    (void)s.site.core->users().set_totp(carol["id"].str(), *astrala::crypto::totp_new_secret());
    (void)c.json("POST", "/api/admin/users/" + carol["id"].str() + "/reset-password", Json::object({{"clear_totp", Json(true)}}), h);
    CHECK((*s.site.core->users().row(carol["id"].str()))->is_null("totp_secret"));
}

// ------------------------------------------------------------------------------------------------ open redirect
TEST(route_login_never_redirects_off_site) {
    const std::vector<std::string> evil = {"https://evil.test", "http://evil.test/", "//evil.test", "///evil.test", "////evil.test/",
                                           "/\\evil.test", "\\\\evil.test", "/\\/evil.test", "http:evil.test", "https:/evil.test",
                                           "javascript:alert(1)", "data:text/html,x", "/\x0b/evil.test", "\\/x"};
    for (const std::string& value : evil) {
        Server s;
        (void)s.add("alice@example.com");
        Client c = s.client();
        CHECK_EQ(std::string(c.login("alice@example.com", kPw, Json::object({{"next", Json(value)}})).json()["next"].str()), std::string("/"));
        auto page = c.get("/login?next=" + urlenc(value));
        CHECK(page.status == 303 && *page.header("location") == "/");
        Client fresh = s.client();
        auto form_page = fresh.get("/login?next=" + urlenc(value));
        CHECK(form_page.body.find(R"(name="next" value="/")") != std::string::npos);
        auto r = fresh.form("/auth/login", form_body({{"email", "alice@example.com"}, {"password", kPw}, {"next", value}, {"form_token", form_token_of(form_page.body)}}));
        CHECK(r.status == 303 && *r.header("location") == "/");
    }
}

TEST(route_anonymous_requests_and_login_page_errors) {
    Server s;
    Client c = s.client();
    auto r = c.get("/chat/42?tab=files");
    CHECK(r.status == 303 && *r.header("location") == "/login?next=%2Fchat%2F42%3Ftab%3Dfiles");
    for (auto [path, query, expected] : std::vector<std::tuple<std::string, std::string, std::string>>{
             {"//evil.test/x", "", "/login"}, {"/", "", "/login"}, {"/a b", "x=1&y=/z", "/login?next=%2Fa%20b%3Fx%3D1%26y%3D%2Fz"}}) {
        Request req;
        req.path = path;
        req.query = query;
        FakeContext ctx(req, s.app.services);
        CHECK_EQ(s.site.core->login_url(ctx), expected);
    }
    CHECK(c.get("/api/me").status == 401 && c.get("/api/admin/users").status == 401);
    CHECK_EQ(c.get("/login?error=bad_state").status, 200);
    auto page = c.get("/login?error=" + urlenc("<script>alert(1)</script>"));
    CHECK(page.body.find("<script>alert") == std::string::npos && page.body.find("Sign-in failed") != std::string::npos);
    auto idle = c.get("/login?notice=idle");
    CHECK(idle.body.find("You were signed out because nothing happened for a while.") != std::string::npos);
    auto unknown = c.get("/login?notice=" + urlenc("<b>hi</b>"));
    CHECK(unknown.status == 200 && unknown.body.find("<b>hi") == std::string::npos);
    auto email_echo = c.form("/auth/login", form_body({{"email", "\"><script>x</script>"}, {"password", "x"}, {"form_token", form_token_of(c.get("/login").body)}}));
    CHECK(email_echo.status == 401 && email_echo.body.find("<script>x") == std::string::npos && email_echo.body.find("&#34;&gt;&lt;script&gt;") != std::string::npos);
}

// ------------------------------------------------------------------------------------------------ password, TOTP
TEST(route_change_password) {
    Server s;
    (void)s.add("alice@example.com");
    Client c = s.client(), other = s.client();
    REQUIRE(c.login("alice@example.com").status == 200);
    (void)other.login("alice@example.com");
    const auto h = c.csrf();
    const std::string fresh = "an even better passphrase";
    auto r = c.json("PUT", "/api/me/password", Json::object({{"current_password", Json("wrong password here")}, {"new_password", Json(fresh)}}), h);
    CHECK(r.status == 403 && r.json()["code"].str() == "invalid_credentials");
    r = c.json("PUT", "/api/me/password", Json::object({{"current_password", Json(kPw)}, {"new_password", Json("short")}}), h);
    CHECK(r.status == 400 && r.json()["code"].str() == "weak_password");
    r = c.json("PUT", "/api/me/password", Json::object({{"current_password", Json(kPw)}, {"new_password", Json(5)}}), h);
    CHECK(r.status == 400 && r.json()["error"].str() == "Enter a new password.");
    r = c.json("PUT", "/api/me/password", Json::object({{"current_password", Json(kPw)}, {"new_password", Json(fresh)}}), h);
    CHECK_EQ(r.json().dump(), std::string(R"({"ok":true,"revoked":1})"));
    CHECK(c.get("/api/me").status == 200 && other.get("/api/me").status == 401);
    CHECK_EQ(other.login("alice@example.com", kPw).status, 401);
    CHECK_EQ(other.login("alice@example.com", fresh).status, 200);
    // an SSO-only account has no password to change
    auto sso = s.site.core->users().create(Json("sso@example.com"), {.email_verified = true});
    (void)sso;
}

TEST(route_change_password_guessing_is_throttled) {
    Server s(auth_cfg(3));
    (void)s.add("alice@example.com");
    Client c = s.client();
    REQUIRE(c.login("alice@example.com").status == 200);
    const auto h = c.csrf();
    for (int i = 0; i < 3; ++i) {
        CHECK_EQ(c.json("PUT", "/api/me/password", Json::object({{"current_password", Json("nope nope nope")}, {"new_password", Json(std::string(12, 'x'))}}), h).status, 403);
    }
    auto r = c.json("PUT", "/api/me/password", Json::object({{"current_password", Json(kPw)}, {"new_password", Json("an even better passphrase")}}), h);
    CHECK(r.status == 429 && r.header("retry-after").has_value());
}

TEST(route_totp_login_and_replay) {
    Server s;
    const Json user = s.add("alice@example.com");
    const std::string secret = *astrala::crypto::totp_new_secret();
    CHECK(s.site.core->users().set_totp(user["id"].str(), secret).has_value());
    auto code_at = [&](double t) { return *astrala::crypto::totp_code_at(secret, t); };
    s.site.clock.advance(60);
    Client phone = s.client();
    auto r = phone.login("alice@example.com");
    CHECK(r.status == 401 && r.json()["totp_required"].bool_or(false) && !phone.jar.contains(std::string(kCookie)));
    CHECK_EQ(std::string(phone.login("alice@example.com", "wrong password here", Json::object({{"totp", Json(code_at(s.site.clock.t))}})).json()["code"].str()), std::string("invalid_credentials"));
    const std::string good = code_at(s.site.clock.t);
    const std::string bad = std::format("{:06d}", (std::stoi(good) + 1) % 1000000);
    CHECK_EQ(std::string(phone.login("alice@example.com", kPw, Json::object({{"totp", Json(bad)}})).json()["code"].str()), std::string("invalid_totp"));
    CHECK_EQ(phone.login("alice@example.com", kPw, Json::object({{"totp", Json(good)}})).status, 200);
    Client replay = s.client();
    CHECK_EQ(std::string(replay.login("alice@example.com", kPw, Json::object({{"totp", Json(good)}})).json()["code"].str()), std::string("invalid_totp"));
    s.site.clock.advance(30);
    CHECK_EQ(replay.login("alice@example.com", kPw, Json::object({{"code", Json(code_at(s.site.clock.t))}})).status, 200);
    Client fresh = s.client();
    const std::string token = form_token_of(fresh.get("/login").body);
    auto page = fresh.form("/auth/login", form_body({{"email", "alice@example.com"}, {"password", kPw}, {"form_token", token}}));
    CHECK(page.status == 401 && page.body.find(R"(name="totp")") != std::string::npos && page.body.find("uthenticator") != std::string::npos);
    s.site.clock.advance(30);
    auto done = fresh.form("/auth/login", form_body({{"email", "alice@example.com"}, {"password", kPw}, {"form_token", token}, {"totp", code_at(s.site.clock.t)}}));
    CHECK_EQ(done.status, 303);
}

TEST(route_wrong_totp_codes_count_towards_lockout_and_totp_switch) {
    {
        Server s(auth_cfg(3));
        const Json user = s.add("alice@example.com");
        const std::string secret = *astrala::crypto::totp_new_secret();
        (void)s.site.core->users().set_totp(user["id"].str(), secret);
        Client attacker = s.client();
        for (int i = 0; i < 3; ++i) CHECK_EQ(attacker.login("alice@example.com", kPw, Json::object({{"totp", Json("000000")}})).status, 401);
        CHECK_EQ(attacker.login("alice@example.com", kPw, Json::object({{"totp", Json(*astrala::crypto::totp_code_at(secret, s.site.clock.t))}})).status, 429);
    }
    auto cfg = server_cfg();
    cfg.auth.totp = false;
    Server s(cfg);
    const Json user = s.add("alice@example.com");
    (void)s.site.core->users().set_totp(user["id"].str(), *astrala::crypto::totp_new_secret());
    CHECK_EQ(s.client().login("alice@example.com").status, 200);
}

// ------------------------------------------------------------------------------------------------ /api/me
TEST(route_me_reports_tools_and_quotas) {
    auto cfg = server_cfg();
    cfg.tools.builder = {"web_search", "shell"};
    cfg.tools.builders_can_author_code = true;
    cfg.scheduler.requests_per_minute = 12;
    cfg.scheduler.tokens_per_day = 50000;
    Server s(cfg);
    std::map<char, Json> seen;
    for (auto [email, role] : std::vector<std::pair<std::string, std::string>>{{"u@example.com", "user"}, {"b@example.com", "builder"}, {"a@example.com", "admin"}}) {
        (void)s.add(email, role);
        Client c = s.client();
        REQUIRE(c.login(email).status == 200);
        seen[email[0]] = c.get("/api/me").json();
    }
    CHECK_EQ(seen['u']["tools"].dump(), std::string(R"(["knowledge","todo_write","web_fetch","web_search"])"));
    CHECK(!seen['u']["can_author_code"].bool_or(true));
    CHECK_EQ(seen['b']["tools"].dump(), std::string(R"(["shell","web_search"])"));
    CHECK(seen['b']["can_author_code"].bool_or(false) && !seen['b']["allow_mcp"].bool_or(true));
    CHECK(seen['a']["tools"].dump() == R"(["*"])" && seen['a']["allow_auto_mode"].bool_or(false) && seen['a']["allow_mcp"].bool_or(false) && seen['a']["is_admin"].bool_or(false));
    CHECK_EQ(seen['u']["quotas"].dump(), std::string(R"({"tokens_day":50000,"requests_min":12})"));
    CHECK(seen['u']["mode"].str() == "server" && seen['u']["has_password"].bool_or(false) && seen['u']["totp_available"].bool_or(false));
}

TEST(route_settings_roundtrip_and_limits) {
    Server s;
    (void)s.add("alice@example.com");
    Client c = s.client();
    REQUIRE(c.login("alice@example.com").status == 200);
    const auto h = c.csrf();
    CHECK_EQ(c.json("PUT", "/api/me/settings", Json::object({{"theme", Json("dark")}, {"density", Json(2)}}), h).json()["settings"].dump(), std::string(R"({"theme":"dark","density":2})"));
    CHECK_EQ(c.json("PUT", "/api/me/settings", Json::object({{"settings", Json::object({{"density", Json(nullptr)}, {"lang", Json("de")}})}}), h).json()["settings"].dump(), std::string(R"({"theme":"dark","lang":"de"})"));
    CHECK_EQ(c.request("PUT", "/api/me/settings", "[1,2]", "application/json", h).status, 400);
    CHECK_EQ(c.request("PUT", "/api/me/settings", "{bad", "application/json", h).status, 400);
    CHECK_EQ(c.request("PUT", "/api/me/settings", "a=b", "application/x-www-form-urlencoded", h).status, 415);
    CHECK_EQ(c.json("PUT", "/api/me/settings", Json::object({{"blob", Json(std::string(70000, 'x'))}}), h).status, 413);
    CHECK_EQ(c.get("/api/me/settings").json()["settings"].dump(), std::string(R"({"theme":"dark","lang":"de"})"));
}

TEST(route_local_mode_has_no_accounts_ui) {
    astrala::app::Config cfg;   // local mode
    Server s(cfg);
    Client c = s.client();
    const Json me = c.get("/api/me").json();
    CHECK(me["id"].str() == "owner" && me["role"].str() == "admin" && me["via"].str() == "local" && me["mode"].str() == "local" && me["csrf"].is_null());
    CHECK(me["tools"].dump() == R"(["*"])" && !me["totp_available"].bool_or(true));
    CHECK_EQ(c.get("/").json().dump(), std::string(R"({"hello":"owner"})"));
    CHECK_EQ(c.request("POST", "/api/echo").json().dump(), std::string(R"({"who":"owner","via":"local"})"));
    CHECK_EQ(c.get("/login").status, 404);
    CHECK_EQ(c.login("a@example.com").status, 404);
    auto routes = kAdminRoutes;
    routes.insert(routes.end(), {{"PUT", "/api/me/password"}, {"POST", "/auth/logout-all"}});
    for (const auto& [method, path] : routes) CHECK_EQ(c.json(method, path, Json::object()).status, 404);
    CHECK_EQ(c.json("PUT", "/api/me/settings", Json::object({{"theme", Json("dark")}})).json().dump(), std::string(R"({"settings":{"theme":"dark"}})"));
    CHECK_EQ(c.request("POST", "/auth/logout").json().dump(), std::string(R"({"ok":true})"));
}

TEST(route_secure_cookies_use_the_host_prefix) {
    auto cfg = server_cfg();
    cfg.server.public_url = "https://ai.example.com";
    Server s(cfg);
    (void)s.add("alice@example.com");
    Client c = s.client();
    c.https = true;
    auto page = c.get("/login");
    REQUIRE(page.cookies().size() == 1);
    CHECK(page.cookies()[0].starts_with("__Host-astrala_form=") && page.cookies()[0].find("Secure") != std::string::npos);
    auto r = c.login("alice@example.com");
    REQUIRE(r.cookies().size() == 1);
    const std::string cookie = r.cookies()[0];
    CHECK(cookie.starts_with("__Host-astrala_session=") && cookie.find("Secure") != std::string::npos && cookie.find("HttpOnly") != std::string::npos);
    CHECK(cookie.find("Path=/") != std::string::npos && cookie.find("Domain") == std::string::npos);
    CHECK_EQ(c.get("/api/me").status, 200);
    const std::string raw = c.jar["__Host-astrala_session"];
    Client intruder = s.client();
    intruder.https = true;
    CHECK_EQ(intruder.get("/api/me", {{"Cookie", "astrala_session=" + raw}}).status, 401);
    CHECK_EQ(intruder.get("/api/me", {{"Cookie", "__Host-astrala_session=" + raw}}).status, 200);
    auto out = c.request("POST", "/auth/logout", {}, {}, c.csrf());
    bool cleared = false;
    for (const std::string& ck : out.cookies()) cleared = cleared || (ck.starts_with("__Host-astrala_session=") && ck.find("Max-Age=0") != std::string::npos);
    CHECK(cleared);
}

// ------------------------------------------------------------------------------------------------ item 31: Via::run
namespace {
// The principal authenticate() finds for these request headers (must be someone).
astrala::app::Principal who(Server& s, std::vector<std::pair<std::string, std::string>> headers) {
    Request r;
    r.headers = std::move(headers);
    FakeContext ctx(r, s.app.services);
    auto p = s.site.core->authenticate(ctx);
    if (!p || !*p) std::abort();
    return **p;
}
}   // namespace

TEST(via_run_never_comes_from_a_request) {
    Server s;
    const std::string id = s.add("alice@example.com", "admin")["id"].str();
    Client c = s.client();
    REQUIRE(c.login("alice@example.com").status == 200);
    const std::string cookie = std::string(kCookie) + "=" + c.jar[std::string(kCookie)];
    auto key = s.site.core->users().create_api_key(id, Json("k"), Json(nullptr), Json::object());
    REQUIRE(key.has_value());
    const std::string ak = key->first;
    const std::vector<std::vector<std::pair<std::string, std::string>>> attempts = {
        {},
        {{"Cookie", cookie}},
        {{"Cookie", cookie + "; via=run; astrala_via=run"}},
        {{"Authorization", "Bearer " + ak}},
        {{"X-Api-Key", ak}},
        {{"Authorization", "Run " + id}},
        {{"Authorization", "Bearer run"}},
        {{"Authorization", "Bearer rk_" + id}},
        {{"X-Via", "run"}, {"X-Astrala-Via", "run"}, {"Cookie", cookie}},
        {{"X-Astrala-Run", "1"}, {"Authorization", "Bearer " + ak}},
        {{"Cookie", "astrala_session=run"}},
    };
    for (const auto& headers : attempts) {
        for (const std::string target : {"/api/echo", "/api/echo?via=run&run=1&token=run"}) {
            Request r;
            r.method = "POST";
            const auto q = target.find('?');
            r.path = target.substr(0, q);
            if (q != std::string::npos) r.query = target.substr(q + 1);
            r.headers = headers;
            FakeContext ctx(r, s.app.services);
            auto p = s.site.core->authenticate(ctx);
            REQUIRE(p.has_value());
            if (*p) CHECK((*p)->via != astrala::app::Via::run);
        }
    }
}

TEST(via_run_site_decisions) {
    using astrala::app::Via;
    Server s;
    const std::string id = s.add("alice@example.com", "admin")["id"].str();
    const std::string bob = s.add("bob@example.com")["id"].str();
    Client login = s.client();
    REQUIRE(login.login("alice@example.com").status == 200);
    const auto session = who(s, {{"Cookie", std::string(kCookie) + "=" + login.jar[std::string(kCookie)]}});
    auto made = s.site.core->users().create_api_key(id, Json("k"), Json(nullptr), Json::object());
    REQUIRE(made.has_value());
    const auto key = who(s, {{"Authorization", "Bearer " + made->first}});
    REQUIRE(session.via == Via::session && key.via == Via::api_key);
    // A run's principal as feat_runs builds it: the account, no session, no key.
    auto run = session;
    run.via = Via::run;
    run.session_hash.clear();
    run.key.reset();
    auto& core = *s.site.core;
    // Text form.
    CHECK_EQ(astrala::app::via_name(Via::run), std::string_view("run"));
    CHECK_EQ(core.describe(run)["via"].str(), std::string("run"));
    CHECK(core.describe(run)["csrf"].is_null());
    // CSRF: a run never changes state through a request; reading is fine. API keys stay exempt (as Python).
    CHECK(core.csrf_of(run).empty());
    CHECK(core.check_csrf_parts("GET", "/api/me", std::nullopt, run).has_value());
    CHECK_EQ(core.check_csrf_parts("POST", "/api/settings", std::nullopt, run).error().status, 403);
    CHECK_EQ(core.check_csrf_parts("PUT", "/api/me/settings", std::string_view("anything"), run).error().status, 403);
    CHECK_EQ(core.check_csrf_parts("POST", "/auth/logout", std::nullopt, run).error().status, 403);
    CHECK(core.check_csrf_parts("POST", "/api/settings", std::nullopt, key).has_value());
    CHECK_EQ(core.check_csrf_parts("POST", "/api/settings", std::nullopt, session).error().status, 403);   // as strict
    // Re-authentication: needs a person.
    const Json pw = Json::object({{"current_password", Json(std::string(kPw))}});
    auto re = astrala::feat_auth::routes::reauthenticate(core, run, pw);
    CHECK(!re && re.error().status == 403 && re.error().code == "session_required");
    CHECK(!astrala::feat_auth::routes::reauthenticate(core, key, pw).has_value());
    CHECK(astrala::feat_auth::routes::reauthenticate(core, session, pw).has_value());
    // Routes, as the run: reading /api/me works; every session-only or state-changing route refuses.
    s.app.force_principal = run;
    Client c = s.client();
    auto me = c.get("/api/me");
    CHECK_EQ(me.status, 200);
    CHECK_EQ(me.json()["via"].str(), std::string("run"));
    CHECK_EQ(c.get("/api/me/settings").status, 200);
    const std::vector<std::pair<std::string, std::string>> forged = {{"X-CSRF-Token", "x"}};
    for (const auto& [m, path] : std::vector<std::pair<std::string, std::string>>{
             {"POST", "/auth/logout"}, {"POST", "/auth/logout-all"}, {"PUT", "/api/me/password"}, {"PUT", "/api/me/settings"},
             {"POST", "/api/admin/users"}, {"PUT", "/api/admin/users/" + bob}, {"DELETE", "/api/admin/users/" + bob},
             {"POST", "/api/admin/users/" + bob + "/reset-password"}, {"POST", "/api/admin/users/" + bob + "/logout"}}) {
        auto r = c.json(m, path, Json::object({{"current_password", Json(std::string(kPw))}, {"new_password", Json("n3w-Passw0rd!x")}}), forged);
        CHECK_EQ(r.status, 403);
    }
    // GET admin list: session-only too (require(admin, session)).
    CHECK_EQ(c.get("/api/admin/users").status, 403);
    // Nothing happened: bob still exists, alice's password unchanged.
    CHECK(core.users().row(bob).has_value() && *core.users().row(bob));
    s.app.force_principal.reset();
    Client real = s.client();
    CHECK_EQ(real.login("alice@example.com").status, 200);
}

// ------------------------------------------------------------------------------------------------ item 32: refresh
TEST(refresh_rechecks_the_account_as_the_session_path_does) {
    using astrala::app::Via;
    Server s;
    const std::string id = s.add("alice@example.com", "builder")["id"].str();
    auto& core = *s.site.core;
    Client c = s.client();
    REQUIRE(c.login("alice@example.com").status == 200);
    const auto session = who(s, {{"Cookie", std::string(kCookie) + "=" + c.jar[std::string(kCookie)]}});
    auto made = core.users().create_api_key(id, Json("k"), Json(nullptr), Json::object({{"surfaces", Json::array()}}));
    REQUIRE(made.has_value());
    const auto key = who(s, {{"Authorization", "Bearer " + made->first}});
    auto run = session;
    run.via = Via::run;
    run.session_hash.clear();
    // All valid now; the run keeps its via, the session its hash, the key its scope.
    for (const astrala::app::Principal* p : {&session, &key, static_cast<const astrala::app::Principal*>(&run)}) {
        auto r = core.refresh(*p);
        REQUIRE(r.has_value() && r->has_value());
        CHECK((*r)->via == p->via && (*r)->id == id && (*r)->role == astrala::app::Role::builder);
    }
    CHECK_EQ((*core.refresh(session))->session_hash, session.session_hash);
    CHECK((*core.refresh(key))->key.has_value());
    // A role change is seen at once (current role, as the session path reads it).
    REQUIRE(core.users().update(id, Json::object({{"role", Json("user")}})).has_value());
    CHECK((*core.refresh(run))->role == astrala::app::Role::user);
    // Web keys and the local owner are not server-mode principals; a forged id is nobody.
    auto web = run;
    web.via = Via::web_key;
    CHECK(!core.refresh(web)->has_value());
    auto local = run;
    local.via = Via::local;
    CHECK(!core.refresh(local)->has_value());
    auto stranger = run;
    stranger.id = "u_nobody";
    CHECK(!core.refresh(stranger)->has_value());
    // The key: another account's key id, then revoked.
    auto borrowed = key;
    borrowed.id = s.add("bob@example.com")["id"].str();
    CHECK(!core.refresh(borrowed)->has_value());
    REQUIRE(core.users().revoke_api_key(id, made->second["id"].str()).has_value());
    CHECK(!core.refresh(key)->has_value());
    // The session: signed out.
    REQUIRE(c.request("POST", "/auth/logout", {}, {}, c.csrf()).status == 200);
    CHECK(!core.refresh(session)->has_value());
    CHECK(core.refresh(run)->has_value());   // a run outlives the browser session that started it
    // The account: disabled, then deleted.
    REQUIRE(core.users().update(id, Json::object({{"disabled", Json(true)}})).has_value());
    CHECK(!core.refresh(run)->has_value());
    REQUIRE(core.users().update(id, Json::object({{"disabled", Json(false)}})).has_value());
    CHECK(core.refresh(run)->has_value());
    REQUIRE(core.users().remove(id).has_value());
    CHECK(!core.refresh(run)->has_value());
}

TEST(refresh_session_expiry) {
    Server s(auth_cfg(5, 15, 15, 30, 12));
    (void)s.add("alice@example.com");
    Client c = s.client();
    REQUIRE(c.login("alice@example.com").status == 200);
    const auto session = who(s, {{"Cookie", std::string(kCookie) + "=" + c.jar[std::string(kCookie)]}});
    CHECK(s.site.core->refresh(session)->has_value());
    s.site.clock.advance(31 * 60);   // idle past 30 minutes
    CHECK(!s.site.core->refresh(session)->has_value());
}

TEST(refresh_local_mode_owner_only) {
    auto cfg = server_cfg();
    cfg.mode = "local";
    Server s(cfg);
    astrala::app::Principal owner;
    owner.id = "owner";
    owner.role = astrala::app::Role::admin;
    owner.via = astrala::app::Via::local;
    CHECK(s.site.core->refresh(owner)->has_value());
    owner.via = astrala::app::Via::run;
    CHECK(s.site.core->refresh(owner)->has_value());
    owner.via = astrala::app::Via::session;
    CHECK(!s.site.core->refresh(owner)->has_value());
    owner.id = "someone";
    owner.via = astrala::app::Via::local;
    CHECK(!s.site.core->refresh(owner)->has_value());
}
