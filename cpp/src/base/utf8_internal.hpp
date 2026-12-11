// Internal UTF-8 primitives shared by json.cpp and text.cpp (not a public header).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace astrala::detail {

// Decodes the code point starting at s[i] (i < s.size()). Returns its length 1..4, or 0 if the bytes there are not
// well-formed UTF-8 (overlong forms, surrogates, values above U+10FFFF and truncated sequences are rejected).
[[nodiscard]] inline std::size_t decode_utf8(std::string_view s, std::size_t i, std::uint32_t& cp) noexcept {
    if (i >= s.size()) return 0;
    const std::size_t n = s.size() - i;
    const auto b = [&](std::size_t k) noexcept { return static_cast<std::uint32_t>(static_cast<unsigned char>(s[i + k])); };
    const std::uint32_t c0 = b(0);
    if (c0 < 0x80) {
        cp = c0;
        return 1;
    }
    if (c0 < 0xC2) return 0;
    if (c0 < 0xE0) {
        if (n < 2) return 0;
        const std::uint32_t c1 = b(1);
        if ((c1 & 0xC0U) != 0x80U) return 0;
        cp = ((c0 & 0x1FU) << 6) | (c1 & 0x3FU);
        return 2;
    }
    if (c0 < 0xF0) {
        if (n < 3) return 0;
        const std::uint32_t c1 = b(1);
        const std::uint32_t c2 = b(2);
        if ((c1 & 0xC0U) != 0x80U || (c2 & 0xC0U) != 0x80U) return 0;
        if (c0 == 0xE0 && c1 < 0xA0) return 0;    // overlong
        if (c0 == 0xED && c1 >= 0xA0) return 0;   // UTF-16 surrogate
        cp = ((c0 & 0x0FU) << 12) | ((c1 & 0x3FU) << 6) | (c2 & 0x3FU);
        return 3;
    }
    if (c0 < 0xF5) {
        if (n < 4) return 0;
        const std::uint32_t c1 = b(1);
        const std::uint32_t c2 = b(2);
        const std::uint32_t c3 = b(3);
        if ((c1 & 0xC0U) != 0x80U || (c2 & 0xC0U) != 0x80U || (c3 & 0xC0U) != 0x80U) return 0;
        if (c0 == 0xF0 && c1 < 0x90) return 0;    // overlong
        if (c0 == 0xF4 && c1 >= 0x90) return 0;   // above U+10FFFF
        cp = ((c0 & 0x07U) << 18) | ((c1 & 0x3FU) << 12) | ((c2 & 0x3FU) << 6) | (c3 & 0x3FU);
        return 4;
    }
    return 0;
}

// Appends the UTF-8 form of cp; surrogates and values above U+10FFFF are written as U+FFFD.
inline void append_utf8(std::string& out, std::uint32_t cp) {
    if ((cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF) cp = 0xFFFD;
    const auto ch = [](std::uint32_t v) { return static_cast<char>(static_cast<unsigned char>(v)); };
    if (cp < 0x80) {
        out.push_back(ch(cp));
    } else if (cp < 0x800) {
        out.push_back(ch(0xC0U | (cp >> 6)));
        out.push_back(ch(0x80U | (cp & 0x3FU)));
    } else if (cp < 0x10000) {
        out.push_back(ch(0xE0U | (cp >> 12)));
        out.push_back(ch(0x80U | ((cp >> 6) & 0x3FU)));
        out.push_back(ch(0x80U | (cp & 0x3FU)));
    } else {
        out.push_back(ch(0xF0U | (cp >> 18)));
        out.push_back(ch(0x80U | ((cp >> 12) & 0x3FU)));
        out.push_back(ch(0x80U | ((cp >> 6) & 0x3FU)));
        out.push_back(ch(0x80U | (cp & 0x3FU)));
    }
}

}   // namespace astrala::detail
