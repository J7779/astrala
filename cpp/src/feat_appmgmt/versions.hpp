// Version handling of astrala/engines.py: valid_version, version_key / newer (PEP 440 with the digits fallback),
// _is_pre, parse_pypi (requires_python through a PEP 440 specifier subset), parse_github. The PEP 440 subset is
// written from the specification (packaging.version.Version ordering, packaging.specifiers operators).
#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::appmgmt {

inline constexpr std::size_t kMaxVersionChars = 64;
inline constexpr std::size_t kMaxReleaseParts = 32;

// A parsed PEP 440 version (normalised form).
struct Pep440 {
    std::uint64_t epoch = 0;
    std::vector<std::uint64_t> release;
    std::optional<std::pair<int, std::uint64_t>> pre;    // 0 = a, 1 = b, 2 = rc
    std::optional<std::uint64_t> post;
    std::optional<std::uint64_t> dev;
    std::vector<std::variant<std::uint64_t, std::string>> local;
    [[nodiscard]] bool is_prerelease() const noexcept { return pre.has_value() || dev.has_value(); }
};
// packaging.version.Version(text), or nullopt for an invalid version.
[[nodiscard]] std::optional<Pep440> parse_pep440(std::string_view text);
// <0, 0, >0 as packaging compares two Versions.
[[nodiscard]] int compare_pep440(const Pep440& a, const Pep440& b) noexcept;
// `version in SpecifierSet(spec)` for a final release; nullopt when the specifier set is invalid.
[[nodiscard]] std::optional<bool> specifier_contains(std::string_view spec, const Pep440& version);

// engines.valid_version: [A-Za-z0-9][A-Za-z0-9.+!_-]{0,63}.
[[nodiscard]] bool valid_version(std::string_view v) noexcept;
// engines.newer(a, b): true when b is newer than a.
[[nodiscard]] bool newer(std::string_view a, std::string_view b);
// Sort predicate "a sorts after b" for sort(key=version_key, reverse=True) (stable sort keeps equal keys in order).
[[nodiscard]] bool version_greater(std::string_view a, std::string_view b);
// engines._TAG_RE: b\d{1,7}.
[[nodiscard]] bool is_llama_tag(std::string_view t) noexcept;
// engines._NAME_RE: [A-Za-z0-9][A-Za-z0-9._-]{0,99}.
[[nodiscard]] bool valid_dist_name(std::string_view n) noexcept;
// engines.canon: runs of - _ . become -, lower case.
[[nodiscard]] std::string canon(std::string_view name);

// engines.parse_pypi: stable versions with a non-yanked file supporting `python_version` (nullopt: every file
// counts), newest first, at most `limit`.
[[nodiscard]] std::vector<std::string> parse_pypi(const Json& data, std::optional<std::string_view> python_version,
                                                  std::size_t limit = 80);

struct GithubAsset {
    std::string name, url, sha256;
    std::int64_t size = 0;
};
struct GithubVersions {
    std::vector<std::string> versions;
    std::map<std::string, GithubAsset> assets;   // runtime: tag -> macOS arm64 asset
};
// engines.parse_github. Errors (code "parse", message = Python exception type name) where Python would raise.
[[nodiscard]] Result<GithubVersions> parse_github(const Json& releases, std::string_view tag_prefix, bool runtime,
                                                  std::size_t limit = 40);

}   // namespace astrala::appmgmt
