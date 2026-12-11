// SHA-1/256/512 and HMAC contexts through OpenSSL 3 (Linux, Windows): EVP_MD_CTX for digests, EVP_MAC "HMAC" for
// MACs. Same results as hash_apple.cpp (CommonCrypto); the one-shot functions are in hash.cpp.
//
// The contexts are heap objects owned by pointer. EVP_MD_CTX_free / EVP_MAC_CTX_free cleanse the hash state
// (OPENSSL_clear_free) before releasing it. The constructors are noexcept: if OpenSSL cannot allocate or initialise
// a context the process aborts rather than continue with a context that would produce a wrong digest or MAC.
#include "astrala/crypto/hash.hpp"

#include <openssl/core_names.h>
#include <openssl/evp.h>
#include <openssl/params.h>

#include <cstdio>
#include <cstdlib>

namespace astrala::crypto {
namespace {

[[noreturn]] void die(const char* what) noexcept {
    std::fprintf(stderr, "astrala crypto: OpenSSL %s failed\n", what);
    std::abort();
}

EVP_MD_CTX* new_md(const EVP_MD* md) noexcept {
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    if (ctx == nullptr || EVP_DigestInit_ex(ctx, md, nullptr) != 1) die("digest init");
    return ctx;
}

void md_update(EVP_MD_CTX* ctx, ByteView data) noexcept {
    if (data.empty()) return;
    if (EVP_DigestUpdate(ctx, data.data(), data.size()) != 1) die("digest update");
}

template <std::size_t N>
std::array<std::byte, N> md_final(EVP_MD_CTX* ctx) noexcept {
    std::array<std::byte, N> d{};
    unsigned int len = 0;
    // C API boundary: OpenSSL writes unsigned char*.
    if (EVP_DigestFinal_ex(ctx, reinterpret_cast<unsigned char*>(d.data()), &len) != 1 || len != N) die("digest final");
    return d;
}

// The HMAC implementation, fetched once per process (thread-safe static initialisation; never freed).
EVP_MAC* hmac_impl() noexcept {
    static EVP_MAC* const mac = [] {
        EVP_MAC* m = EVP_MAC_fetch(nullptr, "HMAC", nullptr);
        if (m == nullptr) die("HMAC fetch");
        return m;
    }();
    return mac;
}

template <HashAlg A>
constexpr const char* digest_name() noexcept {
    if constexpr (A == HashAlg::sha1) return "SHA1";
    else if constexpr (A == HashAlg::sha256) return "SHA256";
    else return "SHA512";
}

}   // namespace

Sha256::Sha256() noexcept : ctx_(new_md(EVP_sha256())) {}
Sha256::~Sha256() { EVP_MD_CTX_free(ctx_); }
void Sha256::update(ByteView data) noexcept { md_update(ctx_, data); }
Sha256Digest Sha256::finish() noexcept { return md_final<kSha256Size>(ctx_); }

Sha512::Sha512() noexcept : ctx_(new_md(EVP_sha512())) {}
Sha512::~Sha512() { EVP_MD_CTX_free(ctx_); }
void Sha512::update(ByteView data) noexcept { md_update(ctx_, data); }
Sha512Digest Sha512::finish() noexcept { return md_final<kSha512Size>(ctx_); }

Sha1::Sha1() noexcept : ctx_(new_md(EVP_sha1())) {}
Sha1::~Sha1() { EVP_MD_CTX_free(ctx_); }
void Sha1::update(ByteView data) noexcept { md_update(ctx_, data); }
Sha1Digest Sha1::finish() noexcept { return md_final<kSha1Size>(ctx_); }

template <HashAlg A>
Hmac<A>::Hmac(ByteView key) noexcept : ctx_(EVP_MAC_CTX_new(hmac_impl())) {
    if (ctx_ == nullptr) die("HMAC context");
    // C API boundary: OSSL_PARAM takes a mutable char* for the digest name (it is only read).
    const OSSL_PARAM params[] = {
        OSSL_PARAM_construct_utf8_string(OSSL_MAC_PARAM_DIGEST, const_cast<char*>(digest_name<A>()), 0),
        OSSL_PARAM_construct_end()};
    // An empty key must still be a non-null pointer: a null key means "keep the previous key" to EVP_MAC_init.
    static const unsigned char empty_key = 0;
    const auto* k = key.empty() ? &empty_key : reinterpret_cast<const unsigned char*>(key.data());
    if (EVP_MAC_init(ctx_, k, key.size(), params) != 1) die("HMAC init");
}
template <HashAlg A>
Hmac<A>::~Hmac() { EVP_MAC_CTX_free(ctx_); }
template <HashAlg A>
void Hmac<A>::update(ByteView data) noexcept {
    if (data.empty()) return;
    // C API boundary: OpenSSL reads unsigned char*.
    if (EVP_MAC_update(ctx_, reinterpret_cast<const unsigned char*>(data.data()), data.size()) != 1) die("HMAC update");
}
template <HashAlg A>
typename Hmac<A>::Digest Hmac<A>::finish() noexcept {
    Digest d{};
    std::size_t len = 0;
    if (EVP_MAC_final(ctx_, reinterpret_cast<unsigned char*>(d.data()), &len, d.size()) != 1 || len != d.size())
        die("HMAC final");
    return d;
}

template class Hmac<HashAlg::sha1>;
template class Hmac<HashAlg::sha256>;
template class Hmac<HashAlg::sha512>;

}   // namespace astrala::crypto
