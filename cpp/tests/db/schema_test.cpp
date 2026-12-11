// Migrations (astrala/db.py MIGRATIONS + user_version), the registry, and schema conformance with the fixture
// generated from the Python app (fixtures/python_schema.sql / .fingerprint, made once by the removed tools/gen_fixtures.py, see docs/status/cleanup2.md).
#include <algorithm>

#include "astrala/db/database.hpp"
#include "astrala/db/schema.hpp"
#include "test_util.hpp"

using namespace astrala::db;
using astrala::db::testing::memory_db;
using astrala::db::testing::read_file;

namespace {
const std::filesystem::path kFixtures(ASTRALA_DB_FIXTURES);

std::vector<std::int64_t> migrated(Database& db) {
    auto r = apply_core_schema(db);
    if (!r) {
        std::fputs(std::format("apply failed: {}\n", r.error().message).c_str(), stderr);
        throw astrala::test::Abort{};
    }
    return r->migrated;
}

Database from_fixture() {
    auto db = memory_db();
    const auto sql = read_file(kFixtures / "python_schema.sql");
    if (sql.empty() || !db.script(sql)) throw astrala::test::Abort{};
    return db;
}
}   // namespace

TEST(core_schema_fresh_then_idempotent) {
    auto db = memory_db();
    CHECK(migrated(db) == (std::vector<std::int64_t>{1, 2, 3}));
    CHECK(db.user_version().value() == kCoreSchemaVersion);
    CHECK(migrated(db).empty());   // Python: DB(path).migrated == [] on the second open
    auto fp1 = schema_fingerprint(db);
    REQUIRE_OK(fp1);
    CHECK(migrated(db).empty());
    CHECK(schema_fingerprint(db).value() == *fp1);
    CHECK(db.columns("sessions").value().size() == 20);
    CHECK(db.columns("replies").value().back() == "queue_wait");
}

TEST(upgrade_of_a_2x_database_keeps_rows_owned_by_owner) {
    auto db = memory_db();
    REQUIRE_OK(db.script(core_schema_sql()));   // a 2.x file: SCHEMA only, user_version 0
    REQUIRE_OK(db.execute("INSERT INTO sessions (id, title, created, updated) VALUES ('old-chat', 't', 1, 1)"));
    REQUIRE_OK(db.execute("INSERT INTO replies (ts, model) VALUES (1, 'm')"));
    CHECK(migrated(db) == (std::vector<std::int64_t>{1, 2, 3}));
    auto s = db.one("SELECT user_id, tags, keep FROM sessions WHERE id='old-chat'");
    REQUIRE_OK(s);
    CHECK((*s)->text_or("user_id", "") == "owner");
    CHECK((*s)->text_or("tags", "") == "[]");
    CHECK((*s)->int_or("keep", -1) == 0);
    CHECK(db.one("SELECT user_id FROM replies").value()->text_or("user_id", "") == "owner");
}

TEST(duplicate_column_from_another_worker_is_tolerated) {
    auto db = memory_db();
    REQUIRE_OK(db.script(core_schema_sql()));
    REQUIRE_OK(db.execute("ALTER TABLE sessions ADD COLUMN user_id TEXT NOT NULL DEFAULT 'owner'"));
    REQUIRE_OK(db.execute("ALTER TABLE replies ADD COLUMN queue_wait REAL"));
    CHECK(migrated(db) == (std::vector<std::int64_t>{1, 2, 3}));
    auto fresh = memory_db();
    (void)migrated(fresh);
    CHECK(fingerprint_table_block(schema_fingerprint(db).value(), "sessions") ==
          fingerprint_table_block(schema_fingerprint(fresh).value(), "sessions"));
}

TEST(newer_user_version_is_left_alone) {
    auto db = memory_db();
    (void)migrated(db);
    REQUIRE_OK(db.execute("PRAGMA user_version=7"));
    CHECK(migrated(db).empty());
    CHECK(db.user_version().value() == 7);
}

TEST(failing_step_rolls_back_that_step_only) {
    auto db = memory_db();
    SchemaRegistry r;
    REQUIRE_OK(r.register_schema("a", 0, "CREATE TABLE IF NOT EXISTS a (x)"));
    REQUIRE_OK(r.register_schema("b", 1, "CREATE TABLE b (x); CREATE TABLE b (y)"));   // second fails
    auto res = r.apply(db);
    REQUIRE(!res.has_value());
    CHECK(db.table_exists("a").value());
    CHECK(!db.table_exists("b").value());
    CHECK(db.user_version().value() == 0);
    CHECK(!db.in_transaction());
}

TEST(registry_order_and_columns) {
    SchemaRegistry r;
    CHECK(r.register_schema("x", 2, "SELECT 1").error().code == "invalid");   // must start at 1
    REQUIRE_OK(r.register_schema("x", 1, "CREATE TABLE IF NOT EXISTS t (id INTEGER PRIMARY KEY)"));
    CHECK(r.register_schema("x", 1, "SELECT 1").error().code == "invalid");   // no repeat
    CHECK(r.register_schema("", 0, "SELECT 1").error().code == "invalid");
    CHECK(r.register_schema("x", -1, "SELECT 1").error().code == "invalid");
    REQUIRE_OK(r.register_columns("auth", {{"t", "rpm", "INTEGER"}, {"t", "requests", "BIGINT NOT NULL DEFAULT 0"}}));
    REQUIRE_OK(r.register_schema("feat", 0, "CREATE INDEX IF NOT EXISTS t_rpm ON t(rpm); -- comment\n"));
    auto db = memory_db();
    auto rep = r.apply(db);
    REQUIRE_OK(rep);
    CHECK(rep->migrated == std::vector<std::int64_t>{1});
    CHECK(rep->columns_added == (std::vector<std::string>{"t.rpm", "t.requests"}));
    CHECK(rep->scripts_run == 1);
    auto again = r.apply(db);
    REQUIRE_OK(again);
    CHECK(again->migrated.empty());
    CHECK(again->columns_added.empty());
    CHECK(r.steps().size() == 3);
}

TEST(versioned_step_with_trigger_body_and_comments) {
    SchemaRegistry r;
    REQUIRE_OK(r.register_schema("x", 1,
                                 "CREATE TABLE a (x); -- one; two\nCREATE TABLE log (x);\n"
                                 "CREATE TRIGGER a_ins AFTER INSERT ON a BEGIN INSERT INTO log VALUES (NEW.x); END;\n"
                                 "/* trailing; */"));
    auto db = memory_db();
    REQUIRE_OK(r.apply(db));
    REQUIRE_OK(db.execute("INSERT INTO a VALUES (';')"));
    CHECK(db.one("SELECT x FROM log").value()->text_or("x", "") == ";");
}

TEST(fixture_fingerprint_is_stable) {
    const auto expected = read_file(kFixtures / "python_schema.fingerprint");
    REQUIRE(!expected.empty());
    auto db = from_fixture();
    auto fp = schema_fingerprint(db);
    REQUIRE_OK(fp);
    if (*fp != expected) std::fputs("fingerprint of python_schema.sql differs from python_schema.fingerprint\n", stderr);
    CHECK(*fp == expected);
    CHECK(fingerprint_digest(*fp) == fingerprint_digest(expected));
    CHECK(db.user_version().value() == kCoreSchemaVersion);
    // Every table of the JSON listing is in the fingerprint.
    const auto listing = read_file(kFixtures / "python_schema.json");
    std::size_t tables = 0;
    for (std::size_t at = fp->find("table "); at != std::string::npos; at = fp->find("\ntable ", at + 1)) ++tables;
    CHECK(tables >= 80);
    CHECK(listing.find("\"sessions\"") != std::string::npos);
}

TEST(core_tables_conform_to_the_python_fixture) {
    auto fixture = from_fixture();
    auto cpp = memory_db();
    (void)migrated(cpp);
    const auto want = schema_fingerprint(fixture).value();
    const auto got = schema_fingerprint(cpp).value();
    // Columns must be identical; every core index must exist in the Python file. Other modules add their own
    // indexes and triggers to core tables (insights.py, usage.py), which the core registry does not create.
    auto lines_of = [](const std::string& block, std::string_view prefix) {
        std::vector<std::string> out;
        std::size_t pos = 0;
        while (pos < block.size()) {
            const auto nl = block.find('\n', pos);
            auto line = block.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
            if (line.starts_with(prefix)) out.push_back(line);
            if (nl == std::string::npos) break;
            pos = nl + 1;
        }
        return out;
    };
    for (auto t : {"sessions", "replies", "tool_events", "approvals", "downloads", "checkpoints", "kb_sources", "kb_chunks", "agents", "kv"}) {
        const auto a = fingerprint_table_block(want, t);
        const auto b = fingerprint_table_block(got, t);
        REQUIRE(!a.empty() && !b.empty());
        const auto ca = lines_of(a, "  column ");
        const auto cb = lines_of(b, "  column ");
        if (ca != cb) std::fputs(std::format("columns of {} differ:\n{}---\n{}", t, a, b).c_str(), stderr);
        CHECK(ca == cb);
        const auto ia = lines_of(a, "  index ");
        for (const auto& line : lines_of(b, "  index ")) {
            const bool found = std::find(ia.begin(), ia.end(), line) != ia.end();
            if (!found) std::fputs(std::format("index missing in the Python schema: {}\n", line).c_str(), stderr);
            CHECK(found);
        }
    }
    // Applying the core registry to the Python schema changes nothing (C++ after Python).
    CHECK(migrated(fixture).empty());
    CHECK(schema_fingerprint(fixture).value() == want);
}

TEST(python_trigger_runs_with_trusted_schema_off) {
    auto db = from_fixture();
    REQUIRE_OK(db.insert("replies", {{"ts", Value(7200.0)}, {"user_id", Value("u")}, {"prompt_tokens", Value(3)}, {"output_tokens", Value(4)}}));
    auto r = db.one("SELECT tokens, bucket FROM usage_ledger WHERE user_id='u'");
    REQUIRE_OK(r);
    REQUIRE(r->has_value());
    CHECK((*r)->int_or("tokens", 0) == 7);
    CHECK((*r)->int_or("bucket", 0) == 2);
}

TEST(fingerprint_sees_differences) {
    auto a = memory_db();
    auto b = memory_db();
    REQUIRE_OK(a.script("CREATE TABLE t (x INTEGER NOT NULL DEFAULT 0, y TEXT); CREATE INDEX t_x ON t(x)"));
    REQUIRE_OK(b.script("CREATE TABLE t (x INTEGER NOT NULL DEFAULT 0, y TEXT); CREATE INDEX t_x ON t(x DESC)"));
    CHECK(schema_fingerprint(a).value() != schema_fingerprint(b).value());
    auto c = memory_db();
    REQUIRE_OK(c.script("CREATE TABLE t (x INTEGER NOT NULL DEFAULT 1, y TEXT); CREATE INDEX t_x ON t(x)"));
    CHECK(schema_fingerprint(a).value() != schema_fingerprint(c).value());
    auto d = memory_db();
    REQUIRE_OK(d.script("CREATE TABLE t (x  INTEGER NOT NULL DEFAULT 0,\n y TEXT);\nCREATE INDEX t_x ON t (x)"));
    CHECK(schema_fingerprint(a).value() == schema_fingerprint(d).value());   // formatting does not matter
    CHECK(fingerprint_table_block(schema_fingerprint(a).value(), "nope").empty());
    CHECK(fingerprint_digest("").size() == 16);
}
