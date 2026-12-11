// Port of tests/security/test_auth.py (slice X1). Regression tests for the phase-4 authentication review
// (docs/SECURITY.md, "Authentication review"). Ids AUTH-n as in that section.
//
// Python built the app of tests/unit/conftest.py in process (AuthService + routes + mock_oidc.py). Here:
// - account and rate-limit cases run in process on the sign-in package (AuthCore, Users, RateLimiter) with the
//   feat_auth test app (cpp/tests/feat_auth/fakes.hpp: Site / App / Client, the same wiring as build_app);
// - single sign-on round trips run against the server binary in server mode with the kit's MockOIDC, the accounts
//   arranged through feat_auth::Users on the server's own database (svc.users in Python);
// - the two cases that changed objects behind the configuration check (AUTH-5 run time, AUTH-6 Entra preset at the
//   mock) run in process on feat_authx::OIDC, whose Options carry the seams (entra_login) Python monkeypatched.
#if !ASTRALA_WINDOWS
#include <sys/stat.h>
#endif

#include <algorithm>
#include <condition_variable>
#include <format>
#include <functional>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "astrala/app/pipeline.hpp"
#include "astrala/crypto/password.hpp"
#include "astrala/crypto/totp.hpp"
#include "feat_auth/fakes.hpp"
#include "astrala/base/fs.hpp"
#include "kit/kit.hpp"
#include "kit/mock_oidc.hpp"
#include "oidc.hpp"

namespace kit = astrala::kit;
namespace fa = astrala::feat_auth;
namespace ax = astrala::feat_authx;
namespace app = astrala::app;
using astrala::Json;
using kit::J;
using kit::obj;
using kit::arr;

namespace {

const std::string PW = "a perfectly fine passphrase";

// Runs fn(i) in n threads that start together; returns the results.
template <class T>
std::vector<T> in_parallel(int n, const std::function<T(int)>& fn) {
    std::vector<T> out(static_cast<std::size_t>(n));
    std::mutex m;
    std::condition_variable cv;
    int waiting = 0;
    {
        std::vector<std::jthread> threads;
        for (int i = 0; i < n; ++i)
            threads.emplace_back([&, i] {
                {
                    std::unique_lock lock(m);
                    if (++waiting == n) cv.notify_all();
                    cv.wait(lock, [&] { return waiting == n; });
                }
                out[static_cast<std::size_t>(i)] = fn(i);
            });
    }
    return out;
}

app::Config site_cfg(int max_attempts = 5, int lockout = 15) {
    auto c = authtest::server_cfg();
    c.auth.login_max_attempts = max_attempts;
    c.auth.lockout_minutes = lockout;
    return c;
}

Json create_user(authtest::Site& s, std::string_view email, std::string_view role = "user", bool verified = true,
                 std::optional<std::string> password = PW) {
    fa::Users::CreateOptions o;
    o.role = Json(role);
    o.password = std::move(password);
    o.email_verified = verified;
    auto u = s.core->users().create(Json(email), o);
    if (!u) kit::fail("users.create failed: " + u.error().message);
    return *u;
}

// ---------------------------------------------------------------- single sign-on against the server binary
struct SsoSite {
    kit::MockOIDC& mock;
    std::uint16_t port;
    kit::stdfs::path data;
    std::unique_ptr<kit::Server> server;
    app::Config cfg;   // the same [auth] values, for Users on the server's database
    std::optional<astrala::db::Database> db;
    std::unique_ptr<fa::Users> users;

    SsoSite(kit::MockOIDC& m, const std::string& name, const std::string& auth_toml, const std::string& provider_toml = {})
        : mock(m), port(kit::free_port()) {
        data = kit::make_data(name, {.lfm = false});
        const std::string toml = std::format(
            "mode = \"server\"\n[server]\nhost = \"127.0.0.1\"\nport = {}\npublic_url = \"http://127.0.0.1:{}\"\n"
            "[auth]\n{}\n[[auth.oidc]]\nid = \"mock\"\npreset = \"generic\"\nname = \"Mock IdP\"\nissuer = \"{}\"\n"
            "client_id = \"{}\"\nclient_secret_env = \"ASTRALA_TEST_OIDC_SECRET\"\n{}",
            port, port, auth_toml, m.issuer(), m.client_id, provider_toml);
        kit::write_file(data / "astrala.toml", toml);
        server = std::make_unique<kit::Server>(
            data, kit::ServerOptions{.args = {"--config", (data / "astrala.toml").string()},
                                     .env = {{"ASTRALA_TEST_OIDC_SECRET", m.client_secret}},
                                     .port = port});
        server->start();
        auto d = astrala::db::Database::open(data / "astrala.db");
        if (!d) kit::fail("cannot open the server's database");
        db.emplace(std::move(*d));
        cfg = authtest::server_cfg();
        users = std::make_unique<fa::Users>(*db, cfg, [] { return kit::wall_s(); }, astrala::crypto::kPasswordScrypt);
    }
    ~SsoSite() { server->stop(); }
    std::string base() const { return server->base(); }
    kit::Http client() const { return kit::Http(base()); }
    Json create(std::string_view email, std::string_view role = "user", bool verified = true,
                std::optional<std::string> password = PW) {
        fa::Users::CreateOptions o;
        o.role = Json(role);
        o.password = std::move(password);
        o.email_verified = verified;
        auto u = users->create(Json(email), o);
        if (!u) kit::fail("users.create failed: " + u.error().message);
        return *u;
    }
    std::string identity_owner() {
        auto r = db->one("SELECT user_id FROM identities");
        return (r && *r) ? std::string((*r)->text_or("user_id", "")) : std::string();
    }
};

std::string path_and_query(const std::string& url) {
    const auto scheme = url.find("://");
    const auto slash = url.find('/', scheme == std::string::npos ? 0 : scheme + 3);
    return slash == std::string::npos ? "/" : url.substr(slash);
}

// /auth/oidc/<p>/start -> the provider's /authorize (a separate browser, no cookies) -> the callback, as Python's sso().
kit::Response sso(kit::Http& client, std::string_view provider = "mock") {
    const auto start = client.get(std::format("/auth/oidc/{}/start", provider));
    if (start.status_code != 302) kit::fail(std::format("start: {} {}", start.status_code, start.text.substr(0, 200)));
    kit::Http browser;
    const auto back = browser.get(start.location());
    return client.get(path_and_query(back.location()));
}

kit::MockOIDC& fresh_mock(std::unique_ptr<kit::MockOIDC>& holder) {
    holder = std::make_unique<kit::MockOIDC>();
    holder->start();
    return *holder;
}

void need_server() {
    if (kit::server_bin().empty()) kit::skip("no server binary");
}

}   // namespace

// ---- AUTH-1: the sign-in lockout holds when the attempts arrive together
TEST(test_parallel_attempts_cannot_exceed_the_lockout) {
    authtest::Site site(site_cfg(3, 20));
    const Json user = create_user(site, "alice@example.com");
    // Python slowed check_password to 150 ms and counted the calls; here the production scrypt cost (~100 ms a
    // check) keeps every attempt in flight, and each tested password is one invalid_credentials answer.
    auto slow = astrala::crypto::hash_password(PW, astrala::crypto::kPasswordScrypt);
    REQUIRE(slow.has_value());
    REQUIRE(site.db.execute("UPDATE users SET password_hash=? WHERE id=?",
                            {astrala::db::Value(*slow), astrala::db::Value(user["id"].str())})
                .has_value());
    auto results = in_parallel<std::string>(24, [&](int i) {
        auto r = site.core->password_login(Json("alice@example.com"), Json(std::format("wrong guess number {}", i)), Json(nullptr),
                                           std::format("10.0.0.{}", i));
        return r ? std::string("ok") : r.error().code;
    });
    CHECK(std::ranges::none_of(results, [](const std::string& r) { return r == "ok"; }));   // all AuthError
    const auto checked = std::ranges::count(results, std::string("invalid_credentials"));
    ASSERT_MSG(checked <= 3, std::format("{} passwords were tested, the limit is 3", checked));
    CHECK(std::set<std::string>(results.begin(), results.end()) == std::set<std::string>({"invalid_credentials", "rate_limited"}));
    // ... and the address is now locked, for the right password too
    auto locked = site.core->password_login(Json("alice@example.com"), Json(PW), Json(nullptr), "10.0.0.99");
    REQUIRE(!locked.has_value());
    CHECK(locked.error().code == "locked" && locked.error().status == 429);
}

TEST(test_a_successful_sign_in_gives_its_slot_back) {
    authtest::Site site(site_cfg(3));
    (void)create_user(site, "alice@example.com");
    for (int i = 0; i < 10; ++i) {   // many good sign-ins from one address never trip either limit
        auto r = site.core->password_login(Json("alice@example.com"), Json(PW), Json(nullptr), "10.0.0.1");
        CHECK(r && r->text_or("email", "") == "alice@example.com");
    }
    CHECK_EQ(site.count("SELECT COUNT(*) n FROM rate_events"), 0);
}

TEST(test_rate_limiter_is_atomic_and_releasable) {
    authtest::Site site;   // ensure_schema
    fa::RateLimiter limiter(site.db, site.clock.fn());
    auto results = in_parallel<int>(40, [&](int) { return limiter.hit("bucket", 5, 60).first ? 1 : 0; });
    CHECK_EQ(std::ranges::count(results, 1), 5);
    auto slot = limiter.reserve("other", 1, 60);
    REQUIRE(slot.has_value());
    auto second = limiter.reserve("other", 1, 60);
    CHECK(slot->has_value() && second && !second->has_value());
    limiter.release(*slot);
    auto again = limiter.reserve("other", 1, 60);
    CHECK(again && again->has_value());
    auto zero = limiter.reserve("zero", 0, 60);
    CHECK(zero && !zero->has_value());
}

TEST(test_one_authenticator_code_signs_in_once_even_in_parallel) {
    authtest::Site site(site_cfg(50));
    const Json user = create_user(site, "alice@example.com");
    const std::string secret = *astrala::crypto::totp_new_secret();
    REQUIRE(site.core->users().set_totp(user["id"].str(), secret).has_value());
    const std::string code = *astrala::crypto::totp_code_at(secret, site.clock.t);
    auto results = in_parallel<std::string>(8, [&](int) {
        auto r = site.core->password_login(Json("alice@example.com"), Json(PW), Json(code), "10.0.0.1");
        return r ? std::string("ok") : r.error().code;
    });
    CHECK_EQ(std::ranges::count(results, std::string("ok")), 1);
    std::set<std::string> errors;
    for (const auto& r : results)
        if (r != "ok") errors.insert(r);
    CHECK(errors == std::set<std::string>({"invalid_totp"}));
}

TEST(test_reauthentication_attempts_are_bounded_in_parallel) {
    authtest::Site site(site_cfg(3));
    (void)create_user(site, "alice@example.com");
    authtest::App a(site);
    authtest::Client client(a);
    REQUIRE(client.login("alice@example.com").status == 200);
    const auto csrf = client.csrf();
    for (int i = 0; i < 3; ++i) {
        const auto r = client.json("PUT", "/api/me/password",
                                   obj({{"current_password", std::format("wrong {}", i)}, {"new_password", PW + " 2"}}), csrf);
        CHECK_EQ(r.status, 403);
    }
    const auto r = client.json("PUT", "/api/me/password", obj({{"current_password", PW}, {"new_password", PW + " 2"}}), csrf);
    CHECK_EQ(r.status, 429);   // the right password does not get through a full bucket
    CHECK(site.core->users().check_password(*site.core->users().row_by_email(Json("alice@example.com")), PW));   // unchanged
}

// ---- AUTH-2: the redirect after a failed single sign-on does not tell account states apart
TEST(test_sso_redirect_does_not_reveal_account_state) {
    need_server();
    std::unique_ptr<kit::MockOIDC> holder;
    auto& mock = fresh_mock(holder);
    std::set<std::string> locations, pages;
    {   // (a) no account and none may be created
        SsoSite s(mock, "auth-sso-a", "auto_provision = false");
        auto c = s.client();
        locations.insert(sso(c).location());
    }
    {   // (b) an account exists but may not be linked (its address was never verified)
        SsoSite s(mock, "auth-sso-b", "auto_provision = false");
        (void)s.create("alice@example.com", "user", false);
        auto c = s.client();
        locations.insert(sso(c).location());
    }
    {   // (c) the account exists, is linked, and has been disabled
        SsoSite s(mock, "auth-sso-c", "");
        auto c = s.client();
        CHECK_EQ(sso(c).location(), "/");
        const Json alice = *s.users->by_email(Json("alice@example.com"));
        REQUIRE(s.users->update(alice["id"].str(), obj({{"disabled", true}})).has_value());
        kit::Http fresh(s.base());
        locations.insert(sso(fresh).location());
        CHECK(locations == std::set<std::string>({"/login?error=no_account"}));
        for (const char* code : {"not_provisioned", "link_refused", "account_disabled"}) {
            const std::string text = c.get(std::format("/login?error={}", fa::public_sso_code(code))).text;
            const auto at = text.find("page-error");
            REQUIRE(at != std::string::npos);
            pages.insert(text.substr(at + 10, 200));
        }
        CHECK_EQ(pages.size(), std::size_t{1});
    }
}

PARAM_TEST(test_sso_redirect_does_not_say_which_check_failed, Json,
           {{"knobs0", J(R"({"nonce": "attacker-nonce"})")},
            {"knobs1", J(R"({"wrong_signature": true})")},
            {"knobs2", J(R"({"alg": "none"})")},
            {"knobs3", J(R"({"audience": "some-other-client"})")},
            {"knobs4", J(R"({"issuer": "https://evil.example"})")},
            {"knobs5", J(R"({"token_error": true})")}}) {
    need_server();
    std::unique_ptr<kit::MockOIDC> holder;
    auto& mock = fresh_mock(holder);
    SsoSite s(mock, "auth-sso-knobs", "");
    for (const auto& [k, v] : param.members()) mock.set_knob(k, v);
    auto c = s.client();
    CHECK_EQ(sso(c).location(), "/login?error=failed");
    CHECK_EQ(c.get("/api/me").status_code, 401);
}

TEST(test_public_sso_codes_are_a_closed_set) {
    const std::vector<std::string> internal{"bad_state", "bad_nonce", "bad_id_token", "bad_userinfo", "bad_callback",
                                            "token_exchange_failed", "link_refused", "not_provisioned", "account_disabled",
                                            "domain_not_allowed", "tenant_not_allowed", "provider_misconfigured",
                                            "provider_unreachable", "email_unverified", "email_required", "provider_error",
                                            "rate_limited", "anything-else"};
    std::set<std::string> pub;
    for (const auto& c : internal) pub.insert(std::string(fa::public_sso_code(c)));
    CHECK(pub == std::set<std::string>({"failed", "no_account", "not_permitted", "provider_unreachable", "email_unverified",
                                        "email_required", "provider_error", "rate_limited"}));
    for (const auto& p : pub) ASSERT_MSG(fa::login_error(p).has_value(), p);   // public <= LOGIN_ERRORS
}

// ---- AUTH-3: request text in the log cannot start a new log line
TEST(test_provider_id_cannot_forge_log_lines) {
    need_server();
    std::unique_ptr<kit::MockOIDC> holder;
    auto& mock = fresh_mock(holder);
    SsoSite s(mock, "auth-log", "");
    // httpx sends "[" percent-encoded (%5B); a raw "[" in the request target is a 400 before routing
    const auto raw = kit::raw_request(
        s.port,
        std::format("GET /auth/oidc/x%0A2026-01-01%20auth:%20admin%20signed%20in%1b%5B2K/callback?state=s&code=c HTTP/1.1\r\n"
                    "Host: 127.0.0.1:{}\r\nConnection: close\r\n\r\n",
                    s.port));
    CHECK_EQ(kit::parse_raw_response(raw).status_code, 404);
    kit::sleep_s(0.3);
    const std::string log = kit::read_log(s.data);
    std::vector<std::string> lines;
    std::size_t start = 0;
    while (start < log.size()) {
        const auto end = log.find('\n', start);
        const std::string line = log.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (line.find("single sign-on failed") != std::string::npos) lines.push_back(line);
        if (line.starts_with("2026-01-01")) lines.push_back("FORGED: " + line);
        if (end == std::string::npos) break;
        start = end + 1;
    }
    REQUIRE(lines.size() == 1);
    CHECK(lines[0].find('\r') == std::string::npos && lines[0].find('\x1b') == std::string::npos);
    CHECK(lines[0].find("\\n") != std::string::npos);   // the break is shown, escaped
}

// ---- AUTH-4: an address that was only claimed gives way to its proven owner
TEST(test_squatted_address_goes_to_the_proven_owner_without_a_merge) {
    need_server();
    std::unique_ptr<kit::MockOIDC> holder;
    auto& mock = fresh_mock(holder);
    SsoSite s(mock, "auth-squat", "registration = \"open\"");
    auto client = s.client();
    kit::Http squatter(s.base());
    const auto form = squatter.get("/auth/register");
    const auto at = form.text.find("name=\"form_token\" value=\"");
    REQUIRE(at != std::string::npos);
    const auto vstart = at + std::string_view("name=\"form_token\" value=\"").size();
    const std::string token = form.text.substr(vstart, form.text.find('"', vstart) - vstart);
    const auto r = squatter.post("/auth/register", {.data = {{"email", "alice@example.com"}, {"name", "Not Alice"},
                                                             {"password", PW}, {"confirm", PW}, {"form_token", token}}});
    CHECK(r.status_code == 303 && squatter.get("/api/me").status_code == 200);
    const std::string squat_id = squatter.get("/api/me").json()["id"].str();
    auto key = s.users->create_api_key(squat_id, Json("kept for later"), Json(nullptr), Json(nullptr));
    REQUIRE(key.has_value());
    const std::string raw_key = key->first;

    CHECK_EQ(sso(client).location(), "/");   // the real Alice arrives through the identity provider
    const Json me = client.get("/api/me").json();
    CHECK(me["email"] == Json("alice@example.com") && me["id"] != Json(squat_id) && me["has_password"] == Json(false));
    // nothing of the first account leads into Alice's: session, password and API key are all dead
    CHECK_EQ(squatter.get("/api/me").status_code, 401);
    kit::Http fresh(s.base());
    CHECK_EQ(fresh.post("/auth/login", {.json = obj({{"email", "alice@example.com"}, {"password", PW}})}).status_code, 401);
    auto found = s.users->find_api_key(raw_key);
    CHECK(found && !found->has_value());
    const Json old = *s.users->get(squat_id);
    CHECK(old["disabled"] == Json(true) && old["email"].str().ends_with("@set-aside.invalid") &&
          old["email"].str().find("alice=example.com") != std::string::npos);
    CHECK(old["has_password"] == Json(false) && old["providers"] == J("[]"));
    CHECK_EQ(s.identity_owner(), me["id"].str());
}

TEST(test_an_unverified_administrator_is_never_set_aside) {
    need_server();
    std::unique_ptr<kit::MockOIDC> holder;
    auto& mock = fresh_mock(holder);
    SsoSite s(mock, "auth-unverified-admin", "");
    const Json admin = s.create("alice@example.com", "admin", false);
    auto c = s.client();
    CHECK_EQ(sso(c).location(), "/login?error=no_account");
    const Json now = *s.users->get(admin["id"].str());
    CHECK(now["disabled"] == Json(false) && now["email"] == Json("alice@example.com"));
}

TEST(test_an_administrator_can_vouch_for_an_address) {
    need_server();
    std::unique_ptr<kit::MockOIDC> holder;
    auto& mock = fresh_mock(holder);
    SsoSite s(mock, "auth-vouch", "auto_provision = false");
    (void)s.create("root@example.com", "admin", true);
    const Json local = s.create("alice@example.com", "user", false);
    kit::Http admin(s.base());
    CHECK_EQ(admin.post("/auth/login", {.json = obj({{"email", "root@example.com"}, {"password", PW}})}).status_code, 200);
    const std::string csrf = admin.get("/api/me").json()["csrf"].str();
    auto client = s.client();
    CHECK_EQ(sso(client).location(), "/login?error=no_account");
    const auto r = admin.put("/api/admin/users/" + local["id"].str(),
                             {.json = obj({{"email_verified", true}}), .headers = {{"X-CSRF-Token", csrf}}});
    CHECK(r.status_code == 200 && r.json()["user"]["email_verified"] == Json(true));
    CHECK_EQ(admin.put("/api/admin/users/" + local["id"].str(),
                       {.json = obj({{"email_verified", "yes"}}), .headers = {{"X-CSRF-Token", csrf}}})
                 .status_code,
             400);
    kit::Http fresh(s.base());
    CHECK_EQ(sso(fresh).location(), "/");
    CHECK_EQ(s.identity_owner(), local["id"].str());
}

// ---- AUTH-5: an ID-token provider without an issuer is refused, at start and at run time
TEST(test_jwks_without_issuer_is_a_config_error) {
    const auto dir = kit::tmp_path();
    auto load = [&](const std::string& provider) {
        const auto f = dir / ("astrala-" + kit::random_hex(4) + ".toml");
        kit::write_file(f, "mode = \"server\"\n[server]\nhost = \"0.0.0.0\"\npublic_url = \"http://localhost\"\n[[auth.oidc]]\n" + provider);
        return app::load_config(f.string(), dir.string());
    };
    const std::string manual = "id = \"corp\"\npreset = \"generic\"\nclient_id = \"c\"\nauth_url = \"https://idp.example/authorize\"\n"
                               "token_url = \"https://idp.example/token\"\n";
    const auto bad = load(manual + "jwks_uri = \"https://idp.example/jwks\"\n");
    REQUIRE(!bad.has_value());   // ConfigError
    ASSERT_MSG(bad.error().message.find("jwks_uri without issuer") != std::string::npos, bad.error().message);
    const auto with_issuer = load(manual + "jwks_uri = \"https://idp.example/jwks\"\nissuer = \"https://idp.example\"\n");   // fine
    ASSERT_MSG(with_issuer.has_value(), with_issuer ? std::string() : with_issuer.error().message);
    const auto plain = load(manual + "userinfo_url = \"https://idp.example/userinfo\"\n");   // plain OAuth 2.0: fine
    ASSERT_MSG(plain.has_value(), plain ? std::string() : plain.error().message);
}

// A configuration built by hand, past the configuration check (Python: object.__setattr__ on the provider).
TEST(test_issuerless_id_token_provider_never_starts_a_sign_in) {
    kit::MockOIDC mock;
    mock.start();
    auto cfg = authtest::server_cfg();
    app::OidcProvider p;
    p.id = "mock";
    p.name = "Mock IdP";
    p.client_id = mock.client_id;
    p.client_secret_env = "ASTRALA_TEST_OIDC_SECRET";
    p.issuer = "";
    p.auth_url = mock.issuer() + "/authorize";
    p.token_url = mock.issuer() + "/token";
    p.jwks_uri = mock.issuer() + "/jwks";
    cfg.auth.oidc.push_back(p);
    authtest::Site site(cfg);
    ax::OIDC::Options o;
    o.getenv = [&](std::string_view n) -> std::optional<std::string> {
        if (n == "ASTRALA_TEST_OIDC_SECRET") return mock.client_secret;
        return std::nullopt;
    };
    ax::OIDC oidc(site.cfg, site.db, site.core->users(), o);
    auto r = oidc.start("mock", "/");
    REQUIRE(!r.has_value());
    // the route answers 303 to /login?error=<public code>
    CHECK_EQ(std::format("/login?error={}", fa::public_sso_code(r.error().code)), "/login?error=provider_unreachable");
}

// ---- AUTH-6: personal Microsoft accounts choose their own address: listing their tenant does not verify it
TEST(test_personal_microsoft_account_address_is_not_trusted) {
    kit::MockOIDC mock;
    mock.start();
    const std::string msa(ax::kMsaTenant);
    auto cfg = authtest::server_cfg();
    cfg.auth.admin_emails = {"alice@example.com"};
    app::OidcProvider p;
    p.id = "mock";
    p.preset = "entra";
    p.name = "Mock IdP";
    p.client_id = mock.client_id;
    p.client_secret_env = "ASTRALA_TEST_OIDC_SECRET";
    p.tenant = "common";
    p.allowed_tenants = {msa};
    cfg.auth.oidc.push_back(p);
    authtest::Site site(cfg);
    ax::OIDC::Options o;
    o.entra_login = mock.issuer();   // ENTRA_LOGIN and the preset's issuer at the mock
    o.getenv = [&](std::string_view n) -> std::optional<std::string> {
        if (n == "ASTRALA_TEST_OIDC_SECRET") return mock.client_secret;
        return std::nullopt;
    };
    ax::OIDC oidc(site.cfg, site.db, site.core->users(), o);
    auto sign_in = [&]() -> bool {   // sso(client).headers["location"] == "/"
        auto st = oidc.start("mock", "/");
        if (!st) return false;
        kit::Http browser;
        const auto back = browser.get(st->first).location();
        auto param = [&](std::string_view name) -> std::optional<std::string> {
            const std::string key = std::string(name) + "=";
            auto q = back.find('?');
            while (q != std::string::npos) {
                const auto s = q + 1;
                const auto e = back.find('&', s);
                const std::string kv = back.substr(s, e == std::string::npos ? std::string::npos : e - s);
                if (kv.starts_with(key)) return kit::url_unquote(kv.substr(key.size()));
                q = e;
            }
            return std::nullopt;
        };
        ax::OIDC::CallbackParams cp;
        cp.state = param("state");
        cp.code = param("code");
        auto r = oidc.callback("mock", cp, st->second);
        return r.has_value() && r->second == "/";
    };
    mock.set_knob("tid", Json(msa));
    mock.set_knob("issuer", Json(std::format("{}/{}/v2.0", mock.issuer(), msa)));
    mock.set_knob("email_verified", Json(nullptr));
    CHECK(sign_in());
    const Json alice = *site.core->users().by_email(Json("alice@example.com"));
    CHECK(alice["email_verified"] == Json(false) && alice["role"] == Json("user"));   // no admin_emails promotion on a claim
    mock.set_knob("sub", Json("bob"));
    mock.set_knob("email", Json("bob@example.com"));
    mock.set_knob("extra_claims", obj({{"xms_edov", true}}));
    CHECK(sign_in());
    CHECK_EQ((*site.core->users().by_email(Json("bob@example.com")))["email_verified"], Json(true));   // Microsoft vouches
}

// ---- smaller points from the review
TEST(test_set_aside_frees_the_address_and_keeps_it_readable) {
    authtest::Site site;
    const Json u = create_user(site, "A.Very.Long.Local.Part.Indeed.For.A.Mailbox.Name.That.Goes.On@Example.com");
    REQUIRE(site.core->users().set_aside(u["id"].str()).has_value());
    const auto row = *site.core->users().row(u["id"].str());
    REQUIRE(row.has_value());
    const std::string email(row->text_or("email", ""));
    const std::string local = email.substr(0, email.find('@')), domain = email.substr(email.find('@') + 1);
    CHECK(domain == "set-aside.invalid" && local.size() <= 64 && row->int_or("disabled", -1) == 1 &&
          row->is_null("password_hash"));
    CHECK(create_user(site, "a.very.long.local.part.indeed.for.a.mailbox.name.that.goes.on@example.com")["id"] != u["id"]);
    (void)site.core->users().set_aside("owner");   // the built-in owner is never touched
    const auto owner = *site.core->users().row("owner");
    REQUIRE(owner.has_value());
    CHECK_EQ(owner->int_or("disabled", -1), 0);
}

TEST(test_loggable_escapes_everything_unprintable) {
    const std::string hostile = std::string("a\nb\r") + std::string(1, '\0') + "\x1b[31m" + "\xe2\x80\xa8" + "\xc3\xa9";
    CHECK_EQ(fa::loggable(hostile), "'a\\nb\\r\\x00\\x1b[31m\\u2028\\xe9'");
    CHECK_EQ(fa::loggable(std::string(500, 'x')).size(), std::size_t{34});
}

TEST(test_selfcheck_flags_secret_files_others_can_read) {
    const auto scratch = kit::tmp_path();
    const auto secret = scratch / "apple-client-secret.jwt";
    kit::write_file(secret, "not a real secret");
#if ASTRALA_WINDOWS
    (void)astrala::fs::set_mode(secret, 0644);
#else
    ::chmod(secret.c_str(), 0644);
#endif
    auto cfg = authtest::server_cfg();
    app::OidcProvider p;
    p.id = "corp";
    p.issuer = "https://idp.example";
    p.client_id = "c";
    p.client_secret_file = secret.string();
    cfg.auth.oidc.push_back(p);
    auto ids = [&] {
        std::map<std::string, Json> out;
        for (const auto& i : app::selfcheck::run(cfg, cfg.server.host, std::nullopt, nullptr, scratch.string()))
            out[i["id"].str()] = i;
        return out;
    };
    auto now = ids();
    REQUIRE(now.contains("secret_files"));
    CHECK(now["secret_files"]["level"] == Json("warning") && now["secret_files"]["detail"].str().find("corp") != std::string::npos);
    std::string all;
    for (const auto& [k, v] : now) all += v.dump();
    CHECK(all.find("not a real secret") == std::string::npos);   // the check looks at permissions, never at content
#if ASTRALA_WINDOWS
    (void)astrala::fs::set_mode(secret, 0600);
#else
    ::chmod(secret.c_str(), 0600);
#endif
    CHECK(!ids().contains("secret_files"));
}

KIT_MAIN
