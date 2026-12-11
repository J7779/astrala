// Backup API copy, VACUUM INTO, restore into an open connection, integrity checks.
#if ASTRALA_WINDOWS
#include "db/win_acl.hpp"
#else
#include <sys/stat.h>
#endif

#include "astrala/db/backup.hpp"
#include "astrala/db/database.hpp"
#include "astrala/db/schema.hpp"
#include "test_util.hpp"

using namespace astrala::db;
using astrala::db::testing::open_db;
using astrala::db::testing::scratch;

namespace {
#if ASTRALA_WINDOWS
// Windows: 0600 stands for the owner-only DACL (protected, the user and SYSTEM only).
int mode_of(const std::filesystem::path& p) { return astrala::test::win::owner_only(p) ? 0600 : -1; }
#else
int mode_of(const std::filesystem::path& p) {
    struct stat st{};
    if (::stat(p.c_str(), &st) != 0) return -1;
    return static_cast<int>(st.st_mode & 0777);
}
#endif
}   // namespace

TEST(backup_copies_wal_content_with_private_mode) {
    const auto dir = scratch("backup");
    auto db = open_db(dir / "live.db");
    REQUIRE_OK(apply_core_schema(db));
    for (int i = 0; i < 200; ++i) REQUIRE_OK(db.kv_set_text(std::format("k{}", i), std::format("{}", i)));
    // still in the WAL (no checkpoint): the backup must include it
    REQUIRE_OK(backup_to(db, dir / "copy.db"));
    CHECK(mode_of(dir / "copy.db") == 0600);
    auto copy = open_db(dir / "copy.db", OpenOptions{.read_only = true});
    CHECK(copy.one("SELECT COUNT(*) n FROM kv").value()->int_or("n", 0) == 200);
    CHECK(integrity_check(copy).value() == std::vector<std::string>{"ok"});
    CHECK(backup_to(db, dir / "copy.db").error().code == "invalid");   // never overwrites
    REQUIRE_OK(verify_file(dir / "copy.db"));
}

TEST(vacuum_into_new_private_file) {
    const auto dir = scratch("vacuum");
    auto db = open_db(dir / "live.db");
    REQUIRE_OK(apply_core_schema(db));
    REQUIRE_OK(db.kv_set_text("a", "1"));
    REQUIRE_OK(vacuum_into(db, dir / "v.db"));
    CHECK(mode_of(dir / "v.db") == 0600);
    auto v = open_db(dir / "v.db", OpenOptions{.read_only = true});
    CHECK(v.kv_get_text("a").value() == std::optional<std::string>("1"));
    CHECK(vacuum_into(db, dir / "v.db").error().code == "invalid");
    // a path with quotes is data (bound), not SQL
#if ASTRALA_WINDOWS
    REQUIRE_OK(vacuum_into(db, dir / "it's 'x'; DROP TABLE kv.db"));   // '"' is not allowed in Windows file names
#else
    REQUIRE_OK(vacuum_into(db, dir / "it's \"x\"; DROP TABLE kv.db"));
#endif
    CHECK(db.table_exists("kv").value());
}

TEST(restore_into_open_connection) {
    const auto dir = scratch("restore");
    {
        auto src = open_db(dir / "src.db");
        REQUIRE_OK(apply_core_schema(src));
        REQUIRE_OK(src.kv_set_text("restored", "true"));
    }
    auto live = open_db(dir / "live.db");
    REQUIRE_OK(apply_core_schema(live));
    REQUIRE_OK(live.kv_set_text("old", "1"));
    REQUIRE_OK(restore_from(live, dir / "src.db"));
    CHECK(live.kv_get_text("restored").value() == std::optional<std::string>("true"));
    CHECK(!live.kv_get_text("old").value().has_value());
    REQUIRE_OK(live.kv_set_text("after", "1"));   // the connection stays valid
    {
        auto tx = live.transaction();
        REQUIRE_OK(tx);
        CHECK(restore_from(live, dir / "src.db").error().code == "invalid");
    }
    CHECK(!restore_from(live, dir / "missing.db").has_value());
}

TEST(integrity_check_reports_damage) {
    const auto dir = scratch("integrity");
    const auto path = dir / "d.db";
    {
        auto db = open_db(path, OpenOptions{.app_pragmas = false});
        REQUIRE_OK(db.script("CREATE TABLE t (x TEXT); CREATE INDEX t_x ON t(x)"));
        for (int i = 0; i < 500; ++i) REQUIRE_OK(db.execute("INSERT INTO t VALUES (?)", {Value(std::format("row{:05}", i))}));
    }
    REQUIRE_OK(verify_file(path));
    // Damage the last page (an index or table page) and check again: an error, never a crash.
    auto bytes = astrala::db::testing::read_file(path);
    REQUIRE(bytes.size() > 8192);
    for (std::size_t i = bytes.size() - 4000; i < bytes.size() - 100; i += 7) bytes[i] = static_cast<char>(bytes[i] ^ 0x5A);
    astrala::db::testing::write_file(path, bytes);
    auto st = verify_file(path);
    CHECK(!st.has_value());
    if (!st) CHECK(st.error().code == "corrupt" || st.error().code == "db");
    auto q = Database::open(path, OpenOptions{.read_only = true});
    if (q) {
        auto qc = quick_check(*q);
        CHECK(!qc || qc->size() != 1 || (*qc)[0] != "ok");
    }
}
