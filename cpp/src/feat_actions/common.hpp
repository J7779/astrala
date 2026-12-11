// Private helpers of feat_actions: Python string semantics (code-point slicing, strip, isspace), escaping, wiping.
#pragma once

#include <cstddef>
#include <initializer_list>
#include <string>
#include <string_view>

#include "astrala/base/clock.hpp"
#include "astrala/base/encoding.hpp"
#include "astrala/base/ids.hpp"
#include "astrala/base/json.hpp"
#include "astrala/base/text.hpp"
#include "astrala/crypto/bytes.hpp"

namespace astrala::feat_actions {

using encoding::base64_encode;
using encoding::base64url_encode;
using encoding::percent_encode;
using text::is_valid_utf8;
using text::to_lower_ascii;

[[nodiscard]] inline double now_unix() noexcept { return clock::now_unix(); }

[[nodiscard]] constexpr bool ascii_alpha(char c) noexcept { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
[[nodiscard]] constexpr bool ascii_digit(char c) noexcept { return c >= '0' && c <= '9'; }
[[nodiscard]] constexpr bool ascii_alnum(char c) noexcept { return ascii_alpha(c) || ascii_digit(c); }
// Python str.isspace for ASCII (also \x1c-\x1f).
[[nodiscard]] constexpr bool py_space(char c) noexcept {
    return c == ' ' || (c >= '\t' && c <= '\r') || (c >= '\x1c' && c <= '\x1f');
}
// str.strip() (ASCII whitespace and U+0085 / U+00A0 / U+3000 are not distinguished beyond ASCII here).
[[nodiscard]] inline std::string_view py_strip(std::string_view s) noexcept {
    std::size_t a = 0, b = s.size();
    while (a < b && py_space(s[a])) ++a;
    while (b > a && py_space(s[b - 1])) --b;
    return s.substr(a, b - a);
}
// len(s) in code points (invalid bytes count one each).
[[nodiscard]] inline std::size_t cp_len(std::string_view s) noexcept {
    std::size_t n = 0;
    for (char c : s) n += (static_cast<unsigned char>(c) & 0xC0) != 0x80 ? 1 : 0;
    return n;
}
// s[:n] in code points.
[[nodiscard]] inline std::string cp_head(std::string_view s, std::size_t n) {
    std::size_t count = 0, i = 0;
    for (; i < s.size(); ++i) {
        if ((static_cast<unsigned char>(s[i]) & 0xC0) != 0x80) {
            if (count == n) break;
            ++count;
        }
    }
    return std::string(s.substr(0, i));
}
// s[-n:] in code points.
[[nodiscard]] inline std::string cp_tail(std::string_view s, std::size_t n) {
    const std::size_t total = cp_len(s);
    if (total <= n) return std::string(s);
    std::size_t skip = total - n, count = 0, i = 0;
    for (; i < s.size(); ++i) {
        if ((static_cast<unsigned char>(s[i]) & 0xC0) != 0x80) {
            if (count == skip) break;
            ++count;
        }
    }
    return std::string(s.substr(i));
}
[[nodiscard]] inline std::string replace_all(std::string_view s, std::string_view from, std::string_view to) {
    if (from.empty()) return std::string(s);
    std::string out;
    std::size_t i = 0;
    while (true) {
        const std::size_t j = s.find(from, i);
        if (j == std::string_view::npos) break;
        out.append(s.substr(i, j - i)).append(to);
        i = j + from.size();
    }
    out.append(s.substr(i));
    return out;
}
// html.escape(s, quote).
[[nodiscard]] inline std::string html_escape(std::string_view s, bool quote) {
    std::string out;
    for (char c : s) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += quote ? "&quot;" : "\""; break;
            case '\'': out += quote ? "&#x27;" : "'"; break;
            default: out += c;
        }
    }
    return out;
}
// Overwrites a string that held a secret.
inline void wipe_string(std::string& s) noexcept {
    crypto::secure_wipe(s);
    s.clear();
}
// A JSON array of the given items.
inline Json jarr(std::initializer_list<Json> items) { return Json(Json::Array(items)); }
// Python str(x) of a JSON value read from a request (str/int/float/bool/None) — "None", "True", repr floats.
[[nodiscard]] std::string py_str(const Json& v);
// Python's `str(body.get(k) or "")`.
[[nodiscard]] std::string py_str_or_empty(const Json& v);

}   // namespace astrala::feat_actions
