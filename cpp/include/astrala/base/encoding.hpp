// Byte encodings of the Astrala core: base64/base64url, hex, percent-encoding, x-www-form-urlencoded, URLs.
// Byte strings are std::string / std::string_view holding arbitrary bytes. Decoders are strict and return
// Error{"invalid"} with the byte offset of the first offending character.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/base/result.hpp"

namespace astrala::encoding {

// ------------------------------------------------------------------------------------------------ base64 (RFC 4648)

enum class Padding {
    required,    // length must be a multiple of 4, '=' padding as RFC 4648 section 4
    optional,    // accepts both padded and unpadded input (padding, if present, must be correct)
    forbidden,   // no '=' allowed (base64url in JWTs, tokens)
};

// Standard alphabet (+/), padded output.
[[nodiscard]] std::string base64_encode(std::string_view bytes);
// URL-safe alphabet (-_); `pad` adds '=' (Python base64.urlsafe_b64encode pads; secrets.token_urlsafe does not).
[[nodiscard]] std::string base64url_encode(std::string_view bytes, bool pad = false);
// Strict: only the alphabet, the given padding rule, no whitespace, unused trailing bits must be zero.
[[nodiscard]] Result<std::string> base64_decode(std::string_view text, Padding padding = Padding::required);
[[nodiscard]] Result<std::string> base64url_decode(std::string_view text, Padding padding = Padding::optional);

// ------------------------------------------------------------------------------------------------ hex

// Lowercase hex (Python bytes.hex()).
[[nodiscard]] std::string hex_encode(std::string_view bytes);
// Even length, 0-9 a-f A-F only (Python bytes.fromhex without whitespace).
[[nodiscard]] Result<std::string> hex_decode(std::string_view text);

// ------------------------------------------------------------------------------------------------ percent-encoding

// Python urllib.parse.quote(s, safe): A-Z a-z 0-9 _ . - ~ and the bytes in `safe` stay; every other byte becomes %XX
// (uppercase hex). Input is bytes (UTF-8 text is encoded byte by byte, as quote does with str).
[[nodiscard]] std::string percent_encode(std::string_view bytes, std::string_view safe = "/");
// Python urllib.parse.quote_plus(s, safe=""): as percent_encode, and a space becomes '+'.
[[nodiscard]] std::string percent_encode_plus(std::string_view bytes, std::string_view safe = "");
// Lenient decoding as Python unquote_to_bytes: %XX decoded; a '%' not followed by two hex digits is kept literally.
[[nodiscard]] std::string percent_decode(std::string_view text);
// Python urllib.parse.unquote(s): percent_decode then invalid UTF-8 replaced by U+FFFD.
[[nodiscard]] std::string percent_decode_text(std::string_view text);
// Strict: a '%' must be followed by two hex digits; result is bytes (no UTF-8 check).
[[nodiscard]] Result<std::string> percent_decode_strict(std::string_view text);

// ------------------------------------------------------------------------------------------------ forms / query strings

using Pairs = std::vector<std::pair<std::string, std::string>>;

// Fields a query string / form body may have at most (larger input: Error{"limit"}).
inline constexpr std::size_t kMaxFormFields = 10000;

// Python urllib.parse.parse_qsl(text, keep_blank_values, max_num_fields=kMaxFormFields), non-strict: fields split on
// '&' only; '+' is a space; names and values decoded with percent_decode_text (U+FFFD for invalid UTF-8).
// A field without '=' is (name, "") when keep_blank_values, else skipped; empty values likewise.
[[nodiscard]] Result<Pairs> parse_query(std::string_view text, bool keep_blank_values = false,
                                        std::size_t max_fields = kMaxFormFields);
// Python urllib.parse.urlencode(pairs): quote_plus(name) '=' quote_plus(value) joined by '&'.
[[nodiscard]] std::string build_query(const Pairs& pairs);
// Value of the first field with this name, if any.
[[nodiscard]] std::optional<std::string_view> query_value(const Pairs& pairs, std::string_view name) noexcept;

// ------------------------------------------------------------------------------------------------ URLs

// The parts of an absolute or relative URL, as Python urllib.parse.urlsplit returns them, plus the derived
// hostname / port / username / password properties.
struct Url {
    std::string scheme;                 // lowercased; "" if none
    std::string netloc;                 // raw "user:pass@host:port"; "" if none
    bool has_netloc = false;            // "//" was present (also with an empty netloc, "file:///x")
    std::string path;
    std::string query;                  // without '?'
    bool has_query = false;
    std::string fragment;               // without '#'
    bool has_fragment = false;
    // Derived from netloc:
    bool has_userinfo = false;          // an '@' was in netloc (credentials in a URL are often refused by callers)
    std::string username;               // raw (not percent-decoded), as Python
    std::optional<std::string> password;
    std::string host;                   // Python .hostname: brackets removed, ASCII lowercased; "" if none
    bool host_is_ipv6 = false;          // bracketed literal
    std::optional<std::uint16_t> port;  // Python .port

    // urlunsplit(): the URL text again (scheme:, //netloc, path, ?query, #fragment).
    [[nodiscard]] std::string to_string() const;
    // host, or "[host]" for an IPv6 literal, plus ":port" if a port was given (Python-free helper for Host headers).
    [[nodiscard]] std::string host_port() const;
};

// Longest URL accepted.
inline constexpr std::size_t kMaxUrlBytes = 64 * 1024;

// Strict URL split. Rejects (Error{"invalid"}): ASCII control characters, space and other whitespace, backslashes,
// invalid UTF-8, unbalanced or invalid IPv6 literals (RFC 4291 text form, optional %zone; IPv4 inside brackets is
// refused as Python does), a non-numeric port or one above 65535, more than kMaxUrlBytes. Non-ASCII host names (IDN)
// are kept as given. Where Python accepts the same text, the parts equal urlsplit's.
[[nodiscard]] Result<Url> parse_url(std::string_view text);

// True if text is an IPv6 address in RFC 4291 text form (no brackets; an optional "%zone" suffix when allow_zone).
[[nodiscard]] bool is_ipv6_address(std::string_view text, bool allow_zone = true) noexcept;
// True if text is a dotted-quad IPv4 address (four decimal octets 0-255, no leading zeros, as Python ipaddress).
[[nodiscard]] bool is_ipv4_address(std::string_view text) noexcept;

}   // namespace astrala::encoding
