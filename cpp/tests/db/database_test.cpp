// Database operations (the svc.db API of astrala/db.py), type round trips, transactions, cursors, statement cache.
#if ASTRALA_WINDOWS
#include "db/win_acl.hpp"
#else
#include <sys/stat.h>
#endif

#include <cmath>
#include <limits>

#include "astrala/db/database.hpp"
#include "astrala/db/schema.hpp"
#include "test_util.hpp"

using namespace astrala::db;
using astrala::db::testing::memory_db;
using astrala::db::testing::open_db;
using astrala::db::testing::scratch;

namespace {
Database with_table() {
    auto db = memory_db();
    if (!db.script("CREATE TABLE t (id INTEGER PRIMARY KEY AUTOINCREMENT, i INTEGER, r REAL, s TEXT, b BLOB, u TEXT UNIQUE)")) {
        throw astrala::test::Abort{};
    }
    return db;
}

std::string pragma_text(Database& db, std::string_view sql) {
    auto r = db.one(sql);
    if (!r || !*r) return "?";
    const Value& v = (*r)->at(0);
    if (auto i = v.as_int()) return std::to_string(*i);
    if (const auto* s = v.as_text()) return *s;
    return "?";
}
}   // namespace

TEST(open_applies_python_pragmas_and_private_mode) {
    const auto dir = scratch("pragmas");
    const auto path = dir / "sub" / "astrala.db";   // parent folders are created, as Python does
    auto db = open_db(path);
    CHECK(pragma_text(db, "PRAGMA journal_mode") == "wal");
    CHECK(pragma_text(db, "PRAGMA synchronous") == "1");
    CHECK(pragma_text(db, "PRAGMA busy_timeout") == "5000");
    CHECK(pragma_text(db, "PRAGMA cache_size") == "-16000");
    CHECK(pragma_text(db, "PRAGMA temp_store") == "2");
    CHECK(pragma_text(db, "PRAGMA mmap_size") == "134217728");
    CHECK(pragma_text(db, "PRAGMA foreign_keys") == "1");
    CHECK(pragma_text(db, "PRAGMA trusted_schema") == "0");
    CHECK(pragma_text(db, "PRAGMA recursive_triggers") == "0");
    REQUIRE_OK(db.script("CREATE TABLE x (a)"));
    CHECK(pragma_text(db, "PRAGMA auto_vacuum") == "0");   // what a Python-created file has
#if ASTRALA_WINDOWS
    // Windows: the new file gets the owner-only DACL. SQLite creates -wal / -shm with the folder's inheritable DACL
    // (not the database file's), so they are private when the folder is (the app's data folder is created private):
    // checked with a database in a folder made private here.
    CHECK(astrala::test::win::owner_only(path));
    {
        const auto priv = dir / "private";
        std::filesystem::create_directories(priv);
        REQUIRE(astrala::test::win::set_dacl(priv, L"D:P(A;OICI;FA;;;{me})(A;OICI;FA;;;SY)"));
        auto pdb = open_db(priv / "p.db");
        REQUIRE_OK(pdb.script("CREATE TABLE x (a)"));
        CHECK(astrala::test::win::owner_only(priv / "p.db"));
        CHECK(std::filesystem::exists(priv / "p.db-wal"));
        if (astrala::test::win::under_wine())   // Wine does not apply inherited (OICI) entries to new files
            std::fputs("  SKIPPED (Wine does not apply inherited ACLs): -wal inherits the private folder's DACL\n", stderr);
        else
            CHECK(astrala::test::win::owner_only(priv / "p.db-wal", true));
    }
#else
    struct stat st{};
    REQUIRE(::stat(path.c_str(), &st) == 0);
    CHECK((st.st_mode & 0777) == 0600);
    // The WAL and shared-memory files take the database file's mode.
    REQUIRE(::stat((path.string() + "-wal").c_str(), &st) == 0);
    CHECK((st.st_mode & 0077) == 0);
#endif
    {
        auto lock = db.hold();
        int on = -1;
        sqlite3_db_config(db.handle(), SQLITE_DBCONFIG_DEFENSIVE, -1, &on);
        CHECK(on == 1);
        sqlite3_db_config(db.handle(), SQLITE_DBCONFIG_TRUSTED_SCHEMA, -1, &on);
        CHECK(on == 0);
    }
    // Defensive mode: the schema cannot be written directly.
    CHECK(!db.execute("PRAGMA writable_schema=ON; ").has_value() || pragma_text(db, "PRAGMA writable_schema") == "0");
    // Extension loading is unavailable.
    CHECK(!db.query("SELECT load_extension('/nonexistent')").has_value());
}

TEST(open_existing_file_keeps_its_mode_and_read_only_refuses_writes) {
    const auto dir = scratch("mode");
    const auto path = dir / "a.db";
    { auto db = open_db(path); REQUIRE_OK(db.script("CREATE TABLE k (a)")); }
#if ASTRALA_WINDOWS
    // Windows: a DACL that also lets everyone read (the 0640 of the POSIX test) is left as it is.
    REQUIRE(astrala::test::win::set_dacl(path, L"D:P(A;;FA;;;{me})(A;;FA;;;SY)(A;;FR;;;WD)"));
    { auto db = open_db(path); }
    CHECK(!astrala::test::win::owner_only(path));   // an existing file is never re-moded
#else
    ::chmod(path.c_str(), 0640);
    { auto db = open_db(path); }
    struct stat st{};
    REQUIRE(::stat(path.c_str(), &st) == 0);
    CHECK((st.st_mode & 0777) == 0640);   // an existing file is never re-moded
#endif
    auto ro = open_db(path, OpenOptions{.read_only = true});
    CHECK(ro.read_only());
    auto w = ro.execute("INSERT INTO k VALUES (1)");
    REQUIRE(!w.has_value());
    CHECK(w.error().code == "readonly");
    CHECK(ro.query("SELECT * FROM k").has_value());
    auto missing = Database::open(dir / "nope.db", OpenOptions{.create = false});
    REQUIRE(!missing.has_value());
    CHECK(missing.error().code == "io");
    CHECK(missing.error().message.find(dir.string()) == std::string::npos);   // no path in the message
}

TEST(execute_rowcount_and_lastrowid_like_python) {
    auto db = with_table();
    auto r = db.execute("INSERT INTO t (i) VALUES (?)", {1});
    REQUIRE_OK(r);
    CHECK(r->rowcount == 1);
    CHECK(r->lastrowid == 1);
    REQUIRE_OK(db.execute("INSERT INTO t (i) VALUES (?)", {2}));
    auto u = db.execute("UPDATE t SET i=i+1");
    REQUIRE_OK(u);
    CHECK(u->rowcount == 2);
    auto s = db.execute("SELECT * FROM t");
    REQUIRE_OK(s);
    CHECK(s->rowcount == -1);   // not DML
    CHECK(s->lastrowid == 2);   // the connection's last insert rowid
    auto d = db.execute("  /* c */ -- x\n delete FROM t WHERE i=?", {3});
    REQUIRE_OK(d);
    CHECK(d->rowcount == 1);
    auto ddl = db.execute("CREATE TABLE z (a)");
    REQUIRE_OK(ddl);
    CHECK(ddl->rowcount == -1);
    auto rep = db.execute("REPLACE INTO t (id, i) VALUES (1, 5)");
    REQUIRE_OK(rep);
    CHECK(rep->rowcount == 1);
}

TEST(execute_refuses_several_statements_and_bad_binding_counts) {
    auto db = with_table();
    auto two = db.execute("INSERT INTO t (i) VALUES (1); DELETE FROM t");
    REQUIRE(!two.has_value());
    CHECK(two.error().code == "invalid");
    CHECK(db.one("SELECT COUNT(*) n FROM t").value()->int_or("n", -1) == 0);
    CHECK(db.execute("INSERT INTO t (i) VALUES (1);  -- trailing comment\n ;").has_value());
    CHECK(db.execute("").error().code == "invalid");
    CHECK(db.execute("  -- only a comment").error().code == "invalid");
    CHECK(db.execute("INSERT INTO t (i) VALUES (?)").error().code == "invalid");
    CHECK(db.execute("INSERT INTO t (i) VALUES (?)", {1, 2}).error().code == "invalid");
    CHECK(db.execute("SELEC 1").error().code == "db");
    CHECK(db.execute("SELECT * FROM missing_table").error().code == "db");
    CHECK(db.execute(std::string(kMaxSqlBytes + 1, ' ')).error().code == "limit");
}

TEST(query_one_and_cursor) {
    auto db = with_table();
    for (int i = 0; i < 5; ++i) REQUIRE_OK(db.execute("INSERT INTO t (i, s) VALUES (?, ?)", {i, std::format("v{}", i)}));
    auto rows = db.query("SELECT i, s FROM t WHERE i >= ? ORDER BY i", {2});
    REQUIRE_OK(rows);
    REQUIRE(rows->size() == 3);
    CHECK((*rows)[0].int_or("i", -1) == 2);
    CHECK((*rows)[2].text_or("s", "") == "v4");
    CHECK((*rows)[0].names().size() == 2);
    auto none = db.one("SELECT * FROM t WHERE i = ?", {99});
    REQUIRE_OK(none);
    CHECK(!none->has_value());   // no rows is not an error (Python returns None)
    auto first = db.one("SELECT i FROM t ORDER BY i DESC");
    REQUIRE_OK(first);
    CHECK((*first)->int_or("i", -1) == 4);
    // one() on a writing statement runs it to completion (RETURNING several rows)
    auto ret = db.one("UPDATE t SET i = i + 10 RETURNING i");
    REQUIRE_OK(ret);
    CHECK(db.one("SELECT MIN(i) m FROM t").value()->int_or("m", -1) == 10);
    // cursor: rows one by one
    auto c = db.cursor("SELECT i FROM t ORDER BY i");
    REQUIRE_OK(c);
    int n = 0;
    for (;;) {
        auto r = c->next();
        REQUIRE_OK(r);
        if (!*r) break;
        ++n;
    }
    CHECK(n == 5);
    c->reset();
    auto again = c->next();
    REQUIRE_OK(again);
    CHECK(again->has_value());
}

TEST(named_parameters) {
    auto db = with_table();
    REQUIRE_OK(db.execute("INSERT INTO t (i, s) VALUES (:i, @s)", NamedParams{{":i", Value(4)}, {"@s", Value("x")}}));
    auto r = db.query("SELECT s FROM t WHERE i=$i", NamedParams{{"$i", Value(4)}});
    REQUIRE_OK(r);
    CHECK(r->size() == 1);
    CHECK(db.execute("INSERT INTO t (i) VALUES (:i)", NamedParams{{":nope", Value(1)}}).error().code == "invalid");
    CHECK(db.execute("INSERT INTO t (i, s) VALUES (:i, :s)", NamedParams{{":i", Value(1)}}).error().code == "invalid");
    auto c = db.prepare("SELECT ?1 + ?2 AS v");
    REQUIRE_OK(c);
    REQUIRE_OK(c->bind(1, Value(2)));
    REQUIRE_OK(c->bind(2, Value(3)));
    CHECK(c->bind(3, Value(3)).error().code == "invalid");
    CHECK(c->bind(0, Value(3)).error().code == "invalid");
    auto row = c->next();
    REQUIRE_OK(row);
    CHECK((*row)->int_or("v", 0) == 5);
}

TEST(type_round_trips) {
    auto db = with_table();
    const std::int64_t lo = std::numeric_limits<std::int64_t>::min();
    const std::int64_t hi = std::numeric_limits<std::int64_t>::max();
    std::string nul("a\0b\0", 4);
    std::string bad_utf8("\xFF\xFE\x80ok\xC0", 6);
    std::vector<std::uint8_t> big(3 * 1024 * 1024);
    for (std::size_t i = 0; i < big.size(); ++i) big[i] = static_cast<std::uint8_t>(i * 7);
    REQUIRE_OK(db.execute("INSERT INTO t (i, r, s, b) VALUES (?,?,?,?)", {Value(static_cast<long long>(lo)), Value(-0.0), Value(nul), Value::blob(big)}));
    REQUIRE_OK(db.execute("INSERT INTO t (i, r, s, b) VALUES (?,?,?,?)", {Value(static_cast<long long>(hi)), Value(1e308), Value(bad_utf8), Value(Blob{})}));
    REQUIRE_OK(db.execute("INSERT INTO t (i, r, s, b) VALUES (?,?,?,?)",
                          {Value(), Value(std::numeric_limits<double>::quiet_NaN()), Value(""), Value(std::numeric_limits<double>::infinity())}));
    auto rows = db.query("SELECT i, r, s, b, typeof(b) tb, typeof(r) tr, length(s) ls FROM t ORDER BY id");
    REQUIRE_OK(rows);
    REQUIRE(rows->size() == 3);
    const auto& a = (*rows)[0];
    CHECK(a.get_int("i").value() == lo);
    CHECK(a.get_double("r").value() == 0.0);
    CHECK(a.get_text("s").value() == nul);   // embedded NULs kept
    CHECK(a.get_blob("b").value().size() == big.size());
    CHECK(std::equal(big.begin(), big.end(), a.get_blob("b").value().begin()));
    const auto& b = (*rows)[1];
    CHECK(b.get_int("i").value() == hi);
    CHECK(b.get_double("r").value() == 1e308);
    CHECK(b.get_text("s").value() == bad_utf8);   // invalid UTF-8 read back as the stored bytes, no crash
    CHECK(!utf8_valid(b.get_text("s").value()));
    CHECK(b.text_or("tb", "") == "blob");         // an empty blob stays a BLOB, not NULL
    CHECK(b.get_blob("b").value().empty());
    const auto& c = (*rows)[2];
    CHECK(c.is_null("i"));
    CHECK(c.is_null("r"));                        // SQLite stores NaN as NULL
    CHECK(c.text_or("tr", "") == "null");
    CHECK(c.get_text("s").value().empty());
    CHECK(std::isinf(c.get_double("b").value()));  // +inf is a REAL
    // Text with NULs compares by its full length.
    auto eq = db.one("SELECT COUNT(*) n FROM t WHERE s = ?", {Value(nul)});
    CHECK(eq.value()->int_or("n", 0) == 1);
    auto prefix = db.one("SELECT COUNT(*) n FROM t WHERE s = ?", {Value("a")});
    CHECK(prefix.value()->int_or("n", 1) == 0);
}

TEST(integer_overflow_in_sql_is_an_error_not_ub) {
    auto db = memory_db();
    auto r = db.one("SELECT ? + 1 AS v", {Value(static_cast<long long>(std::numeric_limits<std::int64_t>::max()))});
    REQUIRE_OK(r);
    CHECK((*r)->at(0).type() == Type::real);   // SQLite promotes to REAL on overflow
    auto s = db.one("SELECT sum(x) FROM (SELECT ? AS x UNION ALL SELECT ?)",
                    {Value(static_cast<long long>(std::numeric_limits<std::int64_t>::max())), Value(1)});
    REQUIRE(!s.has_value());
    CHECK(s.error().code == "db");             // "integer overflow"
}

TEST(insert_like_python) {
    auto db = with_table();
    auto id = db.insert("t", {{"i", Value(5)}, {"s", Value("x")}});
    REQUIRE_OK(id);
    CHECK(*id == 1);
    auto id2 = db.insert("t", {{"i", Value(6)}});
    CHECK(id2.value() == 2);
    CHECK(db.insert("t", {}).error().code == "invalid");
    CHECK(db.insert("t; DROP TABLE t", {{"i", Value(1)}}).error().code == "invalid");
    CHECK(db.insert("t", {{"i) VALUES (1); --", Value(1)}}).error().code == "invalid");
    CHECK(db.insert("nope", {{"i", Value(1)}}).error().code == "db");
    auto dup = db.insert("t", {{"u", Value("a")}});
    REQUIRE_OK(dup);
    auto dup2 = db.insert("t", {{"u", Value("a")}});
    REQUIRE(!dup2.has_value());
    CHECK(dup2.error().code == "constraint");
    CHECK(dup2.error().status == 409);
    // a column named like a keyword works because names are quoted
    REQUIRE_OK(db.script("CREATE TABLE checkpoints2 (id INTEGER PRIMARY KEY, before BLOB, \"order\" INTEGER)"));
    CHECK(db.insert("checkpoints2", {{"before", Value::blob(std::vector<std::uint8_t>{1})}, {"order", Value(2)}}).has_value());
}

TEST(kv_text_round_trip) {
    auto db = memory_db();
    REQUIRE_OK(apply_core_schema(db));
    auto none = db.kv_get_text("missing");
    REQUIRE_OK(none);
    CHECK(!none->has_value());
    REQUIRE_OK(db.kv_set_text("a", "{\"x\":1}"));
    REQUIRE_OK(db.kv_set_text("a", "[1,2]"));   // upsert
    CHECK(db.kv_get_text("a").value() == std::optional<std::string>("[1,2]"));
    auto row = db.one("SELECT updated FROM kv WHERE k='a'");
    CHECK(row.value()->double_or("updated", 0) > 1.7e9);
    CHECK(db.one("SELECT COUNT(*) n FROM kv").value()->int_or("n", 0) == 1);
}

TEST(script_runs_several_statements) {
    auto db = memory_db();
    REQUIRE_OK(db.script("CREATE TABLE a (x); -- c\nCREATE TABLE IF NOT EXISTS a (x);\n/* x */ INSERT INTO a VALUES (1);;  \n"));
    CHECK(db.one("SELECT COUNT(*) n FROM a").value()->int_or("n", 0) == 1);
    REQUIRE_OK(db.script(""));
    REQUIRE_OK(db.script("-- nothing"));
    CHECK(db.script("INSERT INTO a VALUES (?)").error().code == "invalid");
    auto bad = db.script("INSERT INTO a VALUES (2); SELEC; INSERT INTO a VALUES (3)");
    CHECK(!bad.has_value());
    CHECK(db.one("SELECT COUNT(*) n FROM a").value()->int_or("n", 0) == 2);   // like executescript: stops at the error
}

TEST(executemany_is_one_transaction) {
    auto db = with_table();
    std::vector<Params> rows{{Value(1), Value("a")}, {Value(2), Value("b")}, {Value(3), Value("c")}};
    auto n = db.executemany("INSERT INTO t (i, u) VALUES (?, ?)", rows);
    REQUIRE_OK(n);
    CHECK(*n == 3);
    std::vector<Params> clash{{Value(4), Value("d")}, {Value(5), Value("a")}};
    auto bad = db.executemany("INSERT INTO t (i, u) VALUES (?, ?)", clash);
    REQUIRE(!bad.has_value());
    CHECK(bad.error().code == "constraint");
    CHECK(db.one("SELECT COUNT(*) n FROM t").value()->int_or("n", 0) == 3);   // rolled back entirely
    CHECK(!db.in_transaction());
    std::vector<Params> wrong{{Value(1)}};
    CHECK(!db.executemany("INSERT INTO t (i, u) VALUES (?, ?)", wrong).has_value());
    CHECK(!db.in_transaction());
}

TEST(transactions_and_savepoints) {
    auto db = with_table();
    {
        auto tx = db.transaction();
        REQUIRE_OK(tx);
        CHECK(!tx->is_savepoint());
        REQUIRE_OK(db.execute("INSERT INTO t (i) VALUES (1)"));
    }   // not committed: rolled back
    CHECK(db.one("SELECT COUNT(*) n FROM t").value()->int_or("n", -1) == 0);
    {
        auto tx = db.transaction();
        REQUIRE_OK(tx);
        REQUIRE_OK(db.execute("INSERT INTO t (i) VALUES (1)"));
        {
            auto inner = db.transaction();
            REQUIRE_OK(inner);
            CHECK(inner->is_savepoint());
            REQUIRE_OK(db.execute("INSERT INTO t (i) VALUES (2)"));
        }   // savepoint rolled back, outer continues
        {
            auto inner = db.transaction(Transaction::Kind::deferred);
            REQUIRE_OK(inner);
            REQUIRE_OK(db.execute("INSERT INTO t (i) VALUES (3)"));
            REQUIRE_OK(inner->commit());
            CHECK(inner->commit().error().code == "invalid");
        }
        REQUIRE_OK(tx->commit());
    }
    auto rows = db.query("SELECT i FROM t ORDER BY i");
    REQUIRE_OK(rows);
    REQUIRE(rows->size() == 2);
    CHECK((*rows)[0].int_or("i", 0) == 1);
    CHECK((*rows)[1].int_or("i", 0) == 3);
    {
        auto tx = db.transaction(Transaction::Kind::exclusive);
        REQUIRE_OK(tx);
        REQUIRE_OK(db.execute("DELETE FROM t"));
        REQUIRE_OK(tx->rollback());
        CHECK(!tx->active());
    }
    CHECK(db.one("SELECT COUNT(*) n FROM t").value()->int_or("n", -1) == 2);
    // A transaction moved out of a function keeps working.
    auto make = [&db]() { return db.transaction(); };
    auto moved = make();
    REQUIRE_OK(moved);
    REQUIRE_OK(db.execute("INSERT INTO t (i) VALUES (9)"));
    REQUIRE_OK(moved->commit());
    CHECK(db.one("SELECT COUNT(*) n FROM t").value()->int_or("n", -1) == 3);
}

TEST(statement_cache_reuses_and_is_bounded) {
    auto db = open_db(":memory:", OpenOptions{.statement_cache = 4});
    for (int i = 0; i < 3; ++i) REQUIRE_OK(db.query("SELECT 1"));
    CHECK(db.cached_statements() == 1);
    for (int i = 0; i < 10; ++i) REQUIRE_OK(db.query(std::format("SELECT {}", i)));
    CHECK(db.cached_statements() <= 4);
    // The same SQL used while a cursor on it is open gets its own statement.
    auto c = db.cursor("SELECT 1 AS v");
    REQUIRE_OK(c);
    auto other = db.one("SELECT 1 AS v");
    REQUIRE_OK(other);
    CHECK(c->next().value()->int_or("v", 0) == 1);
    // A cached statement is reset: a schema change re-prepares transparently.
    auto nocache = open_db(":memory:", OpenOptions{.statement_cache = 0});
    REQUIRE_OK(nocache.query("SELECT 1"));
    CHECK(nocache.cached_statements() == 0);
}

TEST(schema_change_after_caching) {
    auto db = memory_db();
    REQUIRE_OK(db.script("CREATE TABLE a (x)"));
    REQUIRE_OK(db.query("SELECT * FROM a"));
    REQUIRE_OK(db.script("ALTER TABLE a ADD COLUMN y; INSERT INTO a VALUES (1, 2)"));
    auto r = db.one("SELECT * FROM a");
    REQUIRE_OK(r);
    CHECK((*r)->size() == 2);
}

TEST(columns_table_exists_add_column) {
    auto db = memory_db();
    REQUIRE_OK(db.script("CREATE TABLE api_keys (id TEXT PRIMARY KEY)"));
    CHECK(db.table_exists("api_keys").value());
    CHECK(!db.table_exists("nope").value());
    CHECK(db.columns("api_keys").value() == std::vector<std::string>{"id"});
    CHECK(db.columns("nope").value().empty());
    CHECK(db.add_column_if_missing("api_keys", "requests", "BIGINT NOT NULL DEFAULT 0").value());
    CHECK(!db.add_column_if_missing("api_keys", "requests", "BIGINT NOT NULL DEFAULT 0").value());
    CHECK(db.add_column_if_missing("api_keys", "x", "TEXT; DROP TABLE api_keys").error().code == "invalid");
    CHECK(db.add_column_if_missing("api_keys; --", "x", "TEXT").error().code == "invalid");
    CHECK(db.add_column_if_missing("missing", "x", "TEXT").error().code == "not_found");
    auto dup = db.execute("ALTER TABLE api_keys ADD COLUMN requests INTEGER");
    REQUIRE(!dup.has_value());
    CHECK(dup.error().code == "duplicate_column");
    CHECK(db.execute("ALTER TABLE api_keys ADD COLUMN \"bad").error().code == "db");
    // sqlite_schema keeps the declaration as the Python app writes it (unquoted)
    auto sql = db.one("SELECT sql FROM sqlite_schema WHERE name='api_keys'");
    CHECK(sql.value()->text_or("sql", "").find(", requests BIGINT NOT NULL DEFAULT 0") != std::string::npos);
}

TEST(user_version_get_and_set) {
    auto db = memory_db();
    CHECK(db.user_version().value() == 0);
    REQUIRE_OK(db.set_user_version(3));
    CHECK(db.user_version().value() == 3);
    CHECK(db.set_user_version(-1).error().code == "invalid");
    CHECK(db.set_user_version(std::int64_t{1} << 40).error().code == "invalid");
    CHECK(db.user_version().value() == 3);
}

TEST(script_inside_a_transaction_joins_it) {
    auto db = memory_db();
    {
        auto tx = db.transaction();
        REQUIRE_OK(tx);
        REQUIRE_OK(db.script("CREATE TABLE a (x); INSERT INTO a VALUES (1);"));
        CHECK(db.in_transaction());   // no implicit COMMIT
    }   // rolled back together with the transaction
    CHECK(!db.table_exists("a").value());
}

TEST(close_is_idempotent_and_calls_after_close_fail) {
    auto db = memory_db();
    db.close();
    db.close();
    CHECK(!db.is_open());
    CHECK(db.execute("SELECT 1").error().code == "invalid");
    CHECK(db.script("SELECT 1").error().code == "invalid");
    CHECK(!db.transaction().has_value());
    auto a = memory_db();
    Database b = std::move(a);
    CHECK(b.execute("SELECT 1").has_value());
    CHECK(a.execute("SELECT 1").error().code == "invalid");   // NOLINT(bugprone-use-after-move): moved-from is safe
    CHECK(!a.in_transaction());
    CHECK(a.cached_statements() == 0);
    CHECK(!a.add_column_if_missing("t", "c", "TEXT").has_value());
    CHECK(!a.script("SELECT 1").has_value());
    CHECK(!schema_fingerprint(a).has_value());
}

TEST(foreign_keys_are_enforced) {
    auto db = memory_db();
    REQUIRE_OK(db.script("CREATE TABLE p (id INTEGER PRIMARY KEY); CREATE TABLE c (pid INTEGER REFERENCES p(id))"));
    auto r = db.execute("INSERT INTO c VALUES (5)");
    REQUIRE(!r.has_value());
    CHECK(r.error().code == "constraint");
}
