#define __STDC_WANT_LIB_EXT1__ 1
// Ed25519 key generation and SIGNING (RFC 8032 §5.1.5 and §5.1.6), written from the RFC text for the update-feed
// signing tool (replaces Python cryptography's Ed25519PrivateKey in tools/sign_update_feed.py). Verification stays in
// astrala::crypto::ed25519_verify (the app's verifier); the tests sign here and verify there.
//
// Secret-dependent work is constant time: field arithmetic on five 51-bit limbs without branches or table lookups,
// a double-and-add-always scalar multiplication with masked selection, and scalar reduction mod L bit by bit with
// masked subtraction. Every buffer that holds secret material is wiped (memset_s) before it is released.
#pragma once

#include <array>
#include <cstddef>
#include <span>

#include "astrala/crypto/bytes.hpp"

namespace astrala::buildtools {

inline constexpr std::size_t kEd25519SeedSize = 32;
inline constexpr std::size_t kEd25519PublicSize = 32;
inline constexpr std::size_t kEd25519SignatureSize = 64;

using Ed25519Public = std::array<std::byte, kEd25519PublicSize>;
using Ed25519Signature = std::array<std::byte, kEd25519SignatureSize>;

// The public key of a 32-byte private seed (RFC 8032 §5.1.5). `seed` must be exactly 32 bytes.
[[nodiscard]] Ed25519Public ed25519_public_key(std::span<const std::byte, kEd25519SeedSize> seed) noexcept;
// The deterministic signature of `message` under `seed` (RFC 8032 §5.1.6, PureEdDSA).
[[nodiscard]] Ed25519Signature ed25519_sign(std::span<const std::byte, kEd25519SeedSize> seed,
                                            crypto::ByteView message) noexcept;

}   // namespace astrala::buildtools
