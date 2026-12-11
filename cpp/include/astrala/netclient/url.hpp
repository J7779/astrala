// URLs for outbound requests: the static checks of astrala/netguard.py (`_check_url`, `_normalize_host`), IDNA
// (RFC 3490 ToASCII with RFC 3492 Punycode), and reference resolution like Python's urllib.parse.urljoin.
#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

#include "astrala/base/result.hpp"

namespace astrala::netclient {

inline constexpr std::size_t kMaxUrlLength = 8192;   // netguard._check_url
inline constexpr std::size_t kMaxHostLength = 253;   // DNS name length

// A URL that passed the static checks: scheme http/https, no userinfo, a host, a port in range.
struct CheckedUrl {
    std::string scheme;   // "http" or "https"
    std::string host;     // as written in the URL, lower case, brackets removed (not yet normalized)
    std::uint16_t port;   // explicit port or the scheme default (an explicit 0 means the default, as in Python)
    std::string target;   // path ("/" when empty) plus "?query" when the query is not empty; no fragment
};

// netguard._check_url. Error code "blocked"; messages are netguard's. `allowed_ports` empty = every port 1..65535.
[[nodiscard]] Result<CheckedUrl> check_url(std::string_view url, std::span<const std::uint16_t> allowed_ports);

struct NormalizedHost {
    std::string name;   // IP literal in canonical text, or the lower-case ASCII (punycode) DNS name
    bool literal = false;
    bool numeric_form = false;   // a name that inet_aton would read as IPv4 (127.1, 0x7f.0.0.1, 2130706433)
};

enum class HostRules : std::uint8_t {
    strict,    // netguard._normalize_host: numeric forms, localhost and private suffixes refused
    lenient,   // local owner (netguard.open_fetch): only malformed hosts refused; numeric forms flagged
};

// Normalizes a host from a URL (brackets, trailing dots, case, IDNA). Error code "blocked".
[[nodiscard]] Result<NormalizedHost> normalize_host(std::string_view host, HostRules rules = HostRules::strict);

// IDNA ToASCII of a whole host name (labels separated by '.', U+3002, U+FF0E, U+FF61): case folding and NFKC via
// CoreFoundation (macOS) or ICU (elsewhere), then Punycode for labels that are not ASCII. Error code "invalid".
[[nodiscard]] Result<std::string> idna_to_ascii(std::string_view host);

// RFC 3492 Punycode encoding of one label given as Unicode code points (no "xn--" prefix). Error code "invalid".
[[nodiscard]] Result<std::string> punycode_encode(std::span<const char32_t> label);

// Resolves `ref` against `base` like Python's urljoin (RFC 3986 section 5.2 with dot-segment removal; a reference
// with the base's own scheme and no authority is treated as relative, as Python does).
[[nodiscard]] std::string url_join(std::string_view base, std::string_view ref);

// The Host header value for this host and port (netguard._host_header): IPv6 in brackets, default ports omitted.
[[nodiscard]] std::string host_header(std::string_view name, std::uint16_t port, std::string_view scheme, bool literal);

// Percent-encodes the bytes of a request target that HTTP clients must not send raw (controls, space, non-ASCII,
// and " < > \ ^ ` { | }); existing %XX escapes are kept.
[[nodiscard]] std::string encode_target(std::string_view target);

}   // namespace astrala::netclient
