// WP-12 feat_actions: a strict parser for the YAML subset that astrala/actions.py accepts for OpenAPI documents
// (PyYAML SafeLoader with aliases refused, YAML 1.1 implicit types). Written by hand (no system YAML library).
//
// Accepted: one document (optional "---" / "..."), block mappings and sequences (also the indentless sequence under
// a key), flow mappings and sequences over several lines, plain / single-quoted / double-quoted scalars (all
// escapes, multi-line folding), literal and folded block scalars with chomping and indentation indicators,
// comments, anchors (ignored: nothing can refer to them).
// Refused (an error, never a value): aliases ("YAML aliases are not allowed." as Python), tags (no object
// construction of any kind), directives, explicit "?" keys, several documents, tabs where a token starts,
// non-printable characters, nesting deeper than kMaxYamlDepth.
// Scalars resolve as PyYAML's YAML 1.1 resolver: null (~, null, empty), booleans (yes/no/on/off/true/false in three
// spellings), ints (decimal, 0b, 0x, leading-0 octal, '_' separators, sexagesimal), floats (with a '.', .inf, .nan),
// timestamps (kept as text in Python's str() form), "<<" merge keys with a mapping or a list of mappings.
// Mapping keys become JSON member names as json.dumps writes Python keys (True -> "true", None -> "null").
#pragma once

#include <cstddef>
#include <string_view>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::feat_actions {

inline constexpr std::size_t kMaxYamlDepth = 200;            // nested collections (deeper: code "RecursionError")
inline constexpr std::size_t kMaxYamlBytes = 4u << 20;       // input size (load_spec caps documents at 1 MB first)
inline constexpr std::size_t kMaxYamlNodes = 2'000'000;      // scalars + collections in one document

// Parses one YAML document. Errors carry as `code` the name of the exception PyYAML would raise (ScannerError,
// ParserError, ComposerError, ConstructorError, ReaderError, YAMLError, RecursionError, ValueError) and a
// description with the line number in `message`. An empty document gives null.
[[nodiscard]] Result<Json> parse_yaml(std::string_view text);

}   // namespace astrala::feat_actions
