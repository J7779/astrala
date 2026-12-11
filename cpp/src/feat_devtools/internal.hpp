// WP-16 feat_devtools: small helpers shared by the package's sources (private).
#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>

#include "astrala/base/encoding.hpp"
#include "astrala/base/fs.hpp"
#include "astrala/base/text.hpp"

namespace astrala::feat_devtools {
using astrala::encoding::hex_encode;
using astrala::fs::read_file;
using astrala::text::decode_utf8;
using astrala::text::is_ascii_space;
using astrala::text::is_valid_utf8;
using astrala::text::repair_utf8;
using astrala::text::to_lower_ascii;
using astrala::text::to_upper_ascii;
using astrala::text::trim;
using astrala::text::trim_chars;
using astrala::text::utf8_length;
}   // namespace astrala::feat_devtools

namespace astrala::feat_devtools::detail {

// Path.resolve() (non-strict): symlinks of the existing part resolved, the rest normalised.
[[nodiscard]] inline std::filesystem::path resolved(const std::filesystem::path& p) {
    std::error_code ec;
    auto r = std::filesystem::weakly_canonical(p, ec);
    if (ec) return p.lexically_normal();
    return r;
}

// p == root or root in p.parents (component-wise).
[[nodiscard]] inline bool under_or_equal(const std::filesystem::path& p, const std::filesystem::path& root) {
    auto pi = p.begin();
    for (auto ri = root.begin(); ri != root.end(); ++ri) {
        if (ri->empty()) continue;
        if (pi == p.end() || *pi != *ri) return false;
        ++pi;
    }
    return true;
}

// Python text[:n] on code points.
[[nodiscard]] inline std::string cut_chars(std::string_view s, std::size_t n) {
    std::size_t count = 0, i = 0;
    while (i < s.size() && count < n) {
        const auto cp = decode_utf8(s, i);
        i += cp ? cp->length : 1;
        ++count;
    }
    return std::string(s.substr(0, i));
}

// Python text[-n:] on code points.
[[nodiscard]] inline std::string last_chars(std::string_view s, std::size_t n) {
    const std::size_t total = utf8_length(s);
    if (total <= n) return std::string(s);
    std::size_t skip = total - n, i = 0;
    while (i < s.size() && skip > 0) {
        const auto cp = decode_utf8(s, i);
        i += cp ? cp->length : 1;
        --skip;
    }
    return std::string(s.substr(i));
}

}   // namespace astrala::feat_devtools::detail
