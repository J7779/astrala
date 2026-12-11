// PBKDF2 (CommonCrypto on macOS, OpenSSL elsewhere) and scrypt (RFC 7914, written from the RFC text).
// Python reference: hashlib.scrypt (astrala/auth/passwords.py), cryptography Scrypt (astrala/dataops.py).
#define __STDC_WANT_LIB_EXT1__ 1
#include <string.h>

#include "astrala/crypto/kdf.hpp"

#if ASTRALA_MACOS
#include <CommonCrypto/CommonCryptoError.h>
#include <CommonCrypto/CommonKeyDerivation.h>
#else
#include <openssl/evp.h>
#endif

#include <algorithm>
#include <array>
#include <bit>
#include <new>
#include <vector>

namespace astrala::crypto {
namespace {

void wipe_words(std::span<std::uint32_t> w) noexcept { secure_wipe(std::as_writable_bytes(w)); }

std::uint32_t load_le32(ByteView b) noexcept {
    return std::to_integer<std::uint32_t>(b[0]) | (std::to_integer<std::uint32_t>(b[1]) << 8) |
           (std::to_integer<std::uint32_t>(b[2]) << 16) | (std::to_integer<std::uint32_t>(b[3]) << 24);
}

void store_le32(std::span<std::byte> b, std::uint32_t v) noexcept {
    b[0] = static_cast<std::byte>(v & 0xFF);
    b[1] = static_cast<std::byte>((v >> 8) & 0xFF);
    b[2] = static_cast<std::byte>((v >> 16) & 0xFF);
    b[3] = static_cast<std::byte>((v >> 24) & 0xFF);
}

// RFC 7914 §4: scryptBlockMix with Salsa20/8; `in` and `out` are 2r 64-byte blocks (32r words) and distinct.
void block_mix(std::span<const std::uint32_t> in, std::span<std::uint32_t> out, std::size_t r) noexcept {
    std::array<std::uint32_t, 16> x{};
    std::copy_n(in.subspan((2 * r - 1) * 16, 16).begin(), 16, x.begin());
    for (std::size_t i = 0; i < 2 * r; ++i) {
        for (std::size_t k = 0; k < 16; ++k) x[k] ^= in[i * 16 + k];
        detail::salsa20_8(x);
        const std::size_t dest = (i % 2 == 0) ? (i / 2) * 16 : (r + i / 2) * 16;   // Y0,Y2,..., Y1,Y3,...
        std::copy(x.begin(), x.end(), out.subspan(dest, 16).begin());
    }
    wipe_words(x);
}

// RFC 7914 §5: scryptROMix on one 128r-byte block `b` (in place), with V of n·32r words.
void ro_mix(std::span<std::byte> b, std::size_t r, std::uint64_t n, std::span<std::uint32_t> v,
            std::span<std::uint32_t> x, std::span<std::uint32_t> y) noexcept {
    const std::size_t words = 32 * r;
    for (std::size_t k = 0; k < words; ++k) x[k] = load_le32(b.subspan(4 * k, 4));
    for (std::uint64_t i = 0; i < n; ++i) {
        std::copy(x.begin(), x.end(), v.subspan(static_cast<std::size_t>(i) * words, words).begin());
        block_mix(x, y, r);
        std::swap_ranges(x.begin(), x.end(), y.begin());
    }
    for (std::uint64_t i = 0; i < n; ++i) {
        const std::size_t last = (2 * r - 1) * 16;   // Integerify: first 64 bits of the last 64-byte block
        const std::uint64_t integer = std::uint64_t{x[last]} | (std::uint64_t{x[last + 1]} << 32);
        const auto j = static_cast<std::size_t>(integer & (n - 1));
        const auto vj = v.subspan(j * words, words);
        for (std::size_t k = 0; k < words; ++k) x[k] ^= vj[k];
        block_mix(x, y, r);
        std::swap_ranges(x.begin(), x.end(), y.begin());
    }
    for (std::size_t k = 0; k < words; ++k) store_le32(b.subspan(4 * k, 4), x[k]);
}

}   // namespace

namespace detail {

void salsa20_8(std::span<std::uint32_t, 16> b) noexcept {
    // RFC 7914 §3 (Salsa20/8 core), column rounds then row rounds, 8 rounds = 4 double rounds.
    std::array<std::uint32_t, 16> x{};
    std::copy(b.begin(), b.end(), x.begin());
    auto quarter = [&x](std::size_t a, std::size_t bb, std::size_t c, std::size_t d) noexcept {
        x[bb] ^= std::rotl(x[a] + x[d], 7);
        x[c] ^= std::rotl(x[bb] + x[a], 9);
        x[d] ^= std::rotl(x[c] + x[bb], 13);
        x[a] ^= std::rotl(x[d] + x[c], 18);
    };
    for (int i = 0; i < 8; i += 2) {
        quarter(0, 4, 8, 12);
        quarter(5, 9, 13, 1);
        quarter(10, 14, 2, 6);
        quarter(15, 3, 7, 11);
        quarter(0, 1, 2, 3);
        quarter(5, 6, 7, 4);
        quarter(10, 11, 8, 9);
        quarter(15, 12, 13, 14);
    }
    for (std::size_t i = 0; i < 16; ++i) b[i] += x[i];
    wipe_words(x);
}

}   // namespace detail

namespace {
// PBKDF2 without the public output cap (scrypt's B is 128·r·p <= 64 KiB).
Status pbkdf2_unchecked(ByteView password, ByteView salt, std::uint32_t iterations, std::span<std::byte> out) noexcept {
#if ASTRALA_MACOS
    // C API boundary: CommonCrypto takes the password as const char* and salt/output as uint8_t*.
    const int rc = CCKeyDerivationPBKDF(kCCPBKDF2, reinterpret_cast<const char*>(password.data()), password.size(),
                                        reinterpret_cast<const std::uint8_t*>(salt.data()), salt.size(),
                                        kCCPRFHmacAlgSHA256, iterations,
                                        reinterpret_cast<std::uint8_t*>(out.data()), out.size());
    if (rc != kCCSuccess) return fail("crypto", "PBKDF2 failed.", 500);
    return {};
#else
    // C API boundary: OpenSSL takes the password as const char*, salt/output as unsigned char*, int lengths (all
    // bounded far below INT_MAX by the callers). Null pointers are avoided for empty inputs.
    static const unsigned char empty = 0;
    const auto* pw = password.empty() ? &empty : reinterpret_cast<const unsigned char*>(password.data());
    const auto* sa = salt.empty() ? &empty : reinterpret_cast<const unsigned char*>(salt.data());
    if (PKCS5_PBKDF2_HMAC(reinterpret_cast<const char*>(pw), static_cast<int>(password.size()), sa,
                          static_cast<int>(salt.size()), static_cast<int>(iterations), EVP_sha256(),
                          static_cast<int>(out.size()), reinterpret_cast<unsigned char*>(out.data())) != 1)
        return fail("crypto", "PBKDF2 failed.", 500);
    return {};
#endif
}
}   // namespace

Status pbkdf2_hmac_sha256(ByteView password, ByteView salt, std::uint32_t iterations,
                          std::span<std::byte> out) noexcept {
    if (iterations == 0 || iterations > kPbkdf2MaxIterations) return fail("invalid", "PBKDF2 iteration count out of range.");
    if (out.empty() || out.size() > kKdfMaxOutput) return fail("invalid", "PBKDF2 output length out of range.");
    if (password.size() > kKdfMaxPasswordBytes || salt.size() > kPbkdf2MaxSaltBytes)
        return fail("limit", "PBKDF2 input too long.");
    return pbkdf2_unchecked(password, salt, iterations, out);
}

Status validate_scrypt_params(const ScryptParams& prm, std::uint64_t max_n_times_r) noexcept {
    if (prm.n < 2 || !std::has_single_bit(prm.n)) return fail("invalid", "scrypt n must be a power of two >= 2.");
    if (prm.r < 1 || prm.r > kScryptMaxR) return fail("invalid", "scrypt r out of range.");
    if (prm.p < 1 || prm.p > kScryptMaxP) return fail("invalid", "scrypt p out of range.");
    if (std::uint64_t{prm.p} * prm.r >= (std::uint64_t{1} << 30)) return fail("invalid", "scrypt p*r too large.");
    // RFC 7914: N < 2^(128·r/8). Only binds for r == 1 (N < 2^16) within the memory cap.
    if (prm.r < 4 && prm.n >= (std::uint64_t{1} << (16 * prm.r))) return fail("invalid", "scrypt n too large for r.");
    std::uint64_t nr = 0;
    if (__builtin_mul_overflow(prm.n, std::uint64_t{prm.r}, &nr) || nr > max_n_times_r)
        return fail("limit", "scrypt parameters demand too much memory.");
    return {};
}

Status scrypt(ByteView password, ByteView salt, const ScryptParams& prm, std::span<std::byte> out,
              std::uint64_t max_n_times_r) {
    if (auto st = validate_scrypt_params(prm, max_n_times_r); !st) return st;
    if (out.empty() || out.size() > kKdfMaxOutput) return fail("invalid", "scrypt output length out of range.");
    if (password.size() > kKdfMaxPasswordBytes || salt.size() > kKdfMaxSaltBytes) return fail("limit", "scrypt input too long.");

    const std::size_t r = prm.r;
    const std::size_t block = 128 * r;   // r <= kScryptMaxR, p <= kScryptMaxP: B <= 64 KiB
    const std::size_t words = 32 * r;
    const auto n_words = static_cast<std::size_t>(prm.n) * words;   // n·r <= cap, so no overflow

    SecureBytes b(block * prm.p);
    std::vector<std::uint32_t> v;
    std::vector<std::uint32_t> xy;
    try {
        v.resize(n_words);
        xy.resize(2 * words);
    } catch (const std::bad_alloc&) {
        return fail("limit", "Not enough memory for scrypt.");
    }
    Status result{};
    if (auto st = pbkdf2_unchecked(password, salt, 1, b.span()); !st) {
        result = st;
    } else {
        const std::span<std::uint32_t> xs(xy);
        for (std::size_t i = 0; i < prm.p; ++i) {
            ro_mix(b.span().subspan(i * block, block), r, prm.n, v, xs.first(words), xs.subspan(words, words));
        }
        result = pbkdf2_hmac_sha256(password, b.view(), 1, out);
    }
    wipe_words(v);
    wipe_words(xy);
    return result;
}

}   // namespace astrala::crypto
