// P-256 public keys and ECDSA signatures of the licensing system (Security.framework, no third-party code).
//
// Signatures are X9.62 DER `SEQUENCE { INTEGER r, INTEGER s }`, parsed strictly (minimal lengths, minimal integer
// encodings, no trailing bytes) and LOW-S IS REQUIRED: 1 <= s <= n/2. ECDSA signatures are malleable ((r, s) and
// (r, n-s) both verify); requiring low-S makes each licence's text unique. The generator normalises its signatures.
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "astrala/base/result.hpp"
#include "astrala/license/codec.hpp"

namespace astrala::license {

using EcPoint = std::array<std::uint8_t, 65>;   // X9.63 uncompressed: 0x04 || X || Y
using Scalar = std::array<std::uint8_t, 32>;    // big-endian

inline constexpr std::size_t kMaxSignatureDer = 72;
inline constexpr std::size_t kSpkiDerSize = 91;

struct PublicKey {
    std::string key_id;                          // first 16 hex chars of SHA-256(SPKI DER)
    EcPoint point{};
    std::optional<std::int64_t> retired_after;   // licences with `issued` later than this are refused under this key
};

// SubjectPublicKeyInfo DER of a P-256 point (91 bytes).
[[nodiscard]] Bytes spki_der(const EcPoint& point);
// PEM ("-----BEGIN PUBLIC KEY-----", 64-column base64).
[[nodiscard]] std::string spki_pem(const EcPoint& point);
// key_id of a point: first 16 lowercase hex characters of SHA-256(SPKI DER).
[[nodiscard]] std::string key_id_of(const EcPoint& point);
// Parses a P-256 SPKI PEM (exactly one PUBLIC KEY block, the fixed P-256 header, uncompressed point) into a key.
[[nodiscard]] Result<PublicKey> public_key_from_pem(std::string_view pem, std::optional<std::int64_t> retired_after);

struct Signature {
    Scalar r{};
    Scalar s{};
};

// Strict DER parse with range checks 1 <= r < n and 1 <= s <= n/2 (low-S).
[[nodiscard]] Result<Signature> parse_signature_der(ByteView der);
// Minimal DER encoding of (r, s).
[[nodiscard]] Bytes encode_signature_der(const Signature& sig);
// For signers: parses a valid DER signature (any s in range) and returns the low-S DER form.
[[nodiscard]] Result<Bytes> normalize_signature_der(ByteView der);

// True only if `der` is a strict low-S DER signature of SHA-256(message) under the key at `point`.
[[nodiscard]] bool verify_p256(const EcPoint& point, ByteView message, ByteView der) noexcept;

}   // namespace astrala::license
