// AES-256-GCM (NIST SP 800-38D) with associated data.
//
// CommonCrypto's PUBLIC headers of the macOS 27 SDK declare no GCM mode (CommonCryptor.h has ECB, CBC, CFB, CTR,
// OFB, XTS, CFB8, RC4 only; the CCCryptorGCM* functions are SPI, not public), so GCM is assembled here:
//   - AES-256 itself is CommonCrypto's (system-provided): ECB for E_K(0^128) and E_K(J0), CTR mode (big-endian
//     counter) for the keystream;
//   - GHASH is hand-written from SP 800-38D §6.4 as a carry-less multiplication in GF(2^128) with the ARMv8 PMULL
//     instruction (constant time; no tables, no secret-dependent branches or indices). A portable bit-serial
//     fallback with masks (also constant time) is compiled when the CPU lacks PMULL.
// Only 96-bit nonces are accepted (the app never uses another length; SP 800-38D recommends it). Tags are 128 bits.
// Decryption authenticates first and releases no plaintext when the tag (compared with constant_time_equal) fails.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include "astrala/crypto/bytes.hpp"

namespace astrala::crypto {

inline constexpr std::size_t kAes256KeySize = 32;
inline constexpr std::size_t kGcmNonceSize = 12;
inline constexpr std::size_t kGcmTagSize = 16;
inline constexpr std::uint64_t kGcmMaxPlaintext = (std::uint64_t{1} << 36) - 32;   // SP 800-38D: 2^39-256 bits
inline constexpr std::uint64_t kGcmMaxAad = std::uint64_t{1} << 32;                 // far below the 2^61 limit

class Aes256Gcm {
public:
    // A cipher for `key` (exactly 32 bytes); the key and the hash subkey are kept in wiped-on-release memory.
    [[nodiscard]] static Result<Aes256Gcm> create(ByteView key);

    // ciphertext || 16-byte tag for `plaintext` under the 12-byte `nonce` and `aad` (Python AESGCM.encrypt).
    [[nodiscard]] Result<Bytes> seal(ByteView nonce, ByteView plaintext, ByteView aad) const;
    // The plaintext of `sealed` (ciphertext || tag), or an error "auth" when the tag does not verify for this key,
    // nonce and aad (Python AESGCM.decrypt raising InvalidTag).
    [[nodiscard]] Result<SecureBytes> open(ByteView nonce, ByteView sealed, ByteView aad) const;

private:
    Aes256Gcm() = default;
    [[nodiscard]] Status crypt_ctr(ByteView nonce, ByteView in, std::span<std::byte> out) const;
    [[nodiscard]] Result<std::array<std::byte, kGcmTagSize>> tag(ByteView nonce, ByteView aad, ByteView ciphertext) const;
    SecureBytes key_;
    SecureBytes h_;   // E_K(0^128)
};

// The vault's blob format (astrala/vault.py): nonce(12) || AES-256-GCM ciphertext || tag, random nonce per value.
[[nodiscard]] Result<Bytes> vault_seal(ByteView key, ByteView plaintext, ByteView aad);
// Opens a vault blob; an "auth" error when the key, aad or blob does not match (Python raises VaultError).
[[nodiscard]] Result<SecureBytes> vault_open(ByteView key, ByteView blob, ByteView aad);

namespace detail {
// GHASH multiply in GF(2^128) (SP 800-38D bit order): x <- x · h. Exposed for tests.
void gf128_mul(std::span<std::byte, 16> x, std::span<const std::byte, 16> h) noexcept;
}   // namespace detail

}   // namespace astrala::crypto
