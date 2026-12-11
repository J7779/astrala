// Python str / float / repr semantics used by astrala/flows.py (len, slicing, strip, lower/upper/casefold, repr,
// str, float(), round()).
#include "pytext.hpp"

#include <charconv>
#include <cmath>
#include <algorithm>
#include <array>
#include <format>
#include <map>
#include <mutex>

#include "astrala/base/text.hpp"

namespace astrala::feat_flows::py {

namespace {

struct Cp {
    char32_t c = 0;
    std::size_t n = 1;
};
Cp at(std::string_view s, std::size_t i) noexcept {
    auto cp = text::decode_utf8(s, i);
    if (!cp || cp->length == 0) return Cp{0xFFFD, 1};
    return Cp{cp->value, cp->length};
}

// Simple lower-case mapping of one code point (the blocks the status file lists); 0 = unchanged.
char32_t lower_of(char32_t c) noexcept {
    if (c >= U'A' && c <= U'Z') return c + 32;
    if (c < 0x80) return 0;
    if ((c >= 0xC0 && c <= 0xDE && c != 0xD7)) return c + 32;
    if (c >= 0x100 && c <= 0x137 && c != 0x130 && (c % 2) == 0) return c + 1;
    if (c >= 0x139 && c <= 0x148 && (c % 2) == 1) return c + 1;
    if (c >= 0x14A && c <= 0x177 && (c % 2) == 0) return c + 1;
    if (c == 0x178) return 0xFF;
    if (c >= 0x179 && c <= 0x17E && (c % 2) == 1) return c + 1;
    if (c >= 0x391 && c <= 0x3AB && c != 0x3A2) return c + 32;
    if (c == 0x386) return 0x3AC;
    if (c >= 0x388 && c <= 0x38A) return c + 37;
    if (c == 0x38C) return 0x3CC;
    if (c == 0x38E || c == 0x38F) return c + 63;
    if (c >= 0x410 && c <= 0x42F) return c + 32;
    if (c >= 0x400 && c <= 0x40F) return c + 80;
    return 0;
}
char32_t upper_of(char32_t c) noexcept {
    if (c >= U'a' && c <= U'z') return c - 32;
    if (c < 0x80) return 0;
    if (c == 0xB5) return 0x39C;
    if (c >= 0xE0 && c <= 0xFE && c != 0xF7) return c - 32;
    if (c == 0xFF) return 0x178;
    if (c >= 0x101 && c <= 0x137 && c != 0x131 && (c % 2) == 1) return c - 1;
    if (c == 0x131) return U'I';
    if (c >= 0x13A && c <= 0x148 && (c % 2) == 0) return c - 1;
    if (c >= 0x14B && c <= 0x177 && (c % 2) == 1) return c - 1;
    if (c >= 0x17A && c <= 0x17E && (c % 2) == 0) return c - 1;
    if (c == 0x17F) return U'S';
    if (c >= 0x3B1 && c <= 0x3CB && c != 0x3C2) return c - 32;
    if (c == 0x3C2) return 0x3A3;
    if (c == 0x3AC) return 0x386;
    if (c >= 0x3AD && c <= 0x3AF) return c - 37;
    if (c == 0x3CC) return 0x38C;
    if (c == 0x3CD || c == 0x3CE) return c - 63;
    if (c >= 0x430 && c <= 0x44F) return c - 32;
    if (c >= 0x450 && c <= 0x45F) return c - 80;
    return 0;
}

bool printable(char32_t c) noexcept {
    if (c < 0x20 || c == 0x7F) return false;
    if (c < 0x7F) return true;
    if (c <= 0xA0 || c == 0xAD) return false;
    if (c == 0x1680 || c == 0x180E || (c >= 0x2000 && c <= 0x200F) || (c >= 0x2028 && c <= 0x202F) ||
        (c >= 0x205F && c <= 0x206F) || c == 0x3000 || c == 0xFEFF || (c >= 0xFFF9 && c <= 0xFFFB) ||
        (c >= 0xD800 && c <= 0xF8FF) || c >= 0xF0000 || c == 0xFFFE || c == 0xFFFF)
        return false;
    return true;
}

}   // namespace

std::size_t len(std::string_view s) noexcept {
    std::size_t n = 0;
    for (std::size_t i = 0; i < s.size(); i += at(s, i).n) ++n;
    return n;
}

std::string_view head(std::string_view s, std::size_t n) noexcept {
    std::size_t i = 0;
    for (std::size_t k = 0; k < n && i < s.size(); ++k) i += at(s, i).n;
    return s.substr(0, std::min(i, s.size()));
}

bool is_space(char32_t c) noexcept {
    return (c >= 0x09 && c <= 0x0D) || (c >= 0x1C && c <= 0x20) || c == 0x85 || c == 0xA0 || c == 0x1680 ||
           (c >= 0x2000 && c <= 0x200A) || c == 0x2028 || c == 0x2029 || c == 0x202F || c == 0x205F || c == 0x3000;
}

std::string_view lstrip(std::string_view s) noexcept {
    std::size_t i = 0;
    while (i < s.size()) {
        const Cp cp = at(s, i);
        if (!is_space(cp.c)) break;
        i += cp.n;
    }
    return s.substr(i);
}

std::string_view strip(std::string_view s) noexcept {
    s = lstrip(s);
    // walk forward remembering the end of the last non-space code point
    std::size_t end = 0;
    for (std::size_t i = 0; i < s.size();) {
        const Cp cp = at(s, i);
        i += cp.n;
        if (!is_space(cp.c)) end = i;
    }
    return s.substr(0, end);
}

std::string_view strip_chars(std::string_view s, std::string_view chars) noexcept {
    while (!s.empty() && chars.find(s.front()) != std::string_view::npos) s.remove_prefix(1);
    while (!s.empty() && chars.find(s.back()) != std::string_view::npos) s.remove_suffix(1);
    return s;
}

std::string lower(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size();) {
        const Cp cp = at(s, i);
        if (cp.c == 0x130) {
            out += "i\xCC\x87";   // U+0130 -> "i" + U+0307 (str.lower)
        } else if (const char32_t m = lower_of(cp.c); m != 0) {
            text::append_utf8(out, m);
        } else {
            out.append(s.substr(i, cp.n));
        }
        i += cp.n;
    }
    return out;
}

std::string upper(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size();) {
        const Cp cp = at(s, i);
        if (cp.c == 0xDF) {
            out += "SS";
        } else if (const char32_t m = upper_of(cp.c); m != 0) {
            text::append_utf8(out, m);
        } else {
            out.append(s.substr(i, cp.n));
        }
        i += cp.n;
    }
    return out;
}

std::string casefold(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size();) {
        const Cp cp = at(s, i);
        if (cp.c == 0xDF) {
            out += "ss";
        } else if (cp.c == 0x3C2) {
            text::append_utf8(out, 0x3C3);
        } else if (cp.c == 0xB5) {
            text::append_utf8(out, 0x3BC);
        } else if (cp.c == 0x17F) {
            out += 's';
        } else if (cp.c == 0x130) {
            out += "i\xCC\x87";
        } else if (const char32_t m = lower_of(cp.c); m != 0) {
            text::append_utf8(out, m);
        } else {
            out.append(s.substr(i, cp.n));
        }
        i += cp.n;
    }
    return out;
}

std::string repr_str(std::string_view s) {
    const bool has_single = s.find('\'') != std::string_view::npos;
    const bool has_double = s.find('"') != std::string_view::npos;
    const char q = has_single && !has_double ? '"' : '\'';
    std::string out(1, q);
    for (std::size_t i = 0; i < s.size();) {
        const Cp cp = at(s, i);
        const char32_t c = cp.c;
        if (c == U'\\') {
            out += "\\\\";
        } else if (c == static_cast<char32_t>(q)) {
            out += '\\';
            out += q;
        } else if (c == U'\t') {
            out += "\\t";
        } else if (c == U'\n') {
            out += "\\n";
        } else if (c == U'\r') {
            out += "\\r";
        } else if (printable(c)) {
            out.append(s.substr(i, cp.n));
        } else if (c < 0x100) {
            out += std::format("\\x{:02x}", static_cast<unsigned>(c));
        } else if (c < 0x10000) {
            out += std::format("\\u{:04x}", static_cast<unsigned>(c));
        } else {
            out += std::format("\\U{:08x}", static_cast<unsigned>(c));
        }
        i += cp.n;
    }
    out += q;
    return out;
}

std::string repr(const Json& v) {
    switch (v.kind()) {
    case Json::Kind::null: return "None";
    case Json::Kind::boolean: return v.bool_or(false) ? "True" : "False";
    case Json::Kind::integer: return std::to_string(v.int_or(0));
    case Json::Kind::real: return python_float_repr(v.double_or(0), false);
    case Json::Kind::string: return repr_str(v.str());
    case Json::Kind::array: {
        std::string out = "[";
        bool first = true;
        for (const auto& x : v.items()) {
            if (!first) out += ", ";
            first = false;
            out += repr(x);
        }
        return out + "]";
    }
    case Json::Kind::object: {
        std::string out = "{";
        bool first = true;
        for (const auto& [k, x] : v.members()) {
            if (!first) out += ", ";
            first = false;
            out += repr_str(k) + ": " + repr(x);
        }
        return out + "}";
    }
    }
    return {};
}

std::string str(const Json& v) { return v.is_string() ? v.str() : repr(v); }

std::optional<double> to_float(const Json& v) {
    if (v.is_bool()) return v.bool_or(false) ? 1.0 : 0.0;
    if (v.is_int()) return static_cast<double>(v.int_or(0));
    if (v.is_number()) return v.double_or(0);
    if (!v.is_string()) return std::nullopt;
    std::string_view s = strip(v.str());
    if (s.empty()) return std::nullopt;
    std::string t;
    // underscores only between digits (float("1_0") works, "_1" / "1__0" / "1_" do not)
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '_') {
            const bool ok = i > 0 && i + 1 < s.size() && std::isdigit(static_cast<unsigned char>(s[i - 1])) != 0 &&
                            std::isdigit(static_cast<unsigned char>(s[i + 1])) != 0;
            if (!ok) return std::nullopt;
            continue;
        }
        t += s[i];
    }
    std::string_view body = t;
    bool neg = false;
    if (!body.empty() && (body[0] == '+' || body[0] == '-')) {
        neg = body[0] == '-';
        body.remove_prefix(1);
    }
    const std::string low = text::to_lower_ascii(body);
    if (low == "inf" || low == "infinity") return neg ? -HUGE_VAL : HUGE_VAL;
    if (low == "nan") return std::nan("");
    if (body.empty()) return std::nullopt;
    for (char c : body) {
        if (!(std::isdigit(static_cast<unsigned char>(c)) != 0 || c == '.' || c == 'e' || c == 'E' || c == '+' || c == '-'))
            return std::nullopt;
    }
    double d = 0;
    auto [p, ec] = std::from_chars(body.data(), body.data() + body.size(), d, std::chars_format::general);
    if (p != body.data() + body.size()) return std::nullopt;
    if (ec == std::errc::result_out_of_range) {
        // overflow -> inf, underflow -> 0 (Python's float() never fails on range)
        const bool tiny = low.find("e-") != std::string::npos;
        d = tiny ? 0.0 : HUGE_VAL;
    } else if (ec != std::errc()) {
        return std::nullopt;
    }
    return neg ? -d : d;
}

double round_half_even(double x) noexcept {
    if (!std::isfinite(x)) return x;
    const double f = std::floor(x);
    const double diff = x - f;
    if (diff < 0.5) return f;
    if (diff > 0.5) return f + 1;
    return std::fmod(f, 2.0) == 0.0 ? f : f + 1;
}

double round_digits(double x, int nd) {
    if (!std::isfinite(x) || x == 0.0) return x;
    std::array<char, 400> buf{};
    auto r = std::to_chars(buf.data(), buf.data() + buf.size(), x, std::chars_format::fixed, nd);
    if (r.ec != std::errc()) return x;
    double out = 0;
    (void)std::from_chars(buf.data(), r.ptr, out);
    return out;
}

textlib::Regex rx(std::string_view pattern, unsigned flags, bool lookaround) {
    // Compiled once per (pattern, flags); patterns are this module's constants or built from re.escape'd text.
    static std::mutex mu;
    static std::map<std::string, textlib::Regex, std::less<>> cache;
    const std::string key = std::format("{}|{}|{}", flags, lookaround ? 1 : 0, pattern);
    std::scoped_lock lock(mu);
    if (auto it = cache.find(key); it != cache.end()) return it->second;
    auto compiled = textlib::Regex::compile(pattern, textlib::RegexOptions{flags, lookaround});
    if (!compiled) compiled = textlib::Regex::compile(R"([^\s\S])");   // never matches
    if (cache.size() > 4096) cache.clear();   // built patterns (choice options) must not grow without bound
    cache.emplace(key, *compiled);
    return *compiled;   // a copy shares the compiled program
}

}   // namespace astrala::feat_flows::py
