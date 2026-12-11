// PBKDF2 (RFC 8018 section 5.2), scrypt (RFC 7914 sections 3-6), AES-256-GCM (NIST SP 800-38D sections 6-7),
// written from the specifications. AES itself is CommonCrypto's (CCCryptor, ECB mode, one block at a time).
#define __STDC_WANT_LIB_EXT1__ 1
#include "crypto.hpp"

#include <CommonCrypto/CommonCryptor.h>
#include <CommonCrypto/CommonHMAC.h>
#include <Security/SecRandom.h>

#include <array>
#include <bit>
#include <string.h>
#include <utility>
#include <vector>

namespace astrala::licensing {
namespace {

using license::wipe;

// ---- scrypt helpers
inline std::uint32_t load32(const std::uint8_t* p) noexcept {
    return std::uint32_t{p[0]} | (std::uint32_t{p[1]} << 8) | (std::uint32_t{p[2]} << 16) |
           (std::uint32_t{p[3]} << 24);
}
inline void store32(std::uint8_t* p, std::uint32_t v) noexcept {
    p[0] = static_cast<std::uint8_t>(v);
    p[1] = static_cast<std::uint8_t>(v >> 8);
    p[2] = static_cast<std::uint8_t>(v >> 16);
    p[3] = static_cast<std::uint8_t>(v >> 24);
}

// Salsa20/8 core (RFC 7914 section 3) applied in place to 16 words.
void salsa20_8(std::span<std::uint32_t, 16> b) noexcept {
    std::array<std::uint32_t, 16> x{};
    std::ranges::copy(b, x.begin());
    const auto R = [](std::uint32_t a, int n) { return std::rotl(a, n); };
    for (int i = 0; i < 8; i += 2) {
        x[4] ^= R(x[0] + x[12], 7);   x[8] ^= R(x[4] + x[0], 9);
        x[12] ^= R(x[8] + x[4], 13);  x[0] ^= R(x[12] + x[8], 18);
        x[9] ^= R(x[5] + x[1], 7);    x[13] ^= R(x[9] + x[5], 9);
        x[1] ^= R(x[13] + x[9], 13);  x[5] ^= R(x[1] + x[13], 18);
        x[14] ^= R(x[10] + x[6], 7);  x[2] ^= R(x[14] + x[10], 9);
        x[6] ^= R(x[2] + x[14], 13);  x[10] ^= R(x[6] + x[2], 18);
        x[3] ^= R(x[15] + x[11], 7);  x[7] ^= R(x[3] + x[15], 9);
        x[11] ^= R(x[7] + x[3], 13);  x[15] ^= R(x[11] + x[7], 18);
        x[1] ^= R(x[0] + x[3], 7);    x[2] ^= R(x[1] + x[0], 9);
        x[3] ^= R(x[2] + x[1], 13);   x[0] ^= R(x[3] + x[2], 18);
        x[6] ^= R(x[5] + x[4], 7);    x[7] ^= R(x[6] + x[5], 9);
        x[4] ^= R(x[7] + x[6], 13);   x[5] ^= R(x[4] + x[7], 18);
        x[11] ^= R(x[10] + x[9], 7);  x[8] ^= R(x[11] + x[10], 9);
        x[9] ^= R(x[8] + x[11], 13);  x[10] ^= R(x[9] + x[8], 18);
        x[12] ^= R(x[15] + x[14], 7); x[13] ^= R(x[12] + x[15], 9);
        x[14] ^= R(x[13] + x[12], 13); x[15] ^= R(x[14] + x[13], 18);
    }
    for (std::size_t i = 0; i < 16; ++i) b[i] += x[i];
    (void)memset_s(x.data(), sizeof(x), 0, sizeof(x));
}

// scryptBlockMix (RFC 7914 section 4): B (2r blocks of 16 words) -> out.
void block_mix(std::span<const std::uint32_t> in, std::span<std::uint32_t> out, std::size_t r) noexcept {
    std::array<std::uint32_t, 16> x{};
    std::ranges::copy(in.subspan((2 * r - 1) * 16, 16), x.begin());
    for (std::size_t i = 0; i < 2 * r; ++i) {
        for (std::size_t k = 0; k < 16; ++k) x[k] ^= in[i * 16 + k];
        salsa20_8(x);
        // Even blocks to the first half, odd blocks to the second half.
        const std::size_t dst = (i % 2 == 0) ? (i / 2) * 16 : (r + i / 2) * 16;
        std::ranges::copy(x, out.begin() + static_cast<std::ptrdiff_t>(dst));
    }
    (void)memset_s(x.data(), sizeof(x), 0, sizeof(x));
}

// scryptROMix (RFC 7914 section 5) on one 128*r-byte block, in place.
void ro_mix(std::span<std::uint8_t> block, std::uint64_t n, std::size_t r, std::vector<std::uint32_t>& v,
            std::vector<std::uint32_t>& x, std::vector<std::uint32_t>& y) noexcept {
    const std::size_t words = 32 * r;
    for (std::size_t k = 0; k < words; ++k) x[k] = load32(block.subspan(k * 4).data());
    for (std::uint64_t i = 0; i < n; ++i) {
        std::ranges::copy(std::span(x).first(words), v.begin() + static_cast<std::ptrdiff_t>(i * words));
        block_mix(std::span(x).first(words), std::span(y).first(words), r);
        std::swap(x, y);
    }
    for (std::uint64_t i = 0; i < n; ++i) {
        // Integerify: first word of the last 64-byte block, mod N (N is a power of two).
        const std::uint64_t j = x[(2 * r - 1) * 16] & (n - 1);
        for (std::size_t k = 0; k < words; ++k) x[k] ^= v[j * words + k];
        block_mix(std::span(x).first(words), std::span(y).first(words), r);
        std::swap(x, y);
    }
    for (std::size_t k = 0; k < words; ++k) store32(block.subspan(k * 4).data(), x[k]);
}

// ---- AES block encryption (CommonCrypto), RAII
class Aes {
public:
    explicit Aes(ByteView key) noexcept {
        if (key.size() == kCCKeySizeAES256) {
            if (CCCryptorCreate(kCCEncrypt, kCCAlgorithmAES, kCCOptionECBMode, key.data(), key.size(), nullptr,
                                &ref_) != kCCSuccess) {
                ref_ = nullptr;
            }
        }
    }
    Aes(const Aes&) = delete;
    Aes& operator=(const Aes&) = delete;
    ~Aes() {
        if (ref_ != nullptr) CCCryptorRelease(ref_);
    }
    [[nodiscard]] bool ok() const noexcept { return ref_ != nullptr; }
    [[nodiscard]] bool encrypt(const std::array<std::uint8_t, 16>& in, std::array<std::uint8_t, 16>& out) noexcept {
        std::size_t moved = 0;
        return CCCryptorUpdate(ref_, in.data(), 16, out.data(), 16, &moved) == kCCSuccess && moved == 16;
    }

private:
    CCCryptorRef ref_ = nullptr;
};

using Block = std::array<std::uint8_t, 16>;

struct U128 {
    std::uint64_t hi = 0, lo = 0;
};

U128 to_u128(const Block& b) noexcept {
    U128 v;
    for (std::size_t i = 0; i < 8; ++i) v.hi = (v.hi << 8) | b[i];
    for (std::size_t i = 8; i < 16; ++i) v.lo = (v.lo << 8) | b[i];
    return v;
}

Block from_u128(U128 v) noexcept {
    Block b{};
    for (std::size_t i = 0; i < 8; ++i) b[7 - i] = static_cast<std::uint8_t>(v.hi >> (8 * i));
    for (std::size_t i = 0; i < 8; ++i) b[15 - i] = static_cast<std::uint8_t>(v.lo >> (8 * i));
    return b;
}

// Multiplication in GF(2^128) (SP 800-38D Algorithm 1), branch-free with masks.
U128 gf_mul(U128 x, U128 y) noexcept {
    U128 z;
    U128 v = y;
    for (int i = 0; i < 128; ++i) {
        const std::uint64_t word = i < 64 ? x.hi : x.lo;
        const std::uint64_t bit = (word >> (63 - (i % 64))) & 1U;
        const std::uint64_t mask = std::uint64_t{0} - bit;
        z.hi ^= v.hi & mask;
        z.lo ^= v.lo & mask;
        const std::uint64_t lsb = std::uint64_t{0} - (v.lo & 1U);
        v.lo = (v.lo >> 1) | (v.hi << 63);
        v.hi = (v.hi >> 1) ^ (0xE100000000000000ULL & lsb);
    }
    return z;
}

class Ghash {
public:
    explicit Ghash(const Block& h) noexcept : h_(to_u128(h)) {}
    void update(ByteView data) noexcept {
        for (std::size_t i = 0; i < data.size(); i += 16) {
            Block b{};
            const std::size_t n = std::min<std::size_t>(16, data.size() - i);
            std::ranges::copy(data.subspan(i, n), b.begin());
            const U128 x = to_u128(b);
            y_.hi ^= x.hi;
            y_.lo ^= x.lo;
            y_ = gf_mul(y_, h_);
        }
    }
    Block finish(std::uint64_t aad_len, std::uint64_t ct_len) noexcept {
        y_.hi ^= aad_len * 8;
        y_.lo ^= ct_len * 8;
        y_ = gf_mul(y_, h_);
        return from_u128(y_);
    }

private:
    U128 h_;
    U128 y_;
};

void inc32(Block& b) noexcept {
    std::uint32_t c = (std::uint32_t{b[12]} << 24) | (std::uint32_t{b[13]} << 16) | (std::uint32_t{b[14]} << 8) | b[15];
    ++c;
    b[12] = static_cast<std::uint8_t>(c >> 24);
    b[13] = static_cast<std::uint8_t>(c >> 16);
    b[14] = static_cast<std::uint8_t>(c >> 8);
    b[15] = static_cast<std::uint8_t>(c);
}

// GCTR + tag computation shared by seal and open. `data` is the input to CTR; `ct` is the ciphertext to hash.
Result<Block> gcm_core(Aes& aes, ByteView nonce, ByteView data, std::span<std::uint8_t> out, ByteView aad,
                       bool hash_output) {
    Block zero{}, h{};
    if (!aes.encrypt(zero, h)) return fail("crypto", "AES failed");
    Block j0{};
    std::ranges::copy(nonce, j0.begin());
    j0[15] = 1;
    Block ctr = j0;
    for (std::size_t i = 0; i < data.size(); i += 16) {
        inc32(ctr);
        Block ks{};
        if (!aes.encrypt(ctr, ks)) return fail("crypto", "AES failed");
        const std::size_t n = std::min<std::size_t>(16, data.size() - i);
        for (std::size_t k = 0; k < n; ++k) out[i + k] = static_cast<std::uint8_t>(data[i + k] ^ ks[k]);
        wipe(ks);
    }
    Ghash g(h);
    g.update(aad);
    g.update(hash_output ? ByteView(out.data(), data.size()) : data);
    Block s = g.finish(aad.size(), data.size());
    Block ek{};
    if (!aes.encrypt(j0, ek)) return fail("crypto", "AES failed");
    for (std::size_t k = 0; k < 16; ++k) s[k] ^= ek[k];
    wipe(h);
    wipe(ek);
    return s;
}

}   // namespace

Result<SecureBytes> pbkdf2_sha256(ByteView password, ByteView salt, std::uint32_t iterations, std::size_t out_len) {
    if (iterations == 0 || out_len == 0 || out_len > (std::size_t{1} << 20)) return fail("invalid", "PBKDF2 parameters");
    if (salt.size() > (std::size_t{1} << 30)) return fail("invalid", "PBKDF2 salt too large");
    SecureBytes out(out_len);
    Bytes msg(salt.begin(), salt.end());
    msg.resize(salt.size() + 4);
    std::uint32_t block = 1;
    for (std::size_t done = 0; done < out_len; ++block) {
        msg[salt.size()] = static_cast<std::uint8_t>(block >> 24);
        msg[salt.size() + 1] = static_cast<std::uint8_t>(block >> 16);
        msg[salt.size() + 2] = static_cast<std::uint8_t>(block >> 8);
        msg[salt.size() + 3] = static_cast<std::uint8_t>(block);
        license::Digest u = license::hmac_sha256(password, msg);
        license::Digest t = u;
        for (std::uint32_t i = 1; i < iterations; ++i) {
            u = license::hmac_sha256(password, u);
            for (std::size_t k = 0; k < t.size(); ++k) t[k] ^= u[k];
        }
        const std::size_t n = std::min(t.size(), out_len - done);
        std::ranges::copy(std::span(t).first(n), out.span().begin() + static_cast<std::ptrdiff_t>(done));
        done += n;
        wipe(u);
        wipe(t);
    }
    wipe(msg);
    return out;
}

Result<SecureBytes> scrypt(ByteView password, ByteView salt, std::uint64_t n, std::uint32_t r, std::uint32_t p,
                           std::size_t out_len) {
    if (n < 2 || n > kScryptMaxN || !std::has_single_bit(n) || r == 0 || r > kScryptMaxR || p == 0 ||
        p > kScryptMaxP || out_len == 0 || out_len > 1024) {
        return fail("invalid", "scrypt parameters out of range");
    }
    if (128 * std::uint64_t{r} * n > kScryptMaxMemory) return fail("invalid", "scrypt would need too much memory");
    const std::size_t block = 128 * std::size_t{r};
    auto b = pbkdf2_sha256(password, salt, 1, block * p);
    if (!b) return b;
    const std::size_t words = 32 * std::size_t{r};
    // V: N * 32r words (at most 2^20 * 1024 words = 4 GiB at the limits; 128 MiB at N=2^17, r=8).
    std::vector<std::uint32_t> v(static_cast<std::size_t>(n) * words);
    std::vector<std::uint32_t> x(words), y(words);
    for (std::uint32_t i = 0; i < p; ++i) ro_mix(b->span().subspan(i * block, block), n, r, v, x, y);
    (void)memset_s(v.data(), v.size() * sizeof(std::uint32_t), 0, v.size() * sizeof(std::uint32_t));
    (void)memset_s(x.data(), x.size() * sizeof(std::uint32_t), 0, x.size() * sizeof(std::uint32_t));
    (void)memset_s(y.data(), y.size() * sizeof(std::uint32_t), 0, y.size() * sizeof(std::uint32_t));
    return pbkdf2_sha256(password, b->view(), 1, out_len);
}

Result<Bytes> gcm_seal(ByteView key, ByteView nonce, ByteView plaintext, ByteView aad) {
    if (key.size() != 32 || nonce.size() != kGcmNonce || plaintext.size() > kMaxGcmData || aad.size() > kMaxGcmData) {
        return fail("invalid", "AES-GCM parameters");
    }
    Aes aes(key);
    if (!aes.ok()) return fail("crypto", "AES key setup failed");
    Bytes out(plaintext.size() + kGcmTag);
    auto tag = gcm_core(aes, nonce, plaintext, std::span(out).first(plaintext.size()), aad, true);
    if (!tag) return std::unexpected(tag.error());
    std::ranges::copy(*tag, out.begin() + static_cast<std::ptrdiff_t>(plaintext.size()));
    return out;
}

Result<SecureBytes> gcm_open(ByteView key, ByteView nonce, ByteView sealed, ByteView aad) {
    if (key.size() != 32 || nonce.size() != kGcmNonce || sealed.size() < kGcmTag || sealed.size() > kMaxGcmData ||
        aad.size() > kMaxGcmData) {
        return fail("invalid", "AES-GCM parameters");
    }
    Aes aes(key);
    if (!aes.ok()) return fail("crypto", "AES key setup failed");
    const ByteView ct = sealed.first(sealed.size() - kGcmTag);
    SecureBytes out(ct.size());
    auto tag = gcm_core(aes, nonce, ct, out.span(), aad, false);
    if (!tag) return std::unexpected(tag.error());
    if (!license::equal_constant_time(*tag, sealed.last(kGcmTag))) {
        out.clear();
        return fail("auth", "authentication failed (wrong passphrase or damaged file)");
    }
    return out;
}

Result<Bytes> random_bytes(std::size_t n) {
    if (n > 4096) return fail("invalid", "too many random bytes");
    Bytes out(n);
    if (n > 0 && SecRandomCopyBytes(kSecRandomDefault, n, out.data()) != errSecSuccess) {
        return fail("crypto", "SecRandomCopyBytes failed");
    }
    return out;
}

Result<std::string> random_uuid_v4() {
    auto b = random_bytes(16);
    if (!b) return std::unexpected(b.error());
    (*b)[6] = static_cast<std::uint8_t>(((*b)[6] & 0x0FU) | 0x40U);
    (*b)[8] = static_cast<std::uint8_t>(((*b)[8] & 0x3FU) | 0x80U);
    const std::string h = license::hex_lower(*b);
    return h.substr(0, 8) + "-" + h.substr(8, 4) + "-" + h.substr(12, 4) + "-" + h.substr(16, 4) + "-" + h.substr(20);
}

}   // namespace astrala::licensing
