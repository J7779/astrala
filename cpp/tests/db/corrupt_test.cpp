// Hostile database files: a corpus of corrupt / foreign files and a deterministic mutation loop over the bytes of a
// valid database. Opening and reading must return a value or an Error, never crash (SQLite itself is system code: a
// crash inside it would show up here as a failed test run and is reported, not hidden).
#if ASTRALA_WINDOWS
#include "db/win_acl.hpp"
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <cstdint>

#include "astrala/db/backup.hpp"
#include "astrala/db/database.hpp"
#include "astrala/db/schema.hpp"
#include "test_util.hpp"

using namespace astrala::db;
using astrala::db::testing::open_db;
using astrala::db::testing::read_file;
using astrala::db::testing::scratch;
using astrala::db::testing::write_file;

namespace {

constexpr int kMutationIterations = 3000;

// splitmix64: fixed-seed deterministic PRNG.
struct Rng {
    std::uint64_t s;
    std::uint64_t next() noexcept {
        std::uint64_t z = (s += 0x9e3779b97f4a7c15ull);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
        return z ^ (z >> 31);
    }
    std::size_t below(std::size_t n) noexcept { return n == 0 ? 0 : static_cast<std::size_t>(next() % n); }
};

// Opens and reads everything it can; returns true if the database worked end to end.
bool exercise(const std::filesystem::path& p, bool read_only) {
    auto db = Database::open(p, OpenOptions{.read_only = read_only, .create = false, .app_pragmas = !read_only});
    if (!db) {
        const auto& c = db.error().code;
        CHECK(c == "corrupt" || c == "io" || c == "db" || c == "busy" || c == "readonly" || c == "invalid");
        return false;
    }
    bool ok = true;
    auto tables = db->query("SELECT name FROM sqlite_schema WHERE type='table'");
    if (!tables) return false;
    for (const auto& t : *tables) {
        auto c = db->cursor("SELECT * FROM pragma_table_info(?)", {Value(t.text_or("name", ""))});
        if (!c) {
            ok = false;
            continue;
        }
        while (true) {
            auto r = c->next();
            if (!r) {
                ok = false;
                break;
            }
            if (!*r) break;
        }
    }
    // Read every row of the known tables (names fixed in the sample).
    for (auto sql : {"SELECT * FROM kv", "SELECT * FROM sessions", "SELECT * FROM kb_chunks", "SELECT COUNT(*) FROM replies"}) {
        auto r = db->query(sql);
        ok = ok && r.has_value();
    }
    auto ic = quick_check(*db);
    ok = ok && ic.has_value() && ic->size() == 1 && (*ic)[0] == "ok";
    (void)schema_fingerprint(*db);
    if (!read_only) {
        auto w = db->kv_set_text("probe", "1");
        ok = ok && w.has_value();
    }
    return ok;
}

std::string sample_bytes(const std::filesystem::path& dir) {
    const auto p = dir / "sample.db";
    {
        auto db = open_db(p, OpenOptions{.app_pragmas = false});   // rollback journal: the whole db is in one file
        if (!apply_core_schema(db)) throw astrala::test::Abort{};
        for (int i = 0; i < 30; ++i) {
            if (!db.kv_set_text(std::format("key{}", i), std::format("{{\"v\":{}}}", i))) throw astrala::test::Abort{};
            if (!db.execute("INSERT INTO sessions (id, title, created, updated, transcript) VALUES (?,?,?,?,?)",
                            {Value(std::format("s{}", i)), Value("t"), Value(1.0), Value(2.0), Value(std::string(300, 'x'))}))
                throw astrala::test::Abort{};
        }
        if (!db.execute("INSERT INTO kb_chunks (kb_id, source_id, text, emb) VALUES ('k','s','txt', ?)",
                        {Value::blob(std::vector<std::uint8_t>(64, 7))}))
            throw astrala::test::Abort{};
    }
    return read_file(p);
}

}   // namespace

TEST(corrupt_corpus_fails_cleanly) {
    const auto dir = scratch("corpus");
    const auto valid = sample_bytes(dir);
    std::vector<std::pair<std::string, std::string>> corpus{
        {"empty", ""},   // an empty file is a valid, empty database
        {"text", "hello, this is not a database\n"},
        {"random", std::string(8192, '\xA7')},
        {"header-only", valid.substr(0, 100)},
        {"truncated-page", valid.substr(0, 4096 + 17)},
        {"half", valid.substr(0, valid.size() / 2)},
        {"zero-page-size", [&] { auto b = valid; b[16] = 0; b[17] = 0; return b; }()},
        {"page-size-3", [&] { auto b = valid; b[16] = 0; b[17] = 3; return b; }()},
        {"huge-page-count", [&] { auto b = valid; b[28] = '\x7F'; b[29] = '\xFF'; return b; }()},
        {"bad-schema-format", [&] { auto b = valid; b[44] = 9; return b; }()},
        {"wal-version-bits", [&] { auto b = valid; b[18] = 2; b[19] = 2; return b; }()},
        {"future-read-version", [&] { auto b = valid; b[18] = 7; return b; }()},
        {"zeroed-page-1-body", [&] { auto b = valid; for (std::size_t i = 100; i < 4096 && i < b.size(); ++i) b[i] = 0; return b; }()},
        {"zip", std::string("PK\x03\x04", 4) + std::string(4000, '\0')},
        {"json", "{\"astrala\": true}"},
    };
    for (const auto& [name, bytes] : corpus) {
        const auto p = dir / (name + ".db");
        write_file(p, bytes);
        (void)exercise(p, true);
        write_file(p, bytes);
        (void)exercise(p, false);
        (void)verify_file(p);
    }
    // the empty file works
    write_file(dir / "e.db", "");
    auto e = Database::open(dir / "e.db");
    CHECK(e.has_value());
    // a directory, a path below a regular file, an unreadable file
    std::filesystem::create_directories(dir / "adir.db");
    CHECK(!Database::open(dir / "adir.db").has_value());
    write_file(dir / "plain", "x");
    CHECK(!Database::open(dir / "plain" / "x.db").has_value());
    write_file(dir / "locked.db", valid);
#if ASTRALA_WINDOWS
    // Windows: an empty protected DACL (mode 0). Wine stores ACLs without enforcing them: checked on Windows only.
    REQUIRE(astrala::test::win::set_dacl(dir / "locked.db", L"D:P"));
    auto locked = Database::open(dir / "locked.db");
    if (astrala::test::win::under_wine()) {
        std::fputs("  SKIPPED (Wine does not enforce ACLs): unreadable database file\n", stderr);
    } else {
        CHECK(!locked.has_value());
    }
    locked = std::unexpected(astrala::Error{});
    REQUIRE(astrala::test::win::set_dacl(dir / "locked.db", L"D:P(A;;FA;;;{me})(A;;FA;;;SY)"));
#else
    ::chmod((dir / "locked.db").c_str(), 0);
    auto locked = Database::open(dir / "locked.db");
    if (::geteuid() != 0) CHECK(!locked.has_value());
    ::chmod((dir / "locked.db").c_str(), 0600);
#endif
    // a foreign file is reported as "corrupt"
    write_file(dir / "foreign.db", "hello, this is not a database\n");
    auto f = Database::open(dir / "foreign.db");
    REQUIRE(!f.has_value());
    CHECK(f.error().code == "corrupt");
}

TEST(mutation_loop_over_database_bytes) {
    const auto dir = scratch("mutate");
    const auto valid = sample_bytes(dir);
    REQUIRE(valid.size() >= 4096);
    Rng rng{0xA57A1A};
    int opened_and_worked = 0;
    const auto p = dir / "m.db";
    for (int it = 0; it < kMutationIterations; ++it) {
        std::string b = valid;
        const std::size_t edits = 1 + rng.below(8);
        for (std::size_t e = 0; e < edits; ++e) {
            // Bias towards the header and page 1 (schema), where damage is most interesting.
            const std::size_t limit = rng.below(4) == 0 ? b.size() : std::min<std::size_t>(b.size(), 4096);
            if (limit == 0) break;
            const std::size_t at = rng.below(limit);
            switch (rng.below(5)) {
                case 0: b[at] = static_cast<char>(b[at] ^ static_cast<char>(1u << rng.below(8))); break;
                case 1: b[at] = static_cast<char>(rng.next() & 0xFFu); break;
                case 2: b.insert(at, 1, static_cast<char>(rng.next() & 0xFFu)); break;
                case 3: b.erase(at, 1 + rng.below(16)); break;
                case 4: b[at] = (rng.below(2) == 0) ? '\0' : '\xFF'; break;
            }
        }
        if (rng.below(10) == 0) b.resize(rng.below(b.size() + 1));
        write_file(p, b);
        std::error_code ec;
        std::filesystem::remove(p.string() + "-wal", ec);
        std::filesystem::remove(p.string() + "-shm", ec);
        std::filesystem::remove(p.string() + "-journal", ec);
        if (exercise(p, it % 2 == 0)) ++opened_and_worked;
    }
    std::fputs(std::format("  mutation loop: {} iterations, {} still fully usable\n", kMutationIterations, opened_and_worked).c_str(), stderr);
    CHECK(opened_and_worked < kMutationIterations);
}
