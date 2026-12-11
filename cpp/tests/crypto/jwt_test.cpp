// JWT / JWK and the update feed, against tokens made by PyJWT and feeds signed and judged by
// astrala.appupdate (fixtures/sig_jwt_py.json, fixtures/update_feed_py.tsv).
#include "astrala/crypto/codec.hpp"
#include "astrala/crypto/jwt.hpp"
#include "astrala/crypto/update_feed.hpp"
#include "test.hpp"
#include "util.hpp"

using namespace astrala;
using namespace astrala::crypto;
using testutil::hex;

namespace {
const Json& doc() {
    static const Json d = [] {
        auto j = Json::parse(testutil::read_fixture("sig_jwt_py.json"));
        return j ? *j : Json();
    }();
    return d;
}
JwtVerifyOptions options_at(double now) {
    JwtVerifyOptions o;
    o.algorithms = {JwsAlg::rs256, JwsAlg::ps256, JwsAlg::es256};
    o.audience = doc().at_path({"jwt", "audience"}).str();
    o.issuer = doc().at_path({"jwt", "issuer"}).str();
    o.now = now;
    return o;
}
std::string b64u(std::string_view s) { return codec::base64url_encode(as_bytes(s)); }
}   // namespace

// Every PyJWT token gets the same verdict as jwt.decode with oidc.py's options (judged at generation time).
TEST(jwt_python_tokens_same_verdict) {
    REQUIRE(doc().is_object());
    const auto ec = jwk_public_key(doc().at_path({"keys", "ec_jwk"}), JwsAlg::es256);
    const auto rsa = jwk_public_key(doc().at_path({"keys", "rsa_jwk"}), JwsAlg::rs256);
    REQUIRE(ec.has_value() && rsa.has_value());
    const double now = static_cast<double>(doc().at_path({"jwt", "generated"}).int_or(0)) + 1;
    const auto& tokens = doc().at_path({"jwt", "tokens"}).items();
    REQUIRE(tokens.size() == 18);
    int accepted = 0;
    for (const auto& t : tokens) {
        const PublicKey& key = t["key"].str() == "ec" ? *ec : *rsa;
        auto r = jwt_verify(t["token"].str(), key, options_at(now));
        const bool expect = t["ok"].int_or(-1) == 1;
        if (r.has_value() != expect) std::fputs(std::format("  token {} {}: {}\n", t["alg"].str(), expect, r ? "accepted" : r.error().message).c_str(), stderr);
        CHECK_EQ(r.has_value(), expect);
        accepted += r.has_value() ? 1 : 0;
        if (r) CHECK_EQ((*r)["sub"].str(), std::string("user-1"));
    }
    CHECK_EQ(accepted, 6);
}

TEST(jwt_algorithm_and_key_type_rules) {
    const auto ec = *jwk_public_key(doc().at_path({"keys", "ec_jwk"}), JwsAlg::es256);
    const auto rsa = *jwk_public_key(doc().at_path({"keys", "rsa_jwk"}), JwsAlg::rs256);
    const double now = static_cast<double>(doc().at_path({"jwt", "generated"}).int_or(0)) + 1;
    const auto& tokens = doc().at_path({"jwt", "tokens"}).items();
    const std::string rs = tokens[0]["token"].str(), es = tokens[2]["token"].str();
    auto o = options_at(now);
    CHECK(jwt_verify(rs, rsa, o).has_value());
    CHECK(!jwt_verify(rs, ec, o).has_value());     // key type must match alg
    CHECK(!jwt_verify(es, rsa, o).has_value());
    o.algorithms = {JwsAlg::es256};
    CHECK(!jwt_verify(rs, rsa, o).has_value());    // alg not in the allow-list
    o.algorithms = {};
    CHECK(!jwt_verify(es, ec, o).has_value());
    o = options_at(now);
    o.audience = "";
    CHECK(!jwt_verify(rs, rsa, o).has_value());
    o = options_at(now);
    o.issuer.reset();                               // Entra templated issuer: iss not compared here
    CHECK(jwt_verify(rs, rsa, o).has_value());
    CHECK(!jws_alg_from_name("none") && !jws_alg_from_name("HS256") && !jws_alg_from_name("rs256"));
    // the RSA 1024 JWK and malformed JWKs are refused
    CHECK(!jwk_public_key(doc().at_path({"keys", "rsa1024_jwk"}), JwsAlg::rs256).has_value());
    Json bad = doc().at_path({"keys", "rsa_jwk"});
    bad.set("use", "enc");
    CHECK(!jwk_public_key(bad, JwsAlg::rs256).has_value());
    bad = doc().at_path({"keys", "rsa_jwk"});
    bad.set("alg", "PS256");
    CHECK(!jwk_public_key(bad, JwsAlg::rs256).has_value());
    CHECK(jwk_public_key(bad, JwsAlg::ps256).has_value());
    bad.set("d", "AQAB");
    CHECK(!jwk_public_key(bad, JwsAlg::ps256).has_value());
    CHECK(!jwk_public_key(doc().at_path({"keys", "rsa_jwk"}), JwsAlg::es256).has_value());
    Json ecbad = doc().at_path({"keys", "ec_jwk"});
    ecbad.set("crv", "P-384");
    CHECK(!jwk_public_key(ecbad, JwsAlg::es256).has_value());
    ecbad = doc().at_path({"keys", "ec_jwk"});
    std::string y = ecbad["y"].str();
    y[5] = y[5] == 'A' ? 'B' : 'A';                 // off the curve
    ecbad.set("y", y);
    CHECK(!jwk_public_key(ecbad, JwsAlg::es256).has_value());
}

TEST(jwt_structure_rules) {
    const auto rsa = *jwk_public_key(doc().at_path({"keys", "rsa_jwk"}), JwsAlg::rs256);
    const double now = static_cast<double>(doc().at_path({"jwt", "generated"}).int_or(0)) + 1;
    const std::string tok = doc().at_path({"jwt", "tokens"})[0]["token"].str();
    const auto d1 = tok.find('.'), d2 = tok.rfind('.');
    const std::string h = tok.substr(0, d1), p = tok.substr(d1 + 1, d2 - d1 - 1), s = tok.substr(d2 + 1);
    for (const std::string& t : {h + "." + p, h + "." + p + "." + s + ".", h + "." + p + "." + s + "=", h + "=." + p + "." + s,
                                 " " + tok, tok + " ", h + "." + p + ".", b64u("[]") + "." + p + "." + s,
                                 b64u(R"({"alg":"RS256","crit":["exp"]})") + "." + p + "." + s,
                                 b64u(R"({"alg":"RS256","kid":5})") + "." + p + "." + s, b64u(R"({"alg":"none"})") + "." + p + ".",
                                 b64u(R"({"alg":"RS256"})") + "." + b64u("[1]") + "." + s}) {
        CHECK(!jwt_verify(t, rsa, options_at(now)).has_value());
    }
    auto parts = jwt_decode_unverified(tok);
    REQUIRE(parts.has_value());
    CHECK_EQ(parts->alg, std::string("RS256"));
    // hostile tokens: truncation at every offset and a mutation loop
    for (std::size_t cut = 0; cut < tok.size(); ++cut) CHECK(!jwt_verify(tok.substr(0, cut), rsa, options_at(now)).has_value());
    testutil::Prng rng{2026};
    int accepted = 0;
    for (int i = 0; i < 3000; ++i) {
        const std::string m = testutil::mutate(tok, rng);
        if (jwt_verify(m, rsa, options_at(now)).has_value() && m != tok) ++accepted;
        (void)jwt_decode_unverified(m);
    }
    CHECK_EQ(accepted, 0);
    CHECK(!jwt_decode_unverified(std::string(kJwtMaxBytes + 1, 'a')).has_value());
    const std::string deep = b64u(std::string(100, '[') + std::string(100, ']'));
    CHECK(!jwt_decode_unverified(b64u(R"({"alg":"RS256"})") + "." + deep + "." + s).has_value());
}

// Feeds signed with tools/sign_update_feed.py's scheme and judged by astrala.appupdate.verify.
TEST(update_feed_python_verdicts) {
    const auto rows = testutil::read_tsv("update_feed_py.tsv");
    REQUIRE(rows.size() == 10);
    const std::string pub = rows[0][0];
    for (std::size_t i = 1; i < rows.size(); ++i) {
        REQUIRE(rows[i].size() == 2);
        const std::string feed = to_string(hex(rows[i][1]));
        auto r = verify_update_feed(feed, pub);
        if (r.has_value() != (rows[i][0] == "1")) std::fputs(std::format("  feed {}: {}\n", i, r ? "accepted" : r.error().message).c_str(), stderr);
        CHECK_EQ(r.has_value(), rows[i][0] == "1");
    }
    auto dup = verify_update_feed(to_string(hex(rows[4][1])), pub);
    REQUIRE(!dup.has_value());
    CHECK_EQ(dup.error().message, std::string("The update information has a duplicated field."));
    CHECK(!verify_update_feed(to_string(hex(rows[1][1])), "").has_value());
    CHECK(!verify_update_feed(to_string(hex(rows[1][1])), "AAAA").has_value());
    CHECK(!verify_update_feed(std::string(kUpdateFeedMaxBytes + 1, ' '), pub).has_value());
    // mutation loop over a signed feed: nothing but the original verifies
    const std::string good = to_string(hex(rows[1][1]));
    testutil::Prng rng{31337};
    int accepted = 0;
    for (int i = 0; i < 3000; ++i) {
        const std::string m = testutil::mutate(good, rng);
        if (auto r = verify_update_feed(m, pub); r && update_feed_canonical(*r) != update_feed_canonical(*Json::parse(good))) ++accepted;
    }
    CHECK_EQ(accepted, 0);
    for (std::size_t cut = 0; cut + 1 < good.size(); ++cut) (void)verify_update_feed(good.substr(0, cut), pub);
}
