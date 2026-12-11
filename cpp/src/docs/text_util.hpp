// Private text helpers of the docs library: UTF-8 decoding with Python's "replace" behaviour, Python's notion of
// whitespace (str.isspace / str.strip / \s), code-point counting and truncation, and the single-byte code pages
// Python uses for documents (cp1252, cp437, latin-1) plus UTF-16. Matches CPython 3.14 codecs.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace astrala::docs::text {

inline constexpr char32_t kReplacement = U'�';

// Appends the UTF-8 form of cp (surrogates and values above U+10FFFF become U+FFFD).
void append_utf8(std::string& out, char32_t cp);

// Decodes one code point at s[i]; advances i. Invalid sequences yield U+FFFD and consume the maximal subpart
// (Unicode 'substitution of maximal subparts', which is what CPython's 'replace' error handler does).
[[nodiscard]] char32_t next_code_point(std::string_view s, std::size_t& i) noexcept;

// True when s is well-formed UTF-8 (no surrogates, no overlongs, nothing above U+10FFFF).
[[nodiscard]] bool valid_utf8(std::string_view s) noexcept;

// bytes.decode("utf-8", errors="replace").
[[nodiscard]] std::string utf8_replace(std::string_view s);

// bytes.decode("cp1252", errors="replace"): the five undefined bytes become U+FFFD.
[[nodiscard]] std::string cp1252_to_utf8(std::string_view s);

// bytes.decode("cp437").
[[nodiscard]] std::string cp437_to_utf8(std::string_view s);

// bytes.decode("latin-1").
[[nodiscard]] std::string latin1_to_utf8(std::string_view s);

// bytes.decode("utf-16", errors="replace") for data that starts with a byte-order mark (the mark is dropped).
[[nodiscard]] std::string utf16_bom_to_utf8(std::string_view s);

// Python str.isspace() for one code point.
[[nodiscard]] bool py_space(char32_t cp) noexcept;

// Python str.strip() with no argument, on UTF-8 text.
[[nodiscard]] std::string_view py_strip(std::string_view s) noexcept;

// Number of code points in UTF-8 text (each invalid byte counts as one).
[[nodiscard]] std::size_t code_points(std::string_view s) noexcept;

// Byte length of the first n code points of s (all of s when it has fewer).
[[nodiscard]] std::size_t prefix_bytes(std::string_view s, std::size_t n) noexcept;

// re.sub(r"\s+", " ", s) with Python's Unicode \s.
[[nodiscard]] std::string collapse_space(std::string_view s);

// Replaces every occurrence of `from` with `to`.
[[nodiscard]] std::string replace_all(std::string_view s, std::string_view from, std::string_view to);

// ASCII lower-casing.
[[nodiscard]] std::string ascii_lower(std::string_view s);

// Python str.isdigit() for ASCII-only answers: true when s is non-empty and every code point is a decimal digit
// (ASCII 0-9 and the Unicode Nd digits of the common scripts).
[[nodiscard]] bool py_isdigit(std::string_view s) noexcept;

}   // namespace astrala::docs::text
