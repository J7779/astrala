// Python shlex.split (posix=True, whitespace_split=True), shlex.quote and shlex.join.
#pragma once

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/result.hpp"

namespace astrala::textlib {

inline constexpr std::size_t kShlexMaxInputBytes = 1024 * 1024;

// shlex.split(s, comments): errors "invalid" with shlex's text ("No closing quotation", "No escaped character"),
// "limit" past kShlexMaxInputBytes.
[[nodiscard]] Result<std::vector<std::string>> shlex_split(std::string_view s, bool comments = false);
// shlex.quote(s).
[[nodiscard]] std::string shlex_quote(std::string_view s);
// shlex.join(words).
[[nodiscard]] std::string shlex_join(std::span<const std::string> words);

}   // namespace astrala::textlib
