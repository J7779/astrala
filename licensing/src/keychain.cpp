// Keychain mode of the licence generator (file-based macOS keychain, non-extractable key, approval per use).
//
// An unsigned command-line tool cannot use the data-protection keychain or the Secure Enclave (both need a
// keychain-access-groups entitlement in a signed app), so this uses the file-based keychain. Its per-use approval
// (an access list with no trusted applications) and opening a keychain by path are only available through
// SecAccessCreate / SecKeychainOpen, which Apple marks deprecated since macOS 10.10 but still ships. Each deprecated
// call is wrapped individually below (push/pop around one statement); no warning class is silenced for the file.
#include <array>
#include <bit>
#include <format>
#include <string>

#include "keystore.hpp"

namespace astrala::licensing {
namespace {

using license::CFRef;

#define ASTRALA_DEPRECATED_CALL(stmt)                                          \
    _Pragma("clang diagnostic push")                                           \
    _Pragma("clang diagnostic ignored \"-Wdeprecated-declarations\"") stmt;    \
    _Pragma("clang diagnostic pop")

Result<CFRef<SecKeychainRef>> open_keychain(std::string_view path) {
    if (path.empty()) return CFRef<SecKeychainRef>();
    const std::string p(path);
    SecKeychainRef kc = nullptr;
    OSStatus st = errSecSuccess;
    ASTRALA_DEPRECATED_CALL(st = SecKeychainOpen(p.c_str(), &kc))
    if (st != errSecSuccess || kc == nullptr) return fail("keychain", "the keychain file could not be opened");
    return CFRef<SecKeychainRef>(kc);
}

Result<license::EcPoint> public_point(SecKeyRef priv) {
    CFRef<SecKeyRef> pub(SecKeyCopyPublicKey(priv));
    if (!pub) return fail("keychain", "the public key is not available");
    CFRef<CFErrorRef> err;
    CFRef<CFDataRef> data(SecKeyCopyExternalRepresentation(pub.get(), err.out()));
    const auto bytes = license::cf_bytes(data.get());
    if (bytes.size() != 65) return fail("keychain", "unexpected public key format");
    license::EcPoint point{};
    std::ranges::copy(bytes, point.begin());
    return point;
}

}   // namespace

Result<SigningKey> keychain_create(std::string_view tag, std::string_view keychain_path) {
    auto kc = open_keychain(keychain_path);
    if (!kc) return std::unexpected(kc.error());
    // Access list with an empty list of trusted applications: every use asks the user.
    CFRef<CFArrayRef> nobody(CFArrayCreate(kCFAllocatorDefault, nullptr, 0, &kCFTypeArrayCallBacks));
    auto descriptor = license::cf_string("Astrala licence signing key");
    SecAccessRef access_raw = nullptr;
    OSStatus st = errSecSuccess;
    ASTRALA_DEPRECATED_CALL(st = SecAccessCreate(descriptor.get(), nobody.get(), &access_raw))
    CFRef<SecAccessRef> access(access_raw);
    if (st != errSecSuccess || !access) return fail("keychain", "SecAccessCreate failed");
    auto tag_data = license::cf_data(license::as_bytes(tag));
    auto label = license::cf_string(std::string("Astrala licence signing key ") + std::string(tag));
    std::array<const void*, 6> pk = {kSecAttrIsPermanent, kSecAttrIsExtractable, kSecAttrIsSensitive,
                                     kSecAttrApplicationTag, kSecAttrLabel, kSecAttrAccess};
    std::array<const void*, 6> pv = {kCFBooleanTrue, kCFBooleanFalse, kCFBooleanTrue,
                                     tag_data.get(), label.get(), access.get()};
    auto priv_attrs = license::cf_dict(pk, pv);
    std::array<const void*, 1> uk = {kSecAttrIsPermanent};
    std::array<const void*, 1> uv = {kCFBooleanFalse};
    auto pub_attrs = license::cf_dict(uk, uv);
    int bits = 256;
    CFRef<CFNumberRef> size(CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &bits));
    // The file-based keychain reads extractability / sensitivity from the top level of the request (the
    // per-key dictionaries carry permanence, tag, label and access list).
    std::array<const void*, 7> k = {kSecAttrKeyType,     kSecAttrKeySizeInBits, kSecAttrIsExtractable,
                                    kSecAttrIsSensitive, kSecPrivateKeyAttrs,   kSecPublicKeyAttrs,
                                    kSecUseKeychain};
    std::array<const void*, 7> v = {kSecAttrKeyTypeECSECPrimeRandom, size.get(),       kCFBooleanFalse,
                                    kCFBooleanTrue,                  priv_attrs.get(), pub_attrs.get(),
                                    kc->get()};
    const std::size_t n = kc->get() != nullptr ? 7 : 6;
    auto attrs = license::cf_dict(std::span(k).first(n), std::span(v).first(n));
    CFRef<CFErrorRef> err;
    SigningKey key;
    key.priv = CFRef<SecKeyRef>(SecKeyCreateRandomKey(attrs.get(), err.out()));
    if (!key.priv) return fail("keychain", "the key could not be created in the keychain");
    auto point = public_point(key.priv.get());
    if (!point) return std::unexpected(point.error());
    key.point = *point;
    key.key_id = license::key_id_of(key.point);
    return key;
}

Result<SigningKey> keychain_load(std::string_view tag, std::string_view keychain_path) {
    auto kc = open_keychain(keychain_path);
    if (!kc) return std::unexpected(kc.error());
    auto tag_data = license::cf_data(license::as_bytes(tag));
    CFRef<CFArrayRef> search;
    if (kc->get() != nullptr) {
        std::array<const void*, 1> one = {kc->get()};
        search = CFRef<CFArrayRef>(CFArrayCreate(kCFAllocatorDefault, one.data(), 1, &kCFTypeArrayCallBacks));
    }
    std::array<const void*, 6> k = {kSecClass, kSecAttrKeyClass, kSecAttrApplicationTag,
                                    kSecReturnRef, kSecMatchLimit, kSecMatchSearchList};
    std::array<const void*, 6> v = {kSecClassKey, kSecAttrKeyClassPrivate, tag_data.get(),
                                    kCFBooleanTrue, kSecMatchLimitOne, search.get()};
    const std::size_t n = search ? 6 : 5;
    auto query = license::cf_dict(std::span(k).first(n), std::span(v).first(n));
    CFTypeRef found = nullptr;
    const OSStatus st = SecItemCopyMatching(query.get(), &found);
    if (st != errSecSuccess || found == nullptr || CFGetTypeID(found) != SecKeyGetTypeID()) {
        if (found != nullptr) CFRelease(found);
        return fail("keychain", "the signing key was not found in the keychain");
    }
    SigningKey key;
    // C API boundary: SecItemCopyMatching returns CFTypeRef (const void*); its type ID was checked above.
    key.priv = CFRef<SecKeyRef>(std::bit_cast<SecKeyRef>(found));
    auto point = public_point(key.priv.get());
    if (!point) return std::unexpected(point.error());
    key.point = *point;
    key.key_id = license::key_id_of(key.point);
    return key;
}

bool key_is_non_extractable(const SigningKey& key) noexcept {
    // Both: the key's own attributes say "not extractable" and an export attempt fails.
    CFRef<CFDictionaryRef> attrs(SecKeyCopyAttributes(key.priv.get()));
    if (!attrs) return false;
    const void* flag = CFDictionaryGetValue(attrs.get(), kSecAttrIsExtractable);
    if (flag == nullptr || CFGetTypeID(flag) != CFBooleanGetTypeID() ||
        CFBooleanGetValue(std::bit_cast<CFBooleanRef>(flag))) {
        return false;
    }
    CFRef<CFErrorRef> err;
    CFRef<CFDataRef> data(SecKeyCopyExternalRepresentation(key.priv.get(), err.out()));
    return !data;
}

Status test_keychain_create(std::string_view path, std::string_view password) {
    const std::string p(path);
    SecKeychainRef kc = nullptr;
    OSStatus st = errSecSuccess;
    ASTRALA_DEPRECATED_CALL(st = SecKeychainCreate(p.c_str(), static_cast<UInt32>(password.size()),
                                                   password.data(), false, nullptr, &kc))
    CFRef<SecKeychainRef> owner(kc);
    if (st != errSecSuccess) return fail("keychain", std::format("SecKeychainCreate failed ({})", st));
    return {};
}

Status test_keychain_delete(std::string_view path) {
    auto kc = open_keychain(path);
    if (!kc) return std::unexpected(kc.error());
    OSStatus st = errSecSuccess;
    ASTRALA_DEPRECATED_CALL(st = SecKeychainDelete(kc->get()))
    if (st != errSecSuccess) return fail("keychain", std::format("SecKeychainDelete failed ({})", st));
    return {};
}

}   // namespace astrala::licensing
