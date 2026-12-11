// Test-only signing helpers (the app never signs). Uses Security.framework (macOS) or OpenSSL 3 (elsewhere) with
// in-memory keys only (never the keychain: kSecAttrIsPermanent is never set).
#pragma once

// The standalone licence generator (licensing/) builds these tests without cmake/Platform.cmake.
#if !defined(ASTRALA_MACOS) && !defined(ASTRALA_LINUX) && !defined(ASTRALA_WINDOWS) && defined(__APPLE__)
#define ASTRALA_MACOS 1
#endif

#if ASTRALA_MACOS
#include <Security/Security.h>
#else
#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/evp.h>
#include <openssl/param_build.h>

#include <memory>
#endif

#include <array>
#include <cstdint>
#include <string>
#include <string_view>

#if ASTRALA_MACOS
#include "astrala/license/cf.hpp"
#endif
#include "astrala/license/codec.hpp"
#include "astrala/license/keys.hpp"
#include "astrala/license/license.hpp"

namespace astrala::license::testing {

// Fixed keys derived in Python (cryptography.ec.derive_private_key) - also used by the cross-implementation vector.
inline constexpr std::string_view kKeyA_D = "1d2c3b4a59687706f5e4d3c2b1a0918f7e6d5c4b3a291807f6e5d4c3b2a19081";
inline constexpr std::string_view kKeyA_Q =
    "044e2850971553cbdc5ff573602171e16b73ba6d52fd38f6a14f6c022bc8d88b273dce1fb06bbf0e4bf1e9ba7ce843ae86f40d942a5444"
    "1607fb0e85eee752addd";
inline constexpr std::string_view kKeyA_Id = "751f46417baffb2f";
inline constexpr std::string_view kKeyB_D = "2a2b2c2d2e2f303132333435363738393a3b3c3d3e3f40414243444546474849";
inline constexpr std::string_view kKeyB_Q =
    "0414fb7011a513f1f20e8e7cc167e27f3d5fcb31aaa50760cec374c4d40139312fc61e6c78eb7344b1e8530757e8f1d80bc402bd7aff9c"
    "fed37e611e2c2b39326b";
inline constexpr std::string_view kKeyB_Id = "041926f583cd86e9";

#if ASTRALA_MACOS
struct TestKey {
    CFRef<SecKeyRef> priv;
    PublicKey pub;
};
#else
struct PkeyFree {
    void operator()(EVP_PKEY* k) const noexcept { EVP_PKEY_free(k); }
};
struct TestKey {
    std::unique_ptr<EVP_PKEY, PkeyFree> priv;
    PublicKey pub;
};

// An EVP_PKEY P-256 key pair from the private scalar and the public point (OpenSSL checks the point is on the curve).
inline EVP_PKEY* openssl_p256_keypair(const Bytes& d, const Bytes& q) {
    EVP_PKEY* out = nullptr;
    OSSL_PARAM_BLD* bld = OSSL_PARAM_BLD_new();
    BIGNUM* bn = BN_bin2bn(d.data(), static_cast<int>(d.size()), nullptr);
    OSSL_PARAM* params = nullptr;
    if (bld != nullptr && bn != nullptr &&
        OSSL_PARAM_BLD_push_utf8_string(bld, OSSL_PKEY_PARAM_GROUP_NAME, "prime256v1", 0) == 1 &&
        OSSL_PARAM_BLD_push_BN(bld, OSSL_PKEY_PARAM_PRIV_KEY, bn) == 1 &&
        OSSL_PARAM_BLD_push_octet_string(bld, OSSL_PKEY_PARAM_PUB_KEY, q.data(), q.size()) == 1)
        params = OSSL_PARAM_BLD_to_param(bld);
    EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new_from_name(nullptr, "EC", nullptr);
    if (params == nullptr || ctx == nullptr || EVP_PKEY_fromdata_init(ctx) != 1 ||
        EVP_PKEY_fromdata(ctx, &out, EVP_PKEY_KEYPAIR, params) != 1)
        out = nullptr;
    EVP_PKEY_CTX_free(ctx);
    OSSL_PARAM_free(params);
    BN_clear_free(bn);
    OSSL_PARAM_BLD_free(bld);
    return out;
}

// A DER ECDSA signature over SHA-256(message) with a raw EVP_PKEY (s may be high).
inline Bytes openssl_sign(EVP_PKEY* key, std::string_view message, const EVP_MD* md) {
    Bytes out;
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    std::size_t len = 0;
    const auto* m = reinterpret_cast<const unsigned char*>(message.data());
    if (ctx != nullptr && EVP_DigestSignInit(ctx, nullptr, md, nullptr, key) == 1 &&
        EVP_DigestSign(ctx, nullptr, &len, m, message.size()) == 1) {
        out.resize(len);
        if (EVP_DigestSign(ctx, out.data(), &len, m, message.size()) == 1) out.resize(len);
        else out.clear();
    }
    EVP_MD_CTX_free(ctx);
    return out;
}
#endif

inline TestKey make_key(std::string_view d_hex, std::string_view q_hex) {
    TestKey k;
    auto q = hex_decode(q_hex, 65);
    auto d = hex_decode(d_hex, 32);
    Bytes raw = *q;
    raw.insert(raw.end(), d->begin(), d->end());
    std::copy(q->begin(), q->end(), k.pub.point.begin());
    k.pub.key_id = key_id_of(k.pub.point);
#if ASTRALA_MACOS
    auto data = cf_data(raw);
    std::array<const void*, 2> keys = {kSecAttrKeyType, kSecAttrKeyClass};
    std::array<const void*, 2> values = {kSecAttrKeyTypeECSECPrimeRandom, kSecAttrKeyClassPrivate};
    auto attrs = cf_dict(keys, values);
    CFRef<CFErrorRef> err;
    k.priv = CFRef<SecKeyRef>(SecKeyCreateWithData(data.get(), attrs.get(), err.out()));
#else
    (void)raw;
    k.priv.reset(openssl_p256_keypair(*d, *q));
#endif
    return k;
}

inline TestKey key_a() { return make_key(kKeyA_D, kKeyA_Q); }
inline TestKey key_b() { return make_key(kKeyB_D, kKeyB_Q); }

// Raw DER signature from Security.framework / OpenSSL (s may be high).
inline Bytes raw_sign(const TestKey& k, std::string_view message) {
#if ASTRALA_MACOS
    auto msg = cf_data(as_bytes(message));
    CFRef<CFErrorRef> err;
    CFRef<CFDataRef> sig(
        SecKeyCreateSignature(k.priv.get(), kSecKeyAlgorithmECDSASignatureMessageX962SHA256, msg.get(), err.out()));
    const auto bytes = cf_bytes(sig.get());
    return Bytes(bytes.begin(), bytes.end());
#else
    return openssl_sign(k.priv.get(), message, EVP_sha256());
#endif
}

// Signs a payload into a full document with a low-S signature.
inline std::string sign_doc(const TestKey& k, std::string_view prefix, std::string_view payload_json) {
    const std::string si = signing_input(prefix, payload_json);
    return assemble(si, *normalize_signature_der(raw_sign(k, si)));
}

// The same signature with s replaced by n - s (the malleated twin).
inline Bytes high_s_twin(ByteView low_der) {
    static constexpr Scalar kN = {0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF,
                                  0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xBC, 0xE6, 0xFA, 0xAD, 0xA7, 0x17,
                                  0x9E, 0x84, 0xF3, 0xB9, 0xCA, 0xC2, 0xFC, 0x63, 0x25, 0x51};
    auto sig = *parse_signature_der(low_der);
    Scalar out{};
    unsigned borrow = 0;
    for (std::size_t i = 32; i-- > 0;) {
        const unsigned a = kN[i];
        const unsigned b = sig.s[i] + borrow;
        borrow = a < b ? 1U : 0U;
        out[i] = static_cast<std::uint8_t>((a + (borrow << 8) - b) & 0xFFU);
    }
    sig.s = out;
    return encode_signature_der(sig);
}

inline constexpr std::int64_t kT0 = 1'765'000'000;   // 2025-12-06

inline License sample_license(std::string_view key_id) {
    License lic;
    lic.id = "3f1c2b4e-5d6a-4b7c-8d9e-0f1a2b3c4d5e";
    lic.key_id = std::string(key_id);
    lic.customer.name = "Example Customer";
    lic.customer.email = "buyer@example.com";
    lic.edition = Edition::team;
    lic.seats = 5;
    lic.features = {"api", "sso"};
    lic.issued = kT0;
    lic.not_before = kT0;
    lic.expires = kT0 + 365 * 86400;
    lic.updates_until = kT0 + 365 * 86400;
    return lic;
}

inline std::string sign_license(const TestKey& k, const License& lic) {
    return sign_doc(k, kLicensePrefix, *license_payload_json(lic));
}

}   // namespace astrala::license::testing
