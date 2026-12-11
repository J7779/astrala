// Schema of astrala.db and how it is migrated (port of astrala/db.py SCHEMA + MIGRATIONS and of the way
// astrala/features/__init__.py, astrala/auth/schema.py and the feature modules create their tables).
//
// How the Python app records what it applied, reproduced here so that C++ and Python can open each other's files:
//   1. idempotent scripts (`CREATE TABLE/INDEX/TRIGGER IF NOT EXISTS`) run at EVERY start: db.py SCHEMA, every
//      feature's SCHEMA, auth STATEMENTS. Nothing is recorded; idempotence is the record.
//   2. numbered steps (db.py MIGRATIONS) recorded in PRAGMA user_version (one counter for the whole file). Step n
//      runs when user_version < n, in one BEGIN IMMEDIATE transaction, tolerating "duplicate column" errors (another
//      worker got there first), and sets user_version = n before COMMIT.
//   3. columns added when missing (auth ADDED_COLUMNS, vault/triggers/videogen): checked with table_info.
// user_version is shared: a new numbered step must be added to BOTH apps with the same number while both exist.
#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/result.hpp"

namespace astrala::db {

class Database;

inline constexpr std::int64_t kCoreSchemaVersion = 3;   // len(MIGRATIONS) in astrala/db.py

// astrala/db.py SCHEMA, verbatim.
[[nodiscard]] std::string_view core_schema_sql() noexcept;
// astrala/db.py MIGRATIONS, verbatim: step n (1-based) is element n-1.
[[nodiscard]] std::span<const std::span<const std::string_view>> core_migrations() noexcept;
// astrala/db.py HISTORY_TABLES.
[[nodiscard]] std::span<const std::string_view> history_tables() noexcept;

struct ColumnAddition {
    std::string table;
    std::string column;
    std::string decl;     // must pass column_decl_valid()
};

struct ApplyReport {
    std::vector<std::int64_t> migrated;      // numbered steps applied now (Python: DB.migrated)
    std::int64_t user_version = 0;           // after applying
    std::size_t scripts_run = 0;
    std::vector<std::string> columns_added;  // "table.column"
};

// Ordered list of schema steps, applied in registration order.
class SchemaRegistry {
public:
    // version 0: an idempotent script run at every start (each in its own transaction).
    // version n >= 1: numbered step recorded in user_version; numbers must be registered as 1, 2, 3, ... with no
    //                 gap or repeat ("invalid" otherwise). The SQL may hold several statements.
    [[nodiscard]] Status register_schema(std::string owner, std::int64_t version, std::string sql);
    // Columns added when missing, after the steps registered before this call.
    [[nodiscard]] Status register_columns(std::string owner, std::vector<ColumnAddition> columns);

    // Applies every step in order. A failing step is rolled back and its error returned (steps before it stay).
    [[nodiscard]] Result<ApplyReport> apply(Database& db) const;

    struct Step {
        std::string owner;
        std::int64_t version = 0;   // 0 = script; -1 = column additions
        std::string sql;
        std::vector<ColumnAddition> columns;
    };
    [[nodiscard]] std::span<const Step> steps() const noexcept { return steps_; }

private:
    std::vector<Step> steps_;
    std::int64_t last_version_ = 0;
};

// The steps of astrala/db.py (owner "db"): SCHEMA as a script, then MIGRATIONS 1..3.
[[nodiscard]] SchemaRegistry core_registry();
// Opens nothing: applies core_registry() to `db` (what DB.__init__ does after opening). Returns DB.migrated.
[[nodiscard]] Result<ApplyReport> apply_core_schema(Database& db);

// Canonical text describing the schema: for every user table (sorted) its columns (pragma_table_xinfo: name,
// declared type, NOT NULL, default, primary-key position, hidden), its indexes (name, unique, origin, partial,
// key columns with collation and order) and triggers and views (whitespace-normalised SQL). sqlite_* objects are
// left out. Two databases with equal fingerprints have the same tables, columns, indexes and triggers.
[[nodiscard]] Result<std::string> schema_fingerprint(Database& db);
// The block of one table (from "table <name>" up to the next table), "" if absent. For conformance checks of a
// subset of the schema.
[[nodiscard]] std::string fingerprint_table_block(std::string_view fingerprint, std::string_view table);
// 64-bit FNV-1a of the text as 16 hex digits (a short handle for logs; compare the full text in tests).
[[nodiscard]] std::string fingerprint_digest(std::string_view fingerprint);

}   // namespace astrala::db
