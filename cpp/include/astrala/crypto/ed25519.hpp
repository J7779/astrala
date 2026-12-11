// Ed25519 signature VERIFICATION (RFC 8032 §5.1.7), hand-written: field arithmetic mod 2^255-19 in five 51-bit
// limbs, extended twisted-Edwards coordinates, SHA-512 from CommonCrypto.
//
// Verification handles only public data (key, message, signature), so it is deliberately variable-time; there is
// no signing here (the update feed is signed offline by tools/sign_update_feed.py with Python cryptography).
//
// Strictness (fails closed; never more lenient than Python's cryptography/OpenSSL, see the cross-check fixture):
//   - S must be canonical (S < L);
//   - A and R must decode per RFC 8032 §5.1.3: y < p (non-canonical encodings refused), no x = 0 with the sign bit
//     set, a square root must exist;
//   - A and R of small order (the 8-torsion points) are refused. OpenSSL accepts a small-order or non-canonically
//     encoded public key; this verifier does not (no legitimate key is either);
//   - the check is the cofactorless one, encode([S]B - [k]A) == R bytes, as OpenSSL does it.
#pragma once

#include <cstddef>

#include "astrala/crypto/bytes.hpp"

namespace astrala::crypto {

inline constexpr std::size_t kEd25519PublicKeySize = 32;
inline constexpr std::size_t kEd25519SignatureSize = 64;

// True only when `signature` (64 bytes) is a valid Ed25519 signature of `message` under `public_key` (32 bytes)
// by the rules in the file comment.
[[nodiscard]] bool ed25519_verify(ByteView public_key, ByteView message, ByteView signature);

}   // namespace astrala::crypto
