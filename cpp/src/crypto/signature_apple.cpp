// The macOS half of signature.cpp: ECDSA P-256 and RSA via Security.framework SecKey (in-memory keys only; no
// keychain access of any kind). Keys are made with SecKeyCreateWithData after signature.cpp has unwrapped and
// checked the DER (der.hpp); signatures are checked with SecKeyVerifySignature.
#include <Security/SecItem.h>
#include <Security/SecKey.h>

#include "cf.hpp"
#include "signature_backend.hpp"

namespace astrala::crypto::backend {
namespace {

SecKeyRef sec(const detail::KeyRef& k) noexcept { return static_cast<SecKeyRef>(k.get()); }

// SecKeyCreateWithData with only type and class attributes (no permanence, no keychain, no access group).
Result<detail::KeyRef> create_key(CFStringRef type, CFStringRef cls, ByteView data) {
    auto d = cf::data(data);
    cf::Ref<CFMutableDictionaryRef> attrs(
        CFDictionaryCreateMutable(kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks));
    if (!d || !attrs) return fail("crypto", "Out of memory.", 500);
    CFDictionarySetValue(attrs.get(), kSecAttrKeyType, type);
    CFDictionarySetValue(attrs.get(), kSecAttrKeyClass, cls);
    cf::Ref<CFErrorRef> err;
    SecKeyRef key = SecKeyCreateWithData(d.get(), attrs.get(), err.out());
    if (key == nullptr) return fail("invalid", "The key was refused.");
    return detail::KeyRef(key);
}

Result<Bytes> external(SecKeyRef key) {
    cf::Ref<CFErrorRef> err;
    cf::Ref<CFDataRef> d(SecKeyCopyExternalRepresentation(key, err.out()));
    if (!d) return fail("crypto", "The key could not be exported.", 500);
    const ByteView v = cf::view(d.get());
    return Bytes(v.begin(), v.end());
}

SecKeyAlgorithm algorithm(Alg alg) noexcept {
    switch (alg) {
        case ecdsa_sha256_der: return kSecKeyAlgorithmECDSASignatureMessageX962SHA256;
        case ecdsa_sha256_raw: return kSecKeyAlgorithmECDSASignatureMessageRFC4754SHA256;
        case rsa_pkcs1_sha256: return kSecKeyAlgorithmRSASignatureMessagePKCS1v15SHA256;
        case rsa_pss_sha256: return kSecKeyAlgorithmRSASignatureMessagePSSSHA256;
    }
    return nullptr;
}

}   // namespace

void release(void* key) noexcept {
    if (key != nullptr) CFRelease(key);
}

Result<detail::KeyRef> ec_public_from_x963(ByteView point) {
    auto k = create_key(kSecAttrKeyTypeECSECPrimeRandom, kSecAttrKeyClassPublic, point);
    if (!k) return std::unexpected(k.error());
    if (SecKeyGetBlockSize(sec(*k)) != kP256ScalarSize) return fail("invalid", "Not a P-256 key.");
    return k;
}

Result<detail::KeyRef> rsa_public_from_pkcs1(ByteView pkcs1) {
    return create_key(kSecAttrKeyTypeRSA, kSecAttrKeyClassPublic, pkcs1);
}

Result<detail::KeyRef> ec_private_from_raw(ByteView point_and_scalar) {
    return create_key(kSecAttrKeyTypeECSECPrimeRandom, kSecAttrKeyClassPrivate, point_and_scalar);
}

Result<detail::KeyRef> ec_generate() {
    cf::Ref<CFMutableDictionaryRef> attrs(
        CFDictionaryCreateMutable(kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks));
    int bits = 256;
    cf::Ref<CFNumberRef> size(CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &bits));
    if (!attrs || !size) return fail("crypto", "Out of memory.", 500);
    CFDictionarySetValue(attrs.get(), kSecAttrKeyType, kSecAttrKeyTypeECSECPrimeRandom);
    CFDictionarySetValue(attrs.get(), kSecAttrKeySizeInBits, size.get());
    cf::Ref<CFErrorRef> err;
    SecKeyRef key = SecKeyCreateRandomKey(attrs.get(), err.out());
    if (key == nullptr) return fail("crypto", "Key generation failed.", 500);
    return detail::KeyRef(key);
}

Result<Bytes> public_bytes(const detail::KeyRef& key, KeyType /*type*/) { return external(sec(key)); }

Result<Bytes> ec_private_public_point(const detail::KeyRef& key) {
    SecKeyRef pub = SecKeyCopyPublicKey(sec(key));
    if (pub == nullptr) return fail("crypto", "No public key.", 500);
    detail::KeyRef owned(pub);
    return external(pub);
}

Result<SecureBytes> ec_private_bytes(const detail::KeyRef& key) {
    auto raw = external(sec(key));   // 04 || X || Y || D
    if (!raw) return std::unexpected(raw.error());
    SecureBytes held{ByteView(*raw)};
    secure_wipe(std::span<std::byte>(*raw));
    return held;
}

Result<bool> verify(const detail::KeyRef& key, Alg alg, ByteView message, ByteView signature) {
    auto m = cf::data(message);
    auto s = cf::data(signature);
    if (!m || !s) return fail("crypto", "Out of memory.", 500);
    cf::Ref<CFErrorRef> err;
    return SecKeyVerifySignature(sec(key), algorithm(alg), m.get(), s.get(), err.out()) != 0;
}

Result<Bytes> ecdsa_sign_der(const detail::KeyRef& key, ByteView message) {
    auto m = cf::data(message);
    if (!m) return fail("crypto", "Out of memory.", 500);
    cf::Ref<CFErrorRef> err;
    cf::Ref<CFDataRef> sig(SecKeyCreateSignature(sec(key), kSecKeyAlgorithmECDSASignatureMessageX962SHA256, m.get(), err.out()));
    if (!sig) return fail("crypto", "Signing failed.", 500);
    const ByteView v = cf::view(sig.get());
    return Bytes(v.begin(), v.end());
}

}   // namespace astrala::crypto::backend
