// WP-14 feat_studiotest (private): Python `str` semantics over UTF-8 text. Python counts code points and treats
// str.split()/strip() whitespace as Unicode white space; these helpers do the same on UTF-8 (each invalid byte is one
// character, U+DC80+byte, as Python's surrogateescape and textlib do), so lengths, slices and offsets match Python.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/json.hpp"

namespace astrala::feat_studiotest::py {

// One character at a byte position: its code point (U+DC80+byte for an invalid byte) and its byte length (>= 1).
struct Char {
    char32_t cp = 0;
    std::size_t len = 1;
};
[[nodiscard]] Char char_at(std::string_view s, std::size_t pos) noexcept;

// str.isspace() for one code point (the characters str.split() / strip() treat as white space).
[[nodiscard]] bool isspace(char32_t cp) noexcept;

// len(s) in code points.
[[nodiscard]] std::size_t len(std::string_view s) noexcept;
// Byte offset of code point index `n` (s.size() when n >= len(s)).
[[nodiscard]] std::size_t byte_of(std::string_view s, std::size_t n) noexcept;
// s[:n] and s[a:b] in code points.
[[nodiscard]] std::string_view prefix(std::string_view s, std::size_t n) noexcept;
[[nodiscard]] std::string_view slice(std::string_view s, std::size_t a, std::size_t b) noexcept;

// s.split() (no argument), s.strip(), s.lstrip() / rstrip() with Unicode white space.
[[nodiscard]] std::vector<std::string_view> split(std::string_view s);
[[nodiscard]] std::string_view strip(std::string_view s) noexcept;
[[nodiscard]] std::string_view rstrip(std::string_view s) noexcept;
// " ".join(s.split()).
[[nodiscard]] std::string norm(std::string_view s);
// s.replace(from, to) for every occurrence.
[[nodiscard]] std::string replace(std::string_view s, std::string_view from, std::string_view to);
// s.lower() for ASCII letters only (used where Python lower-cases text known to be ASCII or compared loosely).
[[nodiscard]] std::string lower_ascii(std::string_view s);
// The Unicode lower case of s (str.lower(); one-to-one mappings, which covers every letter except U+0130).
[[nodiscard]] std::string lower(std::string_view s);

// json.dumps(value, ensure_ascii=False) (separators ", " and ": ").
[[nodiscard]] std::string dumps(const Json& value);
// A Json string value from text that may hold invalid UTF-8 (repaired with U+FFFD, as the JSON writer needs).
[[nodiscard]] Json str(std::string_view s);

// studiotest._clip(v, n): text (or the JSON of a non-string) cut at n code points with "… [k more characters]".
[[nodiscard]] std::string clip(const Json& v, std::size_t n);
[[nodiscard]] std::string clip_text(std::string_view s, std::size_t n);

// repr(s) of a Python str (quotes and escapes as Python 3 chooses them).
[[nodiscard]] std::string repr(std::string_view s);
// str(v) of a value parsed from JSON (str as is; True/False/None; ints; floats as repr; lists and dicts as repr).
[[nodiscard]] std::string to_str(const Json& v);
// repr(v) of a value parsed from JSON.
[[nodiscard]] std::string to_repr(const Json& v);
// int(v) as Python for a JSON value (int, float truncated, bool, decimal text with surrounding white space).
[[nodiscard]] std::optional<std::int64_t> to_int(const Json& v);

// round(x, digits) as Python (round half to even on the decimal value is approximated with the nearest double).
[[nodiscard]] double round_to(double x, int digits) noexcept;

}   // namespace astrala::feat_studiotest::py
