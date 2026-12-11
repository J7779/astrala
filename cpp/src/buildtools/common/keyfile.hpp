#define __STDC_WANT_LIB_EXT1__ 1
// Private-key files of the operator tools (update-feed signing, throwaway licence keys): PEM PKCS#8 as Python
// cryptography wrote them, so key files made by tools/sign_update_feed.py and tools/dev_license.py keep working.
//
// Rules: a key is read only from a file path the operator names (never from the command line or the environment),
// never printed or logged, and every buffer that held it is wiped (memset_s) when released. Key files are created
// with mode 0600 and O_EXCL (never overwritten) and refused inside the repository.
#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

#include "astrala/base/result.hpp"
#include "astrala/crypto/bytes.hpp"
#include "astrala/license/codec.hpp"
#include "astrala/license/keys.hpp"

namespace astrala::buildtools {

inline constexpr std::size_t kMaxKeyFileBytes = 16 * 1024;

// True if `path` (after resolving links and "..", also for a path that does not exist yet) is `root` or inside it.
[[nodiscard]] bool inside_tree(const std::filesystem::path& root, const std::filesystem::path& path);

// Reads a whole regular file of at most `limit` bytes into a wiped-on-release buffer. Errors: "not_found", "io",
// "too_large", "invalid" (not a regular file).
[[nodiscard]] Result<crypto::SecureBytes> read_secret_file(const std::filesystem::path& path,
                                                           std::size_t limit = kMaxKeyFileBytes);
// Creates `path` with `mode` (O_EXCL: error "exists" if it is there) and writes `data`. Parent folders are created
// with mode 0700.
[[nodiscard]] Status write_new_file(const std::filesystem::path& path, crypto::ByteView data, unsigned mode);
// Writes `data` to `path` (created or truncated) and sets `mode`.
[[nodiscard]] Status write_file_mode(const std::filesystem::path& path, std::string_view data, unsigned mode);

// ---- Ed25519 (update feed)
// The 32-byte seed from a "PRIVATE KEY" PEM (PKCS#8, OID 1.3.101.112). Error "invalid" with
// "That is not an Ed25519 private key." for anything else.
[[nodiscard]] Result<crypto::SecureBytes> load_ed25519_seed(const std::filesystem::path& path);
// PEM PKCS#8 text of a seed (what Python cryptography writes for PrivateFormat.PKCS8 / NoEncryption).
[[nodiscard]] crypto::SecureBytes ed25519_pkcs8_pem(crypto::ByteView seed);
// Standard base64 of the raw 32-byte public key.
[[nodiscard]] std::string ed25519_public_base64(crypto::ByteView seed);

// ---- ECDSA P-256 (throwaway licence keys); SecKey objects only in memory, never in a keychain.
struct P256Key {
    license::SecureBytes x963;   // 04 || X || Y || D (97 bytes)
    license::EcPoint point{};    // 04 || X || Y
};
// A new random key (SecKeyCreateRandomKey, kSecAttrIsPermanent = false).
[[nodiscard]] Result<P256Key> generate_p256();
// A P-256 key from a "PRIVATE KEY" PEM (PKCS#8 wrapping SEC1 with the public point).
[[nodiscard]] Result<P256Key> load_p256(const std::filesystem::path& path);
// PEM PKCS#8 of the key.
[[nodiscard]] license::SecureBytes p256_pkcs8_pem(const P256Key& key);
// Low-S DER ECDSA-SHA-256 signature of `message` (the form the licence verifiers require).
[[nodiscard]] Result<license::Bytes> p256_sign(const P256Key& key, license::ByteView message);

}   // namespace astrala::buildtools
