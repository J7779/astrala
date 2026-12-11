// Randomness and identifiers of the Astrala core. All randomness comes from the system CSPRNG (arc4random_buf,
// which on macOS draws from the kernel's CSPRNG and cannot fail).
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace astrala::ids {

// Upper bound on the bytes one token/random_bytes call produces (larger requests are clamped to it).
inline constexpr std::size_t kMaxRandomBytes = 1024 * 1024;
// Python secrets.DEFAULT_ENTROPY.
inline constexpr std::size_t kDefaultTokenBytes = 32;

// Fills `out` with cryptographically secure random bytes.
void random_fill(std::span<std::byte> out) noexcept;
// n random bytes (n clamped to kMaxRandomBytes).
[[nodiscard]] std::string random_bytes(std::size_t n);
// A uniformly random 64-bit value.
[[nodiscard]] std::uint64_t random_u64() noexcept;
// A uniformly random value in [0, bound) without modulo bias; 0 if bound is 0.
[[nodiscard]] std::uint64_t random_below(std::uint64_t bound) noexcept;

// Python secrets.token_urlsafe(n): base64url of n random bytes without padding (n clamped to kMaxRandomBytes).
[[nodiscard]] std::string token_urlsafe(std::size_t nbytes = kDefaultTokenBytes);
// Python secrets.token_hex(n): 2n lowercase hex characters.
[[nodiscard]] std::string token_hex(std::size_t nbytes = kDefaultTokenBytes);
// Python str(uuid.uuid4()): "xxxxxxxx-xxxx-4xxx-[89ab]xxx-xxxxxxxxxxxx", lowercase.
[[nodiscard]] std::string uuid4();
// Python uuid.uuid4().hex: the same 32 hex digits without dashes.
[[nodiscard]] std::string uuid4_hex();

// True if a and b are equal, in time that depends only on their lengths (for secrets: tokens, MACs).
[[nodiscard]] bool constant_time_equals(std::string_view a, std::string_view b) noexcept;
// Overwrites the string's bytes with zeros (memset_s: not optimised away), then clears it.
void secure_wipe(std::string& secret) noexcept;

}   // namespace astrala::ids
