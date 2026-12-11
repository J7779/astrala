// Busy/locked behaviour with two connections, threads sharing one Database (the Python RLock model), and crash
// safety (a child process killed in the middle of a transaction). Run under -fsanitize=thread once (see db.md).
#if ASTRALA_WINDOWS
#include <windows.h>
#else
#include <spawn.h>
#include <sys/wait.h>
#endif

#include <atomic>
#include <chrono>
#include <thread>

#include "astrala/db/backup.hpp"
#include "astrala/db/database.hpp"
#include "astrala/db/schema.hpp"
#include "test_util.hpp"

#if !ASTRALA_WINDOWS
extern char** environ;
#endif

using namespace astrala::db;
using astrala::db::testing::open_db;
using astrala::db::testing::scratch;

TEST(second_connection_gets_busy_after_timeout) {
    const auto dir = scratch("busy");
    auto a = open_db(dir / "x.db");
    REQUIRE_OK(a.script("CREATE TABLE t (x)"));
    auto b = open_db(dir / "x.db", OpenOptions{.busy_timeout_ms = 100});
    auto tx = a.transaction(Transaction::Kind::immediate);
    REQUIRE_OK(tx);
    REQUIRE_OK(a.execute("INSERT INTO t VALUES (1)"));
    const auto t0 = std::chrono::steady_clock::now();
    auto w = b.execute("INSERT INTO t VALUES (2)");
    const auto waited = std::chrono::steady_clock::now() - t0;
    REQUIRE(!w.has_value());
    CHECK(w.error().code == "busy");
    CHECK(w.error().status == 503);
    CHECK(waited >= std::chrono::milliseconds(80));   // the busy handler waited
    // WAL: readers are not blocked by the writer and see the last committed state.
    CHECK(b.one("SELECT COUNT(*) n FROM t").value()->int_or("n", -1) == 0);
    auto btx = b.transaction(Transaction::Kind::immediate);
    CHECK(!btx.has_value());
    REQUIRE_OK(tx->commit());
    REQUIRE_OK(b.execute("INSERT INTO t VALUES (2)"));
    CHECK(a.one("SELECT COUNT(*) n FROM t").value()->int_or("n", -1) == 2);
}

TEST(busy_wait_succeeds_when_lock_released_in_time) {
    const auto dir = scratch("busywait");
    auto a = open_db(dir / "x.db");
    REQUIRE_OK(a.script("CREATE TABLE t (x)"));
    auto b = open_db(dir / "x.db");   // default 5 s timeout
    std::atomic<bool> started{false};
    std::jthread holder([&a, &started] {
        auto tx = a.transaction();
        if (!tx) return;
        started = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        (void)a.execute("INSERT INTO t VALUES (1)");
        (void)tx->commit();
    });
    while (!started) std::this_thread::yield();
    REQUIRE_OK(b.execute("INSERT INTO t VALUES (2)"));   // waits for the holder, then succeeds
    holder.join();
    CHECK(b.one("SELECT COUNT(*) n FROM t").value()->int_or("n", -1) == 2);
}

TEST(threads_share_one_database_read_your_writes) {
    const auto dir = scratch("threads");
    auto db = open_db(dir / "x.db");
    REQUIRE_OK(apply_core_schema(db));
    constexpr int kThreads = 8;
    constexpr int kPerThread = 200;
    std::atomic<int> failures{0};
    {
        std::vector<std::jthread> workers;
        for (int t = 0; t < kThreads; ++t) {
            workers.emplace_back([&db, &failures, t] {
                for (int i = 0; i < kPerThread; ++i) {
                    const auto key = std::format("t{}-{}", t, i);
                    if (!db.kv_set_text(key, std::format("{}", i))) ++failures;
                    // read-your-writes on the shared connection
                    auto back = db.kv_get_text(key);
                    if (!back || *back != std::optional<std::string>(std::format("{}", i))) ++failures;
                    if (i % 50 == 0) {
                        auto tx = db.transaction();
                        if (!tx) {
                            ++failures;
                            continue;
                        }
                        if (!db.insert("replies", {{"ts", Value(1.0)}, {"user_id", Value(key)}})) ++failures;
                        if (!tx->commit()) ++failures;
                    }
                    auto c = db.cursor("SELECT k FROM kv WHERE k LIKE ? LIMIT 3", {Value(std::format("t{}-%", t))});
                    if (!c) {
                        ++failures;
                        continue;
                    }
                    while (true) {
                        auto r = c->next();
                        if (!r) {
                            ++failures;
                            break;
                        }
                        if (!*r) break;
                    }
                }
            });
        }
    }
    CHECK(failures.load() == 0);
    CHECK(db.one("SELECT COUNT(*) n FROM kv").value()->int_or("n", 0) == kThreads * kPerThread);
    CHECK(db.one("SELECT COUNT(*) n FROM replies").value()->int_or("n", 0) == kThreads * (kPerThread / 50));
}

TEST(two_connections_from_threads_writing_concurrently) {
    const auto dir = scratch("twoconn");
    {
        auto init = open_db(dir / "x.db");
        REQUIRE_OK(init.script("CREATE TABLE t (who TEXT, n INTEGER)"));
    }
    std::atomic<int> failures{0};
    {
        std::vector<std::jthread> workers;
        for (int w = 0; w < 2; ++w) {
            workers.emplace_back([&dir, &failures, w] {
                auto db = Database::open(dir / "x.db");
                if (!db) {
                    ++failures;
                    return;
                }
                for (int i = 0; i < 100; ++i) {
                    auto tx = db->transaction(Transaction::Kind::immediate);
                    if (!tx) {
                        ++failures;
                        continue;
                    }
                    if (!db->execute("INSERT INTO t VALUES (?, ?)", {Value(w), Value(i)})) ++failures;
                    if (!tx->commit()) ++failures;
                }
            });
        }
    }
    CHECK(failures.load() == 0);
    auto db = open_db(dir / "x.db");
    CHECK(db.one("SELECT COUNT(*) n FROM t").value()->int_or("n", 0) == 200);
}

TEST(crash_mid_transaction_leaves_last_commit) {
    const auto dir = scratch("crash");
    std::string path = (dir / "crash.db").string();
    std::string tool = ASTRALA_DB_TOOL;
    std::string cmd = "crash-in-transaction";
#if ASTRALA_WINDOWS
    // Windows: db_tool ends itself with TerminateProcess (exit code 9), the SIGKILL of the POSIX run.
    std::wstring line = L"\"" + std::filesystem::path(tool).wstring() + L"\" " + std::filesystem::path(cmd).wstring() + L" \"" +
                        std::filesystem::path(path).wstring() + L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    REQUIRE(::CreateProcessW(nullptr, line.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi) != 0);
    ::CloseHandle(pi.hThread);
    REQUIRE(::WaitForSingleObject(pi.hProcess, 120000) == WAIT_OBJECT_0);
    DWORD code = 0;
    REQUIRE(::GetExitCodeProcess(pi.hProcess, &code) != 0);
    ::CloseHandle(pi.hProcess);
    CHECK(code == 9);
#else
    std::vector<char*> argv{tool.data(), cmd.data(), path.data(), nullptr};   // posix_spawn takes char* const argv[]
    pid_t pid = 0;
    REQUIRE(::posix_spawn(&pid, tool.c_str(), nullptr, nullptr, argv.data(), environ) == 0);
    int status = 0;
    REQUIRE(::waitpid(pid, &status, 0) == pid);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
#endif
    auto db = open_db(path);
    auto rows = db.query("SELECT v FROM crash");
    REQUIRE_OK(rows);
    REQUIRE(rows->size() == 1);   // only the committed row; the killed transaction is gone
    CHECK((*rows)[0].text_or("v", "") == "committed");
    CHECK(integrity_check(db).value() == std::vector<std::string>{"ok"});
    REQUIRE_OK(db.execute("INSERT INTO crash (v) VALUES ('after')"));
}
