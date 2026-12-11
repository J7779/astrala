// Password hashes and the password policy — a port of astrala/auth/passwords.py.
//
// Stored format (self-describing so parameters can be raised later), identical to Python's:
//     scrypt$n=32768,r=8,p=3$<salt, base64>$<derived key, base64>
// The password is hashed as its UTF-8 bytes (Python: password.encode("utf-8", "surrogatepass")).
//
// Parsing is strict: exactly the four '$' fields, exactly "n=<d>,r=<d>,p=<d>" in that order with plain decimal
// digits (no sign, no leading zero, no '_'), canonical padded base64. Python's parser also accepts spellings it
// never writes (extra keys, "+8", " 8", "0_8", non-zero base64 trailing bits); C++ rejects those. Every hash Python
// writes verifies here (tests/crypto/fixtures/passwords_py.tsv).
// Verification bounds are Python's (2 <= n <= 2^20 power of two, 1 <= r <= 32, 1 <= p <= 16, salt 8..64 bytes,
// key 16..64 bytes) plus the scrypt memory cap n·r <= kScryptMaxNTimesR (1 GiB): Python's bounds alone admit
// n=2^20,r=32 (4 GiB); C++ refuses such a hash (Python never writes one).
#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

#include "astrala/crypto/bytes.hpp"
#include "astrala/crypto/kdf.hpp"

namespace astrala::crypto {

inline constexpr ScryptParams kPasswordScrypt{std::uint64_t{1} << 15, 8, 3};   // SCRYPT_N, SCRYPT_R, SCRYPT_P
inline constexpr std::size_t kPasswordSaltBytes = 16;                            // SALT_BYTES
inline constexpr std::size_t kPasswordKeyBytes = 32;                             // KEY_BYTES
inline constexpr std::size_t kMaxPasswordChars = 1024;                           // MAX_PASSWORD_CHARS (code points)
inline constexpr std::uint64_t kPasswordMaxN = std::uint64_t{1} << 20;          // _MAX_N
inline constexpr std::uint32_t kPasswordMaxR = 32;                               // _MAX_R
inline constexpr std::uint32_t kPasswordMaxP = 16;                               // _MAX_P
inline constexpr std::size_t kMaxStoredHashChars = 512;                          // longer stored strings are refused unread

struct PasswordHash {
    ScryptParams params;
    Bytes salt;
    Bytes key;
};

// The fields of a stored hash, or an error when it is not a hash this module accepts for verification.
[[nodiscard]] Result<PasswordHash> parse_password_hash(std::string_view stored);

// A new stored hash for `password` (UTF-8; 1..kMaxPasswordChars code points) with a fresh 16-byte salt.
// `params` other than the default are for tests (Python's tests lower SCRYPT_N the same way).
[[nodiscard]] Result<std::string> hash_password(std::string_view password, const ScryptParams& params = kPasswordScrypt);

// Constant-time check of `password` against `stored`. With no or an unreadable stored hash, or an empty/too-long
// password, the same scrypt work is done against a throw-away hash and false returned, so a missing account is not
// faster to reject than a wrong password. The derived key is compared with constant_time_equal.
[[nodiscard]] bool verify_password(std::string_view password, std::optional<std::string_view> stored);

// True when `stored` is unreadable or was made with weaker parameters than the current ones (Python needs_rehash).
[[nodiscard]] bool password_needs_rehash(std::optional<std::string_view> stored);

// None when the password is acceptable, else the message for the user (Python check_policy, same texts).
// Lower-casing uses CoreFoundation's Unicode case mapping (Python uses str.lower()).
[[nodiscard]] std::optional<std::string> check_password_policy(std::string_view password, std::size_t min_len = 10,
                                                               std::string_view email = {}, std::string_view name = {});

// Number of Unicode code points in UTF-8 text (bytes that are not continuation bytes), as Python's len().
[[nodiscard]] std::size_t utf8_length(std::string_view text) noexcept;

}   // namespace astrala::crypto
