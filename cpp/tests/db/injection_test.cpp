// SQL injection attempts through every parameter path and the identifier validator: hostile text must be stored
// and read back as data, and must never change the schema or other rows.
#include "astrala/db/database.hpp"
#include "astrala/db/identifier.hpp"
#include "astrala/db/schema.hpp"
#include "test_util.hpp"

using namespace astrala::db;
using astrala::db::testing::memory_db;

namespace {
const std::vector<std::string>& payloads() {
    static const std::vector<std::string> p{
        "'; DROP TABLE kv; --",
        "\"; DROP TABLE kv; --",
        "x' OR '1'='1",
        "1; DELETE FROM kv",
        "a') ; INSERT INTO kv (k,v) VALUES ('pwn','1'); --",
        "*/ DROP TABLE kv /*",
        "?; ATTACH DATABASE '/tmp/x.db' AS x; --",
        "\\'; DROP TABLE kv; --",
        std::string("nul\0'; DROP TABLE kv; --", 23),
        "\xFF'; DROP TABLE kv; --",
        ":name",
        "$x @y ?1",
        "%' ESCAPE '\\",
        std::string(100000, '\''),
    };
    return p;
}

void check_intact(Database& db, std::size_t expect_rows) {
    auto tables = db.query("SELECT name FROM sqlite_schema WHERE type='table' AND name IN ('kv','sessions')");
    REQUIRE_OK(tables);
    CHECK(tables->size() == 2);
    auto n = db.one("SELECT COUNT(*) n FROM kv");
    REQUIRE_OK(n);
    CHECK(std::cmp_equal((*n)->int_or("n", -1), expect_rows));
    auto attached = db.query("PRAGMA database_list");
    REQUIRE_OK(attached);
    CHECK(attached->size() == 1);
}
}   // namespace

TEST(injection_through_positional_parameters) {
    auto db = memory_db();
    REQUIRE_OK(apply_core_schema(db));
    std::size_t rows = 0;
    for (const auto& p : payloads()) {
        REQUIRE_OK(db.execute("INSERT INTO kv (k, v, updated) VALUES (?, ?, ?)", {Value(p + "#k"), Value(p), Value(1.0)}));
        ++rows;
        auto back = db.one("SELECT v FROM kv WHERE k = ?", {Value(p + "#k")});
        REQUIRE_OK(back);
        REQUIRE(back->has_value());
        CHECK((*back)->text_or("v", "") == p);
        CHECK(db.query("SELECT * FROM kv WHERE k = ?", {Value(p)}).value().empty());
        auto like = db.query("SELECT s.id FROM sessions s WHERE s.text LIKE ? ESCAPE '\\'", {Value("%" + p + "%")});
        REQUIRE_OK(like);
        check_intact(db, rows);
    }
}

TEST(injection_through_named_parameters_kv_and_insert_values) {
    auto db = memory_db();
    REQUIRE_OK(apply_core_schema(db));
    std::size_t rows = 0;
    for (const auto& p : payloads()) {
        REQUIRE_OK(db.execute("INSERT INTO kv (k, v) VALUES (:k, :v)", NamedParams{{":k", Value("n" + p)}, {":v", Value(p)}}));
        REQUIRE_OK(db.kv_set_text("kv" + p, p));
        CHECK(db.kv_get_text("kv" + p).value() == std::optional<std::string>(p));
        REQUIRE_OK(db.insert("kv", {{"k", Value("i" + p)}, {"v", Value(p)}}));
        rows += 3;
        check_intact(db, rows);
    }
    std::vector<Params> many;
    for (const auto& p : payloads()) many.push_back(Params{Value("m" + p), Value(p)});
    REQUIRE_OK(db.executemany("INSERT INTO kv (k, v) VALUES (?, ?)", many));
    check_intact(db, rows + payloads().size());
}

TEST(injection_through_cursor_bind_by_name_and_index) {
    auto db = memory_db();
    REQUIRE_OK(apply_core_schema(db));
    for (const auto& p : payloads()) {
        auto c = db.prepare("SELECT ?1 AS a, :b AS b");
        REQUIRE_OK(c);
        REQUIRE_OK(c->bind(1, Value(p)));
        REQUIRE_OK(c->bind(":b", Value(p)));
        auto r = c->next();
        REQUIRE_OK(r);
        CHECK((*r)->text_or("a", "") == p);
        CHECK((*r)->text_or("b", "") == p);
        // A payload used as a parameter NAME is just an unknown name.
        auto c2 = db.prepare("SELECT :b AS b");
        REQUIRE_OK(c2);
        if (p != ":b") CHECK(!c2->bind(p, Value(1)).has_value());
    }
    check_intact(db, 0);
}

TEST(injection_through_identifiers_is_refused) {
    auto db = memory_db();
    REQUIRE_OK(apply_core_schema(db));
    for (const auto& p : payloads()) {
        CHECK(db.insert(p, {{"k", Value("x")}}).error().code == "invalid");
        CHECK(db.insert("kv", {{p, Value("x")}}).error().code == "invalid");
        CHECK(db.add_column_if_missing("kv", p, "TEXT").error().code == "invalid");
        CHECK(db.add_column_if_missing(p, "x", "TEXT").error().code == "invalid");
        CHECK(db.add_column_if_missing("kv", "x", "TEXT DEFAULT " + p).error().code == "invalid");
        CHECK(!quote_identifier(p).has_value());
        // Table names given as DATA (pragma_table_info(?)) are safe whatever they contain.
        REQUIRE_OK(db.columns(p));
        REQUIRE_OK(db.table_exists(p));
    }
    check_intact(db, 0);
}

TEST(injection_through_script_without_parameters_only) {
    auto db = memory_db();
    CHECK(db.script("SELECT ?").error().code == "invalid");
    CHECK(db.script("SELECT :x").error().code == "invalid");
}

TEST(injection_through_registry_columns_is_refused) {
    SchemaRegistry r;
    CHECK(!r.register_columns("x", {{"kv", "a; DROP TABLE kv", "TEXT"}}).has_value());
    CHECK(!r.register_columns("x", {{"kv", "a", "TEXT); DROP TABLE kv; --"}}).has_value());
    CHECK(!r.register_columns("x", {{"kv;", "a", "TEXT"}}).has_value());
    CHECK(r.register_columns("x", {{"kv", "a", "TEXT"}}).has_value());
}
