// Hashes and HMACs through CommonCrypto (macOS) or OpenSSL 3 EVP (elsewhere): SHA-256, SHA-512, SHA-1, HMAC over each.
//
// SHA-1 is here only because protocols and formats demand it: the WebSocket handshake (RFC 6455), TOTP/HOTP
// (RFC 6238 default HMAC-SHA-1, what authenticator apps use) and content identifiers the Python app writes to disk
// (upload file names, knowledge/gitops/crawler digests). Never use it for a new security decision.
// MD5 is not offered: the Python app does not use it.
#pragma once

#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

#if ASTRALA_MACOS
#include <CommonCrypto/CommonDigest.h>
#include <CommonCrypto/CommonHMAC.h>
#else
// OpenSSL contexts are held by pointer (opaque types; allocated in the constructor, freed and cleansed in the
// destructor). An allocation failure there aborts the process: these classes are noexcept and must never hand out
// a wrong digest.
struct evp_md_ctx_st;
struct evp_mac_ctx_st;
#endif

#include "astrala/crypto/bytes.hpp"

namespace astrala::crypto {

inline constexpr std::size_t kSha1Size = 20;
inline constexpr std::size_t kSha256Size = 32;
inline constexpr std::size_t kSha512Size = 64;
using Sha1Digest = std::array<std::byte, kSha1Size>;
using Sha256Digest = std::array<std::byte, kSha256Size>;
using Sha512Digest = std::array<std::byte, kSha512Size>;

// Incremental SHA-256. The context is wiped on destruction; not copyable.
class Sha256 {
public:
    Sha256() noexcept;
    Sha256(const Sha256&) = delete;
    Sha256& operator=(const Sha256&) = delete;
    ~Sha256();
    void update(ByteView data) noexcept;                 // any length
    void update(std::string_view data) noexcept { update(as_bytes(data)); }
    [[nodiscard]] Sha256Digest finish() noexcept;        // the digest; the object must not be updated afterwards
private:
#if ASTRALA_MACOS
    CC_SHA256_CTX ctx_;
#else
    evp_md_ctx_st* ctx_;
#endif
};

// Incremental SHA-512 (same contract as Sha256).
class Sha512 {
public:
    Sha512() noexcept;
    Sha512(const Sha512&) = delete;
    Sha512& operator=(const Sha512&) = delete;
    ~Sha512();
    void update(ByteView data) noexcept;
    void update(std::string_view data) noexcept { update(as_bytes(data)); }
    [[nodiscard]] Sha512Digest finish() noexcept;
private:
#if ASTRALA_MACOS
    CC_SHA512_CTX ctx_;
#else
    evp_md_ctx_st* ctx_;
#endif
};

// Incremental SHA-1 — protocol use only (see the file comment).
class Sha1 {
public:
    Sha1() noexcept;
    Sha1(const Sha1&) = delete;
    Sha1& operator=(const Sha1&) = delete;
    ~Sha1();
    void update(ByteView data) noexcept;
    void update(std::string_view data) noexcept { update(as_bytes(data)); }
    [[nodiscard]] Sha1Digest finish() noexcept;
private:
#if ASTRALA_MACOS
    CC_SHA1_CTX ctx_;
#else
    evp_md_ctx_st* ctx_;
#endif
};

// One-shot digests.
[[nodiscard]] Sha256Digest sha256(ByteView data) noexcept;
[[nodiscard]] Sha512Digest sha512(ByteView data) noexcept;
[[nodiscard]] Sha1Digest sha1(ByteView data) noexcept;   // protocol use only
[[nodiscard]] inline Sha256Digest sha256(std::string_view s) noexcept { return sha256(as_bytes(s)); }
[[nodiscard]] inline Sha512Digest sha512(std::string_view s) noexcept { return sha512(as_bytes(s)); }
[[nodiscard]] inline Sha1Digest sha1(std::string_view s) noexcept { return sha1(as_bytes(s)); }
// Lowercase hex SHA-256 of `s` (Python hashlib.sha256(s.encode()).hexdigest(): session/API-key/web-key hashes).
[[nodiscard]] std::string sha256_hex(std::string_view s);

enum class HashAlg { sha1, sha256, sha512 };

template <HashAlg A> struct DigestOf;
template <> struct DigestOf<HashAlg::sha1> { using type = Sha1Digest; };
template <> struct DigestOf<HashAlg::sha256> { using type = Sha256Digest; };
template <> struct DigestOf<HashAlg::sha512> { using type = Sha512Digest; };

// Incremental HMAC (RFC 2104) over CommonCrypto's CCHmac (macOS) or OpenSSL EVP_MAC "HMAC". Any key length. Context wiped on destruction.
template <HashAlg A>
class Hmac {
public:
    using Digest = typename DigestOf<A>::type;
    explicit Hmac(ByteView key) noexcept;
    explicit Hmac(std::string_view key) noexcept : Hmac(as_bytes(key)) {}
    Hmac(const Hmac&) = delete;
    Hmac& operator=(const Hmac&) = delete;
    ~Hmac();
    void update(ByteView data) noexcept;
    void update(std::string_view data) noexcept { update(as_bytes(data)); }
    [[nodiscard]] Digest finish() noexcept;
private:
#if ASTRALA_MACOS
    CCHmacContext ctx_;
#else
    evp_mac_ctx_st* ctx_;
#endif
};
using HmacSha1 = Hmac<HashAlg::sha1>;
using HmacSha256 = Hmac<HashAlg::sha256>;
using HmacSha512 = Hmac<HashAlg::sha512>;

// One-shot HMACs.
[[nodiscard]] Sha256Digest hmac_sha256(ByteView key, ByteView message) noexcept;
[[nodiscard]] Sha512Digest hmac_sha512(ByteView key, ByteView message) noexcept;
[[nodiscard]] Sha1Digest hmac_sha1(ByteView key, ByteView message) noexcept;   // TOTP/HOTP only

// The webhook signature header value of astrala/triggers.py sign(): "sha256=" + hex HMAC-SHA-256(secret,
// "<timestamp>.<raw body>"), or over the body alone without a timestamp. Compare received values with
// constant_time_equal; the timestamp window and replay cache belong to the triggers port.
[[nodiscard]] std::string webhook_signature(std::string_view secret, ByteView body, std::optional<std::string_view> timestamp);

extern template class Hmac<HashAlg::sha1>;
extern template class Hmac<HashAlg::sha256>;
extern template class Hmac<HashAlg::sha512>;

}   // namespace astrala::crypto
