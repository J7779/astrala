// feat_knowledge (WP-08): text handling of knowledge bases with Python's code-point semantics.
// Python reference: astrala/knowledge.py (tokenize, STOPWORDS, chunk_text, _locate, format_context, public_sources).
// Every position, length and slice is counted in code points as Python's str does; UTF-8 in, UTF-8 out.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/json.hpp"

namespace astrala::feat_knowledge {

// ---- code points (Python str semantics; invalid UTF-8 becomes U+FFFD per bad sequence, as errors="replace")
[[nodiscard]] std::u32string to_u32(std::string_view utf8);
[[nodiscard]] std::string to_utf8(std::u32string_view text);
// str.lower() (full mappings, Final_Sigma rule) / str.isspace / str.isdigit / str.isdecimal of CPython 3.14.
[[nodiscard]] std::u32string py_lower(std::u32string_view text);
[[nodiscard]] bool py_isspace(char32_t c) noexcept;
[[nodiscard]] bool py_isdigit(char32_t c) noexcept;
[[nodiscard]] bool py_isdecimal(char32_t c) noexcept;
// Python `\w` (str.isalnum() or "_").
[[nodiscard]] bool py_isword(char32_t c) noexcept;
// str.strip() with no argument (Unicode whitespace).
[[nodiscard]] std::u32string_view py_strip(std::u32string_view s) noexcept;
// The first `n` code points of UTF-8 text (s[:n]).
[[nodiscard]] std::string prefix_chars(std::string_view utf8, std::size_t n);
// Number of code points (len(s)).
[[nodiscard]] std::size_t char_len(std::string_view utf8);

// ---- knowledge.tokenize: lower-cased \w+ words longer than one character (or digits), stop words dropped
// unless nothing else is left.
[[nodiscard]] std::vector<std::string> tokenize(std::string_view text);
[[nodiscard]] bool is_stopword(std::string_view word) noexcept;

// ---- knowledge.chunk_text / _locate
struct Chunk {
    std::string text;                      // UTF-8
    std::string locator;                   // Markdown heading or "page N"
    std::optional<std::int64_t> start, end, page;   // code-point range in the extracted text; page it starts on
};
inline constexpr std::size_t kDefaultChunkSize = 1200, kDefaultChunkOverlap = 200;
// Paragraph-boundary chunks of about `size` code points with `overlap` (exactly Python's algorithm).
[[nodiscard]] std::vector<Chunk> chunk_text(std::string_view text, std::size_t size = kDefaultChunkSize,
                                            std::size_t overlap = kDefaultChunkOverlap);

// ---- knowledge.format_context / public_sources (results are search() result objects)
[[nodiscard]] std::string format_context(const Json& results);
[[nodiscard]] Json public_sources(const Json& results);

}   // namespace astrala::feat_knowledge
