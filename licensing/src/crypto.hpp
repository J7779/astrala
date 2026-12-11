// Primitives of the licence generator that macOS does not offer as a public C API: PBKDF2-HMAC-SHA-256
// (RFC 8018, on CommonCrypto's HMAC), scrypt (RFC 7914) and AES-256-GCM (NIST SP 800-38D, on CommonCrypto's AES
// block cipher). Each is proven against the RFC / NIST vectors in tests/unit_test.cpp and in `selftest`.
#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include "astrala/base/result.hpp"
#include "astrala/license/codec.hpp"

namespace astrala::licensing {

using license::ByteView;
using license::Bytes;
using license::SecureBytes;

inline constexpr std::uint64_t kScryptMaxN = std::uint64_t{1} << 20;
inline constexpr std::uint32_t kScryptMaxR = 32;
inline constexpr std::uint32_t kScryptMaxP = 16;
inline constexpr std::uint64_t kScryptMaxMemory = std::uint64_t{1} << 30;   // 1 GiB
inline constexpr std::size_t kGcmNonce = 12;
inline constexpr std::size_t kGcmTag = 16;
inline constexpr std::size_t kMaxGcmData = 1 << 20;

// PBKDF2-HMAC-SHA-256; out_len bytes. Fails only for out_len > 1 MiB or iterations == 0.
[[nodiscard]] Result<SecureBytes> pbkdf2_sha256(ByteView password, ByteView salt, std::uint32_t iterations,
                                                std::size_t out_len);

// scrypt(P, S, N, r, p, dkLen). N must be a power of two > 1, N <= 2^20, r <= 32, p <= 16 (memory 128*r*N bytes).
[[nodiscard]] Result<SecureBytes> scrypt(ByteView password, ByteView salt, std::uint64_t n, std::uint32_t r,
                                         std::uint32_t p, std::size_t out_len);

// AES-256-GCM with a 96-bit nonce. Output = ciphertext || 16-byte tag.
[[nodiscard]] Result<Bytes> gcm_seal(ByteView key, ByteView nonce, ByteView plaintext, ByteView aad);
// Verifies the tag (constant time) before returning the plaintext; error "auth" if it does not match.
[[nodiscard]] Result<SecureBytes> gcm_open(ByteView key, ByteView nonce, ByteView sealed, ByteView aad);

// Cryptographically secure random bytes (SecRandomCopyBytes).
[[nodiscard]] Result<Bytes> random_bytes(std::size_t n);
// A random lowercase UUID v4.
[[nodiscard]] Result<std::string> random_uuid_v4();

}   // namespace astrala::licensing
