// Text helpers matching CPython 3.14's codecs (Lib/encodings/cp1252.py, cp437.py, utf_16.py, Objects/unicodeobject.c
// 'replace' handling and _PyUnicode_IsWhitespace).
#include "text_util.hpp"

#include <algorithm>

namespace astrala::docs::text {
namespace {

// Code points of bytes 0x80..0xFF, generated from CPython's codec tables.
constexpr std::array<char16_t, 128> kCp437 = {
    0x00C7, 0x00FC, 0x00E9, 0x00E2, 0x00E4, 0x00E0, 0x00E5, 0x00E7, 0x00EA, 0x00EB, 0x00E8, 0x00EF, 0x00EE, 0x00EC,
    0x00C4, 0x00C5, 0x00C9, 0x00E6, 0x00C6, 0x00F4, 0x00F6, 0x00F2, 0x00FB, 0x00F9, 0x00FF, 0x00D6, 0x00DC, 0x00A2,
    0x00A3, 0x00A5, 0x20A7, 0x0192, 0x00E1, 0x00ED, 0x00F3, 0x00FA, 0x00F1, 0x00D1, 0x00AA, 0x00BA, 0x00BF, 0x2310,
    0x00AC, 0x00BD, 0x00BC, 0x00A1, 0x00AB, 0x00BB, 0x2591, 0x2592, 0x2593, 0x2502, 0x2524, 0x2561, 0x2562, 0x2556,
    0x2555, 0x2563, 0x2551, 0x2557, 0x255D, 0x255C, 0x255B, 0x2510, 0x2514, 0x2534, 0x252C, 0x251C, 0x2500, 0x253C,
    0x255E, 0x255F, 0x255A, 0x2554, 0x2569, 0x2566, 0x2560, 0x2550, 0x256C, 0x2567, 0x2568, 0x2564, 0x2565, 0x2559,
    0x2558, 0x2552, 0x2553, 0x256B, 0x256A, 0x2518, 0x250C, 0x2588, 0x2584, 0x258C, 0x2590, 0x2580, 0x03B1, 0x00DF,
    0x0393, 0x03C0, 0x03A3, 0x03C3, 0x00B5, 0x03C4, 0x03A6, 0x0398, 0x03A9, 0x03B4, 0x221E, 0x03C6, 0x03B5, 0x2229,
    0x2261, 0x00B1, 0x2265, 0x2264, 0x2320, 0x2321, 0x00F7, 0x2248, 0x00B0, 0x2219, 0x00B7, 0x221A, 0x207F, 0x00B2,
    0x25A0, 0x00A0};

constexpr std::array<char16_t, 32> kCp1252High = {   // 0x80..0x9F; 0xA0..0xFF equal latin-1
    0x20AC, 0xFFFD, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021, 0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0xFFFD,
    0x017D, 0xFFFD, 0xFFFD, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014, 0x02DC, 0x2122, 0x0161, 0x203A,
    0x0153, 0xFFFD, 0x017E, 0x0178};

constexpr bool in(unsigned char c, unsigned lo, unsigned hi) noexcept { return c >= lo && c <= hi; }

}   // namespace

void append_utf8(std::string& out, char32_t cp) {
    const auto v = static_cast<std::uint32_t>(cp);
    if ((v >= 0xD800 && v <= 0xDFFF) || v > 0x10FFFF) {
        append_utf8(out, kReplacement);
        return;
    }
    if (v < 0x80) {
        out.push_back(static_cast<char>(v));
    } else if (v < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (v >> 6)));
        out.push_back(static_cast<char>(0x80 | (v & 0x3F)));
    } else if (v < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (v >> 12)));
        out.push_back(static_cast<char>(0x80 | ((v >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (v & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (v >> 18)));
        out.push_back(static_cast<char>(0x80 | ((v >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((v >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (v & 0x3F)));
    }
}

char32_t next_code_point(std::string_view s, std::size_t& i) noexcept {
    const auto byte = [&](std::size_t k) { return static_cast<unsigned char>(s[k]); };
    const unsigned char b0 = byte(i);
    if (b0 < 0x80) {
        ++i;
        return b0;
    }
    std::size_t need = 0;
    unsigned lo = 0x80;
    unsigned hi = 0xBF;
    std::uint32_t cp = 0;
    if (in(b0, 0xC2, 0xDF)) {
        need = 1;
        cp = b0 & 0x1Fu;
    } else if (in(b0, 0xE0, 0xEF)) {
        need = 2;
        cp = b0 & 0x0Fu;
        if (b0 == 0xE0) lo = 0xA0;
        if (b0 == 0xED) hi = 0x9F;
    } else if (in(b0, 0xF0, 0xF4)) {
        need = 3;
        cp = b0 & 0x07u;
        if (b0 == 0xF0) lo = 0x90;
        if (b0 == 0xF4) hi = 0x8F;
    } else {
        ++i;
        return kReplacement;
    }
    std::size_t k = i + 1;
    for (std::size_t n = 0; n < need; ++n, ++k) {
        const unsigned lo_n = n == 0 ? lo : 0x80;
        const unsigned hi_n = n == 0 ? hi : 0xBF;
        if (k >= s.size() || !in(byte(k), lo_n, hi_n)) {
            i = k;   // the maximal subpart (at least the lead byte) is replaced by one U+FFFD
            return kReplacement;
        }
        cp = (cp << 6) | (byte(k) & 0x3Fu);
    }
    i = k;
    return static_cast<char32_t>(cp);
}

bool valid_utf8(std::string_view s) noexcept {
    std::size_t i = 0;
    while (i < s.size()) {
        const std::size_t at = i;
        const char32_t cp = next_code_point(s, i);
        if (cp == kReplacement) {
            // A real U+FFFD in the input is three bytes EF BF BD; anything else was an invalid sequence.
            if (!(i - at == 3 && s.substr(at, 3) == "\xEF\xBF\xBD")) return false;
        }
    }
    return true;
}

std::string utf8_replace(std::string_view s) {
    if (valid_utf8(s)) return std::string(s);
    std::string out;
    out.reserve(s.size() + 16);
    std::size_t i = 0;
    while (i < s.size()) append_utf8(out, next_code_point(s, i));
    return out;
}

std::string cp1252_to_utf8(std::string_view s) {
    std::string out;
    out.reserve(s.size() + s.size() / 4);
    for (const char ch : s) {
        const auto b = static_cast<unsigned char>(ch);
        if (b < 0x80) out.push_back(ch);
        else if (b < 0xA0) append_utf8(out, kCp1252High[b - 0x80u]);
        else append_utf8(out, b);
    }
    return out;
}

std::string cp437_to_utf8(std::string_view s) {
    std::string out;
    out.reserve(s.size() + s.size() / 4);
    for (const char ch : s) {
        const auto b = static_cast<unsigned char>(ch);
        if (b < 0x80) out.push_back(ch);
        else append_utf8(out, kCp437[b - 0x80u]);
    }
    return out;
}

std::string latin1_to_utf8(std::string_view s) {
    std::string out;
    out.reserve(s.size() + s.size() / 4);
    for (const char ch : s) append_utf8(out, static_cast<unsigned char>(ch));
    return out;
}

std::string utf16_bom_to_utf8(std::string_view s) {
    std::string out;
    if (s.size() < 2) return out;
    const bool little = static_cast<unsigned char>(s[0]) == 0xFF && static_cast<unsigned char>(s[1]) == 0xFE;
    const auto unit = [&](std::size_t k) -> std::uint32_t {
        const auto a = static_cast<unsigned char>(s[k]);
        const auto b = static_cast<unsigned char>(s[k + 1]);
        return little ? (static_cast<std::uint32_t>(b) << 8 | a) : (static_cast<std::uint32_t>(a) << 8 | b);
    };
    out.reserve(s.size());
    std::size_t k = 2;
    while (k + 1 < s.size()) {
        const std::uint32_t u = unit(k);
        k += 2;
        if (u >= 0xD800 && u <= 0xDBFF) {
            if (k + 1 < s.size()) {
                const std::uint32_t v = unit(k);
                if (v >= 0xDC00 && v <= 0xDFFF) {
                    k += 2;
                    append_utf8(out, static_cast<char32_t>(0x10000 + ((u - 0xD800) << 10) + (v - 0xDC00)));
                    continue;
                }
            }
            append_utf8(out, kReplacement);
        } else if (u >= 0xDC00 && u <= 0xDFFF) {
            append_utf8(out, kReplacement);
        } else {
            append_utf8(out, static_cast<char32_t>(u));
        }
    }
    if (k < s.size()) append_utf8(out, kReplacement);   // an odd trailing byte ('truncated data')
    return out;
}

bool py_space(char32_t cp) noexcept {
    switch (static_cast<std::uint32_t>(cp)) {
    case 0x09: case 0x0A: case 0x0B: case 0x0C: case 0x0D: case 0x1C: case 0x1D: case 0x1E: case 0x1F: case 0x20:
    case 0x85: case 0xA0: case 0x1680: case 0x2028: case 0x2029: case 0x202F: case 0x205F: case 0x3000:
        return true;
    default:
        return cp >= 0x2000 && cp <= 0x200A;
    }
}

std::string_view py_strip(std::string_view s) noexcept {
    std::size_t start = 0;
    while (start < s.size()) {
        std::size_t i = start;
        if (!py_space(next_code_point(s, i))) break;
        start = i;
    }
    std::size_t end = start;
    std::size_t i = start;
    while (i < s.size()) {
        const char32_t cp = next_code_point(s, i);
        if (!py_space(cp)) end = i;
    }
    return s.substr(start, end - start);
}

std::size_t code_points(std::string_view s) noexcept {
    std::size_t n = 0;
    std::size_t i = 0;
    while (i < s.size()) {
        (void)next_code_point(s, i);
        ++n;
    }
    return n;
}

std::size_t prefix_bytes(std::string_view s, std::size_t n) noexcept {
    std::size_t i = 0;
    for (std::size_t k = 0; k < n && i < s.size(); ++k) (void)next_code_point(s, i);
    return i;
}

std::string collapse_space(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    std::size_t i = 0;
    bool in_space = false;
    while (i < s.size()) {
        const std::size_t at = i;
        const char32_t cp = next_code_point(s, i);
        if (py_space(cp)) {
            if (!in_space) out.push_back(' ');
            in_space = true;
        } else {
            out.append(s.substr(at, i - at));
            in_space = false;
        }
    }
    return out;
}

std::string replace_all(std::string_view s, std::string_view from, std::string_view to) {
    std::string out;
    if (from.empty()) return std::string(s);
    out.reserve(s.size());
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

std::string ascii_lower(std::string_view s) {
    std::string out(s);
    std::ranges::transform(out, out.begin(), [](char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : c; });
    return out;
}

bool py_isdigit(std::string_view s) noexcept {
    if (s.empty()) return false;
    std::size_t i = 0;
    while (i < s.size()) {
        const auto cp = static_cast<std::uint32_t>(next_code_point(s, i));
        const bool digit = (cp >= '0' && cp <= '9') || cp == 0xB2 || cp == 0xB3 || cp == 0xB9 || cp == 0x2070 ||
                           (cp >= 0x2074 && cp <= 0x2079) || (cp >= 0x2080 && cp <= 0x2089) ||
                           (cp >= 0x0660 && cp <= 0x0669) || (cp >= 0x06F0 && cp <= 0x06F9) ||
                           (cp >= 0x0966 && cp <= 0x096F) || (cp >= 0xFF10 && cp <= 0xFF19) ||
                           (cp >= 0x2460 && cp <= 0x2468);
        if (!digit) return false;
    }
    return true;
}

}   // namespace astrala::docs::text
