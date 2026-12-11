// Single sign-on through the real server pipeline and routes against the fake provider (port of the HTTP cases of
// tests/unit/test_oidc.py and the OIDC cases of tests/security/test_auth.py).
#include <format>

#include "astrala/crypto/hash.hpp"
#include "harness.hpp"
#include "test.hpp"
#include "db/win_posix.hpp"

using namespace axtest;
using astrala::Json;

namespace {

bool failed(App& app, const HttpReply& r, std::string_view code) {
    const std::string expected = "/login?error=" + std::string(astrala::feat_auth::public_sso_code(code));
    bool ok = r.status == 303 && r.header("location") == expected && app.last_failure() == code;
    for (const auto& [k, v] : r.headers) {
        if (k == "set-cookie" && v.starts_with("astrala_session=") && v.find("Max-Age=0") == std::string::npos) ok = false;
    }
    if (!ok) std::fputs(std::format("  failed(): status {} location {} reason {} (wanted {})\n", r.status, r.header("location"),
                                    app.last_failure(), code).c_str(), stderr);
    return ok;
}

Json arr(std::initializer_list<const char*> items) {
    Json a = Json::array();
    for (const char* i : items) a.push_back(Json(i));
    return a;
}

Json role_map() { return Json::object({{"astrala-admins", Json("admin")}, {"astrala-builders", Json("builder")}}); }

}   // namespace

TEST(flow_happy_path_end_to_end) {
    REQUIRE(Idp::get().ok());
    Idp::get().knobs(Json::object());
    App app({.auth = auth_with(mock_provider())});
    REQUIRE(app.ok());
    CHECK(app.error().empty());
    Browser b(app);
    auto page = b.get("/login");
    CHECK(page.body.find("href=\"/auth/oidc/mock/start?next=/\"") != std::string::npos);
    CHECK(page.body.find("Continue with Mock IdP") != std::string::npos);
    auto start = b.get("/auth/oidc/mock/start");
    REQUIRE(start.status == 302);
    const std::string loc = start.header("location");
    CHECK(loc.starts_with(Idp::get().issuer() + "/authorize?"));
    CHECK_EQ(query_param(loc, "redirect_uri"), std::string("http://localhost/auth/oidc/mock/callback"));
    CHECK_EQ(query_param(loc, "code_challenge_method"), std::string("S256"));
    CHECK(query_param(loc, "state").size() >= 43 && query_param(loc, "nonce").size() >= 43);
    CHECK_EQ(query_param(loc, "code_challenge").size(), std::size_t{43});
    CHECK_EQ(start.header("cache-control"), std::string("no-store"));
    // routes.py sets no-referrer, but server.py's guard then runs security.apply_headers on every response without a
    // CSP, which overwrites it with same-origin; the effective header (one, not two) is the server's.
    int referrer = 0;
    for (const auto& [k, v] : start.headers) referrer += k == "referrer-policy" ? 1 : 0;
    CHECK_EQ(referrer, 1);
    CHECK_EQ(start.header("referrer-policy"), std::string("same-origin"));
    const std::string set = start.header("set-cookie");
    CHECK(set.starts_with("astrala_oidc=" + query_param(loc, "state")));
    CHECK(set.find("HttpOnly") != std::string::npos && set.find("SameSite=lax") != std::string::npos && set.find("Max-Age=600") != std::string::npos);
    auto auth = idp_get(path_of(loc));
    REQUIRE(auth.status == 302);
    auto done = b.get(path_of(auth.header("location")));
    CHECK_EQ(done.status, 303);
    CHECK_EQ(done.header("location"), std::string("/"));
    bool cleared = false;
    for (const auto& [k, v] : done.headers) cleared = cleared || (k == "set-cookie" && v.starts_with("astrala_oidc=") && v.find("Max-Age=0") != std::string::npos);
    // Both cookies arrive (fixed core defect, 2026-12-09: several Set-Cookie headers used to collapse to the last).
    CHECK(cleared);
    bool session = false;
    for (const auto& [k, v] : done.headers) session = session || (k == "set-cookie" && v.starts_with("astrala_session="));
    CHECK(session);
    CHECK_EQ(app.count("SELECT COUNT(*) FROM oidc_states"), 0);
    auto me = b.get("/api/me").json();
    CHECK_EQ(me["email"].str(), std::string("alice@example.com"));
    CHECK_EQ(me["name"].str(), std::string("Alice Example"));
    CHECK_EQ(me["role"].str(), std::string("user"));
    CHECK_EQ(me["via"].str(), std::string("session"));
    CHECK_EQ(app.count("SELECT COUNT(*) FROM identities WHERE provider='mock' AND subject='mock-subject-1'"), 1);
    CHECK_EQ(app.count("SELECT email_verified FROM users WHERE email='alice@example.com'"), 1);
    CHECK_EQ(Idp::get().stats()["jwks_fetches"].int_or(-1), 1);
}

TEST(flow_next_is_kept_but_only_on_site) {
    Idp::get().knobs(Json::object());
    App app({.auth = auth_with(mock_provider())});
    Browser b(app);
    CHECK_EQ(sso(b, "mock", "/chat/42?tab=files").header("location"), std::string("/chat/42?tab=files"));
    for (const char* evil : {"https://evil.test/", "//evil.test", "/\\evil.test"}) {
        Browser f(app);
        CHECK_EQ(sso(f, "mock", evil).header("location"), std::string("/"));
    }
}

TEST(flow_returning_user_matched_by_subject_and_session_rotates) {
    Idp::get().knobs(Json::object());
    App app({.auth = auth_with(mock_provider())});
    Browser b(app);
    sso(b);
    const std::string first = b.get("/api/me").jstr("id");
    const auto old = b.cookie("astrala_session");
    Idp::get().knobs(Json::object({{"email", Json("alice.renamed@example.com")}}), false);
    sso(b);
    CHECK(b.cookie("astrala_session") != old);
    CHECK_EQ(b.get("/api/me").jstr("id"), first);
    Browser stale(app);
    stale.set_cookie("astrala_session", *old);
    CHECK_EQ(stale.get("/api/me").status, 401);
    CHECK_EQ(app.count("SELECT COUNT(*) FROM users WHERE email IS NOT NULL"), 1);
    CHECK_EQ(app.count("SELECT COUNT(*) FROM identities"), 1);
}

TEST(flow_state_checks) {
    Idp::get().knobs(Json::object());
    App app({.auth = auth_with(mock_provider())});
    // wrong state, missing state
    {
        Browser b(app);
        auto start = b.get("/auth/oidc/mock/start");
        const std::string cb = path_of(idp_get(path_of(start.header("location"))).header("location"));
        std::string tampered = cb;
        tampered.replace(tampered.find("state="), 6, "state=x");
        CHECK(failed(app, b.get(tampered), "bad_state"));
        CHECK(failed(app, b.get(cb.substr(0, cb.find("&state="))), "bad_state"));
        CHECK_EQ(b.get("/api/me").status, 401);
    }
    // replay: never reaches the provider again
    {
        Browser b(app);
        auto start = b.get("/auth/oidc/mock/start");
        const std::string cb = path_of(idp_get(path_of(start.header("location"))).header("location"));
        CHECK_EQ(b.get(cb).status, 303);
        const auto calls = Idp::get().stats()["calls"].size();
        CHECK(failed(app, b.get(cb), "bad_state"));
        CHECK_EQ(Idp::get().stats()["calls"].size(), calls);
    }
    // bound to the browser that started (login CSRF)
    {
        Browser attacker(app), victim(app);
        auto start = attacker.get("/auth/oidc/mock/start");
        const std::string cb = path_of(idp_get(path_of(start.header("location"))).header("location"));
        CHECK(failed(app, victim.get(cb), "bad_state"));
        CHECK_EQ(victim.get("/api/me").status, 401);
        CHECK(failed(app, attacker.get(cb), "bad_state"));   // burnt for everyone
        Browser one(app), two(app);
        const std::string cb1 = path_of(idp_get(path_of(one.get("/auth/oidc/mock/start").header("location"))).header("location"));
        (void)two.get("/auth/oidc/mock/start");
        CHECK(failed(app, two.get(cb1), "bad_state"));
    }
}

TEST(flow_state_of_another_provider_is_refused) {
    Idp::get().knobs(Json::object());
    Json other = mock_provider(Json::object({{"id", Json("other")}}));
    Json a = auth_with(mock_provider());
    a.find_mutable("oidc")->push_back(other);
    App app({.auth = a});
    Browser b(app);
    std::string cb = path_of(idp_get(path_of(b.get("/auth/oidc/other/start").header("location"))).header("location"));
    cb.replace(cb.find("/oidc/other/"), 12, "/oidc/mock/");
    CHECK(failed(app, b.get(cb), "bad_state"));
}

TEST(flow_id_token_rejections) {
    struct Case {
        Json knobs;
        std::string code;
    };
    const std::vector<Case> cases{
        {Json::object({{"nonce", Json("attacker-nonce")}}), "bad_nonce"},
        {Json::object({{"nonce", Json("")}}), "bad_nonce"},
        {Json::object({{"wrong_signature", Json(true)}}), "bad_id_token"},
        {Json::object({{"unknown_kid", Json(true)}}), "bad_id_token"},
        {Json::object({{"alg", Json("none")}}), "bad_id_token"},
        {Json::object({{"alg", Json("HS256")}}), "bad_id_token"},
        {Json::object({{"audience", Json("some-other-client")}}), "bad_id_token"},
        {Json::object({{"audience", arr({"some-other-client", "third"})}}), "bad_id_token"},
        {Json::object({{"audience", arr({"astrala-test-client", "other"})}}), "bad_id_token"},
        {Json::object({{"audience", arr({"astrala-test-client", "other"})}, {"azp", Json("other")}}), "bad_id_token"},
        {Json::object({{"azp", Json("other")}}), "bad_id_token"},
        {Json::object({{"issuer", Json("https://evil.example")}}), "bad_id_token"},
        {Json::object({{"expired", Json(true)}}), "bad_id_token"},
        {Json::object({{"omit_id_token", Json(true)}}), "bad_id_token"},
        {Json::object({{"sub", Json("")}}), "bad_id_token"},
        {Json::object({{"token_error", Json(true)}}), "token_exchange_failed"},
        {Json::object({{"email_verified", Json(false)}}), "email_unverified"},
        {Json::object({{"email", Json()}}), "email_required"},
        {Json::object({{"email", Json("not-an-email")}}), "email_required"},
        {Json::object({{"userinfo_sub", Json("someone-else")}, {"email_in_id_token", Json(false)}}), "bad_userinfo"},
    };
    App app({.auth = auth_with(mock_provider())});
    for (const auto& c : cases) {
        Idp::get().knobs(c.knobs);
        Browser b(app);
        CHECK(failed(app, sso(b), c.code));
        CHECK_EQ(b.get("/api/me").status, 401);
        CHECK_EQ(app.count("SELECT COUNT(*) FROM users WHERE email IS NOT NULL"), 0);
        CHECK_EQ(app.count("SELECT COUNT(*) FROM auth_sessions"), 0);
        auto page = b.get("/login?error=" + std::string(astrala::feat_auth::public_sso_code(c.code)));
        CHECK(page.status == 200 && page.body.find("page-error") != std::string::npos);
    }
    Idp::get().knobs(Json::object({{"audience", arr({"astrala-test-client", "other"})}, {"azp", Json("astrala-test-client")}}));
    Browser ok(app);
    CHECK_EQ(sso(ok).header("location"), std::string("/"));
}

TEST(flow_provider_errors_are_not_reflected) {
    Idp::get().knobs(Json::object({{"authorize_error", Json("access_denied")}}));
    App app({.auth = auth_with(mock_provider())});
    Browser b(app);
    auto r = sso(b);
    CHECK(failed(app, r, "provider_error"));
    auto page = b.get(r.header("location"));
    CHECK(page.body.find("cancelled or refused") != std::string::npos);
    CHECK(page.body.find("denied") == std::string::npos && page.body.find("<b>") == std::string::npos);
    // a hostile error parameter is never logged raw either
    for (const auto& line : app.log_lines()) CHECK(line.find('\n') == std::string::npos);
}

TEST(flow_discovery_and_secret_problems) {
    Idp::get().knobs(Json::object({{"discovery_issuer", Json("https://evil.example")}}));
    App app({.auth = auth_with(mock_provider())});
    Browser b(app);
    auto r = b.get("/auth/oidc/mock/start");
    CHECK_EQ(r.status, 303);
    CHECK_EQ(r.header("location"), std::string("/login?error=provider_unreachable"));
    Idp::get().knobs(Json::object());
    ::setenv("ASTRALA_TEST_OIDC_SECRET", "the-wrong-secret", 1);
    App app2({.auth = auth_with(mock_provider())});
    Browser b2(app2);
    CHECK(failed(app2, sso(b2), "token_exchange_failed"));
    ::unsetenv("ASTRALA_TEST_OIDC_SECRET");
    Browser b3(app2);
    CHECK(failed(app2, sso(b3), "provider_misconfigured"));
    ::setenv("ASTRALA_TEST_OIDC_SECRET", std::string(kClientSecret).c_str(), 1);
}

TEST(flow_unknown_disabled_and_rate_limited) {
    Idp::get().knobs(Json::object());
    App app({.auth = auth_with(mock_provider())});
    Browser b(app);
    CHECK_EQ(b.get("/auth/oidc/nope/start").status, 404);
    CHECK_EQ(b.get("/auth/oidc/nope/callback?code=x&state=y").status, 404);
    CHECK_EQ(b.post_form("/auth/oidc/mock/callback", "code=x&state=y").status, 405);   // not a form_post provider
    App limited({.auth = auth_with(mock_provider())});
    Browser l(limited);
    for (int i = 0; i < 30; ++i) CHECK_EQ(l.get("/auth/oidc/mock/start").status, 302);
    CHECK_EQ(l.get("/auth/oidc/mock/start").status, 429);
    CHECK_EQ(limited.count("SELECT COUNT(*) FROM oidc_states"), 30);
    App off({.auth = auth_with(mock_provider(Json::object({{"enabled", Json(false)}})))});
    Browser o(off);
    CHECK_EQ(o.get("/auth/oidc/mock/start").status, 404);
    CHECK(o.get("/login").body.find("Continue with") == std::string::npos);
}

TEST(flow_email_verification_rules) {
    Idp::get().knobs(Json::object({{"email_in_id_token", Json(false)}}));
    App app({.auth = auth_with(mock_provider(), Json::object({{"admin_emails", arr({"carol@example.com"})}}))});
    Browser b(app);
    CHECK_EQ(sso(b).header("location"), std::string("/"));
    CHECK_EQ(b.get("/api/me").jstr("email"), std::string("alice@example.com"));
    Idp::get().knobs(Json::object({{"email_verified", Json("false")}, {"sub", Json("another")}, {"email", Json("bob@example.com")}}));
    Browser b2(app);
    CHECK(failed(app, sso(b2), "email_unverified"));
    // not reported: may sign in, the address is not trusted (no admin_emails promotion)
    Idp::get().knobs(Json::object({{"email_verified", Json()}, {"sub", Json("c")}, {"email", Json("carol@example.com")}}));
    Browser b3(app);
    CHECK_EQ(sso(b3).header("location"), std::string("/"));
    CHECK_EQ(b3.get("/api/me").jstr("role"), std::string("user"));
    CHECK_EQ(app.count("SELECT email_verified FROM users WHERE email='carol@example.com'"), 0);
}

TEST(flow_domain_rules) {
    App app({.auth = auth_with(mock_provider(Json::object({{"allowed_domains", arr({"corp.example"})}})))});
    Idp::get().knobs(Json::object());
    Browser b(app);
    CHECK(failed(app, sso(b), "domain_not_allowed"));
    Idp::get().knobs(Json::object({{"email", Json("alice@corp.example")}}));
    CHECK_EQ(sso(b).header("location"), std::string("/"));
    Idp::get().knobs(Json::object({{"email", Json("eve@corp.example.evil.test")}, {"sub", Json("eve")}}));
    Browser e(app);
    CHECK(failed(app, sso(e), "domain_not_allowed"));
    Idp::get().knobs(Json::object({{"email", Json("mallory@corp.example")}, {"sub", Json("mallory")}, {"email_verified", Json()}}));
    Browser m(app);
    CHECK(failed(app, sso(m), "domain_not_allowed"));
    // the global list applies to existing links too
    App g({.auth = auth_with(mock_provider(), Json::object({{"allowed_email_domains", arr({"corp.example"})}}))});
    Idp::get().knobs(Json::object({{"email", Json("alice@corp.example")}}));
    Browser gb(g);
    CHECK_EQ(sso(gb).header("location"), std::string("/"));
    Idp::get().knobs(Json::object({{"email", Json("alice@elsewhere.example")}}));
    Browser gb2(g);
    CHECK(failed(g, sso(gb2), "domain_not_allowed"));
    // Google: the hosted-domain claim must name an allowed domain
    App gg({.auth = auth_with(mock_provider(Json::object({{"preset", Json("google")}, {"allowed_domains", arr({"corp.example"})}})))});
    Idp::get().knobs(Json::object({{"email", Json("alice@corp.example")}}));
    Browser g1(gg);
    CHECK(failed(gg, sso(g1), "domain_not_allowed"));
    Idp::get().knobs(Json::object({{"email", Json("alice@corp.example")}, {"hd", Json("corp.example")}}));
    CHECK_EQ(sso(g1).header("location"), std::string("/"));
}

TEST(flow_tenant_rule) {
    const char* a = "11111111-1111-4111-8111-111111111111";
    App app({.auth = auth_with(mock_provider(Json::object({{"preset", Json("entra")}, {"tenant", Json(a)}, {"allowed_tenants", arr({a})}})))});
    REQUIRE(app.ok());
    Browser b(app);
    Idp::get().knobs(Json::object({{"tid", Json("22222222-2222-4222-8222-222222222222")}}));
    CHECK(failed(app, sso(b), "tenant_not_allowed"));
    Idp::get().knobs(Json::object());
    CHECK(failed(app, sso(b), "tenant_not_allowed"));
    CHECK_EQ(app.count("SELECT COUNT(*) FROM users WHERE email IS NOT NULL"), 0);
    Idp::get().knobs(Json::object({{"tid", Json("11111111-1111-4111-8111-111111111111")}}));
    CHECK_EQ(sso(b).header("location"), std::string("/"));
}

TEST(flow_provisioning_and_linking) {
    // auto_provision off: refused until an admin creates the account
    {
        Idp::get().knobs(Json::object());
        App app({.auth = auth_with(mock_provider(), Json::object({{"auto_provision", Json(false)}}))});
        Browser b(app);
        CHECK(failed(app, sso(b), "not_provisioned"));
        CHECK(b.get("/login?error=no_account").body.find("Ask an administrator") != std::string::npos);
        const std::string id = app.make_user("alice@example.com", "builder");
        CHECK_EQ(sso(b).header("location"), std::string("/"));
        auto me = b.get("/api/me").json();
        CHECK_EQ(me["id"].str(), id);
        CHECK_EQ(me["role"].str(), std::string("builder"));
    }
    // linking by verified email both sides
    {
        Idp::get().knobs(Json::object());
        App app({.auth = auth_with(mock_provider())});
        const std::string id = app.make_user("alice@example.com");
        Browser b(app);
        CHECK_EQ(sso(b).header("location"), std::string("/"));
        CHECK_EQ(b.get("/api/me").jstr("id"), id);
        CHECK_EQ(app.count("SELECT COUNT(*) FROM users WHERE email IS NOT NULL"), 1);
    }
    // pre-hijacking: a self-registered (unverified) holder of the address is set aside, never merged
    {
        Idp::get().knobs(Json::object());
        App app({.auth = auth_with(mock_provider(), Json::object({{"registration", Json("open")}}))});
        const std::string squatter = app.make_user("alice@example.com", "user", false);
        Browser b(app);
        CHECK_EQ(sso(b).header("location"), std::string("/"));
        auto me = b.get("/api/me").json();
        CHECK(me["id"].str() != squatter);
        CHECK_EQ(me["email"].str(), std::string("alice@example.com"));
        CHECK_EQ(app.count(std::format("SELECT disabled FROM users WHERE id='{}'", squatter)), 1);
        CHECK_EQ(app.count(std::format("SELECT COUNT(*) FROM identities WHERE user_id='{}'", squatter)), 0);
    }
    // ... but not without auto-provisioning, and never an administrator
    {
        Idp::get().knobs(Json::object());
        App app({.auth = auth_with(mock_provider(), Json::object({{"registration", Json("open")}, {"auto_provision", Json(false)}}))});
        const std::string squatter = app.make_user("alice@example.com", "user", false);
        Browser b(app);
        CHECK(failed(app, sso(b), "link_refused"));
        CHECK_EQ(app.count(std::format("SELECT disabled FROM users WHERE id='{}'", squatter)), 0);
        App app2({.auth = auth_with(mock_provider())});
        (void)app2.make_user("root@example.com", "admin");
        const std::string adm = app2.make_user("alice@example.com", "admin", false);
        Browser b2(app2);
        CHECK(failed(app2, sso(b2), "link_refused"));
        CHECK_EQ(app2.count(std::format("SELECT disabled FROM users WHERE id='{}'", adm)), 0);
    }
    // the provider did not verify: no linking to an existing account
    {
        Idp::get().knobs(Json::object({{"email_verified", Json()}}));
        App app({.auth = auth_with(mock_provider())});
        (void)app.make_user("alice@example.com", "admin");
        Browser b(app);
        CHECK(failed(app, sso(b), "link_refused"));
        CHECK_EQ(app.count("SELECT COUNT(*) FROM identities"), 0);
    }
}

TEST(flow_disabled_and_deleted_accounts) {
    Idp::get().knobs(Json::object());
    App app({.auth = auth_with(mock_provider())});
    Browser b(app);
    sso(b);
    const std::string id = b.get("/api/me").jstr("id");
    (void)app.make_user("admin@example.com", "admin");
    (void)app.core().users().update(id, Json::object({{"disabled", Json(true)}}));
    Browser o(app);
    CHECK(failed(app, sso(o), "account_disabled"));
    CHECK_EQ(o.get("/api/me").status, 401);
    CHECK_EQ(b.get("/api/me").status, 401);
    (void)app.core().db().execute("DELETE FROM users WHERE id=?", {astrala::db::Value(id)});
    Browser n(app);
    CHECK_EQ(sso(n).header("location"), std::string("/"));
    const std::string second = n.get("/api/me").jstr("id");
    CHECK(second != id && !second.empty());
    CHECK_EQ(app.count(std::format("SELECT COUNT(*) FROM identities WHERE user_id='{}'", second)), 1);
}

TEST(flow_roles_from_groups) {
    struct Case {
        Json groups;
        std::string role;
    };
    for (const auto& c : std::vector<Case>{{arr({"astrala-builders"}), "builder"},
                                           {arr({"staff", "astrala-builders", "astrala-admins"}), "admin"},
                                           {arr({"staff"}), "user"}, {Json::array(), "user"}, {Json(), "user"}}) {
        Idp::get().knobs(Json::object({{"groups", c.groups}}));
        App app({.auth = auth_with(mock_provider(Json::object({{"role_map", role_map()}})))});
        (void)app.make_user("root@example.com", "admin");
        Browser b(app);
        CHECK_EQ(sso(b).header("location"), std::string("/"));
        CHECK_EQ(b.get("/api/me").jstr("role"), c.role);
    }
    // follows the provider on every sign-in; never removes the last admin
    Idp::get().knobs(Json::object({{"groups", arr({"astrala-admins"})}}));
    App app({.auth = auth_with(mock_provider(Json::object({{"role_map", role_map()}})))});
    Browser b(app);
    sso(b);
    CHECK_EQ(b.get("/api/me").jstr("role"), std::string("admin"));
    Idp::get().knobs(Json::object({{"groups", Json::array()}}));
    sso(b);
    CHECK_EQ(b.get("/api/me").jstr("role"), std::string("admin"));   // the only admin keeps the role
    (void)app.make_user("root@example.com", "admin");
    Idp::get().knobs(Json::object({{"groups", arr({"astrala-builders"})}}));
    Browser again(app);
    sso(again);
    CHECK_EQ(again.get("/api/me").jstr("role"), std::string("builder"));
    CHECK_EQ(b.get("/api/me").jstr("role"), std::string("builder"));   // existing sessions see it at once
    // groups from userinfo, nested claims
    Idp::get().knobs(Json::object({{"groups", arr({"astrala-builders"})}, {"groups_in_id_token", Json(false)}}));
    App ui({.auth = auth_with(mock_provider(Json::object({{"role_map", role_map()}})))});
    (void)ui.make_user("root@example.com", "admin");
    Browser u(ui);
    sso(u);
    CHECK_EQ(u.get("/api/me").jstr("role"), std::string("builder"));
    Idp::get().knobs(Json::object({{"sub", Json("kc")}, {"email", Json("kc@example.com")},
                                   {"extra_claims", Json::object({{"realm_access", Json::object({{"roles", arr({"offline_access", "astrala-admins"})}})}})}}));
    App nested({.auth = auth_with(mock_provider(Json::object({{"role_map", role_map()}, {"group_claim", Json("realm_access.roles")}})))});
    Browser nb(nested);
    sso(nb);
    CHECK_EQ(nb.get("/api/me").jstr("role"), std::string("admin"));
}

TEST(flow_admin_emails) {
    Idp::get().knobs(Json::object());
    App app({.auth = auth_with(mock_provider(Json::object({{"role_map", Json::object({{"nobody", Json("builder")}})}})),
                               Json::object({{"admin_emails", arr({"Alice@Example.com"})}}))});
    Browser b(app);
    sso(b);
    CHECK_EQ(b.get("/api/me").jstr("role"), std::string("admin"));
    Idp::get().knobs(Json::object({{"sub", Json("bob")}, {"email", Json("bob@example.com")}}));
    Browser o(app);
    sso(o);
    CHECK_EQ(o.get("/api/me").jstr("role"), std::string("user"));
}

TEST(flow_github_and_discord) {
    const std::string iss = Idp::get().issuer();
    auto gh = [&] {
        return mock_provider(Json::object({{"preset", Json("github")}, {"issuer", Json()}, {"auth_url", Json(iss + "/authorize")},
                                           {"token_url", Json(iss + "/token")}, {"userinfo_url", Json(iss + "/github/user")}}));
    };
    Idp::get().knobs(Json::object());
    App app({.auth = auth_with(gh())});
    Browser b(app);
    auto start = b.get("/auth/oidc/mock/start");
    CHECK_EQ(query_param(start.header("location"), "scope"), std::string("read:user user:email"));
    CHECK(start.header("location").find("nonce=") == std::string::npos);
    CHECK_EQ(b.get(path_of(idp_get(path_of(start.header("location"))).header("location"))).header("location"), std::string("/"));
    CHECK_EQ(b.get("/api/me").jstr("name"), std::string("Alice Example"));
    CHECK_EQ(app.count("SELECT COUNT(*) FROM identities WHERE subject='424242'"), 1);
    CHECK_EQ(Idp::get().stats()["jwks_fetches"].int_or(-1), 0);
    for (const char* emails : {R"([{"email": "alice@example.com", "primary": true, "verified": false}])",
                               R"([{"email": "alice@example.com", "primary": false, "verified": true}])",
                               R"([{"email": "alice@example.com", "primary": "true", "verified": "true"}])", "[]", R"("nonsense")"}) {
        Idp::get().knobs(Json::object({{"github_emails", Json::parse(emails).value_or(Json())}}));
        App a2({.auth = auth_with(gh())});
        Browser b2(a2);
        CHECK(failed(a2, sso(b2), "email_unverified"));
        CHECK_EQ(a2.count("SELECT COUNT(*) FROM users WHERE email IS NOT NULL"), 0);
    }
    Json dc = mock_provider(Json::object({{"preset", Json("discord")}, {"issuer", Json()}, {"auth_url", Json(iss + "/authorize")},
                                          {"token_url", Json(iss + "/token")}, {"userinfo_url", Json(iss + "/discord/users/@me")}}));
    Idp::get().knobs(Json::object({{"discord_verified", Json(false)}}));
    App d({.auth = auth_with(dc)});
    Browser db(d);
    CHECK(failed(d, sso(db), "email_unverified"));
    Idp::get().knobs(Json::object());
    CHECK_EQ(sso(db).header("location"), std::string("/"));
    CHECK_EQ(d.count("SELECT COUNT(*) FROM identities WHERE subject='80351110224678912'"), 1);
}

TEST(flow_form_post_callback_like_sign_in_with_apple) {
    Idp::get().knobs(Json::object({{"email_verified", Json("true")}, {"name", Json("")}}));
    ::setenv("ASTRALA_TEST_APPLE_SECRET", std::string(kClientSecret).c_str(), 1);
    App app({.auth = auth_with(mock_provider(Json::object({{"preset", Json("apple")}, {"name", Json("Apple")},
                                                           {"client_secret_env", Json("ASTRALA_TEST_APPLE_SECRET")}})))});
    REQUIRE(app.ok());
    Browser b(app);
    auto start = b.get("/auth/oidc/mock/start");
    REQUIRE(start.status == 302);
    CHECK_EQ(query_param(start.header("location"), "response_mode"), std::string("form_post"));
    CHECK_EQ(query_param(start.header("location"), "scope"), std::string("openid email name"));
    auto page = idp_get(path_of(start.header("location")));
    auto fields = Json::parse(page.header("x-mock-form-fields")).value_or(Json());
    std::string body = std::format("code={}&state={}&user={}", urlenc(fields["code"].str()), urlenc(fields["state"].str()),
                                   urlenc(R"({"name": {"firstName": "Alice", "lastName": "Appleseed"}})"));
    auto r = b.post_form("/auth/oidc/mock/callback", body);
    CHECK_EQ(r.status, 303);
    CHECK_EQ(r.header("location"), std::string("/"));
    CHECK_EQ(b.get("/api/me").jstr("name"), std::string("Alice Appleseed"));
    // still needs the state cookie of the browser that started; JSON bodies are refused
    Browser other(app), stranger(app);
    auto f2 = Json::parse(idp_get(path_of(other.get("/auth/oidc/mock/start").header("location"))).header("x-mock-form-fields")).value_or(Json());
    CHECK(failed(app, stranger.post_form("/auth/oidc/mock/callback", std::format("code={}&state={}", urlenc(f2["code"].str()), urlenc(f2["state"].str()))),
                 "bad_state"));
    CHECK_EQ(other.post_json("/auth/oidc/mock/callback", Json::object({{"code", Json("x")}})).status, 400);
    CHECK_EQ(other.post_raw("/auth/oidc/mock/callback", "x", "text/plain").status, 400);   // 415 is not an error page: 400
}
