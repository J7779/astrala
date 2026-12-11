// Private helpers of feat_providers (not part of the public API).
#pragma once

#include <string>
#include <string_view>

#include "astrala/base/clock.hpp"
#include "astrala/base/encoding.hpp"
#include "astrala/base/fs.hpp"
#include "astrala/base/ids.hpp"
#include "astrala/base/text.hpp"

namespace astrala::feat_providers {

using clock::now_unix;
using encoding::base64_encode;
using encoding::parse_url;
using fs::read_file;
using fs::write_file_atomic;
using text::repair_utf8;

// str.strip() for ASCII whitespace.
[[nodiscard]] inline std::string_view text_strip(std::string_view s) noexcept {
    auto sp = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; };
    while (!s.empty() && sp(s.front())) s.remove_prefix(1);
    while (!s.empty() && sp(s.back())) s.remove_suffix(1);
    return s;
}

// At most `max` bytes of s, cut on a UTF-8 boundary (Python's s[:max] counts code points; this is a byte bound).
[[nodiscard]] inline std::string cut_utf8(std::string_view s, std::size_t max) {
    if (s.size() <= max) return std::string(s);
    std::size_t n = max;
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0U) == 0x80U) --n;
    return std::string(s.substr(0, n));
}

// Python round(x, digits) (half-even on the scaled value).
[[nodiscard]] double round_to(double x, int digits);

}   // namespace astrala::feat_providers
