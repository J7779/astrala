// Key derivation: PBKDF2-HMAC-SHA-256 (CommonCrypto, system-provided) and scrypt (RFC 7914, hand-written over
// that PBKDF2 and a hand-written Salsa20/8 core).
//
// scrypt memory is 128·n·r bytes for V plus 128·r·p for B. A stored hash or an export header is untrusted input,
// so parameters are validated BEFORE any allocation: n a power of two >= 2, 1 <= r <= kScryptMaxR, 1 <= p <= kScryptMaxP,
// p·r < 2^30 (RFC 7914), and n·r <= a caller-given cap (default kScryptMaxNTimesR = 2^23, i.e. 1 GiB for V).
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

#include "astrala/crypto/bytes.hpp"

namespace astrala::crypto {

inline constexpr std::uint32_t kPbkdf2MaxIterations = 10'000'000;
inline constexpr std::size_t kKdfMaxOutput = 4096;                     // bytes of derived key per call
inline constexpr std::uint64_t kScryptMaxNTimesR = std::uint64_t{1} << 23;   // V = 128·n·r <= 1 GiB
inline constexpr std::uint32_t kScryptMaxR = 32;                        // Python's verify bound (_MAX_R)
inline constexpr std::uint32_t kScryptMaxP = 16;                        // Python's verify bound (_MAX_P)
inline constexpr std::size_t kKdfMaxPasswordBytes = 64 * 1024;
inline constexpr std::size_t kKdfMaxSaltBytes = 1024;                  // scrypt salt
inline constexpr std::size_t kPbkdf2MaxSaltBytes = 1024 * 1024;         // PBKDF2 salt (scrypt passes B: <= 64 KiB)

struct ScryptParams {
    std::uint64_t n = 0;   // CPU/memory cost, a power of two >= 2
    std::uint32_t r = 0;   // block size
    std::uint32_t p = 0;   // parallelisation (computed sequentially here)
};

// PBKDF2-HMAC-SHA-256 (RFC 8018) into `out` (1..kKdfMaxOutput bytes). Empty password/salt allowed.
[[nodiscard]] Status pbkdf2_hmac_sha256(ByteView password, ByteView salt, std::uint32_t iterations,
                                        std::span<std::byte> out) noexcept;

// Ok when `params` satisfy the rules in the file comment with n·r <= max_n_times_r; an error ("limit"/"invalid")
// naming the violated rule otherwise. Never allocates.
[[nodiscard]] Status validate_scrypt_params(const ScryptParams& params,
                                            std::uint64_t max_n_times_r = kScryptMaxNTimesR) noexcept;

// scrypt (RFC 7914 §6) into `out` (1..kKdfMaxOutput bytes) after validate_scrypt_params. All intermediate
// buffers are wiped. Errors: invalid/limit parameters, out of memory for V ("limit").
[[nodiscard]] Status scrypt(ByteView password, ByteView salt, const ScryptParams& params, std::span<std::byte> out,
                            std::uint64_t max_n_times_r = kScryptMaxNTimesR);

namespace detail {
// The Salsa20/8 core (RFC 7914 §3) on 16 little-endian words, in place. Exposed for the RFC §8 test vector.
void salsa20_8(std::span<std::uint32_t, 16> b) noexcept;
}   // namespace detail

}   // namespace astrala::crypto
