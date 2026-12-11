// Text encodings the crypto formats need (stored password hashes, JWT, export headers, TOTP secrets).
// General-purpose encoders for the rest of the app belong to `base`; these exist so `crypto` depends on nothing
// but result.hpp, and they are strict where a format demands it.
#pragma once

#include <cstddef>
#include <string>
#include <string_view>

#include "astrala/crypto/bytes.hpp"

namespace astrala::crypto::codec {

inline constexpr std::size_t kMaxDecodeInput = 64 * 1024 * 1024;   // longest text any decoder here accepts

// RFC 4648 §4 base64 with '=' padding (Python base64.b64encode).
[[nodiscard]] std::string base64_encode(ByteView data);
// RFC 4648 §5 base64url without padding (Python urlsafe_b64encode(...).rstrip("=")).
[[nodiscard]] std::string base64url_encode(ByteView data);
// Strict base64: standard alphabet, padding required to a multiple of 4, no whitespace, unused trailing bits must
// be zero (Python b64decode(validate=True) accepts non-zero trailing bits; nothing Python writes has them).
[[nodiscard]] Result<Bytes> base64_decode(std::string_view text);
// Strict base64url as JWS uses it: URL alphabet, no padding, no whitespace, zero trailing bits.
[[nodiscard]] Result<Bytes> base64url_decode(std::string_view text);
// Lowercase hex (Python bytes.hex()).
[[nodiscard]] std::string hex_encode(ByteView data);
// Hex, either case, even length.
[[nodiscard]] Result<Bytes> hex_decode(std::string_view text);
// RFC 4648 §6 base32 without padding (Python b32encode(...).rstrip("=")).
[[nodiscard]] std::string base32_encode_unpadded(ByteView data);
// RFC 4648 base32 as Python b32decode(text + padding) decodes it: upper-case alphabet, optional '=' padding to a
// multiple of 8, unpadded length mod 8 in {0,2,4,5,7}; non-zero trailing bits accepted (as Python does).
[[nodiscard]] Result<Bytes> base32_decode(std::string_view text);

}   // namespace astrala::crypto::codec
