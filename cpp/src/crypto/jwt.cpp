// JWT / JWK for OpenID Connect ID tokens.
// Python reference: astrala/auth/oidc.py (_usable_key, _validate_id_token: ALLOWED_ALGS, CLOCK_SKEW_S, the
// jwt.decode options) and PyJWT 2.x api_jws.py/api_jwt.py claim validation as installed in .venv.
#include "astrala/crypto/jwt.hpp"

#include <algorithm>
#include <cmath>

#include "astrala/crypto/codec.hpp"

namespace astrala::crypto {
namespace {

Status bad(std::string message) { return fail("jwt", std::move(message), 401); }

Result<Json> segment_json(std::string_view seg) {
    auto raw = codec::base64url_decode(seg);
    if (!raw) return std::unexpected(bad("Malformed token encoding.").error());
    Json::ParseOptions po;
    po.max_depth = kJwtMaxJsonDepth;
    po.max_bytes = kJwtMaxBytes;
    auto j = Json::parse(to_string(*raw), po);
    if (!j || !j->is_object()) return std::unexpected(bad("Malformed token JSON.").error());
    return j;
}

// Python int() of a claim value, as PyJWT applies it: numbers (reals truncated toward zero) and strings of
// decimal digits with an optional sign and surrounding ASCII whitespace. Booleans and other kinds: nullopt.
std::optional<double> int_claim(const Json& v) {
    switch (v.kind()) {
    case Json::Kind::integer: return static_cast<double>(v.int_or(0));
    case Json::Kind::real: return std::trunc(v.double_or(0));
    case Json::Kind::string: {
        std::string_view s = v.str();
        while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\n' || s.front() == '\r')) s.remove_prefix(1);
        while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\n' || s.back() == '\r')) s.remove_suffix(1);
        bool negative = false;
        if (!s.empty() && (s.front() == '+' || s.front() == '-')) {
            negative = s.front() == '-';
            s.remove_prefix(1);
        }
        if (s.empty() || s.size() > 18 || !std::ranges::all_of(s, [](char c) { return c >= '0' && c <= '9'; })) return std::nullopt;
        double value = 0;
        for (const char c : s) value = value * 10 + (c - '0');
        return negative ? -value : value;
    }
    default: return std::nullopt;
    }
}

Status check_signature(const JwtParts& p, JwsAlg alg, const PublicKey& key) {
    const ByteView input = as_bytes(p.signing_input);
    Status st;
    switch (alg) {
    case JwsAlg::rs256: st = key.verify_rsa_pkcs1_sha256(input, p.signature); break;
    case JwsAlg::ps256: st = key.verify_rsa_pss_sha256(input, p.signature); break;
    case JwsAlg::es256: st = key.verify_ecdsa_sha256_raw(input, p.signature); break;
    }
    if (!st) return bad("Signature verification failed.");
    return {};
}

}   // namespace

std::optional<JwsAlg> jws_alg_from_name(std::string_view name) noexcept {
    if (name == "RS256") return JwsAlg::rs256;
    if (name == "PS256") return JwsAlg::ps256;
    if (name == "ES256") return JwsAlg::es256;
    return std::nullopt;
}

std::string_view jws_alg_name(JwsAlg alg) noexcept {
    switch (alg) {
    case JwsAlg::rs256: return "RS256";
    case JwsAlg::ps256: return "PS256";
    case JwsAlg::es256: return "ES256";
    }
    return "";
}

Result<JwtParts> jwt_decode_unverified(std::string_view token) {
    if (token.size() > kJwtMaxBytes) return std::unexpected(bad("Token too large.").error());
    const auto d1 = token.find('.');
    const auto d2 = d1 == std::string_view::npos ? d1 : token.find('.', d1 + 1);
    if (d2 == std::string_view::npos || token.find('.', d2 + 1) != std::string_view::npos)
        return std::unexpected(bad("Not enough segments.").error());
    JwtParts p;
    auto header = segment_json(token.substr(0, d1));
    if (!header) return std::unexpected(header.error());
    auto payload = segment_json(token.substr(d1 + 1, d2 - d1 - 1));
    if (!payload) return std::unexpected(payload.error());
    auto sig = codec::base64url_decode(token.substr(d2 + 1));
    if (!sig) return std::unexpected(bad("Malformed signature encoding.").error());
    const Json* alg = header->find("alg");
    if (alg == nullptr || !alg->is_string()) return std::unexpected(bad("Token has no algorithm.").error());
    p.alg = alg->str();
    if (const Json* kid = header->find("kid")) {
        if (!kid->is_string()) return std::unexpected(bad("Key ID header parameter must be a string.").error());
        p.kid = kid->str();
    }
    if (header->contains("crit")) return std::unexpected(bad("Unsupported critical header.").error());
    p.header = std::move(*header);
    p.payload = std::move(*payload);
    p.signing_input = std::string(token.substr(0, d2));
    p.signature = std::move(*sig);
    return p;
}

Result<PublicKey> jwk_public_key(const Json& jwk, JwsAlg alg) {
    if (!jwk.is_object()) return std::unexpected(bad("JWK is not an object.").error());
    const Json& use = jwk["use"];
    if (!use.is_null() && !(use.is_string() && use.str() == "sig")) return std::unexpected(bad("JWK not for signatures.").error());
    const Json& jalg = jwk["alg"];
    if (!jalg.is_null() && !(jalg.is_string() && jalg.str() == jws_alg_name(alg))) return std::unexpected(bad("JWK algorithm mismatch.").error());
    if (jwk.contains("d")) return std::unexpected(bad("JWK holds a private key.").error());
    auto b64 = [&](std::string_view name) -> Result<Bytes> {
        const Json& v = jwk[name];
        if (!v.is_string()) return std::unexpected(bad("JWK member missing.").error());
        std::string_view s = v.str();
        while (s.ends_with('=')) s.remove_suffix(1);
        auto r = codec::base64url_decode(s);
        if (!r || r->empty()) return std::unexpected(bad("JWK member malformed.").error());
        return r;
    };
    const std::string_view kty = jwk["kty"].string_or("");
    if (alg == JwsAlg::rs256 || alg == JwsAlg::ps256) {
        if (kty != "RSA") return std::unexpected(bad("JWK key type mismatch.").error());
        auto n = b64("n");
        auto e = b64("e");
        if (!n || !e) return std::unexpected(bad("JWK RSA members malformed.").error());
        auto key = PublicKey::rsa_from_components(*n, *e);
        if (!key || key->bits() < kJwkMinRsaBits) return std::unexpected(bad("JWK RSA key refused.").error());
        return key;
    }
    if (kty != "EC" || jwk["crv"].string_or("") != "P-256") return std::unexpected(bad("JWK key type mismatch.").error());
    auto x = b64("x");
    auto y = b64("y");
    if (!x || !y || x->size() != 32 || y->size() != 32) return std::unexpected(bad("JWK EC members malformed.").error());
    auto key = PublicKey::ec_p256_from_coordinates(*x, *y);
    if (!key) return std::unexpected(bad("JWK EC key refused.").error());
    return key;
}

Result<Json> jwt_verify(std::string_view token, const PublicKey& key, const JwtVerifyOptions& o) {
    if (o.audience.empty()) return std::unexpected(bad("No audience to check.").error());
    auto p = jwt_decode_unverified(token);
    if (!p) return std::unexpected(p.error());
    const auto alg = jws_alg_from_name(p->alg);
    if (!alg || std::ranges::find(o.algorithms, *alg) == o.algorithms.end())
        return std::unexpected(bad("The specified alg value is not allowed.").error());
    if (auto st = check_signature(*p, *alg, key); !st) return std::unexpected(st.error());

    const Json& c = p->payload;
    for (const auto& name : o.required) {
        if (c[name].is_null()) return std::unexpected(bad("Token is missing the \"" + name + "\" claim.").error());
    }
    const double leeway = static_cast<double>(o.leeway);
    if (const Json* iat = c.find("iat")) {
        const auto v = int_claim(*iat);
        if (!v) return std::unexpected(bad("Issued At claim (iat) must be an integer.").error());
        if (*v > o.now + leeway) return std::unexpected(bad("The token is not yet valid (iat).").error());
    }
    if (const Json* nbf = c.find("nbf")) {
        const auto v = int_claim(*nbf);
        if (!v) return std::unexpected(bad("Not Before claim (nbf) must be an integer.").error());
        if (*v > o.now + leeway) return std::unexpected(bad("The token is not yet valid (nbf).").error());
    }
    if (const Json* exp = c.find("exp")) {
        const auto v = int_claim(*exp);
        if (!v) return std::unexpected(bad("Expiration Time claim (exp) must be an integer.").error());
        if (*v <= o.now - leeway) return std::unexpected(bad("Signature has expired.").error());
    }
    if (o.issuer) {
        const Json* iss = c.find("iss");
        if (iss == nullptr) return std::unexpected(bad("Token is missing the \"iss\" claim.").error());
        if (!iss->is_string() || iss->str() != *o.issuer) return std::unexpected(bad("Invalid issuer.").error());
    }
    const Json& aud = c["aud"];
    if (!aud.truthy()) return std::unexpected(bad("Token is missing the \"aud\" claim.").error());
    bool aud_ok = false;
    if (aud.is_string()) {
        aud_ok = aud.str() == o.audience;
    } else if (aud.is_array()) {
        for (const Json& a : aud.items()) {
            if (!a.is_string()) return std::unexpected(bad("Invalid claim format in token.").error());
            aud_ok = aud_ok || a.str() == o.audience;
        }
    } else {
        return std::unexpected(bad("Invalid claim format in token.").error());
    }
    if (!aud_ok) return std::unexpected(bad("Audience doesn't match.").error());
    if (const Json* sub = c.find("sub"); sub != nullptr && !sub->is_string()) return std::unexpected(bad("Subject must be a string.").error());
    if (const Json* jti = c.find("jti"); jti != nullptr && !jti->is_string()) return std::unexpected(bad("JWT ID must be a string.").error());
    return std::move(p->payload);
}

}   // namespace astrala::crypto
