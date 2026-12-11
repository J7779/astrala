// Byte buffers, constant-time comparison, secure wiping and the system CSPRNG (SecRandomCopyBytes).
//
// Every comparison of a secret in this library goes through constant_time_equal(); callers comparing secrets
// (session/CSRF/form tokens, webhook signatures, web-key MACs, the LAN token) must use it too. The places:
//   password.cpp verify_password  — scrypt-derived key vs stored key (also on the dummy path);
//   aead.cpp Aes256Gcm::open      — computed GCM tag vs received tag, before any decryption;
//   totp.cpp totp_match_step      — every candidate code of the window vs the typed code, all compared.
// Signature checks compare no secrets: SecKey does ECDSA/RSA; Ed25519 compares public encodings.
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/result.hpp"

namespace astrala::crypto {

using Bytes = std::vector<std::byte>;
using ByteView = std::span<const std::byte>;

inline constexpr std::size_t kMaxRandomRequest = 1024 * 1024;   // largest single random_* request

// A byte view of the characters of `s` (no copy).
[[nodiscard]] inline ByteView as_bytes(std::string_view s) noexcept {
    return std::as_bytes(std::span<const char>(s.data(), s.size()));
}
// A copy of `b` as a std::string (bytes unchanged).
[[nodiscard]] std::string to_string(ByteView b);
// A copy of the characters of `s` as bytes.
[[nodiscard]] Bytes to_bytes(std::string_view s);

// True when a and b have equal length and content. The time taken depends only on the lengths (which are
// treated as public), never on where the contents differ.
[[nodiscard]] bool constant_time_equal(ByteView a, ByteView b) noexcept;
[[nodiscard]] inline bool constant_time_equal(std::string_view a, std::string_view b) noexcept {
    return constant_time_equal(as_bytes(a), as_bytes(b));
}

// Overwrites `data` with zeros through memset_s (macOS) or OPENSSL_cleanse (never optimised away).
void secure_wipe(std::span<std::byte> data) noexcept;
// Overwrites the characters of `s` with zeros the same way, then clears it.
void secure_wipe(std::string& s) noexcept;

// A heap buffer for secrets: zero-initialised, wiped with memset_s when destroyed or moved-from, never copied
// implicitly (use clone()), never resized (so no unwiped reallocation can be left behind).
class SecureBytes {
public:
    SecureBytes() noexcept = default;
    explicit SecureBytes(std::size_t size);                 // `size` zero bytes
    explicit SecureBytes(ByteView data);                    // a copy of `data`
    SecureBytes(const SecureBytes&) = delete;
    SecureBytes& operator=(const SecureBytes&) = delete;
    SecureBytes(SecureBytes&& other) noexcept;
    SecureBytes& operator=(SecureBytes&& other) noexcept;
    ~SecureBytes();

    [[nodiscard]] SecureBytes clone() const;                // an explicit deep copy
    [[nodiscard]] std::span<std::byte> span() noexcept { return buf_; }
    [[nodiscard]] ByteView view() const noexcept { return buf_; }
    [[nodiscard]] std::size_t size() const noexcept { return buf_.size(); }
    [[nodiscard]] bool empty() const noexcept { return buf_.empty(); }

private:
    void wipe() noexcept;
    std::vector<std::byte> buf_;
};

// Fills `out` from the system CSPRNG (SecRandomCopyBytes); an error only if the system generator fails.
[[nodiscard]] Status random_fill(std::span<std::byte> out) noexcept;
// `n` random bytes (n <= kMaxRandomRequest).
[[nodiscard]] Result<Bytes> random_bytes(std::size_t n);
// `n` random bytes in a wiped-on-release buffer (n <= kMaxRandomRequest).
[[nodiscard]] Result<SecureBytes> random_secure(std::size_t n);
// Python secrets.token_urlsafe(nbytes): base64url of `nbytes` random bytes without '=' padding.
[[nodiscard]] Result<std::string> token_urlsafe(std::size_t nbytes);
// Python secrets.token_hex(nbytes): lowercase hex of `nbytes` random bytes.
[[nodiscard]] Result<std::string> token_hex(std::size_t nbytes);
// Python secrets.randbelow(bound): uniform in [0, bound) by rejection sampling; bound must be > 0.
[[nodiscard]] Result<std::uint64_t> random_below(std::uint64_t bound);

}   // namespace astrala::crypto
