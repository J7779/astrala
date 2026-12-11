// Strict JSON for signed licensing documents (private parser of the licensing library; replaceable by
// astrala::Json once that offers the same strictness).
//
// Accepted: RFC 8259 JSON with these additional rules -
//   - integers only (int64); a fraction or exponent is an error ("floats are not allowed")
//   - duplicate object keys are an error (astrala::Json lets the last one win, which would let two verifiers
//     disagree about a signed document)
//   - the input must be valid UTF-8; \u escapes of lone surrogates are an error
//   - nesting depth and input size are limited by the caller
// Canonical form (dump_canonical) = Python json.dumps(value, sort_keys=True, separators=(",", ":"),
// ensure_ascii=False): keys sorted by code point (= UTF-8 byte order), no whitespace, non-ASCII written as UTF-8,
// escapes only for '"', '\\', \b \f \n \r \t and \u00xx (lowercase hex) for the other characters below U+0020.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/result.hpp"

namespace astrala::license::cjson {

struct Member;

struct Value {
    enum class Kind { null, boolean, integer, string, array, object };
    Kind kind = Kind::null;
    bool boolean = false;
    std::int64_t integer = 0;
    std::string string;
    std::vector<Value> items;      // array
    std::vector<Member> members;   // object, in input order

    // The member's value, or nullptr if absent or this is not an object.
    [[nodiscard]] const Value* find(std::string_view key) const noexcept;
    [[nodiscard]] bool is_null() const noexcept { return kind == Kind::null; }
};

struct Member {
    std::string key;
    Value value;
};

// Builders.
[[nodiscard]] Value null() noexcept;
[[nodiscard]] Value boolean(bool v) noexcept;
[[nodiscard]] Value integer(std::int64_t v) noexcept;
[[nodiscard]] Value string(std::string v) noexcept;
[[nodiscard]] Value array(std::vector<Value> items) noexcept;
[[nodiscard]] Value object(std::vector<Member> members) noexcept;

struct Limits {
    std::size_t max_depth = 4;     // 1 = a flat object or array
    std::size_t max_bytes = 8192;
};

// Parses one JSON value (surrounding JSON whitespace allowed; anything else after the value is an error).
[[nodiscard]] Result<Value> parse(std::string_view text, const Limits& limits);
// The canonical serialisation (see top of file). Object keys must be unique (true for parsed values).
[[nodiscard]] std::string dump_canonical(const Value& value);
// Parses and requires that the input is byte-identical to its canonical serialisation.
[[nodiscard]] Result<Value> parse_canonical(std::string_view text, const Limits& limits);

}   // namespace astrala::license::cjson
