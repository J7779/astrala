// Private helpers of feat_publish (Python str()/strip()/slicing semantics, database shorthands).
#pragma once

#include <initializer_list>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/db/database.hpp"
#include "astrala/db/json.hpp"
#include "astrala/feat_publish/publish.hpp"

namespace astrala::feat_publish::detail {

// Python str(value) for JSON scalars (None, True/False, ints, repr(float), the text itself); containers as JSON text.
[[nodiscard]] std::string py_str(const Json& value);
// Python str(value or ""): "" for falsy values.
[[nodiscard]] std::string py_str_or_empty(const Json& value);
// str.strip() with Python's Unicode whitespace set.
[[nodiscard]] std::string_view py_strip(std::string_view s) noexcept;
// s[:n] in code points.
[[nodiscard]] std::string_view cp_prefix(std::string_view s, std::size_t n) noexcept;
// len(s) in code points.
[[nodiscard]] std::size_t cp_len(std::string_view s) noexcept;
// Python str.lower() restricted to ASCII letters (non-ASCII text never passes the validators that follow).
[[nodiscard]] std::string lower(std::string_view s);
// json.dumps(value, ensure_ascii=False) (default separators) / compact JSON text for HTTP bodies.
[[nodiscard]] std::string dumps(const Json& value);
// A PubError 500 for a database failure (Python would answer 500 Internal Server Error).
[[nodiscard]] PubError db_error(const Error& e);
// db shorthands returning Json rows (dict(row)).
[[nodiscard]] PubResult<std::optional<Json>> one(db::Database& db, std::string_view sql, std::initializer_list<db::Value> params);
[[nodiscard]] PubResult<Json> all(db::Database& db, std::string_view sql, std::span<const db::Value> params);
[[nodiscard]] PubResult<std::int64_t> exec(db::Database& db, std::string_view sql, std::span<const db::Value> params);
[[nodiscard]] PubResult<std::int64_t> exec(db::Database& db, std::string_view sql, std::initializer_list<db::Value> params);
// A JSON scalar as a bound value (null for containers).
[[nodiscard]] db::Value value_of(const Json& v);

// A JSON array from values (Json has no initializer-list array constructor).
[[nodiscard]] inline Json arr(std::initializer_list<Json> items) {
    Json a = Json::array();
    for (const Json& j : items) a.push_back(j);
    return a;
}

}   // namespace astrala::feat_publish::detail
