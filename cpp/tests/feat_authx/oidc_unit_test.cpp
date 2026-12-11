// OIDC against the fake provider at object level (port of tests/unit/test_oidc.py cases that need the clock, the
// Entra login host or the misbehaving provider), plus the pure helpers.
#include <format>

#include "astrala/crypto/hash.hpp"
#include "rig.hpp"
#include "test.hpp"

using namespace axtest;
using astrala::Json;
namespace ax = astrala::feat_authx;

namespace {

const std::string kTenantA = "11111111-1111-4111-8111-111111111111";
const std::string kTenantB = "22222222-2222-4222-8222-222222222222";

Json arr(std::initializer_list<const char*> items) {
    Json a = Json::array();
    for (const char* i : items) a.push_back(Json(i));
    return a;
}

std::string msg(const astrala::Result<std::string>& r) { return r ? std::string("OK") : r.error().message; }

}   // namespace

// ------------------------------------------------------------------------------------------------ pure helpers
TEST(pkce_challenge_rfc7636_appendix_b) {
    CHECK_EQ(ax::pkce_challenge("dBjftJeZ4CVP-mB92K27uhbUJU1p1r_wW1gFWFOEjXk"), std::string("E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM"));
}

TEST(tristate_and_claim_path_and_string_list) {
    CHECK(ax::tristate(Json(true)) == true);
    CHECK(ax::tristate(Json(" TRUE ")) == true);
    CHECK(ax::tristate(Json("false")) == false);
    CHECK(!ax::tristate(Json("yes")).has_value());
    CHECK(!ax::tristate(Json(1)).has_value());
    auto claims = Json::parse(R"({"a.b": 1, "x": {"y": {"z": ["g1", "", 3, "g2"]}}, "s": "one"})").value();
    CHECK_EQ(ax::claim_path(claims, "a.b")->int_or(0), 1);
    CHECK(ax::claim_path(claims, "x.y.z")->is_array());
    CHECK(ax::claim_path(claims, "x.q") == nullptr);
    CHECK(ax::claim_path(claims, "s.t") == nullptr);
    CHECK_EQ(ax::string_list(ax::claim_path(claims, "x.y.z")).size(), std::size_t{2});
    CHECK_EQ(ax::string_list(ax::claim_path(claims, "s")).size(), std::size_t{1});
    Json big = Json::array();
    for (int i = 0; i < 2100; ++i) big.push_back(Json("g"));
    CHECK_EQ(ax::string_list(&big).size(), ax::kMaxGroups);
}

TEST(check_endpoint_https_or_loopback_http_only) {
    CHECK_EQ(ax::check_endpoint(Json("https://idp.example/token")).value_or("ERR"), std::string("https://idp.example/token"));
    CHECK_EQ(ax::check_endpoint(Json("HTTPS://idp.example/x")).value_or("ERR"), std::string("HTTPS://idp.example/x"));
    CHECK_EQ(ax::check_endpoint(Json("http://127.0.0.1:9/x")).value_or("ERR"), std::string("http://127.0.0.1:9/x"));
    CHECK_EQ(ax::check_endpoint(Json("http://[::1]:9/x")).value_or("ERR"), std::string("http://[::1]:9/x"));
    CHECK_EQ(ax::check_endpoint(Json("http://localhost/x")).value_or("ERR"), std::string("http://localhost/x"));
    CHECK_EQ(ax::check_endpoint(Json(5)).value_or("ERR"), std::string());
    CHECK_EQ(ax::check_endpoint(Json("")).value_or("ERR"), std::string());
    for (const char* bad : {"http://idp.example/x", "http://10.0.0.1/x", "ftp://idp.example/", "https:///nohost", "javascript:alert(1)",
                            "http://127.0.0.1.evil.test/x", "http://user@evil.test@127.0.0.2/"}) {
        auto r = ax::check_endpoint(Json(bad));
        CHECK(!r.has_value());
        if (!r) CHECK_EQ(r.error().code, std::string("provider_misconfigured"));
    }
}

TEST(urlencode_is_quote_plus) {
    CHECK_EQ(ax::urlencode({{"scope", "openid email"}, {"r", "http://x/y?z=1&a"}, {"u", "\xc3\xa9~_.-"}}),
             std::string("scope=openid+email&r=http%3A%2F%2Fx%2Fy%3Fz%3D1%26a&u=%C3%A9~_.-"));
}

TEST(presets_are_complete_and_match_config) {
    const std::vector<std::string_view> expected{"entra", "google", "github", "gitlab", "okta", "auth0", "keycloak",
                                                 "cognito", "apple", "discord", "slack", "generic"};
    CHECK(ax::preset_names() == expected);
    for (auto n : expected) CHECK(!ax::find_preset(n)->label.empty());
    CHECK_EQ(ax::find_preset("apple")->response_mode, std::string_view("form_post"));
    CHECK(ax::find_preset("nope") == nullptr);
}

// ------------------------------------------------------------------------------------------------ flows at object level
TEST(state_expires_after_ten_minutes) {
    REQUIRE(Idp::get().ok());
    Idp::get().knobs(Json::object());
    Rig rig(auth_with(mock_provider()), {}, true);
    REQUIRE(rig.error.empty());
    auto b = rig.begin();
    REQUIRE(b.has_value());
    rig.now += 601;
    auto r = rig.oidc->callback("mock", b->params, b->state);
    REQUIRE(!r.has_value());
    CHECK_EQ(r.error().code, std::string("bad_state"));
    CHECK_EQ(r.error().message, std::string("Sign-in failed. Please try again."));
}

TEST(state_row_stores_only_hashes_and_is_single_use) {
    Idp::get().knobs(Json::object());
    Rig rig(auth_with(mock_provider()));
    auto b = rig.begin();
    REQUIRE(b.has_value());
    const std::string nonce = query_param(b->authorize_url, "nonce");
    auto row = rig.db->one("SELECT * FROM oidc_states").value();
    REQUIRE(row.has_value());
    CHECK_EQ(std::string(row->text_or("state_hash", "")), astrala::crypto::sha256_hex(b->state));
    CHECK_EQ(std::string(row->text_or("nonce", "")), astrala::crypto::sha256_hex(nonce));
    CHECK_EQ(query_param(b->authorize_url, "code_challenge"), ax::pkce_challenge(row->text_or("code_verifier", "")));
    CHECK(b->authorize_url.find(std::string(row->text_or("code_verifier", ""))) == std::string::npos);
    CHECK_EQ(query_param(b->authorize_url, "redirect_uri"), std::string("http://localhost/auth/oidc/mock/callback"));
    CHECK_EQ(query_param(b->authorize_url, "scope"), std::string("openid email profile"));
    CHECK(rig.oidc->callback("mock", b->params, b->state).has_value());
    CHECK_EQ(rig.count("SELECT COUNT(*) FROM oidc_states"), 0);
    auto again = rig.oidc->callback("mock", b->params, b->state);
    CHECK(!again && again.error().code == "bad_state");
}

TEST(cookie_must_match_state) {
    Idp::get().knobs(Json::object());
    Rig rig(auth_with(mock_provider()));
    auto b = rig.begin();
    REQUIRE(b.has_value());
    auto r = rig.oidc->callback("mock", b->params, std::string(b->state) + "x");
    CHECK(!r && r.error().code == "bad_state");
    auto b2 = rig.begin();
    auto r2 = rig.oidc->callback("mock", b2->params, std::nullopt);
    CHECK(!r2 && r2.error().code == "bad_state");
    auto b3 = rig.begin();
    auto big = b3->params;
    big.state = std::string(201, 'a');
    auto r3 = rig.oidc->callback("mock", big, *big.state);
    CHECK(!r3 && r3.error().code == "bad_state");
}

TEST(key_rotation_refetch_is_rate_limited_then_picked_up) {
    Idp::get().knobs(Json::object());
    Rig rig(auth_with(mock_provider()), {}, true);
    // A token signed long ago is still checked against the real time by the provider: keep the fixed clock near now.
    rig.now = std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
    CHECK_EQ(rig.run(), std::string());
    Idp::get().knobs(Json::object({{"rotate_key", Json(true)}}), false);
    CHECK_EQ(rig.run(), std::string("bad_id_token"));   // refetch refused right after a fetch
    rig.now += 11;
    CHECK_EQ(rig.run(), std::string());
    CHECK_EQ(Idp::get().stats()["jwks_fetches"].int_or(-1), 2);
}

TEST(unknown_kid_triggers_exactly_one_refetch) {
    Idp::get().knobs(Json::object({{"unknown_kid", Json(true)}}));
    Rig rig(auth_with(mock_provider()), {}, true);
    rig.now = std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
    CHECK_EQ(rig.run(), std::string("bad_id_token"));
    CHECK_EQ(Idp::get().stats()["jwks_fetches"].int_or(-1), 1);   // the second attempt is inside the 10 s cooldown
    rig.now += 11;
    CHECK_EQ(rig.run(), std::string("bad_id_token"));
    CHECK_EQ(Idp::get().stats()["jwks_fetches"].int_or(-1), 2);   // exactly one forced refetch
}

TEST(leeway_exp_iat_nbf) {
    Idp::get().knobs(Json::object({{"nbf_future", Json(true)}}));
    Rig rig(auth_with(mock_provider()));
    CHECK_EQ(rig.run(), std::string("bad_id_token"));
    Idp::get().knobs(Json::object({{"iat_future", Json(true)}}));
    CHECK_EQ(rig.run(), std::string("bad_id_token"));
    Idp::get().knobs(Json::object({{"expired", Json(true)}}));
    CHECK_EQ(rig.run(), std::string("bad_id_token"));
    // Within the 60 s leeway: the app's clock 50 s behind the provider still accepts a fresh token.
    Idp::get().knobs(Json::object());
    Rig late(auth_with(mock_provider()), {}, true);
    late.now = std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count() - 50;
    CHECK_EQ(late.run(), std::string());
    Rig early(auth_with(mock_provider()), {}, true);
    early.now = std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count() + 300 + 50;
    CHECK_EQ(early.run(), std::string());   // exp = iat + 300; 50 s past exp is inside the leeway
    early.now += 30;
    CHECK_EQ(early.run(), std::string("bad_id_token"));
}

TEST(es256_tokens_verify) {
    Idp::get().knobs(Json::object({{"es256", Json(true)}}));
    Rig rig(auth_with(mock_provider()));
    CHECK_EQ(rig.run(), std::string());
}

TEST(misbehaving_provider_documents) {
    struct Case {
        Json knobs;
        std::string code;
    };
    const std::vector<Case> cases{
        {Json::object({{"oversize", Json("/.well-known/openid-configuration")}}), "provider_unreachable"},
        {Json::object({{"oversize", Json("/jwks")}}), "provider_unreachable"},
        {Json::object({{"oversize", Json("/token")}}), "provider_unreachable"},
        {Json::object({{"deep_discovery", Json(true)}}), "provider_unreachable"},
        {Json::object({{"redirect", Json("/.well-known/openid-configuration")}}), "provider_unreachable"},
        {Json::object({{"redirect", Json("/jwks")}}), "provider_unreachable"},
        {Json::object({{"redirect", Json("/token")}}), "token_exchange_failed"},
        {Json::object({{"jwks_other_origin", Json(true)}}), "provider_unreachable"},
        {Json::object({{"discovery_issuer", Json("https://evil.example")}}), "provider_misconfigured"},
    };
    for (const auto& c : cases) {
        Idp::get().knobs(c.knobs);
        Rig rig(auth_with(mock_provider()));
        CHECK_EQ(rig.run(), c.code);
        CHECK_EQ(rig.count("SELECT COUNT(*) FROM users WHERE email IS NOT NULL"), 0);
    }
    // The untrusted second origin was never contacted (private address, not configured by the operator).
    CHECK_EQ(Idp::get().stats()["other_calls"].size(), std::size_t{0});
}

TEST(slow_provider_times_out) {
    Idp::get().knobs(Json::object({{"slow", Json::object({{"/token", Json(3)}})}}));
    ax::OIDC::Options o;
    o.timeout = std::chrono::milliseconds(800);
    Rig rig(auth_with(mock_provider()), std::move(o));
    const auto t0 = std::chrono::steady_clock::now();
    CHECK_EQ(rig.run(), std::string("provider_unreachable"));
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(3));
    Idp::get().knobs(Json::object());
}

TEST(unreachable_provider) {
    Rig rig(auth_with(mock_provider(Json::object({{"issuer", Json("http://127.0.0.1:18599")}}))));
    auto s = rig.oidc->start("mock", "/");
    REQUIRE(!s.has_value());
    CHECK_EQ(s.error().code, std::string("provider_unreachable"));
    CHECK_EQ(s.error().status, 502);
}

TEST(client_secret_from_env_and_file) {
    ax::OIDC::Options o;
    o.getenv = [](std::string_view n) -> std::optional<std::string> {
        if (n == "S") return std::string("  s3cret \n");
        return std::nullopt;
    };
    const std::string dir = scratch("secret");
    {
        std::FILE* f = std::fopen((dir + "/secret.jwt").c_str(), "w");
        std::fputs("\n file-secret \n", f);
        std::fclose(f);
        std::FILE* g = std::fopen((dir + "/empty").c_str(), "w");
        std::fclose(g);
    }
    Rig rig(auth_with(mock_provider()), std::move(o));
    astrala::app::OidcProvider p;
    p.id = "x";
    p.client_secret_env = "S";
    CHECK_EQ(rig.oidc->client_secret(p).value_or("ERR"), std::string("s3cret"));
    p.client_secret_env = "MISSING";
    CHECK_EQ(msg(rig.oidc->client_secret(p)), std::string("auth.oidc[x]: environment variable MISSING is not set."));
    p.client_secret_env.clear();
    p.client_secret_file = dir + "/secret.jwt";
    CHECK_EQ(rig.oidc->client_secret(p).value_or("ERR"), std::string("file-secret"));
    p.client_secret_file = dir + "/empty";
    CHECK_EQ(msg(rig.oidc->client_secret(p)), std::string("auth.oidc[x]: client_secret_file is empty."));
    p.client_secret_file.clear();
    CHECK_EQ(rig.oidc->client_secret(p).value_or("ERR"), std::string());
}

// ------------------------------------------------------------------------------------------------ Entra at the fake
TEST(entra_multi_tenant_issuer_is_validated_per_tenant) {
    ax::OIDC::Options o;
    o.entra_login = Idp::get().issuer();
    const std::string iss = Idp::get().issuer();
    Rig rig(auth_with(mock_provider(Json::object({{"preset", Json("entra")}, {"issuer", Json()}, {"tenant", Json("organizations")},
                                                  {"allowed_tenants", arr({kTenantA.c_str()})}}))),
            std::move(o));
    REQUIRE(rig.error.empty());
    Idp::get().knobs(Json::object({{"tid", Json(kTenantA)}, {"issuer", Json(iss + "/" + kTenantA + "/v2.0")}, {"roles", arr({"Astrala.Admin"})}}));
    Json user;
    CHECK_EQ(rig.run("mock", &user), std::string());
    CHECK(user["email_verified"].bool_or(false));
    Idp::get().knobs(Json::object({{"sub", Json("s2")}, {"tid", Json(kTenantA)}, {"issuer", Json(iss + "/" + kTenantB + "/v2.0")}}));
    CHECK_EQ(rig.run(), std::string("bad_id_token"));
    Idp::get().knobs(Json::object({{"sub", Json("s2")}, {"tid", Json(kTenantB)}, {"issuer", Json(iss + "/" + kTenantB + "/v2.0")}}));
    CHECK_EQ(rig.run(), std::string("tenant_not_allowed"));
    Idp::get().knobs(Json::object({{"sub", Json("s2")}, {"tid", Json(kTenantA)}, {"issuer", Json(iss)}}));
    CHECK_EQ(rig.run(), std::string("bad_id_token"));
    Idp::get().knobs(Json::object({{"sub", Json("s2")}, {"tid", Json("not-a-guid")}, {"issuer", Json(iss + "/not-a-guid/v2.0")}}));
    CHECK_EQ(rig.run(), std::string("bad_id_token"));
}

TEST(entra_any_tenant_only_trusts_owner_verified_domains) {
    ax::OIDC::Options o;
    o.entra_login = Idp::get().issuer();
    const std::string iss = Idp::get().issuer();
    Rig rig(auth_with(mock_provider(Json::object({{"preset", Json("entra")}, {"issuer", Json()}, {"tenant", Json("common")},
                                                  {"allowed_tenants", arr({"*"})}})),
                      Json::object({{"admin_emails", arr({"alice@example.com", "bob@example.com"})}})),
            std::move(o));
    Idp::get().knobs(Json::object({{"tid", Json(kTenantB)}, {"issuer", Json(iss + "/" + kTenantB + "/v2.0")}, {"email_verified", Json()}}));
    Json alice;
    CHECK_EQ(rig.run("mock", &alice), std::string());
    CHECK(!alice["email_verified"].bool_or(true));
    CHECK_EQ(alice["role"].str(), std::string("user"));
    Idp::get().knobs(Json::object({{"tid", Json(kTenantB)}, {"issuer", Json(iss + "/" + kTenantB + "/v2.0")}, {"email_verified", Json()},
                                   {"sub", Json("bob")}, {"email", Json("bob@example.com")},
                                   {"extra_claims", Json::object({{"xms_edov", Json(true)}})}}));
    Json bob;
    CHECK_EQ(rig.run("mock", &bob), std::string());
    CHECK(bob["email_verified"].bool_or(false));
    CHECK_EQ(bob["role"].str(), std::string("admin"));
    // The consumer tenant is never trusted for its addresses.
    Idp::get().knobs(Json::object({{"tid", Json(std::string(ax::kMsaTenant))}, {"issuer", Json(iss + "/" + std::string(ax::kMsaTenant) + "/v2.0")},
                                   {"email_verified", Json()}, {"sub", Json("carol")}, {"email", Json("carol@example.com")}}));
    Json carol;
    CHECK_EQ(rig.run("mock", &carol), std::string());
    CHECK(!carol["email_verified"].bool_or(true));
}

TEST(entra_single_tenant_upn) {
    ax::OIDC::Options o;
    o.entra_login = Idp::get().issuer();
    const std::string iss = Idp::get().issuer();
    Rig rig(auth_with(mock_provider(Json::object({{"preset", Json("entra")}, {"issuer", Json()}, {"tenant", Json(kTenantA)}}))), std::move(o));
    Idp::get().knobs(Json::object({{"tid", Json(kTenantA)}, {"issuer", Json(iss + "/" + kTenantA + "/v2.0")}, {"email_verified", Json()},
                                   {"email", Json()}, {"extra_claims", Json::object({{"preferred_username", Json("Alice@Example.com")}})}}));
    Json user;
    CHECK_EQ(rig.run("mock", &user), std::string());
    CHECK_EQ(user["email"].str(), std::string("alice@example.com"));
    CHECK(user["email_verified"].bool_or(false));
    Idp::get().knobs(Json::object({{"tid", Json(kTenantA)}, {"issuer", Json(iss + "/" + kTenantB + "/v2.0")}}));
    CHECK_EQ(rig.run(), std::string("bad_id_token"));
}
