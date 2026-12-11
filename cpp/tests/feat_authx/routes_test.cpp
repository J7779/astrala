// Invitations, registration, TOTP enrolment and personal API keys through the real pipeline (port of the matching
// cases of tests/unit/test_auth_routes.py).
#include <chrono>
#include <format>

#include "astrala/crypto/totp.hpp"
#include "harness.hpp"
#include "test.hpp"

using namespace axtest;
using astrala::Json;

namespace {

double now_s() { return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count(); }

std::string code_at(const std::string& secret, double at) { return astrala::crypto::totp_code_at(secret, at).value_or("000000"); }

std::string off_by_one(const std::string& code) { return std::format("{:06d}", (std::stoi(code) + 1) % 1000000); }

std::string bearer(const std::string& key) { return "Authorization: Bearer " + key + "\r\n"; }

// What the key authenticates as ("" = refused). The server lets keys reach /v1 and /ollama only (server.py), so the
// key is checked at the sign-in package's credential lookup, the one the pipeline uses.
std::string key_role(App& app, const std::string& key) {
    const std::string h = "Bearer " + key;
    auto p = app.core().principal_for_headers(h, std::nullopt, std::nullopt, false);
    if (!p || !*p) return {};
    return std::string(astrala::app::role_name((*p)->role));
}

constexpr std::string_view kKeyRefused = "API keys work on /v1 and /ollama only. Sign in to use the app.";

const std::vector<std::pair<std::string, std::string>> kAdminRoutes{
    {"GET", "/api/admin/invitations"}, {"POST", "/api/admin/invitations"}, {"DELETE", "/api/admin/invitations/abc"},
    {"DELETE", "/api/admin/invitations"}};

}   // namespace

TEST(routes_api_key_lifecycle) {
    App app;
    REQUIRE(app.ok());
    const std::string id = app.make_user("alice@example.com", "builder");
    Browser b(app);
    REQUIRE(b.sign_in("alice@example.com"));
    auto r = b.post_json("/api/me/keys", Json::object({{"name", Json("laptop")}, {"expires_days", Json(30)}}));
    CHECK_EQ(r.status, 201);
    auto created = r.json();
    const std::string key = created["key"].str();
    CHECK(key.starts_with("ak_"));
    CHECK_EQ(created["prefix"].str(), key.substr(0, 9));
    CHECK_EQ(created["name"].str(), std::string("laptop"));
    CHECK(!created["expires"].is_null());
    auto listing = b.get("/api/me/keys");
    CHECK(listing.body.find(key) == std::string::npos);
    CHECK_EQ(listing.json()["keys"].size(), std::size_t{1});
    CHECK(listing.json()["keys"][0].find("key") == nullptr);
    CHECK_EQ(app.count(std::format("SELECT COUNT(*) FROM api_keys WHERE key_hash LIKE '%{}%'", key.substr(3))), 0);
    Browser api(app);
    CHECK_EQ(key_role(app, key), std::string("builder"));
    CHECK_EQ(api.get("/api/me", bearer(key)).jstr("error"), std::string(kKeyRefused));
    CHECK(!b.get("/api/me/keys").json()["keys"][0]["last_used"].is_null());
    // an API key cannot manage credentials or mint more keys
    for (const auto& [m, p] : std::vector<std::pair<std::string, std::string>>{
             {"POST", "/api/me/keys"}, {"POST", "/api/me/totp"}, {"DELETE", "/api/me/totp"}, {"DELETE", "/api/me/keys/" + created["id"].str()}}) {
        auto x = api.send(m, p, "{}", "Content-Type: application/json\r\n" + bearer(key));
        CHECK_EQ(x.status, 403);
        CHECK_EQ(x.jstr("error"), std::string(kKeyRefused));   // the server's rule comes before session_required
    }
    CHECK_EQ(api.get("/api/me", "Authorization: Bearer " + key.substr(3) + "\r\n").status, 401);
    CHECK_EQ(api.get("/api/me", bearer(key + "x")).status, 401);
    CHECK_EQ(key_role(app, key.substr(0, key.size() - 1)), std::string());
    // never more than the owner: a demoted owner's key is demoted at once; a disabled owner's key stops
    (void)app.core().users().update(id, Json::object({{"role", Json("user")}}));
    CHECK_EQ(key_role(app, key), std::string("user"));
    // revoke
    CHECK_EQ(b.del("/api/me/keys/k_missing").status, 404);
    auto gone = b.del("/api/me/keys/" + created["id"].str());
    CHECK_EQ(gone.body, std::string(R"({"ok":true})"));
    CHECK_EQ(api.get("/api/me", bearer(key)).status, 401);
    CHECK_EQ(key_role(app, key), std::string());
    auto second = b.post_json("/api/me/keys", Json::object()).json();
    CHECK_EQ(b.del("/api/me/keys?id=" + second["id"].str()).status, 200);
    CHECK_EQ(b.get("/api/me/keys").body, std::string(R"({"keys":[]})"));
    CHECK_EQ(b.post_json("/api/me/keys", Json::object({{"expires_days", Json("soon")}})).status, 400);
    // someone else's key id is not found (no cross-account revocation)
    (void)app.make_user("bob@example.com");
    Browser bob(app);
    REQUIRE(bob.sign_in("bob@example.com"));
    auto third = b.post_json("/api/me/keys", Json::object()).json();
    CHECK_EQ(bob.del("/api/me/keys/" + third["id"].str()).status, 404);
    CHECK_EQ(key_role(app, third["key"].str()), std::string("user"));
    (void)app.make_user("admin@example.com", "admin");
    (void)app.core().users().update(id, Json::object({{"disabled", Json(true)}}));
    CHECK_EQ(key_role(app, third["key"].str()), std::string());
    CHECK_EQ(api.get("/api/me", bearer(third["key"].str())).status, 401);
}

TEST(routes_api_keys_need_csrf_and_a_session) {
    App app;
    (void)app.make_user("alice@example.com");
    Browser b(app);
    REQUIRE(b.sign_in("alice@example.com"));
    const std::string token = b.csrf;
    b.csrf.clear();
    CHECK_EQ(b.post_json("/api/me/keys", Json::object()).status, 403);
    b.csrf = token;
    Browser anon(app);
    CHECK_EQ(anon.get("/api/me/keys").status, 401);
    CHECK_EQ(anon.post_json("/api/me/keys", Json::object()).status, 401);
}

TEST(routes_admin_invitation_routes_are_admin_only) {
    App app;
    for (const char* role : {"user", "builder"}) {
        (void)app.make_user(std::format("{}@example.com", role), role);
        Browser b(app);
        REQUIRE(b.sign_in(std::format("{}@example.com", role)));
        for (const auto& [m, p] : kAdminRoutes) {
            auto r = b.send(m, p, "{}", "Content-Type: application/json\r\n");
            CHECK_EQ(r.status, 403);
            CHECK_EQ(r.jstr("error"), std::string("Your account is not allowed to do this."));   // the server's role guard
        }
    }
    CHECK_EQ(app.count("SELECT COUNT(*) FROM invitations"), 0);
    (void)app.make_user("admin@example.com", "admin");
    Browser admin(app);
    REQUIRE(admin.sign_in("admin@example.com"));
    const std::string key = admin.post_json("/api/me/keys", Json::object()).jstr("key");
    Browser anon(app);
    for (const auto& [m, p] : kAdminRoutes) {
        CHECK_EQ(anon.send(m, p, "{}", "Content-Type: application/json\r\n").status, 401);
        auto r = anon.send(m, p, "{}", "Content-Type: application/json\r\n" + bearer(key));
        CHECK_EQ(r.status, 403);
        CHECK_EQ(r.jstr("error"), std::string(kKeyRefused));
    }
}

TEST(routes_invitation_flow) {
    App app;
    (void)app.make_user("admin@example.com", "admin");
    Browser b(app);
    REQUIRE(b.sign_in("admin@example.com"));
    auto r = b.post_json("/api/admin/invitations", Json::object({{"email", Json("New@Example.com")}, {"role", Json("builder")}}));
    CHECK_EQ(r.status, 201);
    auto inv = r.json();
    CHECK_EQ(inv["invitation"]["email"].str(), std::string("new@example.com"));
    CHECK_EQ(inv["invitation"]["role"].str(), std::string("builder"));
    const std::string token = inv["token"].str();
    const std::string path = inv["path"].str();
    CHECK_EQ(inv["url"].str(), "http://localhost/auth/invite/" + token);
    CHECK_EQ(app.count(std::format("SELECT COUNT(*) FROM invitations WHERE token_hash='{}'", token)), 0);
    auto listed = b.get("/api/admin/invitations");
    CHECK(listed.body.find(token) == std::string::npos);
    CHECK_EQ(listed.json()["invitations"].size(), std::size_t{1});

    Browser guest(app);
    CHECK_EQ(guest.get("/auth/invite/not-a-real-token").status, 404);
    auto page = guest.get(path);
    CHECK_EQ(page.status, 200);
    CHECK(page.body.find("Set up your account") != std::string::npos && page.body.find("new@example.com") != std::string::npos);
    CHECK(page.body.find("name=\"email\"") == std::string::npos);
    const std::string ft = form_token_of(page.body);
    auto done = guest.post_form(path, std::format("name=New+Person&password={0}&confirm={0}&form_token={1}&email=attacker%40evil.test",
                                                  urlenc(kPw), urlenc(ft)));
    CHECK_EQ(done.status, 303);
    CHECK_EQ(done.header("location"), std::string("/"));
    auto me = guest.get("/api/me").json();
    CHECK_EQ(me["email"].str(), std::string("new@example.com"));
    CHECK_EQ(me["role"].str(), std::string("builder"));
    CHECK_EQ(me["name"].str(), std::string("New Person"));
    // single use
    CHECK_EQ(guest.get(path).status, 404);
    Browser another(app);
    CHECK_EQ(another.post_json(path, Json::object({{"name", Json("x")}, {"password", Json(std::string(kPw))}})).status, 404);
    CHECK_EQ(b.get("/api/admin/invitations").body, std::string(R"({"invitations":[]})"));
    CHECK_EQ(b.get("/api/admin/invitations?all=1").json()["invitations"].size(), std::size_t{1});
    // validation + revoke
    CHECK_EQ(b.post_json("/api/admin/invitations", Json::object({{"email", Json("new@example.com")}})).status, 409);
    CHECK_EQ(b.post_json("/api/admin/invitations", Json::object({{"email", Json("x@example.com")}, {"role", Json("tsar")}})).status, 400);
    auto inv2 = b.post_json("/api/admin/invitations", Json::object({{"email", Json("later@example.com")}})).json();
    CHECK_EQ(b.del("/api/admin/invitations/" + inv2["invitation"]["id"].str()).body, std::string(R"({"ok":true})"));
    CHECK_EQ(guest.get(inv2["path"].str()).status, 404);
    CHECK_EQ(b.del("/api/admin/invitations/" + inv2["invitation"]["id"].str()).status, 404);
    auto inv3 = b.post_json("/api/admin/invitations", Json::object()).json();
    CHECK_EQ(b.del("/api/admin/invitations?id=" + inv3["invitation"]["id"].str()).status, 200);
    // an open invitation lets the invitee choose the address (unverified)
    auto open = b.post_json("/api/admin/invitations", Json::object({{"role", Json("user")}})).json();
    Browser g2(app);
    CHECK(g2.get(open["path"].str()).body.find("name=\"email\"") != std::string::npos);
    auto chosen = g2.post_json(open["path"].str(), Json::object({{"email", Json("chosen@example.com")}, {"name", Json("C")},
                                                                 {"password", Json(std::string(kPw))}}));
    CHECK_EQ(chosen.status, 200);
    if (chosen.json()["user"]["email"].str().empty()) std::fputs(("  CHOSEN " + chosen.body + "\n").c_str(), stderr);
    CHECK_EQ(chosen.json()["user"]["email"].str(), std::string("chosen@example.com"));
    CHECK(!chosen.json()["user"]["email_verified"].bool_or(true));
    // an expired invitation is gone
    auto short_inv = b.post_json("/api/admin/invitations", Json::object({{"email", Json("a@example.com")}, {"ttl_hours", Json(1)}})).json();
    (void)app.core().db().execute("UPDATE invitations SET expires = expires - 3601");
    CHECK_EQ(Browser(app).get(short_inv["path"].str()).status, 404);
    CHECK_EQ(Browser(app).post_json(short_inv["path"].str(), Json::object({{"password", Json(std::string(kPw))}})).status, 404);
}

TEST(routes_invitations_refused_when_registration_closed) {
    App app({.auth = Json::object({{"registration", Json("closed")}})});
    (void)app.make_user("admin@example.com", "admin");
    Browser b(app);
    REQUIRE(b.sign_in("admin@example.com"));
    auto r = b.post_json("/api/admin/invitations", Json::object({{"email", Json("x@example.com")}}));
    CHECK_EQ(r.status, 403);
    CHECK_EQ(r.jstr("code"), std::string("registration_closed"));
}

TEST(routes_registration_off_by_default) {
    App app;
    Browser b(app);
    CHECK_EQ(b.get("/auth/register").status, 404);
    CHECK_EQ(b.post_json("/auth/register", Json::object({{"email", Json("x@example.com")}, {"password", Json(std::string(kPw))}})).status, 404);
    CHECK(b.get("/login").body.find("/auth/register") == std::string::npos);
    CHECK_EQ(app.count("SELECT COUNT(*) FROM users WHERE email IS NOT NULL"), 0);
}

TEST(routes_open_registration) {
    App app({.auth = Json::object({{"registration", Json("open")}, {"admin_emails", [] { Json a = Json::array(); a.push_back(Json("boss@example.com")); return a; }()}})});
    Browser b(app);
    CHECK(b.get("/login").body.find("/auth/register") != std::string::npos);
    auto page = b.get("/auth/register");
    CHECK_EQ(page.status, 200);
    CHECK(page.body.find("Create an account") != std::string::npos);
    auto r = b.post_form("/auth/register", std::format("email=boss%40example.com&name=Boss&password={0}&confirm={0}&form_token={1}",
                                                       urlenc(kPw), urlenc(form_token_of(page.body))));
    CHECK_EQ(r.status, 303);
    auto me = b.get("/api/me").json();
    CHECK_EQ(me["email"].str(), std::string("boss@example.com"));
    CHECK_EQ(me["role"].str(), std::string("user"));   // unverified: never promoted by admin_emails
    Browser other(app);
    CHECK_EQ(other.post_json("/auth/register", Json::object({{"email", Json("boss@example.com")}, {"password", Json(std::string(kPw))}})).status, 409);
    CHECK_EQ(other.post_json("/auth/register", Json::object({{"email", Json("w@example.com")}, {"password", Json("short")}})).status, 400);
    for (int i = 0; i < 8; ++i)
        (void)other.post_json("/auth/register", Json::object({{"email", Json(std::format("bulk{}@example.com", i))}, {"password", Json("short")}}));
    CHECK_EQ(other.post_json("/auth/register", Json::object({{"email", Json("late@example.com")}, {"password", Json(std::string(kPw))}})).status, 429);
    // a page post without the form token is refused
    Browser f(app);
    CHECK_EQ(f.post_form("/auth/register", std::format("email=z%40example.com&password={0}&confirm={0}", urlenc(kPw))).status, 403);   // form_expired
}

TEST(routes_totp_enrol_and_disable) {
    App app;
    const std::string id = app.make_user("alice@example.com");
    Browser b(app);
    REQUIRE(b.sign_in("alice@example.com"));
    auto begin = b.post_json("/api/me/totp", Json::object()).json();
    const std::string secret = begin["secret"].str();
    CHECK(begin["uri"].str().starts_with("otpauth://totp/Astrala:alice@example.com?"));
    CHECK_EQ(app.count(std::format("SELECT COUNT(*) FROM users WHERE id='{}' AND totp_secret IS NULL", id)), 1);
    auto confirm = [&](const std::string& s, const std::string& code, std::string_view pw) {
        return b.post_json("/api/me/totp", Json::object({{"secret", Json(s)}, {"code", Json(code)}, {"password", Json(std::string(pw))}}));
    };
    CHECK_EQ(confirm(secret, off_by_one(code_at(secret, now_s())), kPw).jstr("code"), std::string("invalid_totp"));
    CHECK_EQ(confirm(secret, code_at(secret, now_s()), "bad bad bad").status, 403);
    CHECK_EQ(confirm("short", "123456", kPw).status, 400);
    auto ok = confirm(secret, code_at(secret, now_s()), kPw);
    CHECK_EQ(ok.body, std::string(R"({"ok":true,"totp_enabled":true})"));
    CHECK(b.get("/api/me").json()["totp_enabled"].bool_or(false));
    CHECK_EQ(b.post_json("/api/me/totp", Json::object()).status, 409);
    // signing in now asks for the code
    Browser phone(app);
    CHECK(!phone.sign_in("alice@example.com"));
    // removing it needs the password
    CHECK_EQ(b.del("/api/me/totp", Json::object({{"password", Json("wrong wrong wrong")}})).status, 403);
    CHECK_EQ(b.del("/api/me/totp", Json::object({{"password", Json(std::string(kPw))}})).body,
             std::string(R"({"ok":true,"totp_enabled":false})"));
    CHECK(Browser(app).sign_in("alice@example.com"));
}

TEST(routes_totp_can_be_switched_off) {
    App app({.auth = Json::object({{"totp", Json(false)}})});
    (void)app.make_user("alice@example.com");
    Browser b(app);
    REQUIRE(b.sign_in("alice@example.com"));
    CHECK_EQ(b.post_json("/api/me/totp", Json::object()).status, 404);
}

// ------------------------------------------------------------------------------------------------ seat limit
namespace {
constexpr std::string_view kSeatText = "The trial allows 1 account and 1 are in use. Disable an account or get a licence with more seats.";
void refuse_seats(App& app) {
    app.services().add_before_seat([](const Json&) -> std::optional<astrala::app::Refusal> {
        return astrala::app::Refusal{402, std::string(kSeatText)};
    });
}
}   // namespace

TEST(seat_refusal_on_registration) {
    App app({.auth = Json::object({{"registration", Json("open")}})});
    refuse_seats(app);
    Browser b(app);
    auto r = b.post_json("/auth/register", Json::object({{"email", Json("new@example.com")}, {"password", Json(std::string(kPw))}}));
    CHECK_EQ(r.status, 402);
    CHECK_EQ(r.jstr("code"), std::string("license_seats"));
    CHECK_EQ(r.jstr("error"), std::string(kSeatText));
    auto page = b.get("/auth/register");
    auto f = b.post_form("/auth/register", std::format("email=new2%40example.com&name=N&password={0}&confirm={0}&form_token={1}",
                                                       urlenc(kPw), urlenc(form_token_of(page.body))));
    CHECK_EQ(f.status, 400);   // routes.py: account_form(400) for a status outside 400/403/409
    CHECK(f.body.find("Disable an account or get a licence") != std::string::npos);
    CHECK(f.body.find("new2@example.com") != std::string::npos);
    CHECK_EQ(app.count("SELECT COUNT(*) FROM users WHERE email IS NOT NULL"), 0);
    CHECK_EQ(app.count("SELECT COUNT(*) FROM auth_sessions"), 0);
}

TEST(seat_refusal_on_invitation_accept) {
    App app;
    (void)app.make_user("admin@example.com", "admin");
    Browser admin(app);
    REQUIRE(admin.sign_in("admin@example.com"));
    auto inv = admin.post_json("/api/admin/invitations", Json::object({{"email", Json("n@example.com")}})).json();
    auto inv2 = admin.post_json("/api/admin/invitations", Json::object({{"email", Json("m@example.com")}})).json();
    refuse_seats(app);
    Browser g(app);
    auto r = g.post_json(inv["path"].str(), Json::object({{"name", Json("N")}, {"password", Json(std::string(kPw))}}));
    CHECK_EQ(r.status, 402);
    CHECK_EQ(r.jstr("code"), std::string("license_seats"));
    auto page = g.get(inv2["path"].str());
    CHECK_EQ(page.status, 200);
    auto f = g.post_form(inv2["path"].str(), std::format("name=M&password={0}&confirm={0}&form_token={1}", urlenc(kPw), urlenc(form_token_of(page.body))));
    CHECK_EQ(f.status, 400);
    CHECK(f.body.find("Disable an account or get a licence") != std::string::npos);
    // nothing half-created: no account, both invitations still usable
    CHECK_EQ(app.count("SELECT COUNT(*) FROM users WHERE email IN ('n@example.com','m@example.com')"), 0);
    CHECK_EQ(app.count("SELECT COUNT(*) FROM invitations WHERE used_at IS NULL"), 2);
    CHECK_EQ(Browser(app).get(inv["path"].str()).status, 200);
}

TEST(seat_refusal_on_first_single_sign_on) {
    REQUIRE(Idp::get().ok());
    Idp::get().knobs(Json::object());
    App app({.auth = auth_with(mock_provider())});
    refuse_seats(app);
    Browser b(app);
    auto r = sso(b);
    CHECK_EQ(r.status, 303);
    CHECK_EQ(r.header("location"), std::string("/login?error=no_account"));   // oidc.py: not_provisioned
    CHECK_EQ(app.last_failure(), std::string("not_provisioned"));
    CHECK(b.get(r.header("location")).body.find("Ask an administrator") != std::string::npos);
    CHECK_EQ(b.get("/api/me").status, 401);
    CHECK_EQ(app.count("SELECT COUNT(*) FROM users WHERE email IS NOT NULL"), 0);
    CHECK_EQ(app.count("SELECT COUNT(*) FROM identities"), 0);
    CHECK_EQ(app.count("SELECT COUNT(*) FROM oidc_states"), 0);
}
