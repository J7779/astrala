// The OpenSSL 3 half of signature.cpp (Linux, Windows): ECDSA P-256 and RSA with EVP_PKEY objects held only in
// memory. signature.cpp has already unwrapped and checked every DER structure; here the checked bytes are re-wrapped
// in the standard containers (SubjectPublicKeyInfo / PKCS#8) and decoded by OpenSSL, which refuses points that are
// not on the curve. Imported keys are additionally put through EVP_PKEY_public_check / EVP_PKEY_check (for private
// keys this includes the range of D and that the public point equals D·G).
#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/ec.h>
#include <openssl/evp.h>
#include <openssl/rsa.h>
#include <openssl/x509.h>

#include <algorithm>
#include <climits>
#include <memory>

#include "signature_backend.hpp"

namespace astrala::crypto::backend {
namespace {

EVP_PKEY* pkey(const detail::KeyRef& k) noexcept { return static_cast<EVP_PKEY*>(k.get()); }

struct PkeyCtxFree {
    void operator()(EVP_PKEY_CTX* c) const noexcept { EVP_PKEY_CTX_free(c); }
};
struct MdCtxFree {
    void operator()(EVP_MD_CTX* c) const noexcept { EVP_MD_CTX_free(c); }
};
struct BnClearFree {
    void operator()(BIGNUM* b) const noexcept { BN_clear_free(b); }
};
using PkeyCtx = std::unique_ptr<EVP_PKEY_CTX, PkeyCtxFree>;
using MdCtx = std::unique_ptr<EVP_MD_CTX, MdCtxFree>;

// C API boundary: OpenSSL takes unsigned char*.
const unsigned char* uc(const std::byte* p) noexcept { return reinterpret_cast<const unsigned char*>(p); }
unsigned char* uc(std::byte* p) noexcept { return reinterpret_cast<unsigned char*>(p); }

auto refused() { return fail("invalid", "The key was refused."); }

bool is_p256(EVP_PKEY* k) noexcept {
    if (EVP_PKEY_get_base_id(k) != EVP_PKEY_EC) return false;
    char name[64] = {};
    std::size_t len = 0;
    if (EVP_PKEY_get_utf8_string_param(k, OSSL_PKEY_PARAM_GROUP_NAME, name, sizeof name, &len) != 1) return false;
    return std::string_view(name, len) == "prime256v1" || std::string_view(name, len) == "P-256";
}

// Decodes a SubjectPublicKeyInfo DER; the whole input must be consumed.
EVP_PKEY* decode_spki(ByteView der) noexcept {
    if (der.size() > static_cast<std::size_t>(LONG_MAX)) return nullptr;
    const unsigned char* p = uc(der.data());
    EVP_PKEY* k = d2i_PUBKEY(nullptr, &p, static_cast<long>(der.size()));
    if (k != nullptr && p != uc(der.data()) + der.size()) {
        EVP_PKEY_free(k);
        return nullptr;
    }
    return k;
}

bool check(EVP_PKEY* k, bool with_private) noexcept {
    PkeyCtx ctx(EVP_PKEY_CTX_new_from_pkey(nullptr, k, nullptr));
    if (!ctx) return false;
    return (with_private ? EVP_PKEY_check(ctx.get()) : EVP_PKEY_public_check(ctx.get())) == 1;
}

Result<Bytes> ec_point(EVP_PKEY* k) {
    std::size_t len = 0;
    if (EVP_PKEY_get_octet_string_param(k, OSSL_PKEY_PARAM_ENCODED_PUBLIC_KEY, nullptr, 0, &len) != 1 || len == 0 ||
        len > 1024)
        return fail("crypto", "The key could not be exported.", 500);
    Bytes out(len);
    if (EVP_PKEY_get_octet_string_param(k, OSSL_PKEY_PARAM_ENCODED_PUBLIC_KEY, uc(out.data()), out.size(), &len) != 1)
        return fail("crypto", "The key could not be exported.", 500);
    out.resize(len);
    if (out.size() != kP256PointSize || out[0] != std::byte{0x04}) return fail("crypto", "Unexpected key export.", 500);
    return out;
}

}   // namespace

void release(void* key) noexcept { EVP_PKEY_free(static_cast<EVP_PKEY*>(key)); }

Result<detail::KeyRef> ec_public_from_x963(ByteView point) {
    detail::KeyRef k(decode_spki(spki(ec_algorithm_identifier(), point)));
    if (k.get() == nullptr || !check(pkey(k), false)) return refused();
    if (!is_p256(pkey(k))) return fail("invalid", "Not a P-256 key.");
    return k;
}

Result<detail::KeyRef> rsa_public_from_pkcs1(ByteView pkcs1) {
    detail::KeyRef k(decode_spki(spki(rsa_algorithm_identifier(), pkcs1)));
    if (k.get() == nullptr || EVP_PKEY_get_base_id(pkey(k)) != EVP_PKEY_RSA) return refused();
    return k;
}

Result<detail::KeyRef> ec_private_from_raw(ByteView point_and_scalar) {
    if (point_and_scalar.size() != kP256PointSize + kP256ScalarSize) return refused();
    const SecureBytes der = ec_pkcs8(point_and_scalar.first(kP256PointSize), point_and_scalar.subspan(kP256PointSize));
    const unsigned char* p = uc(der.view().data());
    // d2i_AutoPrivateKey copies the scalar into its own BIGNUM (freed with BN_clear_free by OpenSSL); `der` is wiped
    // when it goes out of scope.
    detail::KeyRef k(d2i_AutoPrivateKey(nullptr, &p, static_cast<long>(der.size())));
    if (k.get() == nullptr || p != uc(der.view().data()) + der.size()) return refused();
    if (!is_p256(pkey(k)) || !check(pkey(k), true)) return refused();
    return k;
}

Result<detail::KeyRef> ec_generate() {
    PkeyCtx ctx(EVP_PKEY_CTX_new_from_name(nullptr, "EC", nullptr));
    EVP_PKEY* out = nullptr;
    if (!ctx || EVP_PKEY_keygen_init(ctx.get()) != 1 || EVP_PKEY_CTX_set_group_name(ctx.get(), "P-256") != 1 ||
        EVP_PKEY_generate(ctx.get(), &out) != 1)
        return fail("crypto", "Key generation failed.", 500);
    return detail::KeyRef(out);
}

Result<Bytes> public_bytes(const detail::KeyRef& key, KeyType type) {
    if (type == KeyType::ec_p256) return ec_point(pkey(key));
    // PKCS#1 RSAPublicKey DER (what SecKeyCopyExternalRepresentation returns for an RSA public key).
    unsigned char* buf = nullptr;
    const int len = i2d_PublicKey(pkey(key), &buf);
    if (len <= 0 || buf == nullptr) return fail("crypto", "The key could not be exported.", 500);
    Bytes out(reinterpret_cast<const std::byte*>(buf), reinterpret_cast<const std::byte*>(buf) + len);
    OPENSSL_free(buf);
    return out;
}

Result<Bytes> ec_private_public_point(const detail::KeyRef& key) { return ec_point(pkey(key)); }

Result<SecureBytes> ec_private_bytes(const detail::KeyRef& key) {
    auto point = ec_point(pkey(key));
    if (!point) return std::unexpected(point.error());
    BIGNUM* raw_bn = nullptr;
    if (EVP_PKEY_get_bn_param(pkey(key), OSSL_PKEY_PARAM_PRIV_KEY, &raw_bn) != 1 || raw_bn == nullptr)
        return fail("crypto", "The key could not be exported.", 500);
    const std::unique_ptr<BIGNUM, BnClearFree> d(raw_bn);
    SecureBytes out(kP256PointSize + kP256ScalarSize);
    std::ranges::copy(*point, out.span().begin());
    if (BN_bn2binpad(d.get(), uc(out.span().data() + kP256PointSize), static_cast<int>(kP256ScalarSize)) !=
        static_cast<int>(kP256ScalarSize))
        return fail("crypto", "The key could not be exported.", 500);
    return out;
}

Result<bool> verify(const detail::KeyRef& key, Alg alg, ByteView message, ByteView signature) {
    Bytes der_sig;
    ByteView sig = signature;
    if (alg == ecdsa_sha256_raw) {
        auto d = der::ecdsa_raw_to_der(signature);
        if (!d) return false;
        der_sig = std::move(*d);
        sig = der_sig;
    }
    MdCtx md(EVP_MD_CTX_new());
    if (!md) return fail("crypto", "Out of memory.", 500);
    EVP_PKEY_CTX* pctx = nullptr;   // owned by `md`
    if (EVP_DigestVerifyInit(md.get(), &pctx, EVP_sha256(), nullptr, pkey(key)) != 1) return false;
    if (alg == rsa_pkcs1_sha256) {
        if (EVP_PKEY_CTX_set_rsa_padding(pctx, RSA_PKCS1_PADDING) != 1) return false;
    } else if (alg == rsa_pss_sha256) {
        // RSASSA-PSS with MGF1-SHA-256 and a salt of exactly the digest length (32), as Security.framework and PyJWT.
        if (EVP_PKEY_CTX_set_rsa_padding(pctx, RSA_PKCS1_PSS_PADDING) != 1 ||
            EVP_PKEY_CTX_set_rsa_mgf1_md(pctx, EVP_sha256()) != 1 ||
            EVP_PKEY_CTX_set_rsa_pss_saltlen(pctx, RSA_PSS_SALTLEN_DIGEST) != 1)
            return false;
    }
    static const unsigned char empty = 0;
    const unsigned char* m = message.empty() ? &empty : uc(message.data());
    if (sig.empty()) return false;
    return EVP_DigestVerify(md.get(), uc(sig.data()), sig.size(), m, message.size()) == 1;
}

Result<Bytes> ecdsa_sign_der(const detail::KeyRef& key, ByteView message) {
    MdCtx md(EVP_MD_CTX_new());
    if (!md) return fail("crypto", "Out of memory.", 500);
    if (EVP_PKEY_get_base_id(pkey(key)) != EVP_PKEY_EC ||
        EVP_DigestSignInit(md.get(), nullptr, EVP_sha256(), nullptr, pkey(key)) != 1)
        return fail("crypto", "Signing failed.", 500);
    static const unsigned char empty = 0;
    const unsigned char* m = message.empty() ? &empty : uc(message.data());
    std::size_t len = 0;
    if (EVP_DigestSign(md.get(), nullptr, &len, m, message.size()) != 1 || len == 0)
        return fail("crypto", "Signing failed.", 500);
    Bytes out(len);
    if (EVP_DigestSign(md.get(), uc(out.data()), &len, m, message.size()) != 1) return fail("crypto", "Signing failed.", 500);
    out.resize(len);
    return out;
}

}   // namespace astrala::crypto::backend
