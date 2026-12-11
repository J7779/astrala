// Server identity from PEM, in memory only (no keychain). Replaces what Python's ssl.SSLContext.load_cert_chain
// does for uvicorn's --ssl-certfile/--ssl-keyfile (server.py, tests/integration/test_tls.py).
//
// Route (spike result, see docs/status/tls.md): SecCertificateCreateWithData + SecKeyCreateWithData +
// SecIdentityCreate, then sec_identity_create_with_certificates for the intermediates. None of these touches a
// keychain; SecIdentityCreateWithCertificate (which searches keychains) is NOT used.
#include <Security/Security.h>

#include <format>
#include <string>
#include <utility>
#include <vector>

#include "astrala/base/fs.hpp"
#include "astrala/crypto/bytes.hpp"
#include "astrala/tls/pem.hpp"
#include "astrala/tls/tls.hpp"
#include "cf.hpp"
#include "identity_impl.hpp"

namespace astrala::tls {
namespace {

using detail::Cf;
constexpr std::size_t kSignatureProbeBytes = 32;

std::string cf_error_text(CFErrorRef err) {
    if (err == nullptr) return "unknown error";
    return std::format("Security framework error {}", CFErrorGetCode(err));
}

Cf<CFDataRef> cf_data_copy(crypto::ByteView b) {
    return Cf<CFDataRef>(CFDataCreate(nullptr, reinterpret_cast<const UInt8*>(b.data()),   // C API boundary
                                      static_cast<CFIndex>(b.size())));
}

Cf<CFDictionaryRef> dict(std::initializer_list<std::pair<CFTypeRef, CFTypeRef>> kv) {
    std::vector<const void*> keys, values;
    for (const auto& [k, v] : kv) {
        keys.push_back(k);
        values.push_back(v);
    }
    return Cf<CFDictionaryRef>(CFDictionaryCreate(nullptr, keys.data(), values.data(), static_cast<CFIndex>(keys.size()),
                                                  &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks));
}

// The external representation (PKCS#1 RSAPublicKey or X9.63 point) of a public key.
Result<Cf<CFDataRef>> external(SecKeyRef key) {
    CFErrorRef err = nullptr;
    Cf<CFDataRef> out(SecKeyCopyExternalRepresentation(key, &err));
    Cf<CFErrorRef> err_owner(err);
    if (!out) return fail("invalid", "The certificate's public key cannot be read.");
    return out;
}

crypto::ByteView view(CFDataRef d) noexcept {
    return {reinterpret_cast<const std::byte*>(CFDataGetBytePtr(d)),   // C API boundary
            static_cast<std::size_t>(CFDataGetLength(d))};
}

// Certificate i+1 must have issued certificate i (normalised issuer of i == normalised subject of i+1).
Status check_chain_order(const std::vector<Cf<SecCertificateRef>>& certs) {
    for (std::size_t i = 0; i + 1 < certs.size(); ++i) {
        Cf<CFDataRef> issuer(SecCertificateCopyNormalizedIssuerSequence(certs[i].get()));
        Cf<CFDataRef> subject(SecCertificateCopyNormalizedSubjectSequence(certs[i + 1].get()));
        if (!issuer || !subject || CFEqual(issuer.get(), subject.get()) == 0)
            return fail("invalid", std::format("The certificate chain is not in order: certificate {} did not issue "
                                               "certificate {} (put the server certificate first, then each issuer).",
                                               i + 2, i + 1));
    }
    return {};
}

// Signs a random probe with `priv` and verifies it with the certificate's public key.
Status signature_round_trip(SecKeyRef priv, SecKeyRef cert_pub, pem::KeyType type) {
    auto probe = crypto::random_bytes(kSignatureProbeBytes);
    if (!probe) return std::unexpected(probe.error());
    const SecKeyAlgorithm alg = type == pem::KeyType::rsa ? kSecKeyAlgorithmRSASignatureMessagePSSSHA256
                                                          : kSecKeyAlgorithmECDSASignatureMessageX962SHA256;
    auto msg = cf_data_copy(*probe);
    CFErrorRef err = nullptr;
    Cf<CFDataRef> sig(SecKeyCreateSignature(priv, alg, msg.get(), &err));
    Cf<CFErrorRef> err_owner(err);
    if (!sig) return fail("invalid", std::format("The private key cannot sign ({}).", cf_error_text(err)));
    CFErrorRef verr = nullptr;
    const bool ok = SecKeyVerifySignature(cert_pub, alg, msg.get(), sig.get(), &verr) != 0;
    Cf<CFErrorRef> verr_owner(verr);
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

    std::vector<Cf<SecCertificateRef>> certs;
    for (std::size_t i = 0; i < ders->size(); ++i) {
        auto d = cf_data_copy((*ders)[i]);
        Cf<SecCertificateRef> c(SecCertificateCreateWithData(nullptr, d.get()));
        if (!c) return fail("invalid", std::format("Certificate {} is not a valid X.509 certificate.", i + 1));
        certs.push_back(std::move(c));
    }
    if (auto st = check_chain_order(certs); !st) return std::unexpected(st.error());

    Cf<SecKeyRef> leaf_pub(SecCertificateCopyKey(certs.front().get()));
    if (!leaf_pub) return fail("invalid", "The certificate's public key is not supported.");
    Cf<CFDictionaryRef> leaf_attrs(SecKeyCopyAttributes(leaf_pub.get()));
    if (!leaf_attrs) return fail("invalid", "The certificate's public key is not supported.");
    const auto leaf_type = static_cast<CFTypeRef>(CFDictionaryGetValue(leaf_attrs.get(), kSecAttrKeyType));
    const CFStringRef want_type = key->type == pem::KeyType::rsa ? kSecAttrKeyTypeRSA : kSecAttrKeyTypeECSECPrimeRandom;
    if (leaf_type == nullptr || CFEqual(leaf_type, want_type) == 0)
        return fail("invalid", "The private key does not belong to the certificate (different key types).");
    auto leaf_ext = external(leaf_pub.get());
    if (!leaf_ext) return std::unexpected(leaf_ext.error());

    // The bytes SecKeyCreateWithData takes, in a wiped-on-release buffer.
    crypto::SecureBytes key_data;
    if (key->type == pem::KeyType::rsa) {
        key_data = std::move(key->data);
    } else {
        const crypto::ByteView point = key->ec_public_point.empty() ? view(leaf_ext->get()) : crypto::ByteView(key->ec_public_point);
        if (point.size() != 1 + 2 * key->ec_scalar_bytes)
            return fail("invalid", "The private key does not belong to the certificate (different curves).");
        key_data = crypto::SecureBytes(point.size() + key->ec_scalar_bytes);
        std::ranges::copy(point, key_data.span().begin());
        std::ranges::copy(key->data.view(), key_data.span().begin() + static_cast<std::ptrdiff_t>(point.size()));
        key->data = crypto::SecureBytes();
    }
    Cf<SecKeyRef> priv;
    {
        // No-copy view of the secure buffer: the only copy outside it is the one SecKey makes for itself.
        Cf<CFDataRef> kd(CFDataCreateWithBytesNoCopy(nullptr, reinterpret_cast<const UInt8*>(key_data.view().data()),   // C API boundary
                                                     static_cast<CFIndex>(key_data.size()), kCFAllocatorNull));
        auto bits = Cf<CFNumberRef>([&] {
            const auto n = static_cast<long long>(key->bits);
            return CFNumberCreate(nullptr, kCFNumberLongLongType, &n);
        }());
        auto attrs = dict({{kSecAttrKeyType, want_type}, {kSecAttrKeyClass, kSecAttrKeyClassPrivate}, {kSecAttrKeySizeInBits, bits.get()}});
        CFErrorRef err = nullptr;
        priv = Cf<SecKeyRef>(SecKeyCreateWithData(kd.get(), attrs.get(), &err));
        Cf<CFErrorRef> err_owner(err);
        if (!priv) return fail("invalid", std::format("The private key was refused ({}).", cf_error_text(err)));
    }
    key_data = crypto::SecureBytes();   // wiped; from here only SecKey holds the key

    Cf<SecKeyRef> priv_pub(SecKeyCopyPublicKey(priv.get()));
    if (!priv_pub) return fail("invalid", "The private key's public half cannot be derived.");
    auto priv_ext = external(priv_pub.get());
    if (!priv_ext) return std::unexpected(priv_ext.error());
    if (CFEqual(priv_ext->get(), leaf_ext->get()) == 0)
        return fail("invalid", "The private key does not belong to the certificate (the first certificate in the "
                               "file must be the server certificate).");
    if (auto st = signature_round_trip(priv.get(), leaf_pub.get(), key->type); !st) return std::unexpected(st.error());

    Cf<SecIdentityRef> sec_id(SecIdentityCreate(nullptr, certs.front().get(), priv.get()));
    if (!sec_id) return fail("invalid", "The certificate and key could not be paired.");
    Cf<CFMutableArrayRef> chain(CFArrayCreateMutable(nullptr, 0, &kCFTypeArrayCallBacks));
    for (std::size_t i = 1; i < certs.size(); ++i) CFArrayAppendValue(chain.get(), certs[i].get());
    sec_identity_t sid = certs.size() > 1 ? sec_identity_create_with_certificates(sec_id.get(), chain.get())
                                          : sec_identity_create(sec_id.get());
    if (sid == nullptr) return fail("invalid", "The certificate and key could not be paired.");

    auto impl = std::make_unique<Identity::Impl>();
    impl->identity = SecIdentityHandle(sid);
    impl->key_type = key->type;
    impl->key_bits = key->bits;
    impl->chain_length = certs.size();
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
