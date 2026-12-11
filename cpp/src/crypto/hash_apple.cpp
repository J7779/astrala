// SHA-1/256/512 and HMAC contexts through CommonCrypto (macOS; nothing hand-written here). The one-shot functions
// over these classes are in hash.cpp; the OpenSSL contexts for other systems are in hash_openssl.cpp.
#define __STDC_WANT_LIB_EXT1__ 1
#include <string.h>

#include "astrala/crypto/hash.hpp"

#include <algorithm>
#include <limits>

namespace astrala::crypto {
namespace {

// CommonCrypto takes CC_LONG (32-bit) lengths: feed larger inputs in pieces.
constexpr std::size_t kMaxPiece = std::numeric_limits<CC_LONG>::max() / 2 + 1;

template <class Fn>
void in_pieces(ByteView data, Fn&& fn) noexcept {
    while (!data.empty()) {
        const std::size_t n = std::min(data.size(), kMaxPiece);
        fn(data.data(), static_cast<CC_LONG>(n));   // C API boundary: void* + CC_LONG
        data = data.subspan(n);
    }
}

template <class T>
void wipe_object(T& obj) noexcept {
    (void)memset_s(&obj, sizeof(obj), 0, sizeof(obj));
}

template <std::size_t N>
unsigned char* out_ptr(std::array<std::byte, N>& a) noexcept {
    return reinterpret_cast<unsigned char*>(a.data());   // C API boundary: CommonCrypto writes unsigned char*
}

}   // namespace

Sha256::Sha256() noexcept { CC_SHA256_Init(&ctx_); }
Sha256::~Sha256() { wipe_object(ctx_); }
void Sha256::update(ByteView data) noexcept {
    in_pieces(data, [this](const void* p, CC_LONG n) { CC_SHA256_Update(&ctx_, p, n); });
}
Sha256Digest Sha256::finish() noexcept {
    Sha256Digest d{};
    CC_SHA256_Final(out_ptr(d), &ctx_);
    return d;
}

Sha512::Sha512() noexcept { CC_SHA512_Init(&ctx_); }
Sha512::~Sha512() { wipe_object(ctx_); }
void Sha512::update(ByteView data) noexcept {
    in_pieces(data, [this](const void* p, CC_LONG n) { CC_SHA512_Update(&ctx_, p, n); });
}
Sha512Digest Sha512::finish() noexcept {
    Sha512Digest d{};
    CC_SHA512_Final(out_ptr(d), &ctx_);
    return d;
}

Sha1::Sha1() noexcept { CC_SHA1_Init(&ctx_); }
Sha1::~Sha1() { wipe_object(ctx_); }
void Sha1::update(ByteView data) noexcept {
    in_pieces(data, [this](const void* p, CC_LONG n) { CC_SHA1_Update(&ctx_, p, n); });
}
Sha1Digest Sha1::finish() noexcept {
    Sha1Digest d{};
    CC_SHA1_Final(out_ptr(d), &ctx_);
    return d;
}

namespace {
template <HashAlg A>
constexpr CCHmacAlgorithm cc_alg() noexcept {
    if constexpr (A == HashAlg::sha1) return kCCHmacAlgSHA1;
    else if constexpr (A == HashAlg::sha256) return kCCHmacAlgSHA256;
    else return kCCHmacAlgSHA512;
}
}   // namespace

template <HashAlg A>
Hmac<A>::Hmac(ByteView key) noexcept {
    CCHmacInit(&ctx_, cc_alg<A>(), key.data(), key.size());
}
template <HashAlg A>
Hmac<A>::~Hmac() { wipe_object(ctx_); }
template <HashAlg A>
void Hmac<A>::update(ByteView data) noexcept {
    CCHmacUpdate(&ctx_, data.data(), data.size());
}
template <HashAlg A>
typename Hmac<A>::Digest Hmac<A>::finish() noexcept {
    Digest d{};
    CCHmacFinal(&ctx_, d.data());
    return d;
}

template class Hmac<HashAlg::sha1>;
template class Hmac<HashAlg::sha256>;
template class Hmac<HashAlg::sha512>;

}   // namespace astrala::crypto
