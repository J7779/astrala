// Byte-level helpers of the licensing library: strict base64url, hex, SHA-256 / HMAC-SHA-256 (CommonCrypto),
// constant-time comparison, UTF-8 validation and a wiped byte buffer for secrets. No network, no files.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace astrala::license {

using Bytes = std::vector<std::uint8_t>;
using ByteView = std::span<const std::uint8_t>;
using Digest = std::array<std::uint8_t, 32>;

// Views the characters of a string as bytes (no copy).
[[nodiscard]] ByteView as_bytes(std::string_view text) noexcept;
// Views bytes as characters (no copy).
[[nodiscard]] std::string_view as_chars(ByteView bytes) noexcept;

// base64url (RFC 4648 section 5) without padding.
[[nodiscard]] std::string base64url_encode(ByteView data);
// Strict decode: only [A-Za-z0-9_-], no padding, no whitespace, unused trailing bits must be zero (so every byte
// string has exactly one encoding); nullopt if the result would exceed max_out bytes (checked before allocating).
[[nodiscard]] std::optional<Bytes> base64url_decode(std::string_view text, std::size_t max_out);
// Standard base64 with padding (PEM bodies); decode is strict in the same way and ignores nothing.
[[nodiscard]] std::string base64_encode(ByteView data);
[[nodiscard]] std::optional<Bytes> base64_decode(std::string_view text, std::size_t max_out);

// Lowercase hex.
[[nodiscard]] std::string hex_lower(ByteView data);
// Strict hex decode (either case); nullopt on odd length or a non-hex digit or more than max_out bytes.
[[nodiscard]] std::optional<Bytes> hex_decode(std::string_view text, std::size_t max_out);
// True if text is exactly `length` lowercase hex digits.
[[nodiscard]] bool is_lower_hex(std::string_view text, std::size_t length) noexcept;

// SHA-256 of the bytes.
[[nodiscard]] Digest sha256(ByteView data) noexcept;
// Lowercase hex SHA-256 of the text's bytes.
[[nodiscard]] std::string sha256_hex(std::string_view text);
// HMAC-SHA-256.
[[nodiscard]] Digest hmac_sha256(ByteView key, ByteView data) noexcept;

// Compares in time that depends only on the lengths.
[[nodiscard]] bool equal_constant_time(ByteView a, ByteView b) noexcept;

// Overwrites the bytes with zeros in a way the compiler may not remove (memset_s).
void wipe(std::span<std::uint8_t> bytes) noexcept;
void wipe(std::span<char> chars) noexcept;

// Number of Unicode code points if text is valid UTF-8 (no overlongs, no surrogates, <= U+10FFFF); else nullopt.
[[nodiscard]] std::optional<std::size_t> utf8_length(std::string_view text) noexcept;

// A fixed-size byte buffer for secrets: allocated once, never grows (so no stale copies), wiped when destroyed or
// moved from. Move-only.
class SecureBytes {
public:
    SecureBytes() noexcept = default;
    explicit SecureBytes(std::size_t size);
    explicit SecureBytes(ByteView copy_of);
    SecureBytes(SecureBytes&& other) noexcept;
    SecureBytes& operator=(SecureBytes&& other) noexcept;
    SecureBytes(const SecureBytes&) = delete;
    SecureBytes& operator=(const SecureBytes&) = delete;
    ~SecureBytes();

    [[nodiscard]] std::span<std::uint8_t> span() noexcept { return {bytes_.data(), size_}; }
    [[nodiscard]] ByteView view() const noexcept { return {bytes_.data(), size_}; }
    [[nodiscard]] std::size_t size() const noexcept { return size_; }
    [[nodiscard]] bool empty() const noexcept { return size_ == 0; }
    // Shrinks the visible size (the tail is wiped); never reallocates.
    void truncate(std::size_t size) noexcept;
    void clear() noexcept;

private:
    Bytes bytes_;
    std::size_t size_ = 0;
};

}   // namespace astrala::license
