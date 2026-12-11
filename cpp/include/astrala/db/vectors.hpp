// What the knowledge port needs from this layer. astrala/knowledge.py stores one embedding per chunk in
// kb_chunks.emb as raw float32 bytes (numpy `np.asarray(v, dtype=np.float32).tobytes()`, little-endian on Apple
// silicon) and ranks with a hand-written BM25 in Python (no FTS5 table exists in the schema). These helpers convert
// between that BLOB layout and floats, and report which SQLite features the system library offers.
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "astrala/base/result.hpp"
#include "astrala/db/value.hpp"

namespace astrala::db {

class Database;

inline constexpr std::size_t kMaxEmbeddingDims = 65536;   // largest vector accepted from a BLOB

// The float32 little-endian bytes of `v` (the numpy tobytes() layout). NaN/inf are stored as they are.
[[nodiscard]] std::vector<std::uint8_t> floats_to_blob(std::span<const float> v);
[[nodiscard]] Value floats_to_value(std::span<const float> v);

// Decodes a float32 little-endian BLOB. Errors ("invalid"): size not a multiple of 4, empty, more than
// kMaxEmbeddingDims values, or (when expected_dims != 0) a different dimension.
[[nodiscard]] Result<std::vector<float>> floats_from_blob(std::span<const std::uint8_t> bytes, std::size_t expected_dims = 0);

// What the linked SQLite library offers (checked at run time, not assumed).
struct SqliteFeatures {
    std::string version;            // sqlite3_libversion()
    bool fts5 = false;              // a temporary fts5 table can be created
    bool json = false;              // json(), json_each() work (the app's queries need them)
    bool math = false;              // ENABLE_MATH_FUNCTIONS
    bool load_extension = false;    // true only if extension loading is compiled in (it is disabled per connection)
    bool defensive = false;         // SQLITE_DBCONFIG_DEFENSIVE accepted
    int threadsafe = 0;             // sqlite3_threadsafe()
    std::vector<std::string> compile_options;
};
// Probes a private in-memory connection.
[[nodiscard]] Result<SqliteFeatures> sqlite_features();

}   // namespace astrala::db
