// Private: the small part of Python's str / float / repr semantics that astrala/flows.py relies on.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"
#include "astrala/textlib/regex.hpp"

namespace astrala::feat_flows::py {

// Number of code points (Python len of a str). Input is valid UTF-8 (JSON strings always are).
[[nodiscard]] std::size_t len(std::string_view s) noexcept;
// s[:n] in code points.
[[nodiscard]] std::string_view head(std::string_view s, std::size_t n) noexcept;
// str.isspace for one code point.
[[nodiscard]] bool is_space(char32_t c) noexcept;
// str.strip() / lstrip() / rstrip() (Unicode whitespace).
[[nodiscard]] std::string_view strip(std::string_view s) noexcept;
[[nodiscard]] std::string_view lstrip(std::string_view s) noexcept;
// str.strip(chars) for ASCII chars.
[[nodiscard]] std::string_view strip_chars(std::string_view s, std::string_view chars) noexcept;
// str.lower() / upper() / casefold(): ASCII, Latin-1, Latin Extended-A, Greek and Cyrillic letters (see status file).
[[nodiscard]] std::string lower(std::string_view s);
[[nodiscard]] std::string upper(std::string_view s);
[[nodiscard]] std::string casefold(std::string_view s);
// repr(str).
[[nodiscard]] std::string repr_str(std::string_view s);
// repr(value) / str(value) of a JSON value as the Python object json.loads would give.
[[nodiscard]] std::string repr(const Json& v);
[[nodiscard]] std::string str(const Json& v);
// float(v): nullopt where Python raises (TypeError / ValueError).
[[nodiscard]] std::optional<double> to_float(const Json& v);
// round(x) of a float (banker's rounding) and round(x, nd) for 0 <= nd <= 10 (correctly rounded, as CPython).
[[nodiscard]] double round_half_even(double x) noexcept;
[[nodiscard]] double round_digits(double x, int nd);
// A compiled pattern of this module (patterns are constants; a compile failure is a programming error -> nullopt).
[[nodiscard]] textlib::Regex rx(std::string_view pattern, unsigned flags = 0, bool lookaround = false);

}   // namespace astrala::feat_flows::py
