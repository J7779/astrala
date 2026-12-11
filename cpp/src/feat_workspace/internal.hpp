// Private helpers of feat_workspace (not a public interface).
#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"
#include "astrala/base/text.hpp"
#include "astrala/db/value.hpp"
#include "astrala/textlib/regex.hpp"

namespace astrala::db {
class Database;
}

namespace astrala::feat_workspace {
using namespace ::astrala::text;   // to_lower_ascii, join, split, parse_int, repair_utf8, ...
}

namespace astrala::feat_workspace::detail {

// A compiled constant pattern (cached for the life of the process; thread-safe). Python `re` semantics.
[[nodiscard]] const textlib::Regex& rx(std::string_view pattern, unsigned flags = 0);
// re.match(pattern, text) / re.search(pattern, text) as booleans; an engine error (step budget) counts as no match.
[[nodiscard]] bool re_match(std::string_view pattern, std::string_view text, unsigned flags = 0);
[[nodiscard]] bool re_search(std::string_view pattern, std::string_view text, unsigned flags = 0);

// Python str(v) for the JSON values a parsed front matter or a body can hold (str, bool, int, float, list, None).
[[nodiscard]] std::string py_str(const Json& v);
// repr(str) (quote choice as CPython).
[[nodiscard]] std::string py_repr(std::string_view s);
// str.strip() (ASCII and the common Unicode spaces).
[[nodiscard]] std::string_view py_strip(std::string_view s) noexcept;
[[nodiscard]] std::string_view py_rstrip(std::string_view s) noexcept;
[[nodiscard]] std::string_view py_lstrip(std::string_view s) noexcept;
// Python truthiness of a value from a JSON body (`v or default`).
[[nodiscard]] inline bool truthy(const Json& v) noexcept { return v.truthy(); }
// bytes.decode("utf-8", "replace").
[[nodiscard]] std::string decode_replace(std::string_view bytes);
[[nodiscard]] Error invalid(std::string message);

// Rows as JSON objects (db::to_json) with errors passed on.
[[nodiscard]] Result<Json> rows_json(db::Database& db, std::string_view sql, std::vector<db::Value> params);
[[nodiscard]] Result<Json> row_json(db::Database& db, std::string_view sql, std::vector<db::Value> params);   // null when none
[[nodiscard]] Result<std::int64_t> count(db::Database& db, std::string_view sql, std::vector<db::Value> params);

// kv in Python's byte format (json.dumps(value, ensure_ascii=False)).
[[nodiscard]] Json kv_get(db::Database& db, std::string_view key);
[[nodiscard]] Status kv_set(db::Database& db, std::string_view key, const Json& value);
[[nodiscard]] double now() noexcept;

// Reads a small text file (decoded with replacement); nullopt when unreadable or larger than `max_bytes`.
[[nodiscard]] std::optional<std::string> read_small(const std::filesystem::path& p, std::size_t max_bytes);

}   // namespace astrala::feat_workspace::detail
