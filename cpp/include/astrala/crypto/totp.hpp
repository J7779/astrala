// HOTP (RFC 4226) and TOTP (RFC 6238) — a port of astrala/auth/totp.py. HMAC from CommonCrypto; SHA-1 is the
// default because that is what RFC 6238 and authenticator apps use.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "astrala/crypto/bytes.hpp"
#include "astrala/crypto/hash.hpp"

namespace astrala::crypto {

inline constexpr int kTotpStep = 30;                 // STEP
inline constexpr int kTotpDigits = 6;                // DIGITS
inline constexpr std::size_t kTotpSecretBytes = 20;  // new_secret() default
inline constexpr std::size_t kTotpMaxSecretChars = 256;
inline constexpr int kTotpMaxWindow = 10;

// A fresh shared secret: base32 of `nbytes` random bytes without padding (Python new_secret). 1..64 bytes.
[[nodiscard]] Result<std::string> totp_new_secret(std::size_t nbytes = kTotpSecretBytes);
// The key of a base32 secret as Python _key reads it: ASCII whitespace and '-' removed, upper-cased, padded,
// decoded. Error for an empty or undecodable secret.
[[nodiscard]] Result<SecureBytes> totp_key(std::string_view secret);
// RFC 4226 HOTP value of `counter`, zero-padded to `digits` (1..10) characters.
[[nodiscard]] std::string hotp(ByteView key, std::uint64_t counter, int digits = kTotpDigits, HashAlg alg = HashAlg::sha1);
// The code an authenticator shows at unix time `at` (Python code_at). Error for a bad secret or a negative time.
[[nodiscard]] Result<std::string> totp_code_at(std::string_view secret, double at, int step = kTotpStep,
                                               int digits = kTotpDigits, HashAlg alg = HashAlg::sha1);
// The time-step counter whose code equals `code` within ±window steps of `now`, or nullopt (Python match_step).
// Every candidate is computed and compared with constant_time_equal; the first match wins.
[[nodiscard]] std::optional<std::int64_t> totp_match_step(std::string_view secret, std::string_view code, int window,
                                                          double now, int step = kTotpStep, int digits = kTotpDigits);
// totp_match_step(...) has a value (Python verify).
[[nodiscard]] bool totp_verify(std::string_view secret, std::string_view code, int window, double now);
// The same with the system clock.
[[nodiscard]] bool totp_verify_now(std::string_view secret, std::string_view code, int window = 1);
// otpauth:// key URI for QR codes, byte-identical to Python otpauth_uri.
[[nodiscard]] std::string totp_uri(std::string_view secret, std::string_view account, std::string_view issuer = "Astrala");

}   // namespace astrala::crypto
