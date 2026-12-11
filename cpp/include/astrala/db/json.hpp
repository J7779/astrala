// Bridge between database values and astrala::Json (needs the base library). Python reference: astrala/db.py
// (`dict(row)` sent as JSON by the routes; kv_get = json.loads(v) or default; kv_set = json.dumps(value);
// columns like sessions.transcript / tags hold json.dumps text).
#pragma once

#include <span>
#include <string_view>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"
#include "astrala/db/value.hpp"

namespace astrala::db {

class Database;

// What to do with BLOB columns when a row becomes JSON (Python's json.dumps fails on bytes).
enum class BlobPolicy { error, null, omit };

// NULL -> null, INTEGER -> integer, REAL -> number (NaN/inf -> null), TEXT -> string (invalid UTF-8 replaced by
// U+FFFD per bad byte, as Python's errors="replace"), BLOB -> per policy ("type" error by default).
// Duplicate column names: one member, the last value (dict(row)).
[[nodiscard]] Result<Json> to_json(const Row& row, BlobPolicy blobs = BlobPolicy::error);
[[nodiscard]] Result<Json> to_json(std::span<const Row> rows, BlobPolicy blobs = BlobPolicy::error);
[[nodiscard]] Result<Json> to_json(const Value& value, BlobPolicy blobs = BlobPolicy::error);

// A JSON scalar as a bound value: null, bool -> 0/1, integer, real, string. Arrays/objects are a "type" error
// (Python's sqlite3 cannot bind a list or dict either); bind them as text with json_text().
[[nodiscard]] Result<Value> to_value(const Json& scalar);
// A JSON array of scalars as positional parameters.
[[nodiscard]] Result<Params> to_params(const Json& array);
// The JSON text of any value, as a TEXT parameter (json.dumps(..., ensure_ascii=False); compact separators).
[[nodiscard]] Value json_text(const Json& value);

// The decoded JSON of kv[key]; `fallback` when the key is missing or its text is not valid JSON (Python's kv_get).
// Database errors (e.g. no kv table) are returned.
[[nodiscard]] Result<Json> kv_get(Database& db, std::string_view key, Json fallback = Json());
// Stores json.dumps(value) under key (upsert, updated = now).
[[nodiscard]] Status kv_set(Database& db, std::string_view key, const Json& value);

// Replaces each byte that is not part of well-formed UTF-8 by U+FFFD.
[[nodiscard]] std::string repair_utf8(std::string_view bytes);

}   // namespace astrala::db
