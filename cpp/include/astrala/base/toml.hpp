// TOML 1.0 parser of the Astrala core (astrala.toml). Hand-written from the TOML 1.0.0 specification.
//
// The document becomes a Json object (key order as written):
//   strings, booleans, arrays, tables -> the Json equivalents; integers -> int64 (hex/octal/binary/underscores);
//   floats -> double, except inf / -inf / nan, which Json cannot hold: they become the strings "inf", "-inf",
//   "nan" (+inf is "inf"); offset date-times, local date-times, local dates and local times are validated and kept
//   as the string written in the file (Python tomllib returns datetime objects there).
// Errors: Error{"parse", "line L, column C: <reason>", 400}. The redefinition rules match Python tomllib.
#pragma once

#include <cstddef>
#include <string_view>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::toml {

// Largest document accepted.
inline constexpr std::size_t kMaxBytes = 16 * 1024 * 1024;
// Deepest nesting of arrays / inline tables inside one value.
inline constexpr std::size_t kMaxValueDepth = 64;
// Most parts in one dotted key or table header.
inline constexpr std::size_t kMaxKeyParts = 64;

// Parses a whole TOML document (UTF-8; invalid UTF-8 is an error) into a Json object.
[[nodiscard]] Result<Json> parse(std::string_view text);

}   // namespace astrala::toml
