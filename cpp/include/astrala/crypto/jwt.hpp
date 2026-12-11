// JWT (compact JWS, RFC 7515/7519) parse and verify for OpenID Connect ID tokens, and JWK (RFC 7517/7518) key
// import — the parts of PyJWT that astrala/auth/oidc.py uses, with the options it passes. Uses astrala::Json
// (this file and jwt.cpp are the only JWT parts; the rest of `crypto` does not need `base`).
//
// Strict by construction:
//   - algorithms: RS256, PS256, ES256 only (oidc.py ALLOWED_ALGS). "none" and HS* cannot be named at all; the
//     caller passes an allow-list and the token's "alg" must be in it; the key type must match the algorithm.
//   - structure: exactly three base64url segments (no padding, no whitespace), header and payload JSON objects,
//     "kid" a string when present, any "crit" header refused (PyJWT knows only "b64"; Astrala needs none).
//   - claims as PyJWT validates them (signature first, then): required claims present and not null; iat/nbf/exp
//     numeric (JSON numbers, or strings of decimal digits as Python's int() reads them; booleans are refused —
//     PyJWT would read true as 1); iat > now + leeway → refused; nbf > now + leeway → refused;
//     exp <= now - leeway → refused; "aud" a string or a list of strings containing the audience; "iss" a string
//     equal to the issuer when one is given; "sub" and "jti" strings when present.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/crypto/bytes.hpp"
#include "astrala/crypto/signature.hpp"

namespace astrala::crypto {

inline constexpr std::size_t kJwtMaxBytes = 64 * 1024;          // longest token accepted
inline constexpr std::size_t kJwtMaxJsonDepth = 32;
inline constexpr std::int64_t kJwtDefaultLeeway = 60;           // oidc.py CLOCK_SKEW_S
inline constexpr std::size_t kJwkMinRsaBits = 2048;             // oidc.py _usable_key

enum class JwsAlg { rs256, ps256, es256 };

// The algorithm named `name` ("RS256", "PS256", "ES256"); nullopt for anything else, including "none" and HS*.
[[nodiscard]] std::optional<JwsAlg> jws_alg_from_name(std::string_view name) noexcept;
[[nodiscard]] std::string_view jws_alg_name(JwsAlg alg) noexcept;

struct JwtParts {
    Json header;                      // an object
    Json payload;                     // an object
    std::string alg;                  // header "alg" as given
    std::optional<std::string> kid;   // header "kid"
    std::string signing_input;        // "<header b64>.<payload b64>"
    Bytes signature;
};

// Structure only — NO signature or claim check (PyJWT get_unverified_header plus the payload).
[[nodiscard]] Result<JwtParts> jwt_decode_unverified(std::string_view token);

// The public key of a JWK if it may verify `alg` (oidc.py _usable_key): "use" absent/null or "sig"; "alg"
// absent/null or equal; RS256/PS256 need kty "RSA" with n, e and at least 2048 bits; ES256 needs kty "EC",
// crv "P-256", 32-byte x and y on the curve; any private member "d" refuses the key.
[[nodiscard]] Result<PublicKey> jwk_public_key(const Json& jwk, JwsAlg alg);

struct JwtVerifyOptions {
    std::vector<JwsAlg> algorithms;              // allow-list; empty refuses every token
    std::string audience;                        // must be non-empty
    std::optional<std::string> issuer;           // exact match when set (oidc.py passes None for Entra templates)
    std::int64_t leeway = kJwtDefaultLeeway;     // seconds
    double now = 0;                              // unix seconds
    std::vector<std::string> required = {"exp", "iat", "iss", "aud", "sub"};
};

// The claims of `token` when its signature verifies with `key` and every check in the file comment passes;
// an error "jwt" naming the failed check otherwise.
[[nodiscard]] Result<Json> jwt_verify(std::string_view token, const PublicKey& key, const JwtVerifyOptions& options);

}   // namespace astrala::crypto
