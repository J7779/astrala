// Server identity from PEM, in memory only (OpenSSL builds). The same checks, in the same order and with the same
// messages, as identity.cpp (Security.framework): every certificate parses, the chain is in order, the leaf's key type
// and curve match the private key, the private key's public half equals the leaf's, and a signature made with the
// private key verifies with the leaf's public key. Key bytes are wiped; nothing is written anywhere.
#include <openssl/core_names.h>
#include <openssl/param_build.h>
#include <openssl/rsa.h>

#include <algorithm>
#include <format>
#include <string>
#include <utility>
#include <vector>

#include "astrala/base/fs.hpp"
#include "astrala/crypto/bytes.hpp"
#include "astrala/tls/pem.hpp"
#include "astrala/tls/tls.hpp"
#include "identity_impl_openssl.hpp"
#include "ossl.hpp"

namespace astrala::tls {
namespace {

using detail::BnPtr;
using detail::MdCtxPtr;
using detail::PkeyCtxPtr;
using detail::PkeyPtr;
using detail::X509Ptr;
using detail::ossl_error_text;
constexpr std::size_t kSignatureProbeBytes = 32;

const unsigned char* uchars(crypto::ByteView b) noexcept {
    return reinterpret_cast<const unsigned char*>(b.data());   // C API boundary
}

// The curve OpenSSL calls by `name` for one of the supported sizes, or nullptr.
const char* curve_for_scalar(std::size_t scalar_bytes) noexcept {
    switch (scalar_bytes) {
    case 32: return "prime256v1";
    case 48: return "secp384r1";
    case 66: return "secp521r1";
    default: return nullptr;
    }
}

bool supported_curve(const std::string& name) noexcept {
    return name == "prime256v1" || name == "secp384r1" || name == "secp521r1" || name == "P-256" || name == "P-384" ||
           name == "P-521";
}

std::string group_name(const EVP_PKEY* k) {
    std::array<char, 80> buf{};
    std::size_t len = 0;
    if (EVP_PKEY_get_utf8_string_param(k, OSSL_PKEY_PARAM_GROUP_NAME, buf.data(), buf.size(), &len) != 1) return {};
    return std::string(buf.data(), std::min(len, buf.size()));
}

// The X9.63 uncompressed point (0x04 || X || Y) of an EC public key.
Result<crypto::Bytes> ec_point(EVP_PKEY* k) {
    PkeyPtr dup(EVP_PKEY_dup(k));
    if (!dup) return fail("invalid", "The certificate's public key cannot be read.");
    (void)EVP_PKEY_set_utf8_string_param(dup.get(), OSSL_PKEY_PARAM_EC_POINT_CONVERSION_FORMAT,
                                         OSSL_PKEY_EC_POINT_CONVERSION_FORMAT_UNCOMPRESSED);
    std::size_t len = 0;
    if (EVP_PKEY_get_octet_string_param(dup.get(), OSSL_PKEY_PARAM_ENCODED_PUBLIC_KEY, nullptr, 0, &len) != 1 || len == 0)
        return fail("invalid", "The certificate's public key cannot be read.");
    crypto::Bytes out(len);
    if (EVP_PKEY_get_octet_string_param(dup.get(), OSSL_PKEY_PARAM_ENCODED_PUBLIC_KEY,
                                        reinterpret_cast<unsigned char*>(out.data()), out.size(), &len) != 1)   // C API boundary
        return fail("invalid", "The certificate's public key cannot be read.");
    out.resize(len);
    return out;
}

// Certificate i+1 must have issued certificate i (issuer of i == subject of i+1, canonical comparison).
Status check_chain_order(const std::vector<X509Ptr>& certs) {
    for (std::size_t i = 0; i + 1 < certs.size(); ++i) {
        if (X509_NAME_cmp(X509_get_issuer_name(certs[i].get()), X509_get_subject_name(certs[i + 1].get())) != 0)
            return fail("invalid", std::format("The certificate chain is not in order: certificate {} did not issue "
                                               "certificate {} (put the server certificate first, then each issuer).",
                                               i + 2, i + 1));
    }
    return {};
}

// RSA: the PKCS#1 RSAPrivateKey DER.
Result<PkeyPtr> rsa_private(const crypto::SecureBytes& der) {
    const unsigned char* p = uchars(der.view());
    PkeyPtr k(d2i_PrivateKey(EVP_PKEY_RSA, nullptr, &p, static_cast<long>(der.size())));
    if (!k) return fail("invalid", std::format("The private key was refused ({}).", ossl_error_text()));
    return k;
}

// EC: curve + private scalar + public point.
Result<PkeyPtr> ec_private(const char* curve, crypto::ByteView scalar, crypto::ByteView point) {
    BnPtr priv(BN_secure_new());
    if (!priv || BN_bin2bn(uchars(scalar), static_cast<int>(scalar.size()), priv.get()) == nullptr)
        return fail("invalid", std::format("The private key was refused ({}).", ossl_error_text()));
    OSSL_PARAM_BLD* bld = OSSL_PARAM_BLD_new();
    if (bld == nullptr) return fail("invalid", "The private key was refused (out of memory).");
    OSSL_PARAM* params = nullptr;
    if (OSSL_PARAM_BLD_push_utf8_string(bld, OSSL_PKEY_PARAM_GROUP_NAME, curve, 0) == 1 &&
        OSSL_PARAM_BLD_push_octet_string(bld, OSSL_PKEY_PARAM_PUB_KEY, point.data(), point.size()) == 1 &&
        OSSL_PARAM_BLD_push_BN(bld, OSSL_PKEY_PARAM_PRIV_KEY, priv.get()) == 1) {
        params = OSSL_PARAM_BLD_to_param(bld);
    }
    OSSL_PARAM_BLD_free(bld);
    if (params == nullptr) return fail("invalid", std::format("The private key was refused ({}).", ossl_error_text()));
    PkeyCtxPtr ctx(EVP_PKEY_CTX_new_from_name(nullptr, "EC", nullptr));
    EVP_PKEY* raw = nullptr;
    const bool ok = ctx && EVP_PKEY_fromdata_init(ctx.get()) == 1 &&
                    EVP_PKEY_fromdata(ctx.get(), &raw, EVP_PKEY_KEYPAIR, params) == 1;
    OSSL_PARAM_free(params);   // the scalar came from a secure BIGNUM: its copy is in the secure block, cleared on free
    PkeyPtr k(raw);
    if (!ok || !k) return fail("invalid", std::format("The private key was refused ({}).", ossl_error_text()));
    return k;
}

Status set_pss(EVP_PKEY_CTX* pctx, pem::KeyType type) {
    if (type != pem::KeyType::rsa) return {};
    if (EVP_PKEY_CTX_set_rsa_padding(pctx, RSA_PKCS1_PSS_PADDING) != 1 ||
        EVP_PKEY_CTX_set_rsa_pss_saltlen(pctx, RSA_PSS_SALTLEN_DIGEST) != 1)
        return fail("invalid", std::format("The private key cannot sign ({}).", ossl_error_text()));
    return {};
}

// Signs a random probe with `priv` (RSA-PSS-SHA256 or ECDSA-SHA256) and verifies it with the certificate's key.
Status signature_round_trip(EVP_PKEY* priv, EVP_PKEY* cert_pub, pem::KeyType type) {
    auto probe = crypto::random_bytes(kSignatureProbeBytes);
    if (!probe) return std::unexpected(probe.error());
    crypto::Bytes sig;
    {
        MdCtxPtr md(EVP_MD_CTX_new());
        EVP_PKEY_CTX* pctx = nullptr;
        if (!md || EVP_DigestSignInit(md.get(), &pctx, EVP_sha256(), nullptr, priv) != 1)
            return fail("invalid", std::format("The private key cannot sign ({}).", ossl_error_text()));
        if (auto st = set_pss(pctx, type); !st) return st;
        std::size_t len = 0;
        if (EVP_DigestSign(md.get(), nullptr, &len, uchars(*probe), probe->size()) != 1)
            return fail("invalid", std::format("The private key cannot sign ({}).", ossl_error_text()));
        sig.resize(len);
        if (EVP_DigestSign(md.get(), reinterpret_cast<unsigned char*>(sig.data()), &len, uchars(*probe), probe->size()) != 1)   // C API boundary
            return fail("invalid", std::format("The private key cannot sign ({}).", ossl_error_text()));
        sig.resize(len);
    }
    MdCtxPtr md(EVP_MD_CTX_new());
    EVP_PKEY_CTX* pctx = nullptr;
    bool ok = md && EVP_DigestVerifyInit(md.get(), &pctx, EVP_sha256(), nullptr, cert_pub) == 1;
    if (ok && type == pem::KeyType::rsa)
        ok = EVP_PKEY_CTX_set_rsa_padding(pctx, RSA_PKCS1_PSS_PADDING) == 1 &&
             EVP_PKEY_CTX_set_rsa_pss_saltlen(pctx, RSA_PSS_SALTLEN_DIGEST) == 1;
    ok = ok && EVP_DigestVerify(md.get(), uchars(sig), sig.size(), uchars(*probe), probe->size()) == 1;
    ERR_clear_error();
    if (!ok) return fail("invalid", "The private key does not belong to the certificate.");
    return {};
}

}   // namespace

bool available(std::string* why) {
    if (why != nullptr) why->clear();
    return true;
}

Identity::Identity(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
Identity::~Identity() = default;
pem::KeyType Identity::key_type() const noexcept { return impl_->key_type; }
std::size_t Identity::key_bits() const noexcept { return impl_->key_bits; }
std::size_t Identity::chain_length() const noexcept { return impl_->chain_length; }

Result<std::shared_ptr<const Identity>> Identity::from_pem(std::string_view cert_pem, std::string_view key_pem) {
    auto ders = pem::parse_certificates(cert_pem);
    if (!ders) return std::unexpected(ders.error());
    auto key = pem::parse_private_key(key_pem);
    if (!key) return std::unexpected(key.error());

    std::vector<X509Ptr> certs;
    for (std::size_t i = 0; i < ders->size(); ++i) {
        const auto& der = (*ders)[i];
        const unsigned char* p = uchars(der);
        X509Ptr c(d2i_X509(nullptr, &p, static_cast<long>(der.size())));
        if (!c || p != uchars(der) + der.size()) {
            ERR_clear_error();
            return fail("invalid", std::format("Certificate {} is not a valid X.509 certificate.", i + 1));
        }
        certs.push_back(std::move(c));
    }
    if (auto st = check_chain_order(certs); !st) return std::unexpected(st.error());

    EVP_PKEY* leaf_pub = X509_get0_pubkey(certs.front().get());
    if (leaf_pub == nullptr) {
        ERR_clear_error();
        return fail("invalid", "The certificate's public key is not supported.");
    }
    const int leaf_id = EVP_PKEY_get_base_id(leaf_pub);
    if (leaf_id != EVP_PKEY_RSA && leaf_id != EVP_PKEY_EC) return fail("invalid", "The certificate's public key is not supported.");
    if (leaf_id == EVP_PKEY_EC && !supported_curve(group_name(leaf_pub)))
        return fail("invalid", "The certificate's public key is not supported.");
    const int want_id = key->type == pem::KeyType::rsa ? EVP_PKEY_RSA : EVP_PKEY_EC;
    if (leaf_id != want_id) return fail("invalid", "The private key does not belong to the certificate (different key types).");

    PkeyPtr priv;
    if (key->type == pem::KeyType::rsa) {
        auto k = rsa_private(key->data);
        key->data = crypto::SecureBytes();   // wiped; from here only the EVP_PKEY holds the key
        if (!k) return std::unexpected(k.error());
        priv = std::move(*k);
    } else {
        crypto::Bytes leaf_point;
        if (key->ec_public_point.empty()) {
            auto lp = ec_point(leaf_pub);
            if (!lp) return std::unexpected(lp.error());
            leaf_point = std::move(*lp);
        }
        const crypto::ByteView point = key->ec_public_point.empty() ? crypto::ByteView(leaf_point) : crypto::ByteView(key->ec_public_point);
        const char* curve = curve_for_scalar(key->ec_scalar_bytes);
        if (curve == nullptr || point.size() != 1 + 2 * key->ec_scalar_bytes)
            return fail("invalid", "The private key does not belong to the certificate (different curves).");
        auto k = ec_private(curve, key->data.view(), point);
        key->data = crypto::SecureBytes();
        if (!k) return std::unexpected(k.error());
        priv = std::move(*k);
    }

    if (EVP_PKEY_eq(priv.get(), leaf_pub) != 1) {
        ERR_clear_error();
        return fail("invalid", "The private key does not belong to the certificate (the first certificate in the "
                               "file must be the server certificate).");
    }
    if (auto st = signature_round_trip(priv.get(), leaf_pub, key->type); !st) return std::unexpected(st.error());

    auto impl = std::make_unique<Identity::Impl>();
    impl->key_type = key->type;
    impl->key_bits = key->bits;
    impl->chain_length = certs.size();
    impl->key = std::move(priv);
    impl->leaf = std::move(certs.front());
    for (std::size_t i = 1; i < certs.size(); ++i) impl->chain.push_back(std::move(certs[i]));
    return std::shared_ptr<const Identity>(std::make_shared<Identity>(std::move(impl)));
}

Result<std::shared_ptr<const Identity>> Identity::from_files(const std::filesystem::path& cert_file,
                                                             const std::filesystem::path& key_file) {
    auto cert = fs::read_file(cert_file, pem::kMaxPemFileBytes);
    if (!cert) return fail("invalid", std::format("Cannot read the certificate file {}: {}", cert_file.string(), cert.error().message));
    auto key = fs::read_file(key_file, pem::kMaxPemFileBytes);
    if (!key) return fail("invalid", std::format("Cannot read the key file {}: {}", key_file.string(), key.error().message));
    auto id = from_pem(*cert, *key);
    crypto::secure_wipe(*key);
    if (!id) return fail("invalid", std::format("{} (certificate {}, key {})", id.error().message, cert_file.string(), key_file.string()));
    return id;
}

}   // namespace astrala::tls
