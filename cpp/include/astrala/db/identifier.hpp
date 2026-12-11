// Dynamic SQL identifiers (table / column names) and column declarations. The few places the Python app builds SQL
// text from names (DB.insert, DB.clear over HISTORY_TABLES, dataops' per-table loops, auth ADDED_COLUMNS) go through
// these validators; values are always bound parameters.
#pragma once

#include <cstddef>
#include <string>
#include <string_view>

#include "astrala/base/result.hpp"

namespace astrala::db {

inline constexpr std::size_t kMaxIdentifierBytes = 64;
inline constexpr std::size_t kMaxColumnDeclBytes = 128;

// True for [A-Za-z_][A-Za-z0-9_]* of at most kMaxIdentifierBytes bytes that does not start with "sqlite_"
// (any case; SQLite's internal tables are never named dynamically).
[[nodiscard]] bool identifier_valid(std::string_view name) noexcept;

// The identifier in double quotes, ready to place in SQL, or "invalid" if identifier_valid() is false.
[[nodiscard]] Result<std::string> quote_identifier(std::string_view name);

// True for a column declaration of the form used by the Python app's ALTER TABLE ... ADD COLUMN steps:
//   TYPE [NOT NULL] [DEFAULT literal]   with TYPE one of INTEGER, BIGINT, TEXT, REAL, BLOB, DOUBLE PRECISION, NUMERIC
// and literal an optional '-' then digits [. digits], NULL, or a single-quoted string of [A-Za-z0-9 _.:/,{}[]-]
// (no quote inside). Keywords are case-insensitive, separated by single spaces. At most kMaxColumnDeclBytes.
[[nodiscard]] bool column_decl_valid(std::string_view decl) noexcept;

}   // namespace astrala::db
