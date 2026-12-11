// Signing keys of the licence generator.
//
// File mode (default): the private key as PKCS#8 (RFC 5208 + RFC 5915 ECPrivateKey), encrypted with
// AES-256-GCM under a key derived from a passphrase with scrypt (N=2^17, r=8, p=1). The file is one JSON line;
// every field except the ciphertext is authenticated as AAD, so the KDF parameters cannot be weakened unnoticed.
//
// Keychain mode: a non-extractable, permanent P-256 key in a file-based macOS keychain (the login keychain by
// default) whose access list has no trusted applications, so macOS asks the user before every use. The
// data-protection keychain / Secure Enclave would need a signed app with a keychain-access-group entitlement.
#pragma once

#include <Security/Security.h>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "astrala/base/result.hpp"
#include "astrala/license/cf.hpp"
#include "astrala/license/keys.hpp"
#include "crypto.hpp"

namespace astrala::licensing {

inline constexpr std::uint64_t kKdfN = std::uint64_t{1} << 17;
inline constexpr std::uint32_t kKdfR = 8;
inline constexpr std::uint32_t kKdfP = 1;
inline constexpr std::size_t kSaltBytes = 32;
inline constexpr std::size_t kMaxKeyFileBytes = 16 * 1024;
inline constexpr std::string_view kKeyFileFormat = "astrala-signing-key-1";

struct SigningKey {
    license::CFRef<SecKeyRef> priv;   // never exported in keychain mode
    license::EcPoint point{};
    std::string key_id;
};

// A new random P-256 key held only in memory (file mode).
[[nodiscard]] Result<SigningKey> generate_memory_key();
// Low-S DER ECDSA-SHA-256 signature of message; the result is verified with the public key before it is returned.
[[nodiscard]] Result<Bytes> sign(const SigningKey& key, std::string_view message);

// PKCS#8 DER of (d, point) and back (strict: the exact P-256 template).
[[nodiscard]] Result<SecureBytes> pkcs8_encode(license::ByteView d, const license::EcPoint& point);
struct Pkcs8 {
    SecureBytes d;
    license::EcPoint point{};
};
[[nodiscard]] Result<Pkcs8> pkcs8_decode(license::ByteView der);

struct KdfParams {
    std::uint64_t n = kKdfN;
    std::uint32_t r = kKdfR;
    std::uint32_t p = kKdfP;
};
// Encrypts the in-memory key into the key-file text (one JSON line + newline).
[[nodiscard]] Result<std::string> seal_key_file(const SigningKey& key, license::ByteView passphrase,
                                                std::int64_t created, const KdfParams& params);
// Decrypts a key file; refuses KDF parameters weaker than min_n / r=8 / p=1. Error "auth" = wrong passphrase.
[[nodiscard]] Result<SigningKey> open_key_file(std::string_view text, license::ByteView passphrase,
                                               std::uint64_t min_n = kKdfN);

// Keychain mode. keychain_path empty = the default (login) keychain. Returns the key and its application tag.
[[nodiscard]] Result<SigningKey> keychain_create(std::string_view tag, std::string_view keychain_path);
[[nodiscard]] Result<SigningKey> keychain_load(std::string_view tag, std::string_view keychain_path);
// True if the private key's bytes can NOT be exported (what keychain mode promises).
[[nodiscard]] bool key_is_non_extractable(const SigningKey& key) noexcept;
// For tests only: create / delete a separate keychain file (never the user's keychains).
[[nodiscard]] Status test_keychain_create(std::string_view path, std::string_view password);
[[nodiscard]] Status test_keychain_delete(std::string_view path);

}   // namespace astrala::licensing
