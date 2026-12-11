// Text helpers of the Astrala core: UTF-8, ASCII case, trimming/splitting, number parsing, sizes, HTML escaping.
// Every function works on bytes in std::string_view; none allocates more than its output; none throws except
// std::bad_alloc.
#pragma once

#include <charconv>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <vector>

#include "astrala/base/result.hpp"

namespace astrala::text {

// ------------------------------------------------------------------------------------------------ UTF-8

// One decoded code point and the number of bytes it took.
struct CodePoint {
    char32_t value = 0;
    std::size_t length = 0;
};

// True if s is well-formed UTF-8 (no overlong forms, no surrogates, nothing above U+10FFFF).
[[nodiscard]] bool is_valid_utf8(std::string_view s) noexcept;

// Decodes the code point starting at byte `pos`; nullopt if the bytes there are not well-formed UTF-8 or pos is
// past the end.
[[nodiscard]] std::optional<CodePoint> decode_utf8(std::string_view s, std::size_t pos) noexcept;

// Appends the UTF-8 encoding of cp; surrogates and values above U+10FFFF are written as U+FFFD.
void append_utf8(std::string& out, char32_t cp);

// The UTF-8 encoding of cp (see append_utf8).
[[nodiscard]] std::string encode_utf8(char32_t cp);

// All code points of s, or Error{"invalid"} at the first malformed byte (message names the byte offset).
[[nodiscard]] Result<std::u32string> decode_utf8_all(std::string_view s);

// Number of code points in valid UTF-8 (each invalid byte counts as one).
[[nodiscard]] std::size_t utf8_length(std::string_view s) noexcept;

// s with every maximal ill-formed subsequence replaced by U+FFFD (as Python bytes.decode("utf-8", "replace")).
[[nodiscard]] std::string repair_utf8(std::string_view s);

// The longest prefix of s of at most max_bytes bytes that does not cut a code point in half.
[[nodiscard]] std::string_view truncate_utf8(std::string_view s, std::size_t max_bytes) noexcept;

// ------------------------------------------------------------------------------------------------ ASCII case

[[nodiscard]] constexpr char ascii_lower(char c) noexcept { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; }
[[nodiscard]] constexpr char ascii_upper(char c) noexcept { return c >= 'a' && c <= 'z' ? static_cast<char>(c - 32) : c; }
// s with A-Z lowered; other bytes (including UTF-8) unchanged.
[[nodiscard]] std::string to_lower_ascii(std::string_view s);
// s with a-z raised; other bytes unchanged.
[[nodiscard]] std::string to_upper_ascii(std::string_view s);
// ASCII case-insensitive equality (for header names, schemes, hosts).
[[nodiscard]] bool iequals(std::string_view a, std::string_view b) noexcept;
// ASCII case-insensitive prefix / suffix / substring tests.
[[nodiscard]] bool istarts_with(std::string_view s, std::string_view prefix) noexcept;
[[nodiscard]] bool iends_with(std::string_view s, std::string_view suffix) noexcept;
[[nodiscard]] bool icontains(std::string_view s, std::string_view needle) noexcept;

// ------------------------------------------------------------------------------------------------ trim / split / join

// ASCII whitespace: space, \t, \n, \v, \f, \r.
[[nodiscard]] constexpr bool is_ascii_space(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\n' || c == '\v' || c == '\f' || c == '\r';
}
[[nodiscard]] std::string_view trim(std::string_view s) noexcept;          // both ends, ASCII whitespace
[[nodiscard]] std::string_view trim_left(std::string_view s) noexcept;
[[nodiscard]] std::string_view trim_right(std::string_view s) noexcept;
// Strips every byte in `chars` from both ends (Python str.strip(chars) for ASCII chars).
[[nodiscard]] std::string_view trim_chars(std::string_view s, std::string_view chars) noexcept;

// Python str.split(sep): empty parts kept; "" yields [""]. sep must not be empty (an empty sep yields [s]).
// max_splits < 0 means no limit (Python maxsplit).
[[nodiscard]] std::vector<std::string_view> split(std::string_view s, std::string_view sep, int max_splits = -1);
[[nodiscard]] std::vector<std::string_view> split(std::string_view s, char sep, int max_splits = -1);
// Python str.split() without arguments: runs of ASCII whitespace separate; no empty parts.
[[nodiscard]] std::vector<std::string_view> split_whitespace(std::string_view s);
// Python str.splitlines(): \n, \r\n and \r end a line; no trailing empty part.
[[nodiscard]] std::vector<std::string_view> split_lines(std::string_view s);
// Python str.partition(sep): (before, after, found).
struct Partition {
    std::string_view before;
    std::string_view after;
    bool found = false;
};
[[nodiscard]] Partition partition(std::string_view s, std::string_view sep) noexcept;

// sep.join(parts) for any range of things convertible to string_view.
template <class Range>
[[nodiscard]] std::string join(const Range& parts, std::string_view sep) {
    std::string out;
    bool first = true;
    for (const auto& p : parts) {
        if (!first) out.append(sep);
        first = false;
        out.append(std::string_view(p));
    }
    return out;
}

// s with every non-overlapping occurrence of `from` replaced by `to`, left to right (Python str.replace).
// An empty `from` returns s unchanged.
[[nodiscard]] std::string replace_all(std::string_view s, std::string_view from, std::string_view to);

// ------------------------------------------------------------------------------------------------ log-safe text

// Bytes of output clean_line() writes at most by default (longer input is cut and "…" appended).
inline constexpr std::size_t kCleanLineMaxBytes = 8192;
// One line safe to write into a log: \n \r \t as "\n" "\r" "\t", other C0 controls, DEL, C1 controls (U+0080..U+009F),
// U+2028/U+2029 and bidi controls (U+202A..U+202E, U+2066..U+2069) as \xHH / \uXXXX, invalid UTF-8 bytes as \xHH,
// and a backslash as "\\" so the escapes cannot be forged. Cut at a code-point boundary to max_bytes.
[[nodiscard]] std::string clean_line(std::string_view s, std::size_t max_bytes = kCleanLineMaxBytes);

// ------------------------------------------------------------------------------------------------ numbers

// Strict integer parsing: an optional sign ('-' only for signed T, '+' accepted), then digits of `base` (2..36);
// no whitespace, no prefix, no underscores. Errors: "invalid" (not a number), "range" (does not fit T).
template <std::integral T>
[[nodiscard]] Result<T> parse_int(std::string_view s, int base = 10) {
    if (base < 2 || base > 36) return fail("invalid", "unsupported number base");
    std::string_view body = s;
    if (!body.empty() && body.front() == '+') body.remove_prefix(1);
    if (body.empty() || body.front() == '+' || (body.front() == '-' && !std::is_signed_v<T>)) {
        return fail("invalid", "not an integer", 400);
    }
    if (s.front() == '+' && body.front() == '-') return fail("invalid", "not an integer", 400);
    T value{};
    const auto r = std::from_chars(body.data(), body.data() + body.size(), value, base);
    if (r.ec == std::errc::result_out_of_range) return fail("range", "integer out of range", 400);
    if (r.ec != std::errc{} || r.ptr != body.data() + body.size()) return fail("invalid", "not an integer", 400);
    return value;
}

// Parses an integer and checks it lies in [min, max] ("range" otherwise).
template <std::integral T>
[[nodiscard]] Result<T> parse_int_in(std::string_view s, T min, T max, int base = 10) {
    auto v = parse_int<T>(s, base);
    if (!v) return v;
    if (*v < min || *v > max) return fail("range", std::format("must be between {} and {}", min, max), 400);
    return v;
}

// Strict decimal floating-point parsing ("1", "-2.5", "1e-3", ".5", "5."); finite results only; no whitespace,
// no "nan"/"inf", no hex floats. Errors: "invalid", "range" (overflow).
[[nodiscard]] Result<double> parse_double(std::string_view s);

// ------------------------------------------------------------------------------------------------ sizes

// Below 1000 bytes an integer ("999 B"); above, one decimal and KB/MB/GB/TB/PB/EB in decimal units (1 KB = 1000 B,
// as Finder shows sizes): "1.5 MB", "20.0 GB".
[[nodiscard]] std::string human_size(std::uint64_t bytes);

// ------------------------------------------------------------------------------------------------ HTML

// Python html.escape(s, quote=True): & < > " ' as &amp; &lt; &gt; &quot; &#x27;.
[[nodiscard]] std::string html_escape(std::string_view s);

}   // namespace astrala::text
