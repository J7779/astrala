// Byte helpers, constant-time comparison, wiping, CSPRNG.
// Python reference: hmac.compare_digest / secrets.token_bytes / token_urlsafe / token_hex / randbelow
// (astrala/auth/*.py, astrala/publish.py, astrala/security.py, server.py).
#define __STDC_WANT_LIB_EXT1__ 1
#include <string.h>

#include "astrala/crypto/bytes.hpp"

#if ASTRALA_MACOS
#include <Security/SecRandom.h>
#else
#include <openssl/crypto.h>
#include <openssl/rand.h>
#endif

#include <algorithm>
#include <array>
#include <bit>
#include <format>

#include "astrala/crypto/codec.hpp"

namespace astrala::crypto {

std::string to_string(ByteView b) {
    std::string out;
    out.reserve(b.size());
    for (const std::byte x : b) out.push_back(static_cast<char>(x));
    return out;
}

Bytes to_bytes(std::string_view s) {
    const ByteView v = as_bytes(s);
    return Bytes(v.begin(), v.end());
}

bool constant_time_equal(ByteView a, ByteView b) noexcept {
    if (a.size() != b.size()) return false;   // lengths are public
    unsigned acc = 0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        acc |= std::to_integer<unsigned>(a[i] ^ b[i]);
        __asm__ __volatile__("" : "+r"(acc));   // keep the loop branch-free and complete
    }
    return acc == 0;
}

namespace {
// The one zeroing primitive: memset_s on macOS, OPENSSL_cleanse elsewhere (neither is optimised away).
void wipe_raw(void* p, std::size_t n) noexcept {
#if ASTRALA_MACOS
    (void)memset_s(p, n, 0, n);
#else
    OPENSSL_cleanse(p, n);
#endif
}
}   // namespace

void secure_wipe(std::span<std::byte> data) noexcept {
    if (!data.empty()) wipe_raw(data.data(), data.size());
}

void secure_wipe(std::string& s) noexcept {
    if (!s.empty()) wipe_raw(s.data(), s.size());
    s.clear();
}

SecureBytes::SecureBytes(std::size_t size) : buf_(size) {}
SecureBytes::SecureBytes(ByteView data) : buf_(data.begin(), data.end()) {}
SecureBytes::SecureBytes(SecureBytes&& other) noexcept : buf_(std::move(other.buf_)) { other.buf_.clear(); }
SecureBytes& SecureBytes::operator=(SecureBytes&& other) noexcept {
    if (this != &other) {
        wipe();
        buf_ = std::move(other.buf_);
        other.buf_.clear();
    }
    return *this;
}
SecureBytes::~SecureBytes() { wipe(); }
SecureBytes SecureBytes::clone() const { return SecureBytes(view()); }
void SecureBytes::wipe() noexcept { secure_wipe(std::span<std::byte>(buf_)); }

Status random_fill(std::span<std::byte> out) noexcept {
    if (out.empty()) return {};
#if ASTRALA_MACOS
    // C API boundary: SecRandomCopyBytes takes void*.
    if (SecRandomCopyBytes(kSecRandomDefault, out.size(), out.data()) != errSecSuccess) {
        return fail("crypto", "The system random number generator failed.", 500);
    }
#else
    // OpenSSL's DRBG (seeded from the OS: getrandom on Linux, BCryptGenRandom on Windows). RAND_bytes takes an
    // int length: fill in pieces (requests are capped at kMaxRandomRequest anyway).
    while (!out.empty()) {
        const std::size_t n = std::min<std::size_t>(out.size(), 1U << 20);
        // C API boundary: RAND_bytes writes unsigned char*.
        if (RAND_bytes(reinterpret_cast<unsigned char*>(out.data()), static_cast<int>(n)) != 1) {
            return fail("crypto", "The system random number generator failed.", 500);
        }
        out = out.subspan(n);
    }
#endif
    return {};
}

Result<Bytes> random_bytes(std::size_t n) {
    if (n > kMaxRandomRequest) return fail("limit", "Random request too large.");
    Bytes out(n);
    if (auto st = random_fill(out); !st) return std::unexpected(st.error());
    return out;
}

Result<SecureBytes> random_secure(std::size_t n) {
    if (n > kMaxRandomRequest) return fail("limit", "Random request too large.");
    SecureBytes out(n);
    if (auto st = random_fill(out.span()); !st) return std::unexpected(st.error());
    return out;
}

Result<std::string> token_urlsafe(std::size_t nbytes) {
    auto raw = random_secure(nbytes);
    if (!raw) return std::unexpected(raw.error());
    return codec::base64url_encode(raw->view());
}

Result<std::string> token_hex(std::size_t nbytes) {
    auto raw = random_secure(nbytes);
    if (!raw) return std::unexpected(raw.error());
    return codec::hex_encode(raw->view());
}

Result<std::uint64_t> random_below(std::uint64_t bound) {
    if (bound == 0) return fail("invalid", "random_below needs a positive bound.");
    if (bound == 1) return std::uint64_t{0};
    // Draw just enough bits for bound-1 and reject values >= bound (unbiased, as Python's _randbelow does).
    const int bits = std::bit_width(bound - 1);
    const std::uint64_t mask = bits >= 64 ? ~std::uint64_t{0} : ((std::uint64_t{1} << bits) - 1);
    for (;;) {
        std::array<std::byte, 8> buf{};
        if (auto st = random_fill(buf); !st) return std::unexpected(st.error());
        std::uint64_t v = 0;
        for (const std::byte b : buf) v = (v << 8) | std::to_integer<std::uint64_t>(b);
        v &= mask;
        if (v < bound) return v;
    }
}

}   // namespace astrala::crypto
