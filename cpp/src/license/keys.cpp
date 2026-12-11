// P-256 keys and strict ECDSA signatures. Verification calls Security.framework directly on macOS
// (SecKeyCreateWithData from the X9.63 point + SecKeyVerifySignature with
// kSecKeyAlgorithmECDSASignatureMessageX962SHA256) and OpenSSL 3 elsewhere (d2i_PUBKEY of the same SPKI +
// EVP_PKEY_public_check + EVP_DigestVerify with SHA-256): the `crypto` library did not exist when this was written,
// and the separate licence generator builds this library on its own.
// Python reference: licensing/reference_verify.py (cryptography's load_pem_public_key / verify).
#include "astrala/license/keys.hpp"

#include "platform.hpp"

#if ASTRALA_MACOS
#include <Security/Security.h>
#else
#include <openssl/evp.h>
#include <openssl/x509.h>

#include <memory>
#endif

#include <algorithm>
#include <array>
#include <compare>

#if ASTRALA_MACOS
#include "astrala/license/cf.hpp"
#endif

namespace astrala::license {
namespace {

// SubjectPublicKeyInfo prefix for id-ecPublicKey + prime256v1 with a 65-byte uncompressed point.
constexpr std::array<std::uint8_t, 26> kSpkiPrefix = {0x30, 0x59, 0x30, 0x13, 0x06, 0x07, 0x2a, 0x86, 0x48,
                                                      0xce, 0x3d, 0x02, 0x01, 0x06, 0x08, 0x2a, 0x86, 0x48,
                                                      0xce, 0x3d, 0x03, 0x01, 0x07, 0x03, 0x42, 0x00};

// Group order n of P-256 and floor(n / 2).
constexpr Scalar kOrder = {0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF,
                           0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xBC, 0xE6, 0xFA, 0xAD, 0xA7, 0x17,
                           0x9E, 0x84, 0xF3, 0xB9, 0xCA, 0xC2, 0xFC, 0x63, 0x25, 0x51};
constexpr Scalar kHalfOrder = {0x7F, 0xFF, 0xFF, 0xFF, 0x80, 0x00, 0x00, 0x00, 0x7F, 0xFF, 0xFF,
                               0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xDE, 0x73, 0x7D, 0x56, 0xD3, 0x8B,
                               0xCF, 0x42, 0x79, 0xDC, 0xE5, 0x61, 0x7E, 0x31, 0x92, 0xA8};

constexpr std::string_view kPemBegin = "-----BEGIN PUBLIC KEY-----";
constexpr std::string_view kPemEnd = "-----END PUBLIC KEY-----";
constexpr std::size_t kMaxPem = 4096;

bool is_zero(const Scalar& v) noexcept {
    return std::ranges::all_of(v, [](std::uint8_t b) { return b == 0; });
}

std::strong_ordering compare(const Scalar& a, const Scalar& b) noexcept {
    return std::lexicographical_compare_three_way(a.begin(), a.end(), b.begin(), b.end());
}

// Reads one DER INTEGER at `pos` (strict minimal encoding, non-negative, value fits 32 bytes).
std::optional<Scalar> read_integer(ByteView der, std::size_t& pos) noexcept {
    if (der.size() - pos < 2 || der[pos] != 0x02) return std::nullopt;
    const std::size_t len = der[pos + 1];
    pos += 2;
    if (len == 0 || len > 33 || der.size() - pos < len) return std::nullopt;
    const ByteView body = der.subspan(pos, len);
    if ((body[0] & 0x80U) != 0) return std::nullopt;                         // negative
    if (body[0] == 0x00 && (len == 1 || (body[1] & 0x80U) == 0)) {           // non-minimal (or zero)
        if (len != 1) return std::nullopt;
    }
    ByteView value = body;
    if (value.size() == 33) {
        if (value[0] != 0x00) return std::nullopt;
        value = value.subspan(1);
    } else if (value.size() > 1 && value[0] == 0x00) {
        value = value.subspan(1);
    }
    Scalar out{};
    std::ranges::copy(value, out.begin() + static_cast<std::ptrdiff_t>(32 - value.size()));
    pos += len;
    return out;
}

// Parses DER (r, s); range of r checked; s only checked against [1, n).
Result<Signature> parse_der(ByteView der) {
    if (der.size() < 8 || der.size() > kMaxSignatureDer) return fail("bad_signature", "signature has a wrong size");
    if (der[0] != 0x30 || der[1] >= 0x80 || std::size_t{der[1]} != der.size() - 2) {
        return fail("bad_signature", "signature is not a DER SEQUENCE");
    }
    std::size_t pos = 2;
    auto r = read_integer(der, pos);
    if (!r) return fail("bad_signature", "signature r is not a minimal DER INTEGER");
    auto s = read_integer(der, pos);
    if (!s) return fail("bad_signature", "signature s is not a minimal DER INTEGER");
    if (pos != der.size()) return fail("bad_signature", "trailing bytes after the signature");
    if (is_zero(*r) || compare(*r, kOrder) >= 0) return fail("bad_signature", "signature r out of range");
    if (is_zero(*s) || compare(*s, kOrder) >= 0) return fail("bad_signature", "signature s out of range");
    return Signature{*r, *s};
}

void append_integer(Bytes& out, const Scalar& v) {
    std::size_t first = 0;
    while (first < v.size() - 1 && v[first] == 0) ++first;
    const bool pad = (v[first] & 0x80U) != 0;
    out.push_back(0x02);
    out.push_back(static_cast<std::uint8_t>(v.size() - first + (pad ? 1U : 0U)));
    if (pad) out.push_back(0x00);
    out.insert(out.end(), v.begin() + static_cast<std::ptrdiff_t>(first), v.end());
}

}   // namespace

Bytes spki_der(const EcPoint& point) {
    Bytes out(kSpkiPrefix.begin(), kSpkiPrefix.end());
    out.insert(out.end(), point.begin(), point.end());
    return out;
}

std::string spki_pem(const EcPoint& point) {
    const std::string body = base64_encode(spki_der(point));
    std::string out(kPemBegin);
    out.push_back('\n');
    for (std::size_t i = 0; i < body.size(); i += 64) {
        out.append(body.substr(i, 64));
        out.push_back('\n');
    }
    out.append(kPemEnd);
    out.push_back('\n');
    return out;
}

std::string key_id_of(const EcPoint& point) {
    const Bytes der = spki_der(point);
    return hex_lower(sha256(der)).substr(0, 16);
}

Result<PublicKey> public_key_from_pem(std::string_view pem, std::optional<std::int64_t> retired_after) {
    if (pem.size() > kMaxPem) return fail("invalid", "public key PEM too large");
    const auto begin = pem.find(kPemBegin);
    const auto end = pem.find(kPemEnd);
    if (begin == std::string_view::npos || end == std::string_view::npos || end < begin ||
        pem.find(kPemBegin, begin + 1) != std::string_view::npos) {
        return fail("invalid", "not a single PUBLIC KEY PEM block");
    }
    std::string body;
    for (const char c : pem.substr(begin + kPemBegin.size(), end - begin - kPemBegin.size())) {
        if (c == '\n' || c == '\r' || c == ' ' || c == '\t') continue;
        body.push_back(c);
    }
    auto der = base64_decode(body, kSpkiDerSize);
    if (!der || der->size() != kSpkiDerSize || !std::equal(kSpkiPrefix.begin(), kSpkiPrefix.end(), der->begin())) {
        return fail("invalid", "not a P-256 SubjectPublicKeyInfo");
    }
    PublicKey key;
    std::copy(der->begin() + static_cast<std::ptrdiff_t>(kSpkiPrefix.size()), der->end(), key.point.begin());
    if (key.point[0] != 0x04) return fail("invalid", "public key point is not uncompressed");
    key.key_id = key_id_of(key.point);
    key.retired_after = retired_after;
    return key;
}

Result<Signature> parse_signature_der(ByteView der) {
    auto sig = parse_der(der);
    if (!sig) return sig;
    if (compare(sig->s, kHalfOrder) > 0) return fail("bad_signature", "signature is not low-S");
    return sig;
}

Bytes encode_signature_der(const Signature& sig) {
    Bytes body;
    append_integer(body, sig.r);
    append_integer(body, sig.s);
    Bytes out{0x30, static_cast<std::uint8_t>(body.size())};
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

Result<Bytes> normalize_signature_der(ByteView der) {
    auto sig = parse_der(der);
    if (!sig) return std::unexpected(sig.error());
    if (compare(sig->s, kHalfOrder) > 0) {
        // s = n - s, big-endian subtraction with borrow (unsigned arithmetic).
        Scalar out{};
        unsigned borrow = 0;
        for (std::size_t i = 32; i-- > 0;) {
            const unsigned a = kOrder[i];
            const unsigned b = sig->s[i] + borrow;
            borrow = a < b ? 1U : 0U;
            out[i] = static_cast<std::uint8_t>((a + (borrow << 8) - b) & 0xFFU);
        }
        sig->s = out;
    }
    return encode_signature_der(*sig);
}

bool verify_p256(const EcPoint& point, ByteView message, ByteView der) noexcept {
    if (!parse_signature_der(der)) return false;
#if ASTRALA_MACOS
    CFRef<CFDataRef> key_data = cf_data(point);
    CFRef<CFDataRef> msg = cf_data(message);
    CFRef<CFDataRef> sig = cf_data(der);
    if (!key_data || !msg || !sig) return false;
    int bits = 256;
    CFRef<CFNumberRef> size(CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &bits));
    std::array<const void*, 3> keys = {kSecAttrKeyType, kSecAttrKeyClass, kSecAttrKeySizeInBits};
    std::array<const void*, 3> values = {kSecAttrKeyTypeECSECPrimeRandom, kSecAttrKeyClassPublic, size.get()};
    CFRef<CFDictionaryRef> attrs = cf_dict(keys, values);
    if (!attrs) return false;
    CFRef<CFErrorRef> error;
    CFRef<SecKeyRef> key(SecKeyCreateWithData(key_data.get(), attrs.get(), error.out()));
    if (!key) return false;
    const Boolean ok = SecKeyVerifySignature(key.get(), kSecKeyAlgorithmECDSASignatureMessageX962SHA256, msg.get(),
                                             sig.get(), error.out());
    return ok != 0;
#else
    // The same SubjectPublicKeyInfo spki_der() writes; OpenSSL refuses points that are not on the curve.
    const Bytes spki = spki_der(point);
    const unsigned char* p = spki.data();
    const std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(d2i_PUBKEY(nullptr, &p, static_cast<long>(spki.size())),
                                                                  &EVP_PKEY_free);
    if (!key || p != spki.data() + spki.size() || EVP_PKEY_get_base_id(key.get()) != EVP_PKEY_EC) return false;
    const std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> check(
        EVP_PKEY_CTX_new_from_pkey(nullptr, key.get(), nullptr), &EVP_PKEY_CTX_free);
    if (!check || EVP_PKEY_public_check(check.get()) != 1) return false;
    const std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> md(EVP_MD_CTX_new(), &EVP_MD_CTX_free);
    if (!md || EVP_DigestVerifyInit(md.get(), nullptr, EVP_sha256(), nullptr, key.get()) != 1) return false;
    static const std::uint8_t empty = 0;
    return EVP_DigestVerify(md.get(), der.data(), der.size(), message.empty() ? &empty : message.data(), message.size()) == 1;
#endif
}

}   // namespace astrala::license
