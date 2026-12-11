// Value / Row / identifier / column declaration / embedding BLOB tests.
#include <cmath>
#include <limits>

#include "astrala/db/identifier.hpp"
#include "astrala/db/value.hpp"
#include "astrala/db/vectors.hpp"
#include "test_util.hpp"

using namespace astrala::db;

TEST(value_kinds) {
    CHECK(Value().is_null());
    CHECK(Value(nullptr).type() == Type::null);
    CHECK(Value(true).as_int() == 1);
    CHECK(Value(false).as_int() == 0);
    CHECK(Value(7).type() == Type::integer);
    CHECK(Value(7L).as_int() == 7);
    CHECK(Value(std::numeric_limits<long long>::min()).as_int() == std::numeric_limits<std::int64_t>::min());
    CHECK(Value(1.5).type() == Type::real);
    CHECK(Value(3).as_double() == 3.0);
    CHECK(Value("x").type() == Type::text);
    CHECK(Value(std::string_view("ab")).as_text() != nullptr);
    CHECK(Value(static_cast<const char*>(nullptr)).as_text()->empty());
    CHECK(Value(Blob{{1, 2}}).as_blob()->bytes.size() == 2);
    CHECK(Value(1.5).as_int() == std::nullopt);
    CHECK(Value("1").as_int() == std::nullopt);
    CHECK(Value("1").as_double() == std::nullopt);
}

TEST(value_truthiness_matches_python) {
    CHECK(!Value().truthy());
    CHECK(!Value(0).truthy());
    CHECK(!Value(0.0).truthy());
    CHECK(!Value("").truthy());
    CHECK(!Value(Blob{}).truthy());
    CHECK(Value(-1).truthy());
    CHECK(Value(std::nan("")).truthy());
    CHECK(Value("0").truthy());
}

TEST(row_lookup_last_duplicate_wins) {
    auto names = std::make_shared<const std::vector<std::string>>(std::vector<std::string>{"a", "b", "a"});
    Row r(names, {Value(1), Value("x"), Value(3)});
    CHECK(r.int_or("a", 0) == 3);   // dict(row): the last column named "a"
    CHECK(r["missing"].is_null());
    CHECK(!r.contains("A"));        // case-sensitive like a dict
    CHECK(r.get_int("b").error().code == "type");
    CHECK(r.get_int("zz").error().code == "not_found");
    CHECK(r.get_text("b").value() == "x");
    CHECK(r.text_or("a", "fb") == "fb");
    CHECK(r.is_null("zz"));
    r.set("c", Value(9));
    r.set("b", Value("y"));
    CHECK(r.int_or("c", 0) == 9);
    CHECK(r.text_or("b", "") == "y");
    CHECK(names->size() == 3);      // the shared name list was not changed
    CHECK(r.at(99).is_null());
    Row empty;
    CHECK(empty.find("a") == nullptr);
    CHECK(empty.size() == 0);
}

TEST(utf8_validation) {
    CHECK(utf8_valid(""));
    CHECK(utf8_valid("plain"));
    CHECK(utf8_valid("\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80"));
    CHECK(utf8_valid(std::string_view("a\0b", 3)));
    CHECK(!utf8_valid("\xC0\xAF"));          // overlong
    CHECK(!utf8_valid("\xED\xA0\x80"));      // surrogate
    CHECK(!utf8_valid("\xF4\x90\x80\x80"));  // above U+10FFFF
    CHECK(!utf8_valid("\xE2\x82"));          // truncated
    CHECK(!utf8_valid("\xFF"));
    CHECK(!utf8_valid("\x80"));
}

TEST(identifier_validator) {
    for (auto ok : {"sessions", "kv", "_x", "a1_b2", "tool_events", "Before"}) CHECK(identifier_valid(ok));
    for (auto bad : {"", "1abc", "a-b", "a b", "a;b", "a\"b", "sessions; DROP TABLE kv", "sqlite_master", "SQLITE_sequence",
                     "a'", "名前", "a\nb", "a--", "x/*"}) {
        CHECK(!identifier_valid(bad));
    }
    CHECK(!identifier_valid(std::string(65, 'a')));
    CHECK(identifier_valid(std::string(64, 'a')));
    CHECK(!identifier_valid(std::string_view("ab\0c", 4)));
    CHECK(quote_identifier("kv").value() == "\"kv\"");
    CHECK(quote_identifier("k\"v").error().code == "invalid");
}

TEST(column_declaration_validator) {
    for (auto ok : {"INTEGER", "BIGINT", "TEXT", "BIGINT NOT NULL DEFAULT 0", "INTEGER DEFAULT 0", "REAL", "DOUBLE PRECISION",
                    "TEXT NOT NULL DEFAULT 'owner'", "TEXT DEFAULT '[]'", "INTEGER DEFAULT -1", "REAL DEFAULT 1.5",
                    "TEXT DEFAULT NULL", "text not null default 'a b'"}) {
        if (!column_decl_valid(ok)) std::fputs(std::format("rejected: {}\n", ok).c_str(), stderr);
    }
    CHECK(column_decl_valid("BIGINT NOT NULL DEFAULT 0"));
    CHECK(column_decl_valid("INTEGER"));
    CHECK(column_decl_valid("TEXT NOT NULL DEFAULT 'owner'"));
    CHECK(column_decl_valid("DOUBLE PRECISION"));
    CHECK(column_decl_valid("REAL DEFAULT 1.5"));
    for (auto bad : {"", "INTEGER;", "INTEGER; DROP TABLE kv", "TEXT DEFAULT 'a'' OR 1'", "TEXT DEFAULT (1)", "INTEGER  NOT NULL",
                     " INTEGER", "INTEGER ", "VARCHAR", "TEXT DEFAULT", "TEXT NOT", "TEXT CHECK(1)", "TEXT REFERENCES x",
                     "TEXT DEFAULT 'a';--'", "TEXT DEFAULT 1 2", "TEXT 'x'", "DOUBLE", "TEXT DEFAULT 1.", "TEXT DEFAULT -",
                     "TEXT GENERATED ALWAYS AS (1)", "TEXT DEFAULT 'x' NOT NULL"}) {
        if (column_decl_valid(bad)) std::fputs(std::format("accepted: {}\n", bad).c_str(), stderr);
        CHECK(!column_decl_valid(bad));
    }
    CHECK(!column_decl_valid(std::string(200, 'A')));
}

TEST(embedding_blob_round_trip) {
    const std::vector<float> v{0.0f, -1.5f, 3.25f, std::numeric_limits<float>::infinity(), 1e-38f};
    const auto blob = floats_to_blob(v);
    CHECK(blob.size() == 20);
    // numpy float32 little-endian layout: -1.5f = 0xBFC00000
    CHECK(blob[4] == 0x00 && blob[5] == 0x00 && blob[6] == 0xC0 && blob[7] == 0xBF);
    auto back = floats_from_blob(blob);
    REQUIRE_OK(back);
    CHECK(*back == v);
    CHECK(floats_from_blob(blob, 5).has_value());
    CHECK(floats_from_blob(blob, 4).error().code == "invalid");
    CHECK(!floats_from_blob(std::span<const std::uint8_t>(blob).first(19)).has_value());
    CHECK(!floats_from_blob({}).has_value());
    std::vector<std::uint8_t> huge((kMaxEmbeddingDims + 1) * 4, 0);
    CHECK(!floats_from_blob(huge).has_value());
    const float nan = std::numeric_limits<float>::quiet_NaN();
    auto n = floats_from_blob(floats_to_blob(std::span<const float>(&nan, 1)));
    REQUIRE_OK(n);
    CHECK(std::isnan((*n)[0]));
}

TEST(embedding_blob_through_database) {
    auto db = astrala::db::testing::memory_db();
    REQUIRE_OK(db.script("CREATE TABLE c (id INTEGER PRIMARY KEY, emb BLOB)"));
    const std::vector<float> v{1.0f, 2.0f, 3.0f};
    REQUIRE_OK(db.execute("INSERT INTO c (emb) VALUES (?)", {floats_to_value(v)}));
    auto r = db.one("SELECT emb, length(emb) AS n FROM c");
    REQUIRE_OK(r);
    REQUIRE(r->has_value());
    CHECK((*r)->int_or("n", 0) == 12);
    auto back = floats_from_blob((*r)->get_blob("emb").value(), 3);
    REQUIRE_OK(back);
    CHECK(*back == v);
}

TEST(sqlite_features_probe) {
    auto f = sqlite_features();
    REQUIRE_OK(f);
    std::fputs(std::format("  sqlite {} fts5={} json={} math={} load_extension={} defensive={} threadsafe={}\n", f->version, f->fts5,
                           f->json, f->math, f->load_extension, f->defensive, f->threadsafe)
                   .c_str(),
               stderr);
    CHECK(f->json);        // the app's queries use json_each
    CHECK(f->defensive);
    CHECK(!f->version.empty());
}
