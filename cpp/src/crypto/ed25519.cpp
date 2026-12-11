// Ed25519 verification, written from RFC 8032 §5.1 (no copied implementation).
// Python reference: cryptography Ed25519PublicKey.verify as astrala/appupdate.py uses it.
#include "astrala/crypto/ed25519.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <span>

#include "astrala/crypto/hash.hpp"

namespace astrala::crypto {
namespace {

__extension__ using u128 = unsigned __int128;
using u64 = std::uint64_t;
constexpr u64 kMask51 = (u64{1} << 51) - 1;

// ---------------------------------------------------------------- GF(2^255 - 19)
// Value = v0 + v1·2^51 + v2·2^102 + v3·2^153 + v4·2^204; after carry() every limb is < 2^51 + 2^13.
struct Fe {
    std::array<u64, 5> v{};
};

void carry(Fe& a) noexcept {
    for (int pass = 0; pass < 2; ++pass) {
        for (std::size_t i = 0; i < 4; ++i) {
            a.v[i + 1] += a.v[i] >> 51;
            a.v[i] &= kMask51;
        }
        const u64 c = a.v[4] >> 51;
        a.v[4] &= kMask51;
        a.v[0] += 19 * c;
    }
}

Fe fe(u64 small) noexcept {
    Fe r;
    r.v[0] = small;
    return r;
}

Fe add(const Fe& a, const Fe& b) noexcept {
    Fe r;
    for (std::size_t i = 0; i < 5; ++i) r.v[i] = a.v[i] + b.v[i];
    carry(r);
    return r;
}

// a - b computed as a + 4p - b (4p limbs exceed any carried limb of b).
Fe sub(const Fe& a, const Fe& b) noexcept {
    constexpr u64 kFourP0 = 4 * ((u64{1} << 51) - 19);
    constexpr u64 kFourPi = 4 * ((u64{1} << 51) - 1);
    Fe r;
    r.v[0] = a.v[0] + kFourP0 - b.v[0];
    for (std::size_t i = 1; i < 5; ++i) r.v[i] = a.v[i] + kFourPi - b.v[i];
    carry(r);
    return r;
}

Fe neg(const Fe& a) noexcept { return sub(fe(0), a); }

Fe mul(const Fe& a, const Fe& b) noexcept {
    const auto& x = a.v;
    const auto& y = b.v;
    const u64 y1_19 = 19 * y[1], y2_19 = 19 * y[2], y3_19 = 19 * y[3], y4_19 = 19 * y[4];
    std::array<u128, 5> t{};
    t[0] = u128{x[0]} * y[0] + u128{x[1]} * y4_19 + u128{x[2]} * y3_19 + u128{x[3]} * y2_19 + u128{x[4]} * y1_19;
    t[1] = u128{x[0]} * y[1] + u128{x[1]} * y[0] + u128{x[2]} * y4_19 + u128{x[3]} * y3_19 + u128{x[4]} * y2_19;
    t[2] = u128{x[0]} * y[2] + u128{x[1]} * y[1] + u128{x[2]} * y[0] + u128{x[3]} * y4_19 + u128{x[4]} * y3_19;
    t[3] = u128{x[0]} * y[3] + u128{x[1]} * y[2] + u128{x[2]} * y[1] + u128{x[3]} * y[0] + u128{x[4]} * y4_19;
    t[4] = u128{x[0]} * y[4] + u128{x[1]} * y[3] + u128{x[2]} * y[2] + u128{x[3]} * y[1] + u128{x[4]} * y[0];
    for (std::size_t i = 0; i < 4; ++i) {
        t[i + 1] += t[i] >> 51;
        t[i] &= kMask51;
    }
    const u128 c = t[4] >> 51;
    t[4] &= kMask51;
    t[0] += c * 19;   // c < 2^61: t[0] may exceed 64 bits, so carry once more before narrowing
    t[1] += t[0] >> 51;
    t[0] &= kMask51;
    Fe r;
    for (std::size_t i = 0; i < 5; ++i) r.v[i] = static_cast<u64>(t[i]);
    carry(r);
    return r;
}

Fe sq(const Fe& a) noexcept { return mul(a, a); }

// a^e for a 256-bit little-endian exponent (square-and-multiply; exponents here are public constants).
Fe pow(const Fe& a, const std::array<std::uint8_t, 32>& e) noexcept {
    Fe r = fe(1);
    for (std::size_t i = 256; i-- > 0;) {
        r = sq(r);
        if (((e[i / 8] >> (i % 8)) & 1u) != 0) r = mul(r, a);
    }
    return r;
}

constexpr std::array<std::uint8_t, 32> le_constant(std::uint8_t first, std::uint8_t last) {
    std::array<std::uint8_t, 32> b{};
    b[0] = first;
    for (std::size_t i = 1; i < 31; ++i) b[i] = 0xFF;
    b[31] = last;
    return b;
}
constexpr auto kPMinus2 = le_constant(0xEB, 0x7F);        // 2^255 - 21
constexpr auto kPMinus5Over8 = le_constant(0xFD, 0x0F);   // 2^252 - 3
constexpr auto kPMinus1Over4 = le_constant(0xFB, 0x1F);   // 2^253 - 5

Fe inv(const Fe& a) noexcept { return pow(a, kPMinus2); }

// Canonical little-endian encoding (fully reduced mod p).
std::array<std::uint8_t, 32> to_bytes(Fe a) noexcept {
    carry(a);
    // a < 2^255 + small; subtract p when a >= p: compute a + 19 and look at bit 255.
    Fe t = a;
    t.v[0] += 19;
    for (std::size_t i = 0; i < 4; ++i) {
        t.v[i + 1] += t.v[i] >> 51;
        t.v[i] &= kMask51;
    }
    if ((t.v[4] >> 51) != 0) {
        t.v[4] &= kMask51;
        a = t;   // a + 19 - 2^255 = a - p
    } else {
        for (std::size_t i = 0; i < 4; ++i) {
            a.v[i + 1] += a.v[i] >> 51;
            a.v[i] &= kMask51;
        }
    }
    std::array<std::uint8_t, 32> out{};
    u128 acc = 0;
    int bits = 0;
    std::size_t pos = 0;
    for (std::size_t i = 0; i < 5; ++i) {
        acc |= u128{a.v[i]} << bits;
        bits += 51;
        while (bits >= 8 && pos < 32) {
            out[pos++] = static_cast<std::uint8_t>(acc & 0xFF);
            acc >>= 8;
            bits -= 8;
        }
    }
    if (pos < 32) out[pos] = static_cast<std::uint8_t>(acc & 0xFF);
    return out;
}

// The field element of the low 255 bits of `b`; nullopt when that value is >= p (non-canonical).
std::optional<Fe> from_bytes_canonical(ByteView b) noexcept {
    std::array<std::uint8_t, 32> raw{};
    for (std::size_t i = 0; i < 32; ++i) raw[i] = std::to_integer<std::uint8_t>(b[i]);
    raw[31] &= 0x7F;
    // value >= p  <=>  value in [2^255 - 19, 2^255): bytes 1..30 all 0xFF, byte 31 == 0x7F, byte 0 >= 0xED
    bool high = raw[31] == 0x7F && raw[0] >= 0xED;
    for (std::size_t i = 1; i < 31 && high; ++i) high = raw[i] == 0xFF;
    if (high) return std::nullopt;
    Fe r;
    u128 acc = 0;
    int bits = 0;
    std::size_t limb = 0;
    for (std::size_t i = 0; i < 32; ++i) {
        acc |= u128{raw[i]} << bits;
        bits += 8;
        if (bits >= 51 && limb < 4) {
            r.v[limb++] = static_cast<u64>(acc) & kMask51;
            acc >>= 51;
            bits -= 51;
        }
    }
    r.v[4] = static_cast<u64>(acc);
    return r;
}

bool equal(const Fe& a, const Fe& b) noexcept { return to_bytes(a) == to_bytes(b); }
bool is_zero(const Fe& a) noexcept { return to_bytes(a) == std::array<std::uint8_t, 32>{}; }
bool is_odd(const Fe& a) noexcept { return (to_bytes(a)[0] & 1u) != 0; }

// ---------------------------------------------------------------- the curve -x^2 + y^2 = 1 + d x^2 y^2
struct Point {
    Fe x, y, z, t;   // extended coordinates: x = X/Z, y = Y/Z, x·y = T/Z
};

struct Constants {
    Fe d, d2, sqrt_m1;
    Point base;
};

std::optional<Point> decode(ByteView b, const Constants& c) noexcept;

const Constants& constants() noexcept {
    static const Constants k = [] {
        Constants c;
        c.d = neg(mul(fe(121665), inv(fe(121666))));   // d = -121665/121666
        c.d2 = add(c.d, c.d);
        c.sqrt_m1 = pow(fe(2), kPMinus1Over4);         // 2^((p-1)/4)
        // B: y = 4/5, x even (RFC 8032 §5.1); encoding 0x58 0x66 ... 0x66.
        std::array<std::byte, 32> enc{};
        enc[0] = std::byte{0x58};
        for (std::size_t i = 1; i < 32; ++i) enc[i] = std::byte{0x66};
        c.base = *decode(enc, c);
        return c;
    }();
    return k;
}

Point identity() noexcept { return {fe(0), fe(1), fe(1), fe(0)}; }

// RFC 8032 §5.1.4 addition (complete for this curve, so it also doubles).
Point add(const Point& p, const Point& q, const Constants& c) noexcept {
    const Fe a = mul(sub(p.y, p.x), sub(q.y, q.x));
    const Fe b = mul(add(p.y, p.x), add(q.y, q.x));
    const Fe cc = mul(mul(p.t, c.d2), q.t);
    const Fe d = mul(add(p.z, p.z), q.z);
    const Fe e = sub(b, a), f = sub(d, cc), g = add(d, cc), h = add(b, a);
    return {mul(e, f), mul(g, h), mul(f, g), mul(e, h)};
}

Point negate(const Point& p) noexcept { return {neg(p.x), p.y, p.z, neg(p.t)}; }

// [s]P for a 256-bit little-endian scalar (variable time: public inputs only).
Point scalar_mul(const std::array<std::uint8_t, 32>& s, const Point& p, const Constants& c) noexcept {
    Point r = identity();
    for (std::size_t i = 256; i-- > 0;) {
        r = add(r, r, c);
        if (((s[i / 8] >> (i % 8)) & 1u) != 0) r = add(r, p, c);
    }
    return r;
}

std::array<std::uint8_t, 32> encode(const Point& p) noexcept {
    const Fe zi = inv(p.z);
    const Fe x = mul(p.x, zi), y = mul(p.y, zi);
    auto out = to_bytes(y);
    if (is_odd(x)) out[31] |= 0x80;
    return out;
}

bool is_identity(const Point& p) noexcept { return is_zero(p.x) && equal(p.y, p.z); }

bool small_order(const Point& p, const Constants& c) noexcept {
    Point q = add(p, p, c);
    q = add(q, q, c);
    q = add(q, q, c);
    return is_identity(q);
}

// RFC 8032 §5.1.3, strict (y < p required).
std::optional<Point> decode(ByteView b, const Constants& c) noexcept {
    const bool x0 = (std::to_integer<unsigned>(b[31]) & 0x80u) != 0;
    const auto yo = from_bytes_canonical(b);
    if (!yo) return std::nullopt;
    const Fe y = *yo;
    const Fe yy = sq(y);
    const Fe u = sub(yy, fe(1));
    const Fe v = add(mul(c.d, yy), fe(1));
    const Fe v3 = mul(sq(v), v);
    const Fe v7 = mul(sq(v3), v);
    Fe x = mul(mul(u, v3), pow(mul(u, v7), kPMinus5Over8));
    const Fe vxx = mul(v, sq(x));
    if (equal(vxx, u)) {
        // x is a root
    } else if (equal(vxx, neg(u))) {
        x = mul(x, c.sqrt_m1);
    } else {
        return std::nullopt;
    }
    if (is_zero(x) && x0) return std::nullopt;
    if (is_odd(x) != x0) x = neg(x);
    return Point{x, y, fe(1), mul(x, y)};
}

// ---------------------------------------------------------------- scalars mod L
using Limbs = std::array<u64, 4>;
constexpr Limbs kL = {0x5812631a5cf5d3edULL, 0x14def9dea2f79cd6ULL, 0, 0x1000000000000000ULL};   // 2^252 + 2774...493

bool geq(const Limbs& a, const Limbs& b) noexcept {
    for (std::size_t i = 4; i-- > 0;) {
        if (a[i] != b[i]) return a[i] > b[i];
    }
    return true;
}

void sub_in_place(Limbs& a, const Limbs& b) noexcept {
    u64 borrow = 0;
    for (std::size_t i = 0; i < 4; ++i) {
        const u128 d = u128{a[i]} - b[i] - borrow;
        a[i] = static_cast<u64>(d);
        borrow = static_cast<u64>(d >> 64) & 1u;
    }
}

// (little-endian bytes) mod L by binary long division (public data; simplicity over speed).
std::array<std::uint8_t, 32> reduce_mod_l(std::span<const std::byte> le) noexcept {
    Limbs r{};
    for (std::size_t bit = le.size() * 8; bit-- > 0;) {
        // r = 2r + bit; r < L < 2^253 so 2r + 1 < 2^254 fits
        for (std::size_t i = 4; i-- > 1;) r[i] = (r[i] << 1) | (r[i - 1] >> 63);
        r[0] = (r[0] << 1) | ((std::to_integer<u64>(le[bit / 8]) >> (bit % 8)) & 1u);
        if (geq(r, kL)) sub_in_place(r, kL);
    }
    std::array<std::uint8_t, 32> out{};
    for (std::size_t i = 0; i < 32; ++i) out[i] = static_cast<std::uint8_t>((r[i / 8] >> (8 * (i % 8))) & 0xFF);
    return out;
}

bool scalar_canonical(ByteView s) noexcept {
    Limbs v{};
    for (std::size_t i = 0; i < 32; ++i) v[i / 8] |= std::to_integer<u64>(s[i]) << (8 * (i % 8));
    return !geq(v, kL);
}

}   // namespace

bool ed25519_verify(ByteView public_key, ByteView message, ByteView signature) {
    if (public_key.size() != kEd25519PublicKeySize || signature.size() != kEd25519SignatureSize) return false;
    const ByteView r_bytes = signature.first(32);
    const ByteView s_bytes = signature.subspan(32);
    if (!scalar_canonical(s_bytes)) return false;
    const Constants& c = constants();
    const auto a = decode(public_key, c);
    const auto r = decode(r_bytes, c);
    if (!a || !r || small_order(*a, c) || small_order(*r, c)) return false;
    Sha512 h;
    h.update(r_bytes);
    h.update(public_key);
    h.update(message);
    const Sha512Digest digest = h.finish();
    const auto k = reduce_mod_l(digest);
    std::array<std::uint8_t, 32> s{};
    for (std::size_t i = 0; i < 32; ++i) s[i] = std::to_integer<std::uint8_t>(s_bytes[i]);
    const Point check = add(scalar_mul(s, c.base, c), scalar_mul(k, negate(*a), c), c);
    const auto enc = encode(check);
    for (std::size_t i = 0; i < 32; ++i) {
        if (enc[i] != std::to_integer<std::uint8_t>(r_bytes[i])) return false;
    }
    return true;
}

}   // namespace astrala::crypto
