// Embedding BLOBs and SQLite feature probe. Python reference: astrala/knowledge.py (`np.asarray(v, np.float32).tobytes()`,
// `np.frombuffer(..., dtype=np.float32)`; ranking by a hand-written BM25, no FTS5 table).
#include "astrala/db/vectors.hpp"

#include <bit>
#include <cstring>

#include "astrala/db/database.hpp"

namespace astrala::db {

static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559, "float must be IEEE-754 binary32");

std::vector<std::uint8_t> floats_to_blob(std::span<const float> v) {
    std::vector<std::uint8_t> out;
    out.reserve(v.size() * 4);
    for (float f : v) {
        const auto bits = std::bit_cast<std::uint32_t>(f);
        out.push_back(static_cast<std::uint8_t>(bits & 0xFFu));
        out.push_back(static_cast<std::uint8_t>((bits >> 8) & 0xFFu));
        out.push_back(static_cast<std::uint8_t>((bits >> 16) & 0xFFu));
        out.push_back(static_cast<std::uint8_t>((bits >> 24) & 0xFFu));
    }
    return out;
}

Value floats_to_value(std::span<const float> v) { return Value(Blob{floats_to_blob(v)}); }

Result<std::vector<float>> floats_from_blob(std::span<const std::uint8_t> bytes, std::size_t expected_dims) {
    if (bytes.empty()) return fail("invalid", "empty embedding", 500);
    if (bytes.size() % 4 != 0) return fail("invalid", "embedding size is not a multiple of 4 bytes", 500);
    const std::size_t dims = bytes.size() / 4;
    if (dims > kMaxEmbeddingDims) return fail("invalid", "embedding has too many dimensions", 500);
    if (expected_dims != 0 && dims != expected_dims) return fail("invalid", "embedding dimension mismatch", 500);
    std::vector<float> out;
    out.reserve(dims);
    for (std::size_t i = 0; i < dims; ++i) {
        const auto q = bytes.subspan(i * 4, 4);
        const std::uint32_t bits = std::uint32_t{q[0]} | (std::uint32_t{q[1]} << 8) | (std::uint32_t{q[2]} << 16) |
                                   (std::uint32_t{q[3]} << 24);
        out.push_back(std::bit_cast<float>(bits));
    }
    return out;
}

Result<SqliteFeatures> sqlite_features() {
    SqliteFeatures f;
    f.version = sqlite3_libversion();
    f.threadsafe = sqlite3_threadsafe();
    for (int i = 0;; ++i) {
        const char* o = sqlite3_compileoption_get(i);
        if (o == nullptr) break;
        f.compile_options.emplace_back(o);
    }
    f.load_extension = sqlite3_compileoption_used("OMIT_LOAD_EXTENSION") == 0;
    f.math = sqlite3_compileoption_used("ENABLE_MATH_FUNCTIONS") != 0;
    auto db = Database::open(":memory:", OpenOptions{.app_pragmas = false});
    if (!db) return std::unexpected(db.error());
    {
        auto lock = db->hold();
        int on = 0;
        f.defensive = sqlite3_db_config(db->handle(), SQLITE_DBCONFIG_DEFENSIVE, -1, &on) == SQLITE_OK && on == 1;
    }
    f.fts5 = db->script("CREATE VIRTUAL TABLE temp.astrala_probe USING fts5(x); DROP TABLE temp.astrala_probe;").has_value();
    auto j = db->one("SELECT json_extract('{\"a\":[1,2]}', '$.a[1]') AS v, (SELECT count(*) FROM json_each('[1,2,3]')) AS n");
    f.json = j && *j && (*j)->int_or("v", 0) == 2 && (*j)->int_or("n", 0) == 3;
    if (f.math) {
        auto m = db->one("SELECT sqrt(16.0) AS v");
        f.math = m && *m && (*m)->double_or("v", 0) == 4.0;
    }
    return f;
}

}   // namespace astrala::db
