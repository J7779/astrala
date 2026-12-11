// JSON value, parser and writer of the Astrala core (hand-written; no third-party code).
//
// This header is the CONTRACT every library codes against. The `base` library implements it; it may add members,
// it must not change or remove the ones declared here.
//
// - Integers are kept exact as 64-bit signed values; other numbers are doubles. A number with a fraction or exponent,
//   or outside the int64 range, is a double. NaN and infinities are never parsed or written.
// - Objects keep insertion order (as Python dicts do, which the HTTP API's responses rely on for readability only;
//   no client may depend on key order). Duplicate keys when parsing: the last one wins.
// - Strings are UTF-8. The parser rejects invalid UTF-8 and replaces lone surrogate escapes with U+FFFD.
// - Accessors never throw and never invoke undefined behaviour: a wrong-kind access returns the fallback / a shared
//   null value. Use the is_*() tests or the *_or() accessors.
#pragma once

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "astrala/base/result.hpp"

namespace astrala {

class Json {
public:
    enum class Kind { null, boolean, integer, real, string, array, object };
    using Array = std::vector<Json>;
    using Member = std::pair<std::string, Json>;
    using Object = std::vector<Member>;

    // ---- construction
    Json() noexcept;                                  // null
    Json(std::nullptr_t) noexcept;
    Json(bool v) noexcept;
    Json(int v) noexcept;
    Json(long v) noexcept;
    Json(long long v) noexcept;
    Json(unsigned v) noexcept;
    Json(unsigned long v) noexcept;                   // values above INT64_MAX become a double
    Json(unsigned long long v) noexcept;
    Json(double v) noexcept;                          // NaN / infinity become null
    Json(const char* v);
    Json(std::string_view v);
    Json(std::string v) noexcept;
    Json(Array v) noexcept;
    Json(Object v) noexcept;
    static Json array();                              // []
    static Json object();                             // {}
    static Json object(std::initializer_list<Member> members);

    // ---- inspection
    [[nodiscard]] Kind kind() const noexcept;
    [[nodiscard]] bool is_null() const noexcept;
    [[nodiscard]] bool is_bool() const noexcept;
    [[nodiscard]] bool is_int() const noexcept;
    [[nodiscard]] bool is_number() const noexcept;    // integer or real
    [[nodiscard]] bool is_string() const noexcept;
    [[nodiscard]] bool is_array() const noexcept;
    [[nodiscard]] bool is_object() const noexcept;
    [[nodiscard]] bool truthy() const noexcept;       // Python truthiness: null/false/0/""/[]/{} are false

    [[nodiscard]] bool bool_or(bool fallback) const noexcept;
    [[nodiscard]] std::int64_t int_or(std::int64_t fallback) const noexcept;       // a real with an integral value converts
    [[nodiscard]] double double_or(double fallback) const noexcept;
    [[nodiscard]] std::string_view string_or(std::string_view fallback) const noexcept;
    [[nodiscard]] const std::string& str() const noexcept;                         // "" unless a string
    [[nodiscard]] const Array& items() const noexcept;                             // empty unless an array
    [[nodiscard]] const Object& members() const noexcept;                          // empty unless an object
    [[nodiscard]] std::size_t size() const noexcept;                               // elements / members / bytes of a string; else 0

    // ---- lookup (objects and arrays); a missing key / index / wrong kind yields a shared null value
    [[nodiscard]] const Json* find(std::string_view key) const noexcept;
    [[nodiscard]] bool contains(std::string_view key) const noexcept;
    [[nodiscard]] const Json& operator[](std::string_view key) const noexcept;
    [[nodiscard]] const Json& operator[](std::size_t index) const noexcept;
    [[nodiscard]] const Json& at_path(std::initializer_list<std::string_view> keys) const noexcept;   // nested objects

    // ---- mutation
    Json& set(std::string_view key, Json value);      // becomes an object if null; replaces an existing key in place
    bool erase(std::string_view key);                 // true if the key was present
    Json& push_back(Json value);                      // becomes an array if null
    [[nodiscard]] Array* mutable_items() noexcept;    // nullptr unless an array
    [[nodiscard]] Object* mutable_members() noexcept; // nullptr unless an object
    [[nodiscard]] Json* find_mutable(std::string_view key) noexcept;

    friend bool operator==(const Json& a, const Json& b) noexcept;   // integer 1 == real 1.0; object order ignored

    // ---- parsing
    struct ParseOptions {
        std::size_t max_depth = 128;                  // nested arrays/objects
        std::size_t max_bytes = 64 * 1024 * 1024;     // input size
        bool allow_trailing_whitespace_only = true;   // anything else after the value is an error
    };
    [[nodiscard]] static Result<Json> parse(std::string_view text);
    [[nodiscard]] static Result<Json> parse(std::string_view text, const ParseOptions& options);
    // (base addition) Hard ceiling on ParseOptions::max_depth: dump(), == and the destructor recurse, and a parsed
    // value must stay safe for them on a 512 KiB secondary-thread stack. A larger max_depth is clamped to this.
    static constexpr std::size_t kMaxDepthCeiling = 1024;
    // (base addition) Error codes: every failure of parse() has code "parse", status 400, and a message of the form
    // "invalid JSON at byte <offset>: <reason>". allow_trailing_whitespace_only = false ignores anything after the
    // first complete value (for reading one value from the front of a buffer).

    // ---- writing
    struct DumpOptions {
        int indent = 0;                               // 0 = compact: no spaces after ',' and ':'
        bool sort_keys = false;                       // true (with indent 0, ascii false) = the canonical form used for signatures
        bool ensure_ascii = false;                    // true: escape everything above U+007F as \uXXXX
    };
    [[nodiscard]] std::string dump() const;
    [[nodiscard]] std::string dump(const DumpOptions& options) const;
    [[nodiscard]] std::string canonical() const;      // sort_keys, compact, UTF-8, shortest round-trip numbers

private:
    std::variant<std::nullptr_t, bool, std::int64_t, double, std::string, Array, Object> value_;
};

// ---- (base addition) Python json.dumps compatibility.
// Options of python_json_dumps(), named and defaulted as json.dumps's parameters.
struct PythonDumpOptions {
    bool ensure_ascii = true;                         // json.dumps default
    bool sort_keys = false;
    int indent = -1;                                  // -1 = None (one line); >= 0 = newline + that many spaces per level
    // nullopt = Python's default: (", ", ": ") without indent, (",", ": ") with indent. Compact: {",", ":"}.
    std::optional<std::pair<std::string_view, std::string_view>> separators;
};
// Byte-identical to Python json.dumps(value, ensure_ascii=, sort_keys=, indent=, separators=) for every value a Json
// can hold (floats as repr(float): shortest round trip, "1e+16", "1e-05", "-0.0", integral "1.0"). A Json never
// holds NaN or infinities (they become null on construction), so json.dumps's NaN/Infinity output cannot arise here;
// python_float_repr() formats such doubles for callers that write numbers themselves.
[[nodiscard]] std::string python_json_dumps(const Json& value, const PythonDumpOptions& options = {});
// Python repr(float) of d; NaN / infinities as json.dumps(allow_nan=True) writes them ("NaN", "Infinity",
// "-Infinity") when json_names, else as repr does ("nan", "inf", "-inf").
[[nodiscard]] std::string python_float_repr(double d, bool json_names = true);

}   // namespace astrala
