// fnmatch and pathlib-style glob (Python 3.14 fnmatch.fnmatchcase / pathlib.Path.glob semantics).
#pragma once

#include <cstddef>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>

#include "astrala/base/result.hpp"
#include "astrala/textlib/regex.hpp"

namespace astrala::textlib {

inline constexpr std::size_t kGlobMaxPatternBytes = 4096;
inline constexpr std::size_t kGlobMaxDepth = 256;   // directory levels `**` descends

// A compiled shell pattern: * ? [seq] [!seq] as fnmatch.fnmatchcase (case-sensitive; `*` also matches '/').
class FnPattern {
public:
    // Compiles like fnmatch.translate; fails only on an oversized pattern ("limit").
    [[nodiscard]] static Result<FnPattern> compile(std::string_view pattern);
    // fnmatch.fnmatchcase(name, pattern).
    [[nodiscard]] bool match(std::string_view name) const;

private:
    explicit FnPattern(Regex rx) : rx_(std::move(rx)) {}
    Regex rx_;
};

// fnmatch.fnmatchcase(name, pattern); false if the pattern cannot be compiled.
[[nodiscard]] bool fnmatchcase(std::string_view name, std::string_view pattern);
// fnmatch.fnmatch(name, pattern) on POSIX (normcase is the identity, so the same as fnmatchcase).
[[nodiscard]] bool fnmatch(std::string_view name, std::string_view pattern);

// pathlib.Path(base).glob(pattern): calls fn(path) for every match (base joined with the matched relative path, as
// pathlib returns it); fn returns false to stop. `**` as a whole segment matches zero or more directories and does
// not follow symbolic links to directories; a pattern ending in "**" also yields files; a pattern ending in '/'
// yields only directories; wildcards match hidden names; matching is case-sensitive. Order is unspecified.
// Errors: "invalid" for an empty or absolute pattern (pathlib raises), "limit" for an oversized pattern.
[[nodiscard]] Status glob(const std::filesystem::path& base, std::string_view pattern,
                          const std::function<bool(const std::filesystem::path&)>& fn);

}   // namespace astrala::textlib
