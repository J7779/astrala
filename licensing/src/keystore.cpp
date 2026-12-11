// File-mode signing keys: generation (SecKeyCreateRandomKey, in memory only), PKCS#8, passphrase encryption.
#include "keystore.hpp"

#include <algorithm>
#include <array>
#include <format>

#include "astrala/license/cjson.hpp"

namespace astrala::licensing {
namespace {

namespace cj = license::cjson;
using license::CFRef;

// PKCS#8 PrivateKeyInfo for P-256 with the public key included (138 bytes):
// 30 81 87 | 02 01 00 | 30 13 <ecPublicKey, prime256v1> | 04 6d 30 6b 02 01 01 04 20 <d> a1 44 03 42 00 <point>
constexpr std::array<std::uint8_t, 36> kP8Head = {0x30, 0x81, 0x87, 0x02, 0x01, 0x00, 0x30, 0x13, 0x06,
                                                  0x07, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x02, 0x01, 0x06,
                                                  0x08, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x03, 0x01, 0x07,
                                                  0x04, 0x6d, 0x30, 0x6b, 0x02, 0x01, 0x01, 0x04, 0x20};
constexpr std::array<std::uint8_t, 5> kP8Mid = {0xa1, 0x44, 0x03, 0x42, 0x00};
constexpr std::size_t kP8Size = kP8Head.size() + 32 + kP8Mid.size() + 65;
constexpr std::string_view kSelfCheck = "astrala-license-key-selfcheck";

CFRef<CFDictionaryRef> ec_attrs(CFStringRef key_class) {
    int bits = 256;
    CFRef<CFNumberRef> size(CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &bits));
    std::array<const void*, 3> k = {kSecAttrKeyType, kSecAttrKeyClass, kSecAttrKeySizeInBits};
    std::array<const void*, 3> v = {kSecAttrKeyTypeECSECPrimeRandom, key_class, size.get()};
    return license::cf_dict(k, v);
}

// Imports 04||X||Y||D as a private SecKey (in memory).
Result<SigningKey> import_private(license::ByteView raw97) {
    if (raw97.size() != 97 || raw97[0] != 0x04) return fail("crypto", "private key has a wrong size");
    auto data = license::cf_data(raw97);
    auto attrs = ec_attrs(kSecAttrKeyClassPrivate);
    CFRef<CFErrorRef> err;
    SigningKey key;
    key.priv = CFRef<SecKeyRef>(SecKeyCreateWithData(data.get(), attrs.get(), err.out()));
    if (!key.priv) return fail("crypto", "the private key could not be loaded");
    std::copy(raw97.begin(), raw97.begin() + 65, key.point.begin());
    key.key_id = license::key_id_of(key.point);
    return key;
}

std::string b64(license::ByteView b) { return license::base64url_encode(b); }

const cj::Value* field(const cj::Value& root, std::string_view name, cj::Value::Kind kind) {
    const cj::Value* v = root.find(name);
    return (v != nullptr && v->kind == kind) ? v : nullptr;
}

}   // namespace

Result<SigningKey> generate_memory_key() {
    int bits = 256;
    CFRef<CFNumberRef> size(CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &bits));
    std::array<const void*, 2> k = {kSecAttrKeyType, kSecAttrKeySizeInBits};
    std::array<const void*, 2> v = {kSecAttrKeyTypeECSECPrimeRandom, size.get()};
    auto attrs = license::cf_dict(k, v);
    CFRef<CFErrorRef> err;
    SigningKey key;
    key.priv = CFRef<SecKeyRef>(SecKeyCreateRandomKey(attrs.get(), err.out()));
    if (!key.priv) return fail("crypto", "SecKeyCreateRandomKey failed");
    CFRef<SecKeyRef> pub(SecKeyCopyPublicKey(key.priv.get()));
    CFRef<CFDataRef> pub_data(pub ? SecKeyCopyExternalRepresentation(pub.get(), err.out()) : nullptr);
    const auto bytes = license::cf_bytes(pub_data.get());
    if (bytes.size() != 65) return fail("crypto", "unexpected public key format");
    std::ranges::copy(bytes, key.point.begin());
    key.key_id = license::key_id_of(key.point);
    return key;
}

Result<Bytes> sign(const SigningKey& key, std::string_view message) {
    auto msg = license::cf_data(license::as_bytes(message));
    CFRef<CFErrorRef> err;
    CFRef<CFDataRef> sig(SecKeyCreateSignature(key.priv.get(), kSecKeyAlgorithmECDSASignatureMessageX962SHA256,
                                               msg.get(), err.out()));
    if (!sig) return fail("crypto", "signing failed (or was not approved)");
    auto der = license::normalize_signature_der(license::cf_bytes(sig.get()));
    if (!der) return fail("crypto", "the signature returned by macOS is not valid DER");
    if (!license::verify_p256(key.point, license::as_bytes(message), *der)) {
        return fail("crypto", "the new signature does not verify with the public key");
    }
    return der;
}

Result<SecureBytes> pkcs8_encode(license::ByteView d, const license::EcPoint& point) {
    if (d.size() != 32) return fail("crypto", "private scalar has a wrong size");
    SecureBytes out(kP8Size);
    auto it = std::ranges::copy(kP8Head, out.span().begin()).out;
    it = std::ranges::copy(d, it).out;
    it = std::ranges::copy(kP8Mid, it).out;
    std::ranges::copy(point, it);
    return out;
}

Result<Pkcs8> pkcs8_decode(license::ByteView der) {
    if (der.size() != kP8Size || !std::equal(kP8Head.begin(), kP8Head.end(), der.begin()) ||
        !std::equal(kP8Mid.begin(), kP8Mid.end(), der.begin() + kP8Head.size() + 32)) {
        return fail("crypto", "not a P-256 PKCS#8 private key");
    }
    Pkcs8 out;
    out.d = SecureBytes(der.subspan(kP8Head.size(), 32));
    std::ranges::copy(der.subspan(kP8Head.size() + 32 + kP8Mid.size(), 65), out.point.begin());
    return out;
}

Result<std::string> seal_key_file(const SigningKey& key, license::ByteView passphrase, std::int64_t created,
                                  const KdfParams& params) {
    CFRef<CFErrorRef> err;
    CFRef<CFDataRef> raw(SecKeyCopyExternalRepresentation(key.priv.get(), err.out()));
    // The CFData copy made by Security.framework cannot be wiped by us; it is released immediately.
    SecureBytes raw97(license::cf_bytes(raw.get()));
    raw.reset();
    if (raw97.size() != 97) return fail("crypto", "the private key cannot be exported");
    auto p8 = pkcs8_encode(raw97.view().subspan(65, 32), key.point);
    raw97.clear();
    if (!p8) return std::unexpected(p8.error());
    auto salt = random_bytes(kSaltBytes);
    auto nonce = random_bytes(kGcmNonce);
    if (!salt || !nonce) return fail("crypto", "no random bytes");
    std::vector<cj::Member> m = {
        {"format", cj::string(std::string(kKeyFileFormat))},
        {"key_id", cj::string(key.key_id)},
        {"public_key", cj::string(license::hex_lower(key.point))},
        {"created", cj::integer(created)},
        {"kdf", cj::string("scrypt")},
        {"n", cj::integer(static_cast<std::int64_t>(params.n))},
        {"r", cj::integer(params.r)},
        {"p", cj::integer(params.p)},
        {"salt", cj::string(b64(*salt))},
        {"cipher", cj::string("aes-256-gcm")},
        {"nonce", cj::string(b64(*nonce))},
    };
    const std::string aad = cj::dump_canonical(cj::object(m));
    auto kek = scrypt(passphrase, *salt, params.n, params.r, params.p, 32);
    if (!kek) return std::unexpected(kek.error());
    auto ct = gcm_seal(kek->view(), *nonce, p8->view(), license::as_bytes(aad));
    if (!ct) return std::unexpected(ct.error());
    m.push_back({"ciphertext", cj::string(b64(*ct))});
    return cj::dump_canonical(cj::object(std::move(m))) + "\n";
}

Result<SigningKey> open_key_file(std::string_view text, license::ByteView passphrase, std::uint64_t min_n) {
    if (text.size() > kMaxKeyFileBytes) return fail("invalid", "key file too large");
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.remove_suffix(1);
    auto root = cj::parse_canonical(text, cj::Limits{1, kMaxKeyFileBytes});
    if (!root || root->kind != cj::Value::Kind::object) return fail("invalid", "not an Astrala signing key file");
    const auto* format = field(*root, "format", cj::Value::Kind::string);
    const auto* kdf = field(*root, "kdf", cj::Value::Kind::string);
    const auto* cipher = field(*root, "cipher", cj::Value::Kind::string);
    const auto* n = field(*root, "n", cj::Value::Kind::integer);
    const auto* r = field(*root, "r", cj::Value::Kind::integer);
    const auto* p = field(*root, "p", cj::Value::Kind::integer);
    const auto* salt_s = field(*root, "salt", cj::Value::Kind::string);
    const auto* nonce_s = field(*root, "nonce", cj::Value::Kind::string);
    const auto* ct_s = field(*root, "ciphertext", cj::Value::Kind::string);
    const auto* pub_s = field(*root, "public_key", cj::Value::Kind::string);
    const auto* kid = field(*root, "key_id", cj::Value::Kind::string);
    if (format == nullptr || format->string != kKeyFileFormat || kdf == nullptr || kdf->string != "scrypt" ||
        cipher == nullptr || cipher->string != "aes-256-gcm" || n == nullptr || r == nullptr || p == nullptr ||
        salt_s == nullptr || nonce_s == nullptr || ct_s == nullptr || pub_s == nullptr || kid == nullptr) {
        return fail("invalid", "not an Astrala signing key file");
    }
    if (n->integer < 0 || static_cast<std::uint64_t>(n->integer) < min_n ||
        static_cast<std::uint64_t>(n->integer) > kScryptMaxN || r->integer != kKdfR || p->integer != kKdfP) {
        return fail("invalid", "key file KDF parameters are weaker than required");
    }
    auto salt = license::base64url_decode(salt_s->string, 64);
    auto nonce = license::base64url_decode(nonce_s->string, kGcmNonce);
    auto ct = license::base64url_decode(ct_s->string, 1024);
    auto pub = license::hex_decode(pub_s->string, 65);
    if (!salt || salt->size() < 16 || !nonce || nonce->size() != kGcmNonce || !ct || !pub || pub->size() != 65) {
        return fail("invalid", "key file fields are damaged");
    }
    std::vector<cj::Member> m;
    for (const auto& member : root->members) {
        if (member.key != "ciphertext") m.push_back(member);
    }
    const std::string aad = cj::dump_canonical(cj::object(std::move(m)));
    auto kek = scrypt(passphrase, *salt, static_cast<std::uint64_t>(n->integer), kKdfR, kKdfP, 32);
    if (!kek) return std::unexpected(kek.error());
    auto p8 = gcm_open(kek->view(), *nonce, *ct, license::as_bytes(aad));
    if (!p8) return std::unexpected(p8.error());
    auto parts = pkcs8_decode(p8->view());
    if (!parts) return std::unexpected(parts.error());
    if (!std::equal(parts->point.begin(), parts->point.end(), pub->begin())) {
        return fail("crypto", "key file public key does not match the private key");
    }
    SecureBytes raw(97);
    std::ranges::copy(parts->point, raw.span().begin());
    std::ranges::copy(parts->d.view(), raw.span().begin() + 65);
    auto key = import_private(raw.view());
    if (!key) return key;
    if (key->key_id != kid->string) return fail("crypto", "key file key_id does not match the key");
    // The private scalar must belong to the stored public point: sign and verify once.
    if (auto check = sign(*key, kSelfCheck); !check) return fail("crypto", "private and public key do not match");
    return key;
}

}   // namespace astrala::licensing
