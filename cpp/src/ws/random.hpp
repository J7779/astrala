// Private: random bytes for handshake nonces and masking keys (RFC 6455 §5.3 wants an unpredictable masking key).
// macOS: arc4random_buf (cannot fail). Elsewhere: the crypto library's CSPRNG (OpenSSL); if the system generator
// fails the process aborts rather than send a predictable key.
#pragma once

#include <cstdio>
#include <cstdlib>
#include <span>

#if !ASTRALA_MACOS
#include "astrala/crypto/bytes.hpp"
#endif

namespace astrala::ws {

inline void random_bytes(std::span<std::byte> out) noexcept {
#if ASTRALA_MACOS
    arc4random_buf(out.data(), out.size());
#else
    if (!crypto::random_fill(out)) {
        std::fputs("astrala ws: the system random number generator failed\n", stderr);
        std::abort();
    }
#endif
}

}   // namespace astrala::ws
