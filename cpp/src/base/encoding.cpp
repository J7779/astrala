// Encodings. Python references: base64 (b64encode / urlsafe_b64encode / b64decode(validate=True)), bytes.hex /
// bytes.fromhex, urllib.parse (quote, quote_plus, unquote, unquote_to_bytes, parse_qsl, urlencode, urlsplit and
// the SplitResult hostname/port/username/password properties), ipaddress (IPv4/IPv6 text forms).
#include "astrala/base/encoding.hpp"

#include <array>
#include <charconv>
#include <format>

#include "astrala/base/text.hpp"

namespace astrala::encoding {

namespace {

constexpr std::string_view kB64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
constexpr std::string_view kB64Url = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
constexpr std::string_view kHexLower = "0123456789abcdef";
constexpr std::string_view kHexUpper = "0123456789ABCDEF";

std::uint32_t u8(char c) noexcept { return static_cast<unsigned char>(c); }

std::string b64_encode(std::string_view in, std::string_view alphabet, bool pad) {
    std::string out;
    out.reserve((in.size() + 2) / 3 * 4);
    std::size_t i = 0;
    while (in.size() - i >= 3) {
        const std::uint32_t v = (u8(in[i]) << 16) | (u8(in[i + 1]) << 8) | u8(in[i + 2]);
        out.push_back(alphabet[(v >> 18) & 63U]);
        out.push_back(alphabet[(v >> 12) & 63U]);
        out.push_back(alphabet[(v >> 6) & 63U]);
        out.push_back(alphabet[v & 63U]);
        i += 3;
    }
    const std::size_t rest = in.size() - i;
    if (rest == 1) {
        const std::uint32_t v = u8(in[i]) << 16;
        out.push_back(alphabet[(v >> 18) & 63U]);
        out.push_back(alphabet[(v >> 12) & 63U]);
        if (pad) out += "==";
    } else if (rest == 2) {
        const std::uint32_t v = (u8(in[i]) << 16) | (u8(in[i + 1]) << 8);
        out.push_back(alphabet[(v >> 18) & 63U]);
        out.push_back(alphabet[(v >> 12) & 63U]);
        out.push_back(alphabet[(v >> 6) & 63U]);
        if (pad) out.push_back('=');
    }
    return out;
}

int b64_value(char c, bool url) noexcept {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (url ? c == '-' : c == '+') return 62;
    if (url ? c == '_' : c == '/') return 63;
    return -1;
}

Result<std::string> b64_decode(std::string_view text, Padding padding, bool url) {
    std::size_t data_len = text.size();
    std::size_t pads = 0;
    while (data_len > 0 && text[data_len - 1] == '=' && pads < 2) {
        --data_len;
        ++pads;
    }
    if (pads > 0 && padding == Padding::forbidden) return fail("invalid", "base64: padding not allowed", 400);
    if (pads > 0 || padding == Padding::required) {
        if (text.size() % 4 != 0) return fail("invalid", "base64: length is not a multiple of 4", 400);
    }
    if (data_len % 4 == 1) return fail("invalid", "base64: impossible length", 400);
    if (pads > 0 && (data_len + pads) % 4 != 0) return fail("invalid", "base64: wrong padding", 400);
    std::string out;
    out.reserve(data_len / 4 * 3 + 2);
    std::uint32_t acc = 0;
    int bits = 0;
    for (std::size_t i = 0; i < data_len; ++i) {
        const int v = b64_value(text[i], url);
        if (v < 0) return fail("invalid", std::format("base64: invalid character at byte {}", i), 400);
        acc = ((acc << 6) | static_cast<std::uint32_t>(v)) & 0xFFFFFFU;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<char>((acc >> bits) & 0xFFU));
        }
    }
    if (bits > 0 && (acc & ((1U << bits) - 1U)) != 0) return fail("invalid", "base64: non-zero trailing bits", 400);
    return out;
}

int hex_value(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool always_safe(char c) noexcept {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.' ||
           c == '-' || c == '~';
}

std::string quote(std::string_view in, std::string_view safe, bool plus) {
    std::string out;
    out.reserve(in.size());
    for (const char c : in) {
        if (always_safe(c) || (u8(c) < 0x80 && safe.find(c) != std::string_view::npos)) {
            out.push_back(c);
        } else if (plus && c == ' ') {
            out.push_back('+');
        } else {
            out.push_back('%');
            out.push_back(kHexUpper[u8(c) >> 4]);
            out.push_back(kHexUpper[u8(c) & 0xFU]);
        }
    }
    return out;
}

}   // namespace

std::string base64_encode(std::string_view bytes) { return b64_encode(bytes, kB64, true); }
std::string base64url_encode(std::string_view bytes, bool pad) { return b64_encode(bytes, kB64Url, pad); }
Result<std::string> base64_decode(std::string_view text, Padding padding) { return b64_decode(text, padding, false); }
Result<std::string> base64url_decode(std::string_view text, Padding padding) { return b64_decode(text, padding, true); }

std::string hex_encode(std::string_view bytes) {
    std::string out;
    out.reserve(bytes.size() * 2);
    for (const char c : bytes) {
        out.push_back(kHexLower[u8(c) >> 4]);
        out.push_back(kHexLower[u8(c) & 0xFU]);
    }
    return out;
}

Result<std::string> hex_decode(std::string_view text) {
    if (text.size() % 2 != 0) return fail("invalid", "hex: odd length", 400);
    std::string out;
    out.reserve(text.size() / 2);
    for (std::size_t i = 0; i < text.size(); i += 2) {
        const int hi = hex_value(text[i]);
        const int lo = hex_value(text[i + 1]);
        if (hi < 0 || lo < 0) return fail("invalid", std::format("hex: invalid character at byte {}", hi < 0 ? i : i + 1), 400);
        out.push_back(static_cast<char>(hi * 16 + lo));
    }
    return out;
}

std::string percent_encode(std::string_view bytes, std::string_view safe) { return quote(bytes, safe, false); }
std::string percent_encode_plus(std::string_view bytes, std::string_view safe) { return quote(bytes, safe, true); }

std::string percent_decode(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '%' && i + 2 < text.size() && hex_value(text[i + 1]) >= 0 && hex_value(text[i + 2]) >= 0) {
            out.push_back(static_cast<char>(hex_value(text[i + 1]) * 16 + hex_value(text[i + 2])));
            i += 2;
        } else {
            out.push_back(text[i]);
        }
    }
    return out;
}

std::string percent_decode_text(std::string_view text) { return text::repair_utf8(percent_decode(text)); }

Result<std::string> percent_decode_strict(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '%') {
            out.push_back(text[i]);
            continue;
        }
        if (i + 2 >= text.size() || hex_value(text[i + 1]) < 0 || hex_value(text[i + 2]) < 0) {
            return fail("invalid", std::format("malformed percent escape at byte {}", i), 400);
        }
        out.push_back(static_cast<char>(hex_value(text[i + 1]) * 16 + hex_value(text[i + 2])));
        i += 2;
    }
    return out;
}

Result<Pairs> parse_query(std::string_view text, bool keep_blank_values, std::size_t max_fields) {
    // Python counts the separators before splitting: 1 + number of '&'.
    std::size_t fields = 1;
    for (const char c : text) fields += c == '&' ? 1 : 0;
    if (fields > max_fields) return fail("limit", "too many fields", 413);
    Pairs out;
    for (const auto part : text::split(text, '&')) {
        if (part.empty()) continue;
        const auto [name, value, has_eq] = text::partition(part, "=");
        if (!has_eq && !keep_blank_values) continue;
        if (value.empty() && !keep_blank_values) continue;
        out.emplace_back(percent_decode_text(text::replace_all(name, "+", " ")),
                         percent_decode_text(text::replace_all(value, "+", " ")));
    }
    return out;
}

std::string build_query(const Pairs& pairs) {
    std::string out;
    bool first = true;
    for (const auto& [k, v] : pairs) {
        if (!first) out.push_back('&');
        first = false;
        out += percent_encode_plus(k);
        out.push_back('=');
        out += percent_encode_plus(v);
    }
    return out;
}

std::optional<std::string_view> query_value(const Pairs& pairs, std::string_view name) noexcept {
    for (const auto& [k, v] : pairs) {
        if (k == name) return std::string_view(v);
    }
    return std::nullopt;
}

// ------------------------------------------------------------------------------------------------ IP addresses

bool is_ipv4_address(std::string_view text) noexcept {
    const auto parts = text::split(text, '.');
    if (parts.size() != 4) return false;
    for (const auto p : parts) {
        if (p.empty() || p.size() > 3) return false;
        if (p.size() > 1 && p[0] == '0') return false;
        unsigned v = 0;
        for (const char c : p) {
            if (c < '0' || c > '9') return false;
            v = v * 10 + static_cast<unsigned>(c - '0');
        }
        if (v > 255) return false;
    }
    return true;
}

bool is_ipv6_address(std::string_view text, bool allow_zone) noexcept {
    const std::size_t pct = text.find('%');
    if (pct != std::string_view::npos) {
        if (!allow_zone || pct + 1 == text.size()) return false;
        const std::string_view zone = text.substr(pct + 1);
        if (zone.find('%') != std::string_view::npos) return false;
        text = text.substr(0, pct);
    }
    if (text.size() < 2) return false;
    const std::size_t dbl = text.find("::");
    if (dbl != std::string_view::npos && text.find("::", dbl + 1) != std::string_view::npos) return false;
    // Groups; an IPv4 tail counts as two.
    const auto parts = text::split(text, ':');
    std::size_t groups = 0;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        const auto p = parts[i];
        if (p.empty()) {
            // Empty parts only as part of "::" (leading "::x", trailing "x::", or middle).
            const bool ok = dbl != std::string_view::npos;
            if (!ok) return false;
            continue;
        }
        if (i + 1 == parts.size() && p.find('.') != std::string_view::npos) {
            if (!is_ipv4_address(p)) return false;
            groups += 2;
            continue;
        }
        if (p.size() > 4) return false;
        for (const char c : p) {
            if (hex_value(c) < 0) return false;
        }
        ++groups;
    }
    // A single leading/trailing ':' (not part of "::") is invalid.
    if (text.front() == ':' && !text.starts_with("::")) return false;
    if (text.back() == ':' && !text.ends_with("::")) return false;
    if (dbl == std::string_view::npos) return groups == 8;
    // Count the empty parts: "::" alone gives 3 empties, "::1" 2, "1::" 2, "1::2" 1. More means ":::".
    std::size_t empties = 0;
    for (const auto p : parts) empties += p.empty() ? 1 : 0;
    const std::size_t allowed = (text == "::") ? 3 : (text.starts_with("::") || text.ends_with("::")) ? 2 : 1;
    if (empties != allowed) return false;
    return groups <= 7;
}

// ------------------------------------------------------------------------------------------------ URLs

namespace {

bool is_scheme_char(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '+' || c == '-' ||
           c == '.';
}

bool is_ipvfuture(std::string_view h) noexcept {
    // [vV][0-9a-fA-F]+\..+
    if (h.size() < 4 || (h[0] != 'v' && h[0] != 'V')) return false;
    std::size_t i = 1;
    while (i < h.size() && hex_value(h[i]) >= 0) ++i;
    return i > 1 && i < h.size() && h[i] == '.' && i + 1 < h.size();
}

}   // namespace

Result<Url> parse_url(std::string_view text) {
    if (text.size() > kMaxUrlBytes) return fail("invalid", "URL too long", 414);
    for (std::size_t i = 0; i < text.size(); ++i) {
        const auto c = u8(text[i]);
        if (c <= 0x20 || c == 0x7F || c == '\\') {
            return fail("invalid", std::format("URL: forbidden character at byte {}", i), 400);
        }
    }
    if (!text::is_valid_utf8(text)) return fail("invalid", "URL: invalid UTF-8", 400);
    Url u;
    std::string_view rest = text;
    const std::size_t colon = rest.find(':');
    if (colon != std::string_view::npos && colon > 0 && u8(rest[0]) < 0x80 &&
        ((rest[0] >= 'a' && rest[0] <= 'z') || (rest[0] >= 'A' && rest[0] <= 'Z'))) {
        bool ok = true;
        for (const char c : rest.substr(0, colon)) ok = ok && is_scheme_char(c);
        if (ok) {
            u.scheme = text::to_lower_ascii(rest.substr(0, colon));
            rest.remove_prefix(colon + 1);
        }
    }
    if (rest.starts_with("//")) {
        rest.remove_prefix(2);
        const std::size_t end = rest.find_first_of("/?#");
        const std::string_view netloc = rest.substr(0, end == std::string_view::npos ? rest.size() : end);
        rest.remove_prefix(netloc.size());
        u.netloc = std::string(netloc);
        u.has_netloc = true;
        const bool open = netloc.find('[') != std::string_view::npos;
        const bool close = netloc.find(']') != std::string_view::npos;
        if (open != close) return fail("invalid", "URL: invalid IPv6 literal", 400);
        // Userinfo: everything before the last '@'.
        const std::size_t at = netloc.rfind('@');
        std::string_view hostinfo = netloc;
        if (at != std::string_view::npos) {
            u.has_userinfo = true;
            const std::string_view userinfo = netloc.substr(0, at);
            hostinfo = netloc.substr(at + 1);
            const auto p = text::partition(userinfo, ":");
            u.username = std::string(p.before);
            if (p.found) u.password = std::string(p.after);
        }
        std::string_view host;
        std::string_view port;
        const std::size_t ob = hostinfo.find('[');
        if (ob != std::string_view::npos) {
            if (ob != 0) return fail("invalid", "URL: data before an IPv6 literal", 400);
            const std::size_t cb = hostinfo.find(']');
            if (cb == std::string_view::npos) return fail("invalid", "URL: invalid IPv6 literal", 400);
            host = hostinfo.substr(1, cb - 1);
            const std::string_view after = hostinfo.substr(cb + 1);
            if (!after.empty() && after[0] != ':') return fail("invalid", "URL: data after an IPv6 literal", 400);
            if (!after.empty()) port = after.substr(1);
            if (!is_ipvfuture(host) && !is_ipv6_address(host, true)) {
                return fail("invalid", "URL: invalid IPv6 literal", 400);
            }
            u.host_is_ipv6 = true;
        } else {
            if (open) return fail("invalid", "URL: '[' or ']' outside an IPv6 literal", 400);
            const auto p = text::partition(hostinfo, ":");
            host = p.before;
            port = p.after;
        }
        // Python: hostname lowercased up to a '%' zone (ASCII here; IDN kept as given).
        const auto hz = text::partition(host, "%");
        u.host = text::to_lower_ascii(hz.before);
        if (hz.found) {
            u.host += '%';
            u.host += hz.after;
        }
        if (!port.empty()) {
            auto pv = text::parse_int<unsigned>(port);
            if (!pv || port[0] == '+' || *pv > 65535) return fail("invalid", "URL: invalid port", 400);
            u.port = static_cast<std::uint16_t>(*pv);
        }
    }
    const std::size_t hash = rest.find('#');
    if (hash != std::string_view::npos) {
        u.fragment = std::string(rest.substr(hash + 1));
        u.has_fragment = true;
        rest = rest.substr(0, hash);
    }
    const std::size_t q = rest.find('?');
    if (q != std::string_view::npos) {
        u.query = std::string(rest.substr(q + 1));
        u.has_query = true;
        rest = rest.substr(0, q);
    }
    u.path = std::string(rest);
    return u;
}

std::string Url::to_string() const {
    std::string out;
    if (!scheme.empty()) {
        out += scheme;
        out += ':';
    }
    if (has_netloc) {
        out += "//";
        out += netloc;
    }
    out += path;
    if (has_query) {
        out += '?';
        out += query;
    }
    if (has_fragment) {
        out += '#';
        out += fragment;
    }
    return out;
}

std::string Url::host_port() const {
    std::string out = host_is_ipv6 ? std::format("[{}]", host) : host;
    if (port) out += std::format(":{}", *port);
    return out;
}

}   // namespace astrala::encoding
