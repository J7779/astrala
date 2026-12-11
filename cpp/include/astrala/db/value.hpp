// Values and rows of the SQLite layer (astrala::db). Matches what Python's sqlite3 module hands the application:
// NULL -> None, INTEGER -> int (64-bit), REAL -> float, TEXT -> str, BLOB -> bytes; a row is `dict(sqlite3.Row)`.
//
// - Text is kept as the exact bytes SQLite stored (embedded NULs kept). Invalid UTF-8 is NOT rejected on read (Python
//   raises there); `utf8_valid()` tells, and the Json bridge (json.hpp) repairs it with U+FFFD.
// - Row lookup by name is case-sensitive and, with duplicate column names, returns the LAST column of that name,
//   as `dict(row)` does in Python.
// - Nothing here needs the Json implementation.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "astrala/base/result.hpp"

namespace astrala::db {

// The SQLite storage classes.
enum class Type { null, integer, real, text, blob };

// Bytes of a BLOB value.
struct Blob {
    std::vector<std::uint8_t> bytes;
    friend bool operator==(const Blob&, const Blob&) = default;
};

// One SQL value. Construction from bool stores 0/1 (Python binds True as 1). Unsigned 64-bit and size_t are not
// accepted implicitly: convert explicitly (range-checked) so a value above INT64_MAX cannot wrap silently.
class Value {
public:
    Value() noexcept = default;                                    // NULL
    Value(std::nullptr_t) noexcept {}
    Value(bool v) noexcept : v_(std::int64_t{v ? 1 : 0}) {}
    Value(int v) noexcept : v_(std::int64_t{v}) {}
    Value(long v) noexcept : v_(std::int64_t{v}) {}
    Value(long long v) noexcept : v_(std::int64_t{v}) {}
    Value(unsigned v) noexcept : v_(std::int64_t{v}) {}
    Value(double v) noexcept : v_(v) {}                            // NaN is stored by SQLite as NULL
    Value(std::string v) noexcept : v_(std::move(v)) {}
    Value(std::string_view v) : v_(std::string(v)) {}
    Value(const char* v) : v_(v == nullptr ? std::string() : std::string(v)) {}
    Value(Blob v) noexcept : v_(std::move(v)) {}

    // A BLOB holding a copy of `bytes`.
    [[nodiscard]] static Value blob(std::span<const std::uint8_t> bytes) {
        return Value(Blob{std::vector<std::uint8_t>(bytes.begin(), bytes.end())});
    }

    [[nodiscard]] Type type() const noexcept { return static_cast<Type>(v_.index()); }
    [[nodiscard]] bool is_null() const noexcept { return v_.index() == 0; }

    // The integer, only for an INTEGER value.
    [[nodiscard]] std::optional<std::int64_t> as_int() const noexcept;
    // The number as double, for INTEGER or REAL values.
    [[nodiscard]] std::optional<double> as_double() const noexcept;
    // The text bytes, only for a TEXT value (nullptr otherwise).
    [[nodiscard]] const std::string* as_text() const noexcept { return std::get_if<std::string>(&v_); }
    // The blob, only for a BLOB value (nullptr otherwise).
    [[nodiscard]] const Blob* as_blob() const noexcept { return std::get_if<Blob>(&v_); }
    // Python truthiness: NULL, 0, 0.0, "" and an empty blob are false.
    [[nodiscard]] bool truthy() const noexcept;

    friend bool operator==(const Value&, const Value&) = default;  // same storage class and same value (NaN != NaN)

private:
    std::variant<std::monostate, std::int64_t, double, std::string, Blob> v_;
};

// Positional parameters (`?`, `?NNN`) in order, and named parameters (`:name`, `@name`, `$name`; the name is given
// WITH its prefix character, as sqlite3_bind_parameter_index wants it).
using Params = std::vector<Value>;
using NamedParams = std::vector<std::pair<std::string, Value>>;

// One result row: column names (shared by all rows of one statement) and values.
class Row {
public:
    Row() = default;
    Row(std::shared_ptr<const std::vector<std::string>> names, std::vector<Value> values) noexcept
        : names_(std::move(names)), values_(std::move(values)) {}

    [[nodiscard]] std::size_t size() const noexcept { return values_.size(); }
    [[nodiscard]] std::span<const std::string> names() const noexcept;
    [[nodiscard]] std::span<const Value> values() const noexcept { return values_; }
    // Value of column `index`; a shared NULL when out of range.
    [[nodiscard]] const Value& at(std::size_t index) const noexcept;
    // The value of the last column called `name`, or nullptr.
    [[nodiscard]] const Value* find(std::string_view name) const noexcept;
    [[nodiscard]] bool contains(std::string_view name) const noexcept { return find(name) != nullptr; }
    // Value of `name`; a shared NULL when the column is missing (use contains() to tell the two apart).
    [[nodiscard]] const Value& operator[](std::string_view name) const noexcept;

    // Checked access. Errors: "not_found" (no such column), "type" (NULL or another storage class).
    [[nodiscard]] Result<std::int64_t> get_int(std::string_view name) const;
    [[nodiscard]] Result<double> get_double(std::string_view name) const;          // INTEGER or REAL
    [[nodiscard]] Result<std::string_view> get_text(std::string_view name) const;  // valid while the Row lives
    [[nodiscard]] Result<std::span<const std::uint8_t>> get_blob(std::string_view name) const;

    // Lenient access: the fallback when the column is missing, NULL or of another storage class.
    [[nodiscard]] std::int64_t int_or(std::string_view name, std::int64_t fallback) const noexcept;
    [[nodiscard]] double double_or(std::string_view name, double fallback) const noexcept;
    [[nodiscard]] std::string_view text_or(std::string_view name, std::string_view fallback) const noexcept;
    [[nodiscard]] bool truthy(std::string_view name) const noexcept;               // Python bool(row.get(name))
    [[nodiscard]] bool is_null(std::string_view name) const noexcept;              // missing or NULL

    // Replaces or appends a column (for building response rows); the name list is copied on first change.
    void set(std::string_view name, Value value);

private:
    std::shared_ptr<const std::vector<std::string>> names_;
    std::vector<Value> values_;
};

// True if `bytes` is well-formed UTF-8 (no overlongs, no surrogates, nothing above U+10FFFF).
[[nodiscard]] bool utf8_valid(std::string_view bytes) noexcept;

}   // namespace astrala::db
