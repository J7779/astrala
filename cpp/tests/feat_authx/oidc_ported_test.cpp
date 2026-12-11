// Port of the assertions of tests/unit/test_oidc.py that oidc_flow_test.cpp / oidc_unit_test.cpp do not already make
// (see cpp/tests/PORTED_UNIT_UI.md). Same harness: the real pipeline in server mode against the fake provider.
#include <format>

#include "harness.hpp"
#include "oidc.hpp"
#include "astrala/crypto/jwt.hpp"
#include "test.hpp"

using namespace axtest;
using astrala::Json;
namespace ax = astrala::feat_authx;

namespace {

bool failed(App& app, const HttpReply& r, std::string_view code) {
    const std::string expected = "/login?error=" + std::string(astrala::feat_auth::public_sso_code(code));
    const bool ok = r.status == 303 && r.header("location") == expected && app.last_failure() == code;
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

bool called(std::string_view method, std::string_view path) {
    for (const auto& c : Idp::get().stats()["calls"].items())
        if (c.size() == 2 && c[0].str() == method && c[1].str() == path) return true;
    return false;
}

std::size_t calls_of(std::string_view method, std::string_view path) {
    std::size_t n = 0;
    for (const auto& c : Idp::get().stats()["calls"].items()) n += (c.size() == 2 && c[0].str() == method && c[1].str() == path) ? 1 : 0;
    return n;
}

Json by_email(App& app, const char* email) { return app.core().users().by_email(Json(email)).value_or(Json()); }

constexpr const char* kTenantA = "11111111-1111-4111-8111-111111111111";

}   // namespace

TEST(oidc_ported_returning_user_is_matched_by_subject) {
    Idp::get().knobs(Json::object());
    App app({.auth = auth_with(mock_provider())});
    Browser client(app);
    sso(client);
    const std::string first = client.get("/api/me").jstr("id");
    Idp::get().knobs(Json::object({{"email", Json("alice.renamed@example.com")}}), false);
    Browser other(app);
    CHECK_EQ(sso(other).status, 303);
    CHECK_EQ(other.get("/api/me").jstr("id"), first);
    CHECK_EQ(app.count("SELECT COUNT(*) FROM users WHERE email IS NOT NULL"), 1);
    CHECK_EQ(app.count("SELECT COUNT(*) FROM identities"), 1);
    CHECK_EQ(Idp::get().stats()["jwks_fetches"].int_or(-1), 1);   // discovery + keys are cached
}

TEST(oidc_ported_wrong_and_replayed_state) {
    Idp::get().knobs(Json::object());
    App app({.auth = auth_with(mock_provider())});
    {
        Browser b(app);
        const std::string cb = path_of(idp_get(path_of(b.get("/auth/oidc/mock/start").header("location"))).header("location"));
        std::string tampered = cb;
        tampered.replace(tampered.find("state="), 6, "state=x");
        CHECK(failed(app, b.get(tampered), "bad_state"));
        CHECK(!called("POST", "/token"));
        CHECK_EQ(app.count("SELECT COUNT(*) FROM users WHERE email IS NOT NULL"), 0);
    }
    {
        Browser b(app);
        const std::string cb = path_of(idp_get(path_of(b.get("/auth/oidc/mock/start").header("location"))).header("location"));
        CHECK_EQ(b.get(cb).status, 303);
        CHECK_EQ(b.get("/api/me").status, 200);
        const auto token_calls = calls_of("POST", "/token");
        CHECK(failed(app, b.get(cb), "bad_state"));
        CHECK_EQ(calls_of("POST", "/token"), token_calls);
    }
}

TEST(oidc_ported_email_verification_and_trust) {
    Idp::get().knobs(Json::object({{"email_in_id_token", Json(false)}}));
    App app({.auth = auth_with(mock_provider())});
    Browser b(app);
    CHECK_EQ(sso(b).header("location"), std::string("/"));
    CHECK(called("GET", "/userinfo"));   // test_userinfo_fallback_for_email
    // test_string_email_verified_is_understood
    Idp::get().knobs(Json::object({{"email_verified", Json("true")}, {"sub", Json("s-true")}, {"email", Json("dave@example.com")}}));
    Browser d(app);
    CHECK_EQ(sso(d).header("location"), std::string("/"));
    CHECK(by_email(app, "dave@example.com")["email_verified"] == Json(true));
    // test_provider_that_does_not_report_verification: trust_email makes the address trusted (and admin_emails apply)
    Idp::get().knobs(Json::object({{"email_verified", Json()}, {"sub", Json("s2")}, {"email", Json("carol@example.com")}}));
    App trusting({.auth = auth_with(mock_provider(Json::object({{"trust_email", Json(true)}})),
                                    Json::object({{"admin_emails", arr({"carol@example.com"})}}))});
    Browser t(trusting);
    sso(t);
    const Json carol = by_email(trusting, "carol@example.com");
    CHECK(carol["email_verified"] == Json(true) && carol["role"].str() == "admin");
}

TEST(oidc_ported_domain_and_tenant_details) {
    Idp::get().knobs(Json::object());
    App app({.auth = auth_with(mock_provider(Json::object({{"allowed_domains", arr({"corp.example"})}})))});
    Browser b(app);
    CHECK(failed(app, sso(b), "domain_not_allowed"));
    CHECK(by_email(app, "alice@example.com").is_null());
    // the global list: the first sign-in from outside it is refused too
    App g({.auth = auth_with(mock_provider(), Json::object({{"allowed_email_domains", arr({"corp.example"})}}))});
    Browser gb(g);
    CHECK(failed(g, sso(gb), "domain_not_allowed"));
    // the tenant id is compared case-insensitively
    App ten({.auth = auth_with(mock_provider(Json::object({{"preset", Json("entra")}, {"tenant", Json(kTenantA)}, {"allowed_tenants", arr({kTenantA})}})))});
    REQUIRE(ten.ok());
    std::string upper = kTenantA;
    for (char& c : upper) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    Idp::get().knobs(Json::object({{"tid", Json(upper)}}));
    Browser tb(ten);
    CHECK_EQ(sso(tb).header("location"), std::string("/"));
}

TEST(oidc_ported_provisioning_details) {
    {   // test_auto_provision_off: nothing is written for a refused person
        Idp::get().knobs(Json::object());
        App app({.auth = auth_with(mock_provider(), Json::object({{"auto_provision", Json(false)}}))});
        Browser b(app);
        CHECK(failed(app, sso(b), "not_provisioned"));
        CHECK(by_email(app, "alice@example.com").is_null());
        CHECK_EQ(app.count("SELECT COUNT(*) FROM identities"), 0);
    }
    {   // test_linking_by_verified_email: the local account keeps its name and password and lists the provider
        Idp::get().knobs(Json::object());
        App app({.auth = auth_with(mock_provider())});
        astrala::feat_auth::Users::CreateOptions o;
        o.name = "Local Alice";
        o.password = std::string(kPw);
        o.email_verified = true;
        auto existing = app.core().users().create(Json("alice@example.com"), o);
        REQUIRE(existing.has_value());
        Browser b(app);
        CHECK_EQ(sso(b).header("location"), std::string("/"));
        const Json me = b.get("/api/me").json();
        CHECK(me["id"].str() == (*existing)["id"].str() && me["name"].str() == "Local Alice" && me["has_password"] == Json(true));
        CHECK(app.core().users().get((*existing)["id"].str())->at_path({"providers"}) == arr({"mock"}));
    }
    {   // test_unverified_local_account_is_not_linked_without_auto_provision
        Idp::get().knobs(Json::object());
        App app({.auth = auth_with(mock_provider(), Json::object({{"registration", Json("open")}, {"auto_provision", Json(false)}}))});
        (void)app.make_user("alice@example.com", "user", false);
        Browser b(app);
        CHECK(failed(app, sso(b), "link_refused"));
        CHECK_EQ(app.count("SELECT COUNT(*) FROM identities"), 0);
    }
    {   // test_deleted_account_is_reprovisioned_cleanly: the one identity row names the new account
        Idp::get().knobs(Json::object());
        App app({.auth = auth_with(mock_provider())});
        Browser b(app);
        sso(b);
        const std::string first = by_email(app, "alice@example.com")["id"].str();
        (void)app.core().db().execute("DELETE FROM users WHERE id=?", {astrala::db::Value(first)});
        Browser n(app);
        CHECK_EQ(sso(n).header("location"), std::string("/"));
        const std::string second = by_email(app, "alice@example.com")["id"].str();
        CHECK(second != first);
        CHECK_EQ(app.count("SELECT COUNT(*) FROM identities"), 1);
        CHECK_EQ(app.count(std::format("SELECT COUNT(*) FROM identities WHERE user_id='{}'", second)), 1);
    }
}

TEST(oidc_ported_roles_details) {
    // groups from userinfo are fetched from /userinfo
    Idp::get().knobs(Json::object({{"groups", arr({"astrala-builders"})}, {"groups_in_id_token", Json(false)}}));
    App ui({.auth = auth_with(mock_provider(Json::object({{"role_map", role_map()}})))});
    (void)ui.make_user("root@example.com", "admin");
    Browser u(ui);
    sso(u);
    CHECK_EQ(u.get("/api/me").jstr("role"), std::string("builder"));
    CHECK(called("GET", "/userinfo"));
    // Entra app roles ("roles" claim)
    Idp::get().knobs(Json::object({{"sub", Json("ms")}, {"email", Json("ms@example.com")}, {"tid", Json(kTenantA)}, {"roles", arr({"Astrala.Admin"})}}));
    App single({.auth = auth_with(mock_provider(Json::object({{"role_map", Json::object({{"Astrala.Admin", Json("admin")}})},
                                                              {"preset", Json("entra")}, {"tenant", Json(kTenantA)}})))});
    REQUIRE(single.ok());
    Browser s(single);
    sso(s);
    CHECK_EQ(s.get("/api/me").jstr("role"), std::string("admin"));
    // test_admin_emails_promotes_existing_account_without_role_map
    Idp::get().knobs(Json::object());
    App app({.auth = auth_with(mock_provider(), Json::object({{"admin_emails", arr({"alice@example.com"})}}))});
    (void)app.core().db().execute("UPDATE users SET role='user' WHERE id='nobody'");
    const std::string id = app.make_user("alice@example.com", "user", false);
    (void)app.core().db().execute("UPDATE users SET email_verified=1 WHERE id=?", {astrala::db::Value(id)});
    Browser b(app);
    sso(b);
    CHECK_EQ(b.get("/api/me").jstr("role"), std::string("admin"));
}

TEST(oidc_ported_github_and_discord_details) {
    const std::string iss = Idp::get().issuer();
    Idp::get().knobs(Json::object());
    App app({.auth = auth_with(mock_provider(Json::object({{"preset", Json("github")}, {"issuer", Json()}, {"auth_url", Json(iss + "/authorize")},
                                                           {"token_url", Json(iss + "/token")}, {"userinfo_url", Json(iss + "/github/user")}})))});
    Browser b(app);
    auto start = b.get("/auth/oidc/mock/start");
    CHECK_EQ(query_param(start.header("location"), "code_challenge_method"), std::string("S256"));
    CHECK_EQ(b.get(path_of(idp_get(path_of(start.header("location"))).header("location"))).header("location"), std::string("/"));
    CHECK_EQ(b.get("/api/me").jstr("email"), std::string("alice@example.com"));
    Idp::get().knobs(Json::object());
    App d({.auth = auth_with(mock_provider(Json::object({{"preset", Json("discord")}, {"issuer", Json()}, {"auth_url", Json(iss + "/authorize")},
                                                         {"token_url", Json(iss + "/token")}, {"userinfo_url", Json(iss + "/discord/users/@me")}})))});
    Browser db(d);
    CHECK_EQ(sso(db).header("location"), std::string("/"));
    CHECK(by_email(d, "alice@example.com")["email_verified"] == Json(true));
}

TEST(oidc_ported_presets_are_complete) {
    for (const char* alg : {"RS256", "ES256", "PS256"}) CHECK(astrala::crypto::jws_alg_from_name(alg).has_value());
    for (const char* alg : {"none", "HS256", "RS384", "rs256"}) CHECK(!astrala::crypto::jws_alg_from_name(alg).has_value());
    CHECK_EQ(ax::find_preset("entra")->issuer, std::string_view("https://login.microsoftonline.com/{tenant}/v2.0"));
    CHECK(ax::find_preset("github")->kind == "oauth2" && ax::find_preset("discord")->kind == "oauth2");
    for (const auto name : ax::preset_names()) {
        const ax::Preset* p = ax::find_preset(name);
        for (const std::string_view url : {p->issuer, p->auth_url, p->token_url, p->userinfo_url}) {
            const bool ok = url.empty() || url.starts_with("https://");
            if (!ok) std::fputs(std::format("  preset {}: {}\n", name, url).c_str(), stderr);
            CHECK(ok);
        }
    }
}
