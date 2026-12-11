// Text helpers. Python references: str.split/splitlines/partition/replace/strip, bytes.decode("utf-8", "replace"),
// html.escape (quote=True); astrala/redact.py's single-line log hygiene.
#include "astrala/base/text.hpp"

#include <algorithm>
#include <array>
#include <cmath>

#include "utf8_internal.hpp"

namespace astrala::text {

namespace {

constexpr std::array<char, 16> kHexUpper = {'0', '1', '2', '3', '4', '5', '6', '7',
                                            '8', '9', 'A', 'B', 'C', 'D', 'E', 'F'};
constexpr std::string_view kReplacement = "\xEF\xBF\xBD";

unsigned char byte_at(std::string_view s, std::size_t i) noexcept { return static_cast<unsigned char>(s[i]); }

// Length of the maximal ill-formed subpart starting at i (Unicode 3.9 / Python "replace"): the lead byte plus the
// continuation bytes that could still have started a valid sequence. Always >= 1.
std::size_t maximal_subpart(std::string_view s, std::size_t i) noexcept {
    const unsigned c0 = byte_at(s, i);
    std::size_t need = 0;
    unsigned lo = 0x80;
    unsigned hi = 0xBF;
    if (c0 >= 0xC2 && c0 <= 0xDF) {
        need = 1;
    } else if (c0 >= 0xE0 && c0 <= 0xEF) {
        need = 2;
        if (c0 == 0xE0) lo = 0xA0;
        if (c0 == 0xED) hi = 0x9F;
    } else if (c0 >= 0xF0 && c0 <= 0xF4) {
        need = 3;
        if (c0 == 0xF0) lo = 0x90;
        if (c0 == 0xF4) hi = 0x8F;
    } else {
        return 1;
    }
    std::size_t len = 1;
    for (std::size_t k = 0; k < need && i + len < s.size(); ++k) {
        const unsigned c = byte_at(s, i + len);
        const unsigned l = k == 0 ? lo : 0x80U;
        const unsigned h = k == 0 ? hi : 0xBFU;
        if (c < l || c > h) break;
        ++len;
    }
    return len;
}

}   // namespace

// ------------------------------------------------------------------------------------------------ UTF-8

bool is_valid_utf8(std::string_view s) noexcept {
    std::size_t i = 0;
    while (i < s.size()) {
        if (byte_at(s, i) < 0x80) {
            ++i;
            continue;
        }
        std::uint32_t cp = 0;
        const std::size_t n = detail::decode_utf8(s, i, cp);
        if (n == 0) return false;
        i += n;
    }
    return true;
}

std::optional<CodePoint> decode_utf8(std::string_view s, std::size_t pos) noexcept {
    std::uint32_t cp = 0;
    const std::size_t n = detail::decode_utf8(s, pos, cp);
    if (n == 0) return std::nullopt;
    return CodePoint{static_cast<char32_t>(cp), n};
}

void append_utf8(std::string& out, char32_t cp) { detail::append_utf8(out, static_cast<std::uint32_t>(cp)); }

std::string encode_utf8(char32_t cp) {
    std::string out;
    append_utf8(out, cp);
    return out;
}

Result<std::u32string> decode_utf8_all(std::string_view s) {
    std::u32string out;
    std::size_t i = 0;
    while (i < s.size()) {
        std::uint32_t cp = 0;
        const std::size_t n = detail::decode_utf8(s, i, cp);
        if (n == 0) return fail("invalid", std::format("invalid UTF-8 at byte {}", i), 400);
        out.push_back(static_cast<char32_t>(cp));
        i += n;
    }
    return out;
}

std::size_t utf8_length(std::string_view s) noexcept {
    std::size_t count = 0;
    std::size_t i = 0;
    while (i < s.size()) {
        std::uint32_t cp = 0;
        const std::size_t n = detail::decode_utf8(s, i, cp);
        i += n == 0 ? 1 : n;
        ++count;
    }
    return count;
}

std::string repair_utf8(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    std::size_t i = 0;
    while (i < s.size()) {
        std::uint32_t cp = 0;
        const std::size_t n = detail::decode_utf8(s, i, cp);
        if (n == 0) {
            out.append(kReplacement);
            i += maximal_subpart(s, i);
        } else {
            out.append(s.substr(i, n));
            i += n;
        }
    }
    return out;
}

std::string_view truncate_utf8(std::string_view s, std::size_t max_bytes) noexcept {
    if (s.size() <= max_bytes) return s;
    const std::size_t end = max_bytes;
    const auto is_cont = [&](std::size_t k) { return (byte_at(s, k) & 0xC0U) == 0x80U; };
    if (!is_cont(end)) return s.substr(0, end);
    // s[end] continues a sequence: find its lead (at most 3 bytes back) and drop the sequence if it is cut.
    std::size_t k = end;
    while (k > 0 && end - k < 3 && is_cont(k)) --k;
    std::uint32_t cp = 0;
    const std::size_t n = detail::decode_utf8(s, k, cp);
    if (n != 0 && k + n > end) return s.substr(0, k);
    return s.substr(0, end);
}

// ------------------------------------------------------------------------------------------------ ASCII case

std::string to_lower_ascii(std::string_view s) {
    std::string out(s);
    for (auto& c : out) c = ascii_lower(c);
    return out;
}

std::string to_upper_ascii(std::string_view s) {
    std::string out(s);
    for (auto& c : out) c = ascii_upper(c);
    return out;
}

bool iequals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (ascii_lower(a[i]) != ascii_lower(b[i])) return false;
    }
    return true;
}

bool istarts_with(std::string_view s, std::string_view prefix) noexcept {
    return s.size() >= prefix.size() && iequals(s.substr(0, prefix.size()), prefix);
}

bool iends_with(std::string_view s, std::string_view suffix) noexcept {
    return s.size() >= suffix.size() && iequals(s.substr(s.size() - suffix.size()), suffix);
}

bool icontains(std::string_view s, std::string_view needle) noexcept {
    if (needle.empty()) return true;
    if (needle.size() > s.size()) return false;
    for (std::size_t i = 0; i + needle.size() <= s.size(); ++i) {
        if (iequals(s.substr(i, needle.size()), needle)) return true;
    }
    return false;
}

// ------------------------------------------------------------------------------------------------ trim / split

std::string_view trim_left(std::string_view s) noexcept {
    std::size_t i = 0;
    while (i < s.size() && is_ascii_space(s[i])) ++i;
    return s.substr(i);
}

std::string_view trim_right(std::string_view s) noexcept {
    std::size_t n = s.size();
    while (n > 0 && is_ascii_space(s[n - 1])) --n;
    return s.substr(0, n);
}

std::string_view trim(std::string_view s) noexcept { return trim_right(trim_left(s)); }

std::string_view trim_chars(std::string_view s, std::string_view chars) noexcept {
    const std::size_t first = s.find_first_not_of(chars);
    if (first == std::string_view::npos) return s.substr(s.size());
    const std::size_t last = s.find_last_not_of(chars);
    return s.substr(first, last - first + 1);
}

std::vector<std::string_view> split(std::string_view s, std::string_view sep, int max_splits) {
    std::vector<std::string_view> out;
    if (sep.empty()) {
        out.push_back(s);
        return out;
    }
    std::size_t start = 0;
    int splits = 0;
    for (;;) {
        if (max_splits >= 0 && splits >= max_splits) break;
        const std::size_t at = s.find(sep, start);
        if (at == std::string_view::npos) break;
        out.push_back(s.substr(start, at - start));
        start = at + sep.size();
        ++splits;
    }
    out.push_back(s.substr(start));
    return out;
}

std::vector<std::string_view> split(std::string_view s, char sep, int max_splits) {
    return split(s, std::string_view(&sep, 1), max_splits);
}

std::vector<std::string_view> split_whitespace(std::string_view s) {
    std::vector<std::string_view> out;
    std::size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && is_ascii_space(s[i])) ++i;
        const std::size_t start = i;
        while (i < s.size() && !is_ascii_space(s[i])) ++i;
        if (i > start) out.push_back(s.substr(start, i - start));
    }
    return out;
}

std::vector<std::string_view> split_lines(std::string_view s) {
    std::vector<std::string_view> out;
    std::size_t start = 0;
    std::size_t i = 0;
    while (i < s.size()) {
        if (s[i] == '\n' || s[i] == '\r') {
            out.push_back(s.substr(start, i - start));
            if (s[i] == '\r' && i + 1 < s.size() && s[i + 1] == '\n') ++i;
            ++i;
            start = i;
        } else {
            ++i;
        }
    }
    if (start < s.size()) out.push_back(s.substr(start));
    return out;
}

Partition partition(std::string_view s, std::string_view sep) noexcept {
    const std::size_t at = sep.empty() ? std::string_view::npos : s.find(sep);
    if (at == std::string_view::npos) return Partition{s, {}, false};
    return Partition{s.substr(0, at), s.substr(at + sep.size()), true};
}

std::string replace_all(std::string_view s, std::string_view from, std::string_view to) {
    if (from.empty()) return std::string(s);
    std::string out;
    out.reserve(s.size());
    std::size_t start = 0;
    for (;;) {
        const std::size_t at = s.find(from, start);
        if (at == std::string_view::npos) break;
        out.append(s.substr(start, at - start));
        out.append(to);
        start = at + from.size();
    }
    out.append(s.substr(start));
    return out;
}

// ------------------------------------------------------------------------------------------------ log-safe text

std::string clean_line(std::string_view s, std::size_t max_bytes) {
    std::string out;
    out.reserve(std::min(s.size(), max_bytes) + 8);
    std::size_t i = 0;
    std::string piece;
    while (i < s.size()) {
        piece.clear();
        const unsigned char u = byte_at(s, i);
        std::size_t n = 1;
        if (u < 0x80) {
            switch (u) {
                case '\n': piece = "\\n"; break;
                case '\r': piece = "\\r"; break;
                case '\t': piece = "\\t"; break;
                case '\\': piece = "\\\\"; break;
                default:
                    if (u < 0x20 || u == 0x7F) {
                        piece = std::format("\\x{}{}", kHexUpper[u >> 4], kHexUpper[u & 0xFU]);
                    } else {
                        piece.push_back(static_cast<char>(u));
                    }
            }
        } else {
            std::uint32_t cp = 0;
            n = detail::decode_utf8(s, i, cp);
            if (n == 0) {
                n = 1;
                piece = std::format("\\x{}{}", kHexUpper[u >> 4], kHexUpper[u & 0xFU]);
            } else if ((cp >= 0x80 && cp <= 0x9F) || cp == 0x2028 || cp == 0x2029 || (cp >= 0x202A && cp <= 0x202E) ||
                       (cp >= 0x2066 && cp <= 0x2069) || cp == 0x200E || cp == 0x200F || cp == 0x061C) {
                piece = std::format("\\u{:04X}", cp);
            } else {
                piece.assign(s.substr(i, n));
            }
        }
        if (out.size() + piece.size() > max_bytes) {
            out += "\xE2\x80\xA6";   // …
            return out;
        }
        out += piece;
        i += n;
    }
    return out;
}

// ------------------------------------------------------------------------------------------------ numbers

Result<double> parse_double(std::string_view s) {
    // Grammar: [+-]? (digits [. digits*]? | . digits) ([eE] [+-]? digits)?
    std::size_t i = 0;
    const auto digit = [&](std::size_t k) { return k < s.size() && s[k] >= '0' && s[k] <= '9'; };
    std::size_t start = 0;
    if (i < s.size() && (s[i] == '+' || s[i] == '-')) ++i;
    if (i < s.size() && s[i] == '+') return fail("invalid", "not a number", 400);
    start = (s.size() > 0 && s[0] == '+') ? 1 : 0;
    bool any = false;
    while (digit(i)) {
        ++i;
        any = true;
    }
    if (i < s.size() && s[i] == '.') {
        ++i;
        while (digit(i)) {
            ++i;
            any = true;
        }
    }
    if (!any) return fail("invalid", "not a number", 400);
    if (i < s.size() && (s[i] == 'e' || s[i] == 'E')) {
        ++i;
        if (i < s.size() && (s[i] == '+' || s[i] == '-')) ++i;
        if (!digit(i)) return fail("invalid", "not a number", 400);
        while (digit(i)) ++i;
    }
    if (i != s.size()) return fail("invalid", "not a number", 400);
    const std::string_view body = s.substr(start);
    double d = 0.0;
    const auto r = std::from_chars(body.data(), body.data() + body.size(), d);
    if (r.ptr != body.data() + body.size()) return fail("invalid", "not a number", 400);
    if (r.ec == std::errc::result_out_of_range && std::isinf(d)) return fail("range", "number out of range", 400);
    if (r.ec != std::errc{} && r.ec != std::errc::result_out_of_range) return fail("invalid", "not a number", 400);
    if (!std::isfinite(d)) return fail("range", "number out of range", 400);
    return d;
}

// ------------------------------------------------------------------------------------------------ sizes / HTML

std::string human_size(std::uint64_t bytes) {
    if (bytes < 1000) return std::format("{} B", bytes);
    constexpr std::array<std::string_view, 6> kUnits = {"KB", "MB", "GB", "TB", "PB", "EB"};
    auto value = static_cast<double>(bytes) / 1000.0;
    std::size_t unit = 0;
    // Move up while the one-decimal rendering would reach 1000.0.
    while (unit + 1 < kUnits.size() && std::round(value * 10.0) / 10.0 >= 1000.0) {
        value /= 1000.0;
        ++unit;
    }
    return std::format("{:.1f} {}", value, kUnits[unit]);
}

std::string html_escape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + s.size() / 8);
    for (const char c : s) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            case '\'': out += "&#x27;"; break;
            default: out.push_back(c);
        }
    }
    return out;
}

}   // namespace astrala::text
