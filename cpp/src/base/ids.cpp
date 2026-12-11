// Random ids. Python references: secrets.token_urlsafe / token_hex, uuid.uuid4 (str and .hex).
#define __STDC_WANT_LIB_EXT1__ 1
#include "astrala/base/ids.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <string.h>

#include "astrala/base/encoding.hpp"

#if ASTRALA_WINDOWS
#include <windows.h>
// windows.h first: bcrypt.h needs its types.
#include <bcrypt.h>

#include <cstdio>
#elif !ASTRALA_MACOS
#include <sys/random.h>

#include <cerrno>
#include <cstdio>
#endif

namespace astrala::ids {

void random_fill(std::span<std::byte> out) noexcept {
#if ASTRALA_MACOS
    if (!out.empty()) arc4random_buf(out.data(), out.size());
#elif ASTRALA_WINDOWS
    // BCryptGenRandom with the system-preferred RNG (the kernel CSPRNG). It takes a ULONG length, so large requests go
    // in pieces. A failure means no randomness is available: stop rather than hand out predictable ids or keys.
    std::size_t done = 0;
    while (done < out.size()) {
        const std::size_t n = std::min<std::size_t>(out.size() - done, 1U << 30);
        const NTSTATUS st = ::BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(out.data() + done), static_cast<ULONG>(n),
                                              BCRYPT_USE_SYSTEM_PREFERRED_RNG);
        if (st < 0) {
            std::fputs("astrala: BCryptGenRandom failed\n", stderr);
            std::abort();
        }
        done += n;
    }
#else
    // getrandom(2) from the kernel CSPRNG; it blocks only until the pool is first seeded. A failure other than an
    // interruption means no randomness is available: stop rather than hand out predictable ids or keys.
    std::size_t done = 0;
    while (done < out.size()) {
        const ssize_t n = ::getrandom(out.data() + done, out.size() - done, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            std::fputs("astrala: getrandom failed\n", stderr);
            std::abort();
        }
        done += static_cast<std::size_t>(n);
    }
#endif
}

std::string random_bytes(std::size_t n) {
    std::string out(std::min(n, kMaxRandomBytes), '\0');
    random_fill(std::as_writable_bytes(std::span(out)));
    return out;
}

std::uint64_t random_u64() noexcept {
    std::array<std::byte, 8> b{};
    random_fill(b);
    std::uint64_t v = 0;
    for (const auto x : b) v = (v << 8) | static_cast<std::uint64_t>(x);
    return v;
}

std::uint64_t random_below(std::uint64_t bound) noexcept {
    if (bound == 0) return 0;
    // Rejection sampling: draw until the value falls below the largest multiple of bound.
    const std::uint64_t limit = (0 - bound) % bound;   // 2^64 mod bound (unsigned wrap is intended)
    for (;;) {
        const std::uint64_t v = random_u64();
        if (v >= limit) return v % bound;
    }
}

std::string token_urlsafe(std::size_t nbytes) {
    std::string raw = random_bytes(nbytes);
    std::string out = encoding::base64url_encode(raw, false);
    secure_wipe(raw);
    return out;
}

std::string token_hex(std::size_t nbytes) {
    std::string raw = random_bytes(nbytes);
    std::string out = encoding::hex_encode(raw);
    secure_wipe(raw);
    return out;
}

std::string uuid4_hex() {
    std::string raw = random_bytes(16);
    raw[6] = static_cast<char>((static_cast<unsigned char>(raw[6]) & 0x0FU) | 0x40U);   // version 4
    raw[8] = static_cast<char>((static_cast<unsigned char>(raw[8]) & 0x3FU) | 0x80U);   // RFC 4122 variant
    return encoding::hex_encode(raw);
}

std::string uuid4() {
    const std::string h = uuid4_hex();
    return h.substr(0, 8) + "-" + h.substr(8, 4) + "-" + h.substr(12, 4) + "-" + h.substr(16, 4) + "-" + h.substr(20);
}

bool constant_time_equals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    if (a.empty()) return true;
#if ASTRALA_MACOS
    return timingsafe_bcmp(a.data(), b.data(), a.size()) == 0;
#else
    // Every byte is compared (no early exit); the accumulator is volatile so the loop is not shortened.
    volatile unsigned char diff = 0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        diff = static_cast<unsigned char>(diff | (static_cast<unsigned char>(a[i]) ^ static_cast<unsigned char>(b[i])));
    }
    return diff == 0;
#endif
}

void secure_wipe(std::string& secret) noexcept {
#if ASTRALA_MACOS
    if (!secret.empty()) (void)memset_s(secret.data(), secret.size(), 0, secret.size());
#elif ASTRALA_WINDOWS
    if (!secret.empty()) ::SecureZeroMemory(secret.data(), secret.size());
#else
    if (!secret.empty()) ::explicit_bzero(secret.data(), secret.size());
#endif
    secret.clear();
}

}   // namespace astrala::ids
