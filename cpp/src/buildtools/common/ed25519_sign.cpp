#define __STDC_WANT_LIB_EXT1__ 1
// Ed25519 signing from RFC 8032 (sections 5.1.1 to 5.1.6). Replaces the signing half of Python cryptography used by
// tools/sign_update_feed.py. Hand-written; checked against the RFC 8032 §7.1 test vectors (tests/tools).
#include "ed25519_sign.hpp"

#if ASTRALA_MACOS
#include <CommonCrypto/CommonDigest.h>
#else
#include "astrala/crypto/hash.hpp"
#endif

#include <cstdint>
#include <cstring>
#include <string_view>

namespace astrala::buildtools {
namespace {

using u64 = std::uint64_t;
using u128 = unsigned __int128;
constexpr u64 kMask51 = (u64{1} << 51) - 1;

// An element of GF(2^255 - 19): value = sum l[i] * 2^(51 i). Limbs stay below 2^54 between operations.
struct Fe {
    u64 l[5];
};

template <class T>
void wipe(T& obj) noexcept {
#if ASTRALA_MACOS
    (void)memset_s(&obj, sizeof(obj), 0, sizeof(obj));
#else
    crypto::secure_wipe(std::as_writable_bytes(std::span(&obj, 1)));
#endif
}

Fe fe_small(u64 v) noexcept { return Fe{{v, 0, 0, 0, 0}}; }

void fe_carry(Fe& h) noexcept {
    for (int round = 0; round < 2; ++round) {
        u64 c = 0;
        for (auto& x : h.l) {
            x += c;
            c = x >> 51;
            x &= kMask51;
        }
        h.l[0] += 19 * c;
    }
}

Fe fe_add(const Fe& a, const Fe& b) noexcept {
    Fe r;
    for (int i = 0; i < 5; ++i) r.l[i] = a.l[i] + b.l[i];
    fe_carry(r);
    return r;
}

// a - b computed as a + 4p - b, so no limb underflows for limbs below 2^54.
Fe fe_sub(const Fe& a, const Fe& b) noexcept {
    constexpr u64 k4p0 = 4 * ((u64{1} << 51) - 19);
    constexpr u64 k4pi = 4 * ((u64{1} << 51) - 1);
    Fe r;
    r.l[0] = a.l[0] + k4p0 - b.l[0];
    for (int i = 1; i < 5; ++i) r.l[i] = a.l[i] + k4pi - b.l[i];
    fe_carry(r);
    return r;
}

Fe fe_mul(const Fe& a, const Fe& b) noexcept {
    const u64 b1 = 19 * b.l[1], b2 = 19 * b.l[2], b3 = 19 * b.l[3], b4 = 19 * b.l[4];
    u128 t[5];
    t[0] = u128{a.l[0]} * b.l[0] + u128{a.l[1]} * b4 + u128{a.l[2]} * b3 + u128{a.l[3]} * b2 + u128{a.l[4]} * b1;
    t[1] = u128{a.l[0]} * b.l[1] + u128{a.l[1]} * b.l[0] + u128{a.l[2]} * b4 + u128{a.l[3]} * b3 + u128{a.l[4]} * b2;
    t[2] = u128{a.l[0]} * b.l[2] + u128{a.l[1]} * b.l[1] + u128{a.l[2]} * b.l[0] + u128{a.l[3]} * b4 + u128{a.l[4]} * b3;
    t[3] = u128{a.l[0]} * b.l[3] + u128{a.l[1]} * b.l[2] + u128{a.l[2]} * b.l[1] + u128{a.l[3]} * b.l[0] + u128{a.l[4]} * b4;
    t[4] = u128{a.l[0]} * b.l[4] + u128{a.l[1]} * b.l[3] + u128{a.l[2]} * b.l[2] + u128{a.l[3]} * b.l[1] + u128{a.l[4]} * b.l[0];
    Fe r;
    u128 c = 0;
    for (int i = 0; i < 5; ++i) {
        t[i] += c;
        r.l[i] = static_cast<u64>(t[i]) & kMask51;
        c = t[i] >> 51;
    }
    const u128 folded = u128{r.l[0]} + c * 19;   // c < 2^62: fold in 128 bits
    r.l[0] = static_cast<u64>(folded) & kMask51;
    r.l[1] += static_cast<u64>(folded >> 51);
    fe_carry(r);
    return r;
}

Fe fe_sq(const Fe& a) noexcept { return fe_mul(a, a); }

// a^(p-2) = a^-1 (Fermat). The exponent is public and fixed: 2^255 - 21.
Fe fe_invert(const Fe& a) noexcept {
    // bits of p - 2 from the top: bit 254..5 are 1, bits 4..0 are 01011 (2^255 - 21 = ...11101011).
    Fe r = fe_small(1);
    for (int bit = 254; bit >= 0; --bit) {
        r = fe_sq(r);
        const bool one = bit >= 5 || ((0b01011u >> bit) & 1u) != 0;
        if (one) r = fe_mul(r, a);
    }
    return r;
}

// Fully reduced little-endian 32-byte encoding.
std::array<std::uint8_t, 32> fe_bytes(Fe h) noexcept {
    fe_carry(h);
    // h < 2^255 + small; subtract p once if h >= p.
    u64 q = (h.l[0] + 19) >> 51;
    q = (h.l[1] + q) >> 51;
    q = (h.l[2] + q) >> 51;
    q = (h.l[3] + q) >> 51;
    q = (h.l[4] + q) >> 51;
    h.l[0] += 19 * q;
    u64 c = 0;
    for (auto& x : h.l) {
        x += c;
        c = x >> 51;
        x &= kMask51;
    }
    std::array<std::uint8_t, 32> out{};
    unsigned acc_bits = 0;
    u128 acc = 0;
    std::size_t pos = 0;
    for (const u64 x : h.l) {
        acc |= u128{x} << acc_bits;
        acc_bits += 51;
        while (acc_bits >= 8 && pos < out.size()) {
            out[pos++] = static_cast<std::uint8_t>(acc & 0xFF);
            acc >>= 8;
            acc_bits -= 8;
        }
    }
    if (pos < out.size()) out[pos] = static_cast<std::uint8_t>(acc & 0xFF);
    return out;
}

Fe fe_from_decimal(std::string_view digits) noexcept {
    Fe r = fe_small(0);
    const Fe ten = fe_small(10);
    for (const char ch : digits) r = fe_add(fe_mul(r, ten), fe_small(static_cast<u64>(ch - '0')));
    return r;
}

// Masked select: r = flag ? a : b, flag in {0, 1}.
Fe fe_select(u64 flag, const Fe& a, const Fe& b) noexcept {
    const u64 m = u64{0} - flag;
    Fe r;
    for (int i = 0; i < 5; ++i) r.l[i] = (a.l[i] & m) | (b.l[i] & ~m);
    return r;
}

// Extended homogeneous coordinates (X : Y : Z : T), x = X/Z, y = Y/Z, xy = T/Z (RFC 8032 §5.1.4).
struct Point {
    Fe x, y, z, t;
};

struct Curve {
    Fe d2;     // 2 d, d = -121665/121666
    Point base;
};

const Curve& curve() noexcept {
    static const Curve c = [] {
        Curve k;
        const Fe d = fe_from_decimal("37095705934669439343138083508754565189542113879843219016388785533085940283555");
        k.d2 = fe_add(d, d);
        const Fe bx = fe_from_decimal("15112221349535400772501151409588531511454012693041857206046113283949847762202");
        const Fe by = fe_from_decimal("46316835694926478169428394003475163141307993866256225615783033603165251855960");
        k.base = Point{bx, by, fe_small(1), fe_mul(bx, by)};
        return k;
    }();
    return c;
}

// The unified addition law of RFC 8032 §5.1.4 (complete: also correct for P == Q and the neutral element).
Point point_add(const Point& p, const Point& q, const Fe& d2) noexcept {
    const Fe a = fe_mul(fe_sub(p.y, p.x), fe_sub(q.y, q.x));
    const Fe b = fe_mul(fe_add(p.y, p.x), fe_add(q.y, q.x));
    const Fe c = fe_mul(fe_mul(p.t, d2), q.t);
    const Fe dd = fe_mul(fe_add(p.z, p.z), q.z);
    const Fe e = fe_sub(b, a), f = fe_sub(dd, c), g = fe_add(dd, c), h = fe_add(b, a);
    return Point{fe_mul(e, f), fe_mul(g, h), fe_mul(f, g), fe_mul(e, h)};
}

Point point_select(u64 flag, const Point& a, const Point& b) noexcept {
    return Point{fe_select(flag, a.x, b.x), fe_select(flag, a.y, b.y), fe_select(flag, a.z, b.z), fe_select(flag, a.t, b.t)};
}

// [k]B for a 256-bit little-endian scalar: double-and-add-always, the same operations for every bit.
Point scalar_mult_base(const std::array<std::uint8_t, 32>& k) noexcept {
    const Curve& cv = curve();
    Point q{fe_small(0), fe_small(1), fe_small(1), fe_small(0)};
    for (int i = 255; i >= 0; --i) {
        q = point_add(q, q, cv.d2);
        Point sum = point_add(q, cv.base, cv.d2);
        const u64 bit = (k[static_cast<std::size_t>(i / 8)] >> (i % 8)) & 1u;
        q = point_select(bit, sum, q);
        wipe(sum);
    }
    return q;
}

std::array<std::uint8_t, 32> encode_point(const Point& p) noexcept {
    Fe zi = fe_invert(p.z);
    Fe x = fe_mul(p.x, zi), y = fe_mul(p.y, zi);
    auto out = fe_bytes(y);
    auto xb = fe_bytes(x);
    out[31] = static_cast<std::uint8_t>(out[31] | ((xb[0] & 1u) << 7));
    wipe(zi);
    wipe(x);
    wipe(y);
    wipe(xb);
    return out;
}

// ------------------------------------------------------------------------- scalars mod L (32-bit limbs)

constexpr int kScalarLimbs = 9;   // 288 bits: room for 2r + 1 with r < L < 2^253
using Wide = std::array<std::uint32_t, kScalarLimbs>;

// L = 2^252 + 27742317777372353535851937790883648493, little-endian 32-bit limbs.
constexpr Wide kL{0x5CF5D3ED, 0x5812631A, 0xA2F79CD6, 0x14DEF9DE, 0, 0, 0, 0x10000000, 0};

// r = (r >= L) ? r - L : r, without branches.
void cond_sub_l(Wide& r) noexcept {
    Wide t{};
    std::uint64_t borrow = 0;
    for (int i = 0; i < kScalarLimbs; ++i) {
        const std::uint64_t d = std::uint64_t{r[static_cast<std::size_t>(i)]} - kL[static_cast<std::size_t>(i)] - borrow;
        t[static_cast<std::size_t>(i)] = static_cast<std::uint32_t>(d);
        borrow = (d >> 63) & 1u;
    }
    const std::uint32_t keep_t = static_cast<std::uint32_t>(0) - static_cast<std::uint32_t>(1u - borrow);   // all ones if no borrow
    for (int i = 0; i < kScalarLimbs; ++i) {
        const auto j = static_cast<std::size_t>(i);
        r[j] = (t[j] & keep_t) | (r[j] & ~keep_t);
    }
    wipe(t);
}

// A little-endian number of `bytes` (up to 64 bytes) reduced mod L, bit by bit from the top (constant time).
std::array<std::uint8_t, 32> reduce_mod_l(std::span<const std::uint8_t> bytes) noexcept {
    Wide r{};
    for (std::size_t n = bytes.size() * 8; n-- > 0;) {
        // r = 2r + bit
        std::uint32_t carry = (bytes[n / 8] >> (n % 8)) & 1u;
        for (auto& limb : r) {
            const std::uint32_t top = limb >> 31;
            limb = (limb << 1) | carry;
            carry = top;
        }
        cond_sub_l(r);
    }
    std::array<std::uint8_t, 32> out{};
    for (std::size_t i = 0; i < out.size(); ++i) out[i] = static_cast<std::uint8_t>(r[i / 4] >> (8 * (i % 4)));
    wipe(r);
    return out;
}

// (a * b + c) mod L for 32-byte little-endian a, b, c.
std::array<std::uint8_t, 32> mul_add_mod_l(const std::array<std::uint8_t, 32>& a, const std::array<std::uint8_t, 32>& b,
                                           const std::array<std::uint8_t, 32>& c) noexcept {
    std::array<std::uint64_t, 16> prod{};
    std::array<std::uint32_t, 8> al{}, bl{};
    for (std::size_t i = 0; i < 32; ++i) {
        al[i / 4] |= std::uint32_t{a[i]} << (8 * (i % 4));
        bl[i / 4] |= std::uint32_t{b[i]} << (8 * (i % 4));
    }
    for (std::size_t i = 0; i < 8; ++i) {
        std::uint64_t carry = 0;
        for (std::size_t j = 0; j < 8; ++j) {
            const std::uint64_t cur = prod[i + j] + std::uint64_t{al[i]} * bl[j] + carry;
            prod[i + j] = cur & 0xFFFFFFFFu;
            carry = cur >> 32;
        }
        prod[i + 8] += carry;
    }
    std::uint64_t carry = 0;
    for (std::size_t i = 0; i < 16; ++i) {
        std::uint64_t add = 0;
        if (i < 8) {
            for (std::size_t k = 0; k < 4; ++k) add |= std::uint64_t{c[4 * i + k]} << (8 * k);
        }
        const std::uint64_t cur = prod[i] + add + carry;
        prod[i] = cur & 0xFFFFFFFFu;
        carry = cur >> 32;
    }
    std::array<std::uint8_t, 64> wide{};
    for (std::size_t i = 0; i < 64; ++i) wide[i] = static_cast<std::uint8_t>(prod[i / 4] >> (8 * (i % 4)));
    auto out = reduce_mod_l(wide);
    wipe(prod);
    wipe(al);
    wipe(bl);
    wipe(wide);
    return out;
}

#if ASTRALA_MACOS
using Digest512 = std::array<std::uint8_t, CC_SHA512_DIGEST_LENGTH>;

class Sha512 {
public:
    Sha512() noexcept { CC_SHA512_Init(&ctx_); }
    ~Sha512() { wipe(ctx_); }
    Sha512(const Sha512&) = delete;
    Sha512& operator=(const Sha512&) = delete;
    void update(std::span<const std::uint8_t> data) noexcept {
        // CC_LONG is 32 bits: feed in chunks.
        constexpr std::size_t kChunk = 1u << 30;
        while (!data.empty()) {
            const std::size_t n = data.size() < kChunk ? data.size() : kChunk;
            CC_SHA512_Update(&ctx_, data.data(), static_cast<CC_LONG>(n));
            data = data.subspan(n);
        }
    }
    Digest512 finish() noexcept {
        Digest512 d{};
        CC_SHA512_Final(d.data(), &ctx_);
        return d;
    }

private:
    CC_SHA512_CTX ctx_{};
};
#else
using Digest512 = std::array<std::uint8_t, 64>;

// The crypto library's SHA-512 (OpenSSL), with the byte types of this file.
class Sha512 {
public:
    void update(std::span<const std::uint8_t> data) noexcept { h_.update(std::as_bytes(data)); }
    Digest512 finish() noexcept {
        auto r = h_.finish();   // may hash the secret seed: wiped below
        Digest512 d{};
        for (std::size_t i = 0; i < d.size(); ++i) d[i] = std::to_integer<std::uint8_t>(r[i]);
        crypto::secure_wipe(r);
        return d;
    }

private:
    crypto::Sha512 h_;
};
#endif

std::span<const std::uint8_t> u8(crypto::ByteView v) noexcept {
    // Documented C API boundary: std::byte and uint8_t have the same representation.
    return {reinterpret_cast<const std::uint8_t*>(v.data()), v.size()};
}

struct Expanded {
    std::array<std::uint8_t, 32> a{};        // clamped secret scalar
    std::array<std::uint8_t, 32> prefix{};
    ~Expanded() {
        wipe(a);
        wipe(prefix);
    }
};

void expand(std::span<const std::byte, kEd25519SeedSize> seed, Expanded& out) noexcept {
    Sha512 h;
    h.update(u8(seed));
    Digest512 d = h.finish();
    std::memcpy(out.a.data(), d.data(), 32);
    std::memcpy(out.prefix.data(), d.data() + 32, 32);
    wipe(d);
    out.a[0] = static_cast<std::uint8_t>(out.a[0] & 248u);
    out.a[31] = static_cast<std::uint8_t>((out.a[31] & 127u) | 64u);
}

}   // namespace

Ed25519Public ed25519_public_key(std::span<const std::byte, kEd25519SeedSize> seed) noexcept {
    Expanded e;
    expand(seed, e);
    Point A = scalar_mult_base(e.a);
    const auto enc = encode_point(A);
    wipe(A);
    Ed25519Public out{};
    for (std::size_t i = 0; i < out.size(); ++i) out[i] = std::byte{enc[i]};
    return out;
}

Ed25519Signature ed25519_sign(std::span<const std::byte, kEd25519SeedSize> seed, crypto::ByteView message) noexcept {
    Expanded e;
    expand(seed, e);
    Point A = scalar_mult_base(e.a);
    const auto a_enc = encode_point(A);
    wipe(A);

    Sha512 hr;
    hr.update(e.prefix);
    hr.update(u8(message));
    Digest512 rd = hr.finish();
    auto r = reduce_mod_l(rd);
    wipe(rd);
    Point R = scalar_mult_base(r);
    const auto r_enc = encode_point(R);
    wipe(R);

    Sha512 hk;
    hk.update(r_enc);
    hk.update(a_enc);
    hk.update(u8(message));
    const Digest512 kd = hk.finish();
    const auto k = reduce_mod_l(kd);
    auto s = mul_add_mod_l(k, e.a, r);
    wipe(r);

    Ed25519Signature sig{};
    for (std::size_t i = 0; i < 32; ++i) {
        sig[i] = std::byte{r_enc[i]};
        sig[32 + i] = std::byte{s[i]};
    }
    wipe(s);
    return sig;
}

}   // namespace astrala::buildtools
