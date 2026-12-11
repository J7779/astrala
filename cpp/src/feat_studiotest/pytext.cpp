// WP-14 feat_studiotest: Python str helpers over UTF-8 (see pytext.hpp). Python reference: str.split / strip /
// lower / len / slicing, studiotest._clip, json.dumps(ensure_ascii=False).
#include "pytext.hpp"

#if ASTRALA_MACOS
#include <CoreFoundation/CoreFoundation.h>
#else
#define U_SHOW_CPLUSPLUS_API 0
#include <unicode/ustring.h>

#include <cstdint>
#include <utility>
#endif

#include <cmath>
#include <format>
#include <memory>

#include "astrala/base/text.hpp"

namespace astrala::feat_studiotest::py {

Char char_at(std::string_view s, std::size_t pos) noexcept {
    if (pos >= s.size()) return {0, 1};
    const auto b = static_cast<unsigned char>(s[pos]);
    if (b < 0x80) return {b, 1};
    if (auto cp = text::decode_utf8(s, pos)) return {cp->value, cp->length};
    return {static_cast<char32_t>(0xDC00u + b), 1};
}

bool isspace(char32_t c) noexcept {
    return (c >= 0x09 && c <= 0x0D) || (c >= 0x1C && c <= 0x20) || c == 0x85 || c == 0xA0 || c == 0x1680 ||
           (c >= 0x2000 && c <= 0x200A) || c == 0x2028 || c == 0x2029 || c == 0x202F || c == 0x205F || c == 0x3000;
}

std::size_t len(std::string_view s) noexcept { return text::utf8_length(s); }

std::size_t byte_of(std::string_view s, std::size_t n) noexcept {
    std::size_t pos = 0;
    for (std::size_t i = 0; i < n && pos < s.size(); ++i) pos += char_at(s, pos).len;
    return pos < s.size() ? pos : s.size();
}

std::string_view prefix(std::string_view s, std::size_t n) noexcept { return s.substr(0, byte_of(s, n)); }

std::string_view slice(std::string_view s, std::size_t a, std::size_t b) noexcept {
    if (b <= a) return {};
    const std::size_t from = byte_of(s, a);
    const std::size_t to = from + byte_of(s.substr(from), b - a);
    return s.substr(from, to - from);
}

std::vector<std::string_view> split(std::string_view s) {
    std::vector<std::string_view> out;
    std::size_t pos = 0, start = 0;
    bool in_word = false;
    while (pos < s.size()) {
        const Char c = char_at(s, pos);
        if (isspace(c.cp)) {
            if (in_word) out.push_back(s.substr(start, pos - start));
            in_word = false;
        } else if (!in_word) {
            in_word = true;
            start = pos;
        }
        pos += c.len;
    }
    if (in_word) out.push_back(s.substr(start));
    return out;
}

std::string_view rstrip(std::string_view s) noexcept {
    std::size_t pos = 0, end = 0;
    while (pos < s.size()) {
        const Char c = char_at(s, pos);
        pos += c.len;
        if (!isspace(c.cp)) end = pos;
    }
    return s.substr(0, end);
}

std::string_view strip(std::string_view s) noexcept {
    std::size_t pos = 0;
    while (pos < s.size()) {
        const Char c = char_at(s, pos);
        if (!isspace(c.cp)) break;
        pos += c.len;
    }
    return rstrip(s.substr(pos));
}

std::string norm(std::string_view s) {
    std::string out;
    for (auto w : split(s)) {
        if (!out.empty()) out += ' ';
        out += w;
    }
    return out;
}

std::string replace(std::string_view s, std::string_view from, std::string_view to) {
    if (from.empty()) return std::string(s);
    std::string out;
    std::size_t pos = 0;
    while (true) {
        const std::size_t hit = s.find(from, pos);
        if (hit == std::string_view::npos) break;
        out.append(s.substr(pos, hit - pos));
        out.append(to);
        pos = hit + from.size();
    }
    out.append(s.substr(pos));
    return out;
}

std::string lower_ascii(std::string_view s) { return text::to_lower_ascii(s); }

namespace {
#if ASTRALA_MACOS
struct CfRelease {
    void operator()(const void* p) const noexcept {
        if (p != nullptr) CFRelease(p);
    }
};
using CfString = std::unique_ptr<const __CFString, CfRelease>;
using CfMutableString = std::unique_ptr<__CFString, CfRelease>;

// Lower-cases one well-formed UTF-8 piece with CoreFoundation (full Unicode case mapping, no locale).
std::string lower_valid(std::string_view s) {
    bool ascii = true;
    for (char c : s) ascii = ascii && static_cast<unsigned char>(c) < 0x80;
    if (ascii) return text::to_lower_ascii(s);
    if (s.size() > static_cast<std::size_t>(LONG_MAX / 2)) return text::to_lower_ascii(s);
    // CF boundary: bytes are passed as UInt8 (documented C API).
    CfMutableString m(CFStringCreateMutable(kCFAllocatorDefault, 0));
    CfString src(CFStringCreateWithBytes(kCFAllocatorDefault, reinterpret_cast<const UInt8*>(s.data()),
                                         static_cast<CFIndex>(s.size()), kCFStringEncodingUTF8, false));
    if (!m || !src) return text::to_lower_ascii(s);
    CFStringAppend(m.get(), src.get());
    CFStringLowercase(m.get(), nullptr);
    const CFIndex n = CFStringGetLength(m.get());
    CFIndex need = 0;
    (void)CFStringGetBytes(m.get(), CFRangeMake(0, n), kCFStringEncodingUTF8, 0, false, nullptr, 0, &need);
    if (need < 0) return text::to_lower_ascii(s);
    std::string out(static_cast<std::size_t>(need), '\0');
    CFIndex used = 0;
    (void)CFStringGetBytes(m.get(), CFRangeMake(0, n), kCFStringEncodingUTF8, 0, false,
                           reinterpret_cast<UInt8*>(out.data()), need, &used);
    out.resize(static_cast<std::size_t>(used < 0 ? 0 : used));
    return out;
}
#else
// Lower-cases one well-formed UTF-8 piece with ICU (full Unicode case mapping, root locale: no locale rules).
std::string lower_valid(std::string_view s) {
    bool ascii = true;
    for (char c : s) ascii = ascii && static_cast<unsigned char>(c) < 0x80;
    if (ascii) return text::to_lower_ascii(s);
    if (!std::in_range<std::int32_t>(s.size())) return text::to_lower_ascii(s);
    UErrorCode st = U_ZERO_ERROR;
    std::int32_t n16 = 0;
    u_strFromUTF8(nullptr, 0, &n16, s.data(), static_cast<std::int32_t>(s.size()), &st);
    if (st != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(st)) return text::to_lower_ascii(s);
    std::u16string u(static_cast<std::size_t>(n16), u'\0');
    st = U_ZERO_ERROR;
    u_strFromUTF8(u.data(), n16, nullptr, s.data(), static_cast<std::int32_t>(s.size()), &st);
    if (U_FAILURE(st)) return text::to_lower_ascii(s);
    st = U_ZERO_ERROR;
    const std::int32_t need = u_strToLower(nullptr, 0, u.data(), n16, "", &st);
    if (st != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(st)) return text::to_lower_ascii(s);
    std::u16string low(static_cast<std::size_t>(need), u'\0');
    st = U_ZERO_ERROR;
    (void)u_strToLower(low.data(), need, u.data(), n16, "", &st);
    if (U_FAILURE(st)) return text::to_lower_ascii(s);
    std::int32_t n8 = 0;
    st = U_ZERO_ERROR;
    u_strToUTF8(nullptr, 0, &n8, low.data(), need, &st);
    if (st != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(st)) return text::to_lower_ascii(s);
    std::string out(static_cast<std::size_t>(n8), '\0');
    st = U_ZERO_ERROR;
    u_strToUTF8(out.data(), n8, nullptr, low.data(), need, &st);
    if (U_FAILURE(st)) return text::to_lower_ascii(s);
    return out;
}
#endif
}   // namespace

std::string lower(std::string_view s) {
    // Valid runs go through CoreFoundation; an invalid byte stays as it is (Python's surrogate has no case).
    std::string out;
    std::size_t pos = 0, start = 0;
    while (pos < s.size()) {
        const auto b = static_cast<unsigned char>(s[pos]);
        if (b < 0x80) {
            ++pos;
            continue;
        }
        if (auto cp = text::decode_utf8(s, pos)) {
            pos += cp->length;
            continue;
        }
        out += lower_valid(s.substr(start, pos - start));
        out += s[pos];
        ++pos;
        start = pos;
    }
    out += lower_valid(s.substr(start));
    return out;
}

std::string dumps(const Json& value) {
    return python_json_dumps(value, PythonDumpOptions{.ensure_ascii = false, .sort_keys = false, .indent = -1, .separators = {}});
}

Json str(std::string_view s) {
    if (text::is_valid_utf8(s)) return Json(std::string(s));
    return Json(text::repair_utf8(s));
}

std::string clip_text(std::string_view s, std::size_t n) {
    const std::size_t total = len(s);
    if (total <= n) return std::string(s);
    return std::format("{}… [{} more characters]", prefix(s, n), total - n);
}

std::string clip(const Json& v, std::size_t n) {
    if (v.is_string()) return clip_text(v.str(), n);
    return clip_text(dumps(v), n);
}

std::string repr(std::string_view s) {
    const bool has_single = s.find('\'') != std::string_view::npos, has_double = s.find('"') != std::string_view::npos;
    const char q = (has_single && !has_double) ? '"' : '\'';
    std::string out(1, q);
    std::size_t pos = 0;
    while (pos < s.size()) {
        const Char c = char_at(s, pos);
        const char32_t cp = c.cp;
        if (cp == static_cast<char32_t>(q) || cp == U'\\') {
            out += '\\';
            out += static_cast<char>(cp);
        } else if (cp == U'\n') {
            out += "\\n";
        } else if (cp == U'\r') {
            out += "\\r";
        } else if (cp == U'\t') {
            out += "\\t";
        } else if (cp < 0x20 || (cp >= 0x7F && cp <= 0xA0) || cp == 0xAD) {
            out += std::format("\\x{:02x}", static_cast<unsigned>(cp));
        } else if ((cp >= 0xD800 && cp <= 0xDFFF) || (cp >= 0x2000 && cp <= 0x200F) || (cp >= 0x2028 && cp <= 0x202F) ||
                   (cp >= 0x205F && cp <= 0x206F) || cp == 0x1680 || cp == 0x3000 || cp == 0xFEFF) {
            out += std::format("\\u{:04x}", static_cast<unsigned>(cp));
        } else {
            out.append(s.substr(pos, c.len));
        }
        pos += c.len;
    }
    out += q;
    return out;
}

namespace {
std::string container_repr(const Json& v) {
    if (v.is_string()) return repr(v.str());
    if (v.is_array()) {
        std::string out = "[";
        for (std::size_t i = 0; i < v.items().size(); ++i) out += (i ? ", " : "") + container_repr(v.items()[i]);
        return out + "]";
    }
    if (v.is_object()) {
        std::string out = "{";
        bool first = true;
        for (const auto& [k, x] : v.members()) {
            out += (first ? "" : ", ") + repr(k) + ": " + container_repr(x);
            first = false;
        }
        return out + "}";
    }
    return to_str(v);
}
}   // namespace

std::string to_str(const Json& v) {
    switch (v.kind()) {
    case Json::Kind::null: return "None";
    case Json::Kind::boolean: return v.bool_or(false) ? "True" : "False";
    case Json::Kind::integer: return std::to_string(v.int_or(0));
    case Json::Kind::real: return python_float_repr(v.double_or(0), false);
    case Json::Kind::string: return v.str();
    default: return container_repr(v);
    }
}

std::string to_repr(const Json& v) { return container_repr(v); }

std::optional<std::int64_t> to_int(const Json& v) {
    switch (v.kind()) {
    case Json::Kind::boolean: return v.bool_or(false) ? 1 : 0;
    case Json::Kind::integer: return v.int_or(0);
    case Json::Kind::real: {
        const double d = v.double_or(0);
        if (!std::isfinite(d) || d >= 9.2e18 || d <= -9.2e18) return std::nullopt;
        return static_cast<std::int64_t>(d);
    }
    case Json::Kind::string: {
        std::string t(strip(v.str()));
        std::erase(t, '_');   // int("1_000") is 1000 (underscores between digits; close enough for a limit field)
        if (t.starts_with('+')) t.erase(0, 1);
        auto r = text::parse_int<std::int64_t>(t);
        return r ? std::optional<std::int64_t>(*r) : std::nullopt;
    }
    default: return std::nullopt;
    }
}

double round_to(double x, int digits) noexcept {
    const double f = std::pow(10.0, digits);
    const double r = std::nearbyint(x * f) / f;   // FE_TONEAREST: half to even, as Python on the scaled value
    return std::isfinite(r) ? r : x;
}

}   // namespace astrala::feat_studiotest::py
