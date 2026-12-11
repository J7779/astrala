// AES-256-GCM: CommonCrypto (macOS) or OpenSSL (elsewhere) AES (ECB block + CTR keystream) and a hand-written constant-time GHASH
// (NIST SP 800-38D §6.4, §7.1, §7.2).
// Python reference: cryptography AESGCM as used by astrala/vault.py and astrala/dataops.py.
#include "astrala/crypto/aead.hpp"

#if ASTRALA_MACOS
#include <CommonCrypto/CommonCryptor.h>
#else
#include <openssl/evp.h>
#endif

#include <algorithm>
#include <array>

#if defined(__ARM_FEATURE_CRYPTO) || defined(__ARM_FEATURE_AES)
#include <arm_neon.h>
#define ASTRALA_HAVE_PMULL 1
#endif

namespace astrala::crypto {
namespace {

// Field element in polynomial order: bit i of (lo, hi) is the coefficient of x^i (x^0..x^63 in lo).
struct Poly {
    std::uint64_t lo = 0;
    std::uint64_t hi = 0;
};

// SP 800-38D bit order: byte 0 bit 7 is x^0. Reversing the bits of each byte and reading little-endian gives the
// plain polynomial order, where carry-less multiplication applies directly.
Poly load(std::span<const std::byte, 16> b) noexcept {
    Poly p;
    for (std::size_t k = 0; k < 8; ++k) {
        p.lo |= std::uint64_t{__builtin_bitreverse8(std::to_integer<std::uint8_t>(b[k]))} << (8 * k);
        p.hi |= std::uint64_t{__builtin_bitreverse8(std::to_integer<std::uint8_t>(b[8 + k]))} << (8 * k);
    }
    return p;
}

void store(Poly p, std::span<std::byte, 16> b) noexcept {
    for (std::size_t k = 0; k < 8; ++k) {
        b[k] = static_cast<std::byte>(__builtin_bitreverse8(static_cast<std::uint8_t>((p.lo >> (8 * k)) & 0xFF)));
        b[8 + k] = static_cast<std::byte>(__builtin_bitreverse8(static_cast<std::uint8_t>((p.hi >> (8 * k)) & 0xFF)));
    }
}

// 64x64 -> 128-bit carry-less product, constant time.
Poly clmul64(std::uint64_t a, std::uint64_t b) noexcept {
#ifdef ASTRALA_HAVE_PMULL
    const poly128_t r = vmull_p64(a, b);
    return {static_cast<std::uint64_t>(r), static_cast<std::uint64_t>(r >> 64)};
#else
    Poly r;
    for (unsigned i = 0; i < 64; ++i) {
        const std::uint64_t mask = std::uint64_t{0} - ((b >> i) & 1u);
        r.lo ^= (a << i) & mask;
        r.hi ^= (i == 0 ? 0 : (a >> (64 - i))) & mask;
    }
    return r;
#endif
}

// a·b mod x^128 + x^7 + x^2 + x + 1.
Poly gf_mul(Poly a, Poly b) noexcept {
    const Poly p0 = clmul64(a.lo, b.lo);
    const Poly p2 = clmul64(a.hi, b.hi);
    const Poly m1 = clmul64(a.lo, b.hi);
    const Poly m2 = clmul64(a.hi, b.lo);
    const std::uint64_t r0 = p0.lo;
    const std::uint64_t r1 = p0.hi ^ m1.lo ^ m2.lo;
    const std::uint64_t r2 = p2.lo ^ m1.hi ^ m2.hi;
    const std::uint64_t r3 = p2.hi;
    // x^128 = x^7 + x^2 + x + 1 (0x87): fold (r3:r2)·x^128 into the low half, then the <= 7 overflow bits.
    constexpr std::uint64_t kPoly = 0x87;
    const Poly c0 = clmul64(r2, kPoly);
    const Poly c1 = clmul64(r3, kPoly);
    const std::uint64_t w0 = c0.lo;
    const std::uint64_t w1 = c0.hi ^ c1.lo;
    const Poly d = clmul64(c1.hi, kPoly);   // c1.hi < 2^7, so d < 2^15 fits in d.lo
    return {r0 ^ w0 ^ d.lo, r1 ^ w1};
}

class Ghash {
public:
    explicit Ghash(ByteView h) noexcept : h_(load(h.first<16>())) {}
    ~Ghash() { h_ = {}; y_ = {}; }
    Ghash(const Ghash&) = delete;
    Ghash& operator=(const Ghash&) = delete;
    // Absorbs `data` zero-padded to a multiple of 16 bytes.
    void absorb_padded(ByteView data) noexcept {
        while (data.size() >= 16) {
            block(data.first<16>());
            data = data.subspan(16);
        }
        if (!data.empty()) {
            std::array<std::byte, 16> last{};
            std::ranges::copy(data, last.begin());
            block(last);
        }
    }
    void block(std::span<const std::byte, 16> b) noexcept {
        const Poly x = load(b);
        y_.lo ^= x.lo;
        y_.hi ^= x.hi;
        y_ = gf_mul(y_, h_);
    }
    [[nodiscard]] std::array<std::byte, 16> result() const noexcept {
        std::array<std::byte, 16> out{};
        store(y_, out);
        return out;
    }

private:
    Poly h_;
    Poly y_;
};

void put_be64(std::span<std::byte> out, std::uint64_t v) noexcept {
    for (std::size_t i = 0; i < 8; ++i) out[i] = static_cast<std::byte>((v >> (56 - 8 * i)) & 0xFF);
}

#if ASTRALA_MACOS
// RAII CCCryptorRef.
class Cryptor {
public:
    Cryptor() = default;
    Cryptor(const Cryptor&) = delete;
    Cryptor& operator=(const Cryptor&) = delete;
    ~Cryptor() {
        if (ref_ != nullptr) CCCryptorRelease(ref_);
    }
    CCCryptorRef* out() noexcept { return &ref_; }
    [[nodiscard]] CCCryptorRef get() const noexcept { return ref_; }

private:
    CCCryptorRef ref_ = nullptr;
};

// E_K(block) with AES-256 via CommonCrypto ECB.
Status aes_block(ByteView key, std::span<const std::byte, 16> in, std::span<std::byte, 16> out) noexcept {
    std::size_t moved = 0;
    const CCCryptorStatus st = CCCrypt(kCCEncrypt, kCCAlgorithmAES, kCCOptionECBMode, key.data(), key.size(), nullptr,
                                       in.data(), in.size(), out.data(), out.size(), &moved);
    if (st != kCCSuccess || moved != 16) return fail("crypto", "AES failed.", 500);
    return {};
}

#else
// RAII EVP_CIPHER_CTX (EVP_CIPHER_CTX_free cleanses the expanded key schedule).
class Cipher {
public:
    Cipher() noexcept : ctx_(EVP_CIPHER_CTX_new()) {}
    Cipher(const Cipher&) = delete;
    Cipher& operator=(const Cipher&) = delete;
    ~Cipher() { EVP_CIPHER_CTX_free(ctx_); }
    [[nodiscard]] EVP_CIPHER_CTX* get() const noexcept { return ctx_; }

private:
    EVP_CIPHER_CTX* ctx_;
};

// C API boundary: OpenSSL takes unsigned char* and int lengths (GCM inputs are capped far below INT_MAX for one
// call: the CTR pass is fed in pieces).
const unsigned char* uc(const std::byte* p) noexcept { return reinterpret_cast<const unsigned char*>(p); }
unsigned char* uc(std::byte* p) noexcept { return reinterpret_cast<unsigned char*>(p); }

// E_K(block) with AES-256 via OpenSSL ECB (no padding).
Status aes_block(ByteView key, std::span<const std::byte, 16> in, std::span<std::byte, 16> out) noexcept {
    Cipher c;
    int moved = 0;
    if (c.get() == nullptr || key.size() != 32 ||
        EVP_EncryptInit_ex(c.get(), EVP_aes_256_ecb(), nullptr, uc(key.data()), nullptr) != 1 ||
        EVP_CIPHER_CTX_set_padding(c.get(), 0) != 1 ||
        EVP_EncryptUpdate(c.get(), uc(out.data()), &moved, uc(in.data()), 16) != 1 || moved != 16)
        return fail("crypto", "AES failed.", 500);
    return {};
}
#endif

}   // namespace

namespace detail {
void gf128_mul(std::span<std::byte, 16> x, std::span<const std::byte, 16> h) noexcept {
    store(gf_mul(load(x), load(h)), x);
}
}   // namespace detail

Result<Aes256Gcm> Aes256Gcm::create(ByteView key) {
    if (key.size() != kAes256KeySize) return fail("invalid", "AES-256-GCM needs a 32-byte key.");
    Aes256Gcm g;
    g.key_ = SecureBytes(key);
    g.h_ = SecureBytes(16);
    const std::array<std::byte, 16> zero{};
    if (auto st = aes_block(g.key_.view(), zero, g.h_.span().first<16>()); !st) return std::unexpected(st.error());
    return g;
}

Status Aes256Gcm::crypt_ctr(ByteView nonce, ByteView in, std::span<std::byte> out) const {
    if (in.empty()) return {};
    // Counter block inc32(J0) = nonce || 00000002. At most 2^32 - 2 blocks are processed (kGcmMaxPlaintext), so the
    // low 32 bits never wrap and CommonCrypto's 128-bit big-endian increment equals GCM's inc32.
    std::array<std::byte, 16> ctr{};
    std::ranges::copy(nonce, ctr.begin());
    ctr[15] = std::byte{2};
#if ASTRALA_MACOS
    Cryptor c;
    if (CCCryptorCreateWithMode(kCCEncrypt, kCCModeCTR, kCCAlgorithmAES, ccNoPadding, ctr.data(), key_.view().data(),
                                key_.size(), nullptr, 0, 0, kCCModeOptionCTR_BE, c.out()) != kCCSuccess) {
        return fail("crypto", "AES-CTR setup failed.", 500);
    }
    std::size_t moved = 0;
    if (CCCryptorUpdate(c.get(), in.data(), in.size(), out.data(), out.size(), &moved) != kCCSuccess || moved != in.size()) {
        return fail("crypto", "AES-CTR failed.", 500);
    }
#else
    // OpenSSL's AES-CTR increments the whole 16-byte counter big-endian, like CommonCrypto's kCCModeOptionCTR_BE.
    Cipher c;
    if (c.get() == nullptr || key_.size() != 32 ||
        EVP_EncryptInit_ex(c.get(), EVP_aes_256_ctr(), nullptr, uc(key_.view().data()), uc(ctr.data())) != 1)
        return fail("crypto", "AES-CTR setup failed.", 500);
    std::size_t done = 0;
    while (done < in.size()) {
        const std::size_t n = std::min<std::size_t>(in.size() - done, std::size_t{1} << 30);
        int moved = 0;
        if (EVP_EncryptUpdate(c.get(), uc(out.data() + done), &moved, uc(in.data() + done), static_cast<int>(n)) != 1 ||
            static_cast<std::size_t>(moved) != n)
            return fail("crypto", "AES-CTR failed.", 500);
        done += n;
    }
#endif
    return {};
}

Result<std::array<std::byte, kGcmTagSize>> Aes256Gcm::tag(ByteView nonce, ByteView aad, ByteView ciphertext) const {
    Ghash gh(h_.view());
    gh.absorb_padded(aad);
    gh.absorb_padded(ciphertext);
    std::array<std::byte, 16> lens{};
    put_be64(std::span(lens).first(8), static_cast<std::uint64_t>(aad.size()) * 8);
    put_be64(std::span(lens).subspan(8), static_cast<std::uint64_t>(ciphertext.size()) * 8);
    gh.block(lens);
    std::array<std::byte, 16> s = gh.result();
    std::array<std::byte, 16> j0{};
    std::ranges::copy(nonce, j0.begin());
    j0[15] = std::byte{1};
    std::array<std::byte, 16> ej0{};
    if (auto st = aes_block(key_.view(), j0, ej0); !st) return std::unexpected(st.error());
    for (std::size_t i = 0; i < 16; ++i) s[i] ^= ej0[i];
    secure_wipe(ej0);
    return s;
}

Result<Bytes> Aes256Gcm::seal(ByteView nonce, ByteView plaintext, ByteView aad) const {
    if (nonce.size() != kGcmNonceSize) return fail("invalid", "AES-GCM nonce must be 12 bytes.");
    if (plaintext.size() > kGcmMaxPlaintext) return fail("limit", "AES-GCM plaintext too long.");
    if (aad.size() > kGcmMaxAad) return fail("limit", "AES-GCM associated data too long.");
    Bytes out(plaintext.size() + kGcmTagSize);
    const std::span<std::byte> ct = std::span(out).first(plaintext.size());
    if (auto st = crypt_ctr(nonce, plaintext, ct); !st) return std::unexpected(st.error());
    auto t = tag(nonce, aad, ct);
    if (!t) return std::unexpected(t.error());
    std::ranges::copy(*t, out.begin() + static_cast<std::ptrdiff_t>(plaintext.size()));
    return out;
}

Result<SecureBytes> Aes256Gcm::open(ByteView nonce, ByteView sealed, ByteView aad) const {
    if (nonce.size() != kGcmNonceSize) return fail("invalid", "AES-GCM nonce must be 12 bytes.");
    if (sealed.size() < kGcmTagSize) return fail("auth", "Ciphertext too short.");
    if (sealed.size() - kGcmTagSize > kGcmMaxPlaintext) return fail("limit", "AES-GCM ciphertext too long.");
    if (aad.size() > kGcmMaxAad) return fail("limit", "AES-GCM associated data too long.");
    const ByteView ct = sealed.first(sealed.size() - kGcmTagSize);
    auto expected = tag(nonce, aad, ct);
    if (!expected) return std::unexpected(expected.error());
    if (!constant_time_equal(ByteView(*expected), sealed.last(kGcmTagSize))) {
        return fail("auth", "Authentication failed (wrong key, or the data or associated data was changed).");
    }
    SecureBytes plain(ct.size());
    if (auto st = crypt_ctr(nonce, ct, plain.span()); !st) return std::unexpected(st.error());
    return plain;
}

Result<Bytes> vault_seal(ByteView key, ByteView plaintext, ByteView aad) {
    auto g = Aes256Gcm::create(key);
    if (!g) return std::unexpected(g.error());
    auto nonce = random_bytes(kGcmNonceSize);
    if (!nonce) return std::unexpected(nonce.error());
    auto sealed = g->seal(*nonce, plaintext, aad);
    if (!sealed) return std::unexpected(sealed.error());
    Bytes out = std::move(*nonce);
    out.insert(out.end(), sealed->begin(), sealed->end());
    return out;
}

Result<SecureBytes> vault_open(ByteView key, ByteView blob, ByteView aad) {
    auto g = Aes256Gcm::create(key);
    if (!g) return std::unexpected(g.error());
    if (blob.size() < kGcmNonceSize + kGcmTagSize) return fail("auth", "Vault blob too short.");
    return g->open(blob.first(kGcmNonceSize), blob.subspan(kGcmNonceSize), aad);
}

}   // namespace astrala::crypto
