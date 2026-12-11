// Small private helpers of feat_localmodels (header-only).
#pragma once

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>

#include "astrala/base/fs.hpp"
#include "astrala/base/result.hpp"
#include "astrala/base/text.hpp"

namespace astrala::feat_localmodels {

[[nodiscard]] inline std::string ascii_lower(std::string_view s) { return text::to_lower_ascii(s); }

// os.path.expanduser for "~" and "~/..." (HOME); anything else unchanged.
[[nodiscard]] inline std::filesystem::path expand_user(const std::filesystem::path& p) {
    const std::string s = p.string();
    if (s == "~" || s.starts_with("~/")) {
        const char* home = std::getenv("HOME");   // NOLINT(concurrency-mt-unsafe): read-only use
        if (home != nullptr) return std::filesystem::path(std::string(home) + s.substr(1));
    }
    return p;
}

[[nodiscard]] inline Result<std::string> read_file_limited(const std::filesystem::path& p, std::size_t limit) {
    return fs::read_file(p, limit, true);
}

// bytes.decode("utf-8", "replace").
[[nodiscard]] inline std::string utf8_replace_invalid(std::string_view s) { return text::repair_utf8(s); }

// time.time()
[[nodiscard]] inline double now_seconds() noexcept {
    return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
}

}   // namespace astrala::feat_localmodels
