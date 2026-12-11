// Test kit: Ed25519 signing (RFC 8032 §5.1.6, written from the RFC text) and RSA signing via Security.framework,
// for the fake update feed and the mock OpenID provider only.
#include "kit/test_crypto.hpp"

#if ASTRALA_MACOS
#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>
#else
#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/evp.h>
#endif

#include <format>
#include <random>
#include <stdexcept>
#include <vector>

#include "astrala/crypto/codec.hpp"
#include "astrala/crypto/hash.hpp"
#include "astrala/crypto/signature.hpp"

namespace astrala::kit {

namespace {

using u64 = std::uint64_t;
using u128 = unsigned __int128;
using Fe = std::array<u64, 5>;   // 51-bit limbs, value mod p = 2^255 - 19
constexpr u64 kMask51 = (u64{1} << 51) - 1;

Fe fe(u64 v) { return {v & kMask51, v >> 51, 0, 0, 0}; }

Fe carry(Fe a) {
    for (int r = 0; r < 2; ++r)
        for (std::size_t i = 0; i < 5; ++i) {
            const u64 c = a[i] >> 51;
            a[i] &= kMask51;
            if (i == 4) a[0] += c * 19;
            else a[i + 1] += c;
        }
    return a;
}
Fe add(const Fe& a, const Fe& b) {
    Fe r;
    for (std::size_t i = 0; i < 5; ++i) r[i] = a[i] + b[i];
    return carry(r);
}
Fe sub(const Fe& a, const Fe& b) {   // a + 4p - b
    static constexpr Fe four_p{0x1fffffffffffb4, 0x1ffffffffffffc, 0x1ffffffffffffc, 0x1ffffffffffffc, 0x1ffffffffffffc};
    Fe r;
    for (std::size_t i = 0; i < 5; ++i) r[i] = a[i] + four_p[i] - b[i];
    return carry(r);
}
Fe mul(const Fe& a, const Fe& b) {
    std::array<u128, 5> t{};
    for (std::size_t i = 0; i < 5; ++i)
        for (std::size_t j = 0; j < 5; ++j) {
            const u128 p = static_cast<u128>(a[i]) * b[j];
            if (i + j < 5) t[i + j] += p;
            else t[i + j - 5] += p * 19;
        }
    Fe r{};
    u128 c = 0;
    for (std::size_t i = 0; i < 5; ++i) {
        t[i] += c;
        r[i] = static_cast<u64>(t[i]) & kMask51;
        c = t[i] >> 51;
    }
    r[0] += static_cast<u64>(c) * 19;
    return carry(r);
}
Fe pow_bytes(const Fe& a, const std::array<std::uint8_t, 32>& e) {
    Fe r = fe(1);
    for (int bit = 255; bit >= 0; --bit) {
        r = mul(r, r);
        if ((e[static_cast<std::size_t>(bit) / 8] >> (bit % 8)) & 1u) r = mul(r, a);
    }
    return r;
}
std::array<std::uint8_t, 32> exponent(std::uint8_t low, std::uint8_t high) {
    std::array<std::uint8_t, 32> e;
    e.fill(0xff);
    e[0] = low;
    e[31] = high;
    return e;
}
Fe inv(const Fe& a) { return pow_bytes(a, exponent(0xeb, 0x7f)); }   // p - 2

std::array<std::uint8_t, 32> to_bytes(Fe a) {
    a = carry(a);
    // subtract p if a >= p
    u64 q = (a[0] + 19) >> 51;
    q = (a[1] + q) >> 51;
    q = (a[2] + q) >> 51;
    q = (a[3] + q) >> 51;
    q = (a[4] + q) >> 51;
    a[0] += 19 * q;
    for (std::size_t i = 0; i < 4; ++i) {
        a[i + 1] += a[i] >> 51;
        a[i] &= kMask51;
    }
    a[4] &= kMask51;
    std::array<std::uint8_t, 32> out{};
    u128 acc = 0;
    int bits = 0;
    std::size_t o = 0;
    for (std::size_t i = 0; i < 5; ++i) {
        acc |= static_cast<u128>(a[i]) << bits;
        bits += 51;
        while (bits >= 8 && o < 32) {
            out[o++] = static_cast<std::uint8_t>(acc & 0xffu);
            acc >>= 8;
            bits -= 8;
        }
    }
    while (o < 32) {
        out[o++] = static_cast<std::uint8_t>(acc & 0xffu);
        acc >>= 8;
    }
    return out;
}
Fe from_bytes(const std::array<std::uint8_t, 32>& b) {
    Fe r{};
    for (std::size_t bit = 0; bit < 255; ++bit)
        if ((b[bit / 8] >> (bit % 8)) & 1u) r[bit / 51] |= u64{1} << (bit % 51);
    return r;
}
bool fe_eq(const Fe& a, const Fe& b) { return to_bytes(a) == to_bytes(b); }

struct Pt {
    Fe x, y, z, t;
};
const Fe& d2() {
    static const Fe v = [] {
        const Fe d = mul(sub(fe(0), fe(121665)), inv(fe(121666)));
        return add(d, d);
    }();
    return v;
}
Pt padd(const Pt& p, const Pt& q) {
    const Fe a = mul(sub(p.y, p.x), sub(q.y, q.x)), b = mul(add(p.y, p.x), add(q.y, q.x));
    const Fe c = mul(mul(p.t, d2()), q.t), dd = mul(add(p.z, p.z), q.z);
    const Fe e = sub(b, a), f = sub(dd, c), g = add(dd, c), h = add(b, a);
    return {mul(e, f), mul(g, h), mul(f, g), mul(e, h)};
}
const Pt& base() {
    static const Pt b = [] {
        std::array<std::uint8_t, 32> enc{};
        enc.fill(0x66);
        enc[0] = 0x58;
        const Fe y = from_bytes(enc), one = fe(1);
        const Fe d = mul(sub(fe(0), fe(121665)), inv(fe(121666)));
        const Fe u = sub(mul(y, y), one), v = add(mul(d, mul(y, y)), one);
        const Fe v3 = mul(mul(v, v), v), v7 = mul(mul(v3, v3), v);
        Fe x = mul(mul(u, v3), pow_bytes(mul(u, v7), exponent(0xfd, 0x0f)));   // (p-5)/8
        if (!fe_eq(mul(v, mul(x, x)), u)) x = mul(x, pow_bytes(fe(2), exponent(0xfb, 0x1f)));   // * sqrt(-1)
        if (to_bytes(x)[0] & 1u) x = sub(fe(0), x);   // sign bit 0
        return Pt{x, y, one, mul(x, y)};
    }();
    return b;
}
Pt scalar_mult(const std::array<std::uint8_t, 32>& k) {
    Pt r{fe(0), fe(1), fe(1), fe(0)};
    for (int bit = 255; bit >= 0; --bit) {
        r = padd(r, r);
        if ((k[static_cast<std::size_t>(bit) / 8] >> (bit % 8)) & 1u) r = padd(r, base());
    }
    return r;
}
std::array<std::uint8_t, 32> encode(const Pt& p) {
    const Fe zi = inv(p.z);
    auto out = to_bytes(mul(p.y, zi));
    if (to_bytes(mul(p.x, zi))[0] & 1u) out[31] |= 0x80u;
    return out;
}

// Scalars mod L = 2^252 + 27742317777372353535851937790883648493, as little-endian 64-bit limbs.
using Wide = std::array<u64, 8>;
constexpr std::array<u64, 4> kL{0x5812631a5cf5d3edULL, 0x14def9dea2f79cd6ULL, 0, 0x1000000000000000ULL};
std::array<std::uint8_t, 32> reduce(const Wide& w) {
    std::array<u64, 5> r{};   // r < 2L
    for (int bit = 511; bit >= 0; --bit) {
        for (std::size_t i = 4; i > 0; --i) r[i] = (r[i] << 1) | (r[i - 1] >> 63);
        r[0] = (r[0] << 1) | ((w[static_cast<std::size_t>(bit) / 64] >> (bit % 64)) & 1u);
        bool ge = r[4] != 0;
        if (!ge)
            for (std::size_t i = 4; i-- > 0;) {
                if (r[i] != kL[i]) {
                    ge = r[i] > kL[i];
                    break;
                }
                if (i == 0) ge = true;
            }
        if (ge) {
            u64 borrow = 0;
            for (std::size_t i = 0; i < 5; ++i) {
                const u64 li = i < 4 ? kL[i] : 0;
                const u128 s = static_cast<u128>(r[i]) - li - borrow;
                r[i] = static_cast<u64>(s);
                borrow = (s >> 64) != 0 ? 1 : 0;
            }
        }
    }
    std::array<std::uint8_t, 32> out{};
    for (std::size_t i = 0; i < 32; ++i) out[i] = static_cast<std::uint8_t>(r[i / 8] >> (8 * (i % 8)));
    return out;
}
Wide wide_from(const crypto::Sha512Digest& h) {
    Wide w{};
    for (std::size_t i = 0; i < 64; ++i) w[i / 8] |= static_cast<u64>(std::to_integer<std::uint8_t>(h[i])) << (8 * (i % 8));
    return w;
}
std::array<u64, 4> limbs(const std::array<std::uint8_t, 32>& b) {
    std::array<u64, 4> l{};
    for (std::size_t i = 0; i < 32; ++i) l[i / 8] |= static_cast<u64>(b[i]) << (8 * (i % 8));
    return l;
}
crypto::Sha512Digest sha512_of(std::initializer_list<std::string_view> parts) {
    crypto::Sha512 h;
    for (auto p : parts) h.update(crypto::as_bytes(p));
    return h.finish();
}
std::string_view sv(const std::array<std::uint8_t, 32>& a) {
    return {reinterpret_cast<const char*>(a.data()), a.size()};   // byte array viewed as chars (no copy)
}

#if ASTRALA_MACOS
std::string cf_data(CFDataRef d) {
    std::string out(reinterpret_cast<const char*>(CFDataGetBytePtr(d)), static_cast<std::size_t>(CFDataGetLength(d)));
    CFRelease(d);
    return out;
}

// DER INTEGER reader for the PKCS#1 RSAPublicKey SecKeyCopyExternalRepresentation returns.
std::string der_int(std::string_view der, std::size_t& pos) {
    auto byte = [&]() -> unsigned {
        if (pos >= der.size()) throw std::runtime_error("bad DER");
        return static_cast<unsigned char>(der[pos++]);
    };
    if (byte() != 0x02) throw std::runtime_error("DER: INTEGER expected");
    std::size_t len = byte();
    if (len & 0x80u) {
        const std::size_t n = len & 0x7fu;
        len = 0;
        for (std::size_t i = 0; i < n; ++i) len = (len << 8) | byte();
    }
    if (pos + len > der.size()) throw std::runtime_error("bad DER");
    std::string v(der.substr(pos, len));
    pos += len;
    while (v.size() > 1 && v[0] == '\0') v.erase(0, 1);
    return v;
}
#endif

}   // namespace

// ---------------------------------------------------------------------------------------------------- Ed25519
Ed25519Key Ed25519Key::generate() {
    std::random_device rd;
    std::array<std::uint8_t, 32> seed{};
    for (auto& b : seed) b = static_cast<std::uint8_t>(rd() & 0xffu);
    return from_seed(seed);
}

Ed25519Key Ed25519Key::from_seed(const std::array<std::uint8_t, 32>& seed) {
    Ed25519Key k;
    k.seed_ = seed;
    const auto h = crypto::sha512(crypto::as_bytes(sv(seed)));
    std::array<std::uint8_t, 32> a{};
    for (std::size_t i = 0; i < 32; ++i) a[i] = std::to_integer<std::uint8_t>(h[i]);
    a[0] &= 248u;
    a[31] &= 127u;
    a[31] |= 64u;
    k.pub_ = encode(scalar_mult(a));
    return k;
}

std::string Ed25519Key::public_base64() const { return b64(sv(pub_)); }

std::array<std::uint8_t, 64> Ed25519Key::sign(std::string_view m) const {
    const auto h = crypto::sha512(crypto::as_bytes(sv(seed_)));
    std::array<std::uint8_t, 32> a{}, prefix{};
    for (std::size_t i = 0; i < 32; ++i) {
        a[i] = std::to_integer<std::uint8_t>(h[i]);
        prefix[i] = std::to_integer<std::uint8_t>(h[i + 32]);
    }
    a[0] &= 248u;
    a[31] &= 127u;
    a[31] |= 64u;
    const auto r = reduce(wide_from(sha512_of({sv(prefix), m})));
    const auto R = encode(scalar_mult(r));
    const auto k = reduce(wide_from(sha512_of({sv(R), sv(pub_), m})));
    // S = (r + k * a) mod L
    const auto kl = limbs(k), al = limbs(a), rl = limbs(r);
    Wide w{};
    for (std::size_t i = 0; i < 4; ++i) {
        u128 c = 0;
        for (std::size_t j = 0; j < 4; ++j) {
            const u128 t = static_cast<u128>(kl[i]) * al[j] + w[i + j] + c;
            w[i + j] = static_cast<u64>(t);
            c = t >> 64;
        }
        w[i + 4] += static_cast<u64>(c);
    }
    u128 c = 0;
    for (std::size_t i = 0; i < 8; ++i) {
        const u128 t = static_cast<u128>(w[i]) + (i < 4 ? rl[i] : 0) + c;
        w[i] = static_cast<u64>(t);
        c = t >> 64;
    }
    const auto S = reduce(w);
    std::array<std::uint8_t, 64> sig{};
    for (std::size_t i = 0; i < 32; ++i) {
        sig[i] = R[i];
        sig[i + 32] = S[i];
    }
    return sig;
}

// -------------------------------------------------------------------------------------------------------- RSA
#if ASTRALA_MACOS
struct RsaKey::Impl {
    SecKeyRef priv = nullptr;
    SecKeyRef pub = nullptr;
    ~Impl() {
        if (pub != nullptr) CFRelease(pub);
        if (priv != nullptr) CFRelease(priv);
    }
};
RsaKey::RsaKey(RsaKey&&) noexcept = default;
RsaKey& RsaKey::operator=(RsaKey&&) noexcept = default;
RsaKey::~RsaKey() = default;

RsaKey RsaKey::generate(int bits) {
    RsaKey k;
    k.impl_ = std::make_unique<Impl>();
    CFMutableDictionaryRef attrs = CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFNumberRef size = CFNumberCreate(nullptr, kCFNumberIntType, &bits);
    CFDictionarySetValue(attrs, kSecAttrKeyType, kSecAttrKeyTypeRSA);
    CFDictionarySetValue(attrs, kSecAttrKeySizeInBits, size);
    CFDictionarySetValue(attrs, kSecAttrIsPermanent, kCFBooleanFalse);   // memory only, never a keychain
    CFErrorRef err = nullptr;
    k.impl_->priv = SecKeyCreateRandomKey(attrs, &err);
    CFRelease(size);
    CFRelease(attrs);
    if (k.impl_->priv == nullptr) {
        if (err != nullptr) CFRelease(err);
        throw std::runtime_error("SecKeyCreateRandomKey failed");
    }
    k.impl_->pub = SecKeyCopyPublicKey(k.impl_->priv);
    return k;
}

std::string RsaKey::sign_rs256(std::string_view message) const {
    CFDataRef data = CFDataCreate(nullptr, reinterpret_cast<const UInt8*>(message.data()), static_cast<CFIndex>(message.size()));
    CFErrorRef err = nullptr;
    CFDataRef sig = SecKeyCreateSignature(impl_->priv, kSecKeyAlgorithmRSASignatureMessagePKCS1v15SHA256, data, &err);
    CFRelease(data);
    if (sig == nullptr) {
        if (err != nullptr) CFRelease(err);
        throw std::runtime_error("SecKeyCreateSignature failed");
    }
    return cf_data(sig);
}

namespace {
std::string pkcs1(SecKeyRef pub) {
    CFErrorRef err = nullptr;
    CFDataRef d = SecKeyCopyExternalRepresentation(pub, &err);
    if (d == nullptr) {
        if (err != nullptr) CFRelease(err);
        throw std::runtime_error("SecKeyCopyExternalRepresentation failed");
    }
    return cf_data(d);
}
std::size_t skip_seq(std::string_view der) {
    if (der.size() < 2 || static_cast<unsigned char>(der[0]) != 0x30) throw std::runtime_error("DER: SEQUENCE expected");
    const auto l = static_cast<unsigned char>(der[1]);
    return (l & 0x80u) ? 2 + (l & 0x7fu) : 2;
}
}   // namespace

std::string RsaKey::modulus() const {
    const std::string der = pkcs1(impl_->pub);
    std::size_t pos = skip_seq(der);
    return der_int(der, pos);
}
std::string RsaKey::exponent() const {
    const std::string der = pkcs1(impl_->pub);
    std::size_t pos = skip_seq(der);
    (void)der_int(der, pos);
    return der_int(der, pos);
}
#else
// OpenSSL (Linux, Windows): an in-memory RSA key (EVP_PKEY_Q_keygen), RS256 with EVP_DigestSign.
struct RsaKey::Impl {
    EVP_PKEY* key = nullptr;
    ~Impl() { EVP_PKEY_free(key); }
};
RsaKey::RsaKey(RsaKey&&) noexcept = default;
RsaKey& RsaKey::operator=(RsaKey&&) noexcept = default;
RsaKey::~RsaKey() = default;

RsaKey RsaKey::generate(int bits) {
    RsaKey k;
    k.impl_ = std::make_unique<Impl>();
    k.impl_->key = EVP_PKEY_Q_keygen(nullptr, nullptr, "RSA", static_cast<std::size_t>(bits));
    if (k.impl_->key == nullptr) throw std::runtime_error("EVP_PKEY_Q_keygen failed");
    return k;
}

std::string RsaKey::sign_rs256(std::string_view message) const {
    EVP_MD_CTX* md = EVP_MD_CTX_new();
    std::size_t len = 0;
    std::string sig;
    const auto* in = reinterpret_cast<const unsigned char*>(message.data());
    bool ok = md != nullptr && EVP_DigestSignInit(md, nullptr, EVP_sha256(), nullptr, impl_->key) == 1 &&
              EVP_DigestSign(md, nullptr, &len, in, message.size()) == 1;
    if (ok) {
        sig.resize(len);
        ok = EVP_DigestSign(md, reinterpret_cast<unsigned char*>(sig.data()), &len, in, message.size()) == 1;
        sig.resize(len);
    }
    EVP_MD_CTX_free(md);
    if (!ok) throw std::runtime_error("EVP_DigestSign failed");
    return sig;
}

namespace {
std::string bn_param(EVP_PKEY* key, const char* name) {
    BIGNUM* bn = nullptr;
    if (EVP_PKEY_get_bn_param(key, name, &bn) != 1 || bn == nullptr) throw std::runtime_error("EVP_PKEY_get_bn_param failed");
    std::string out(static_cast<std::size_t>(BN_num_bytes(bn)), '\0');
    BN_bn2bin(bn, reinterpret_cast<unsigned char*>(out.data()));
    BN_free(bn);
    if (out.empty()) out.push_back('\0');
    return out;
}
}   // namespace

std::string RsaKey::modulus() const { return bn_param(impl_->key, OSSL_PKEY_PARAM_RSA_N); }
std::string RsaKey::exponent() const { return bn_param(impl_->key, OSSL_PKEY_PARAM_RSA_E); }
#endif
std::string RsaKey::public_pem() const {
    const std::string n = modulus(), e = exponent();
    auto pk = crypto::PublicKey::rsa_from_components(crypto::as_bytes(n), crypto::as_bytes(e));
    if (!pk) throw std::runtime_error("rsa_from_components: " + pk.error().message);
    auto pem = pk->spki_pem();
    if (!pem) throw std::runtime_error("spki_pem: " + pem.error().message);
    return *pem;
}

std::string b64url(std::string_view bytes) { return crypto::codec::base64url_encode(crypto::as_bytes(bytes)); }
std::string b64(std::string_view bytes) { return crypto::codec::base64_encode(crypto::as_bytes(bytes)); }
std::string sha256_raw(std::string_view data) {
    const auto d = crypto::sha256(data);
    return {reinterpret_cast<const char*>(d.data()), d.size()};
}
std::string hmac_sha256_raw(std::string_view key, std::string_view data) {
    const auto d = crypto::hmac_sha256(crypto::as_bytes(key), crypto::as_bytes(data));
    return {reinterpret_cast<const char*>(d.data()), d.size()};
}

}   // namespace astrala::kit
