// The command runner (astrala/terminal.py Runner): one job's ownership, the working-folder rules at start, the
// environment it gets, output and time limits, the per-account cap, and the child's whole process group being
// killed on stop, on server shutdown and when the account is switched off. Commands are harmless (/bin/echo,
// /usr/bin/true, /bin/sleep, small scripts written to the scratch folder).
#if ASTRALA_WINDOWS
#include <cstdio>

#include "test.hpp"

// Every case here runs POSIX programs (/bin/echo, /bin/sleep, /bin/sh scripts) and checks POSIX process groups.
TEST(ws_runner_posix_programs) {
    std::fputs("  SKIPPED ws_runner_*: the runner tests run /bin/sh scripts and /bin, /usr/bin programs (not on Windows)\n", stderr);
}
#else
#include <signal.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <thread>

#include "astrala/feat_workspace/terminal.hpp"
#include "ws_support.hpp"

using namespace astrala;
using namespace astrala::feat_workspace;
using wstest::World;
namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {
Json wait_done(Runner& r, std::string_view user, std::string_view id, std::chrono::milliseconds limit = 10s) {
    const auto end = std::chrono::steady_clock::now() + limit;
    Json v;
    while (std::chrono::steady_clock::now() < end) {
        auto x = r.view(user, id);
        if (!x) return Json();
        v = *x;
        if (v["done"].bool_or(false)) return v;
        std::this_thread::sleep_for(20ms);
    }
    return v;
}
bool pid_alive(pid_t pid) { return ::kill(pid, 0) == 0; }
pid_t read_pid(const fs::path& p) {
    for (int i = 0; i < 200; ++i) {
        const std::string t = wstest::read_file(p);
        if (!t.empty() && t.back() == '\n') return static_cast<pid_t>(std::atoi(t.c_str()));
        std::this_thread::sleep_for(20ms);
    }
    return 0;
}
bool gone_soon(pid_t pid) {
    for (int i = 0; i < 250; ++i) {
        if (!pid_alive(pid)) return true;
        std::this_thread::sleep_for(20ms);
    }
    return false;
}
Runner::StartOptions opts(std::chrono::seconds t = 30s, std::size_t max_bytes = 512 * 1024) {
    Runner::StartOptions o;
    o.timeout = t;
    o.max_bytes = max_bytes;
    return o;
}
}   // namespace

TEST(ws_runner_ownership_and_output) {
    World w(false);
    Runner r(w.data());
    const std::string dir = (w.scratch() / "run").string();
    fs::create_directories(dir);
    auto id = r.start("alice", dir, "echo hello", {"/bin/echo", "hello"}, opts());
    REQUIRE(id.has_value());
    auto v = wait_done(r, "alice", *id);
    CHECK_EQ(v["out"].str(), std::string("hello\n"));
    CHECK_EQ(v["code"].int_or(-1), 0);
    // Another account can never read, list or stop it.
    CHECK(!r.view("bob", *id).has_value());
    CHECK(!r.output("bob", *id).has_value());
    CHECK(!r.stop("bob", *id));
    CHECK_EQ(r.list("bob").size(), 0u);
    CHECK_EQ(r.list("alice").size(), 1u);
    CHECK(!r.list("alice")[0].contains("out"));
    // A long-running job of alice's survives bob's stop attempts.
    auto slow = r.start("alice", dir, "sleep 5", {"/bin/sleep", "5"}, opts());
    REQUIRE(slow.has_value());
    CHECK(!r.stop("bob", *slow));
    r.stop_user("bob");
    CHECK(!(*r.view("alice", *slow))["done"].bool_or(true));
    CHECK(r.stop("alice", *slow));
    auto sv = wait_done(r, "alice", *slow);
    CHECK(sv["done"].bool_or(false));
    CHECK(sv["stopped"].bool_or(false) && !sv["timed_out"].bool_or(true));
    // Offsets read the rest of the output.
    auto o = r.view("alice", *id, 3);
    CHECK_EQ((*o)["out"].str(), std::string("lo\n"));
}

TEST(ws_runner_working_folder_rules) {
    World w(false);
    Runner r(w.data());
    fs::create_directories(w.data() / "inside");
    for (const std::string& bad : {std::string("/"), w.data().string(), (w.data() / "inside").string(), std::string("/etc"),
                                  std::string("/usr/bin")}) {
        auto id = r.start("alice", bad, "true", {"/usr/bin/true"}, opts());
        CHECK(!id.has_value());
        if (!id) CHECK_EQ(id.error().status, 403);
    }
    auto missing = r.start("alice", (w.scratch() / "missing").string(), "true", {"/usr/bin/true"}, opts());
    CHECK(!missing.has_value());
    CHECK(!r.start("alice", w.scratch().string(), "", {}, opts()).has_value());
    // A link into the data folder is the data folder (containment by device and inode).
    fs::create_directories(w.scratch());
    fs::create_directory_symlink(w.data() / "inside", w.scratch() / "sneaky");
    CHECK(!r.start("alice", (w.scratch() / "sneaky").string(), "true", {"/usr/bin/true"}, opts()).has_value());
}

TEST(ws_runner_environment_is_scrubbed) {
    World w(false);
    Runner r(w.data());
    const fs::path dir = w.scratch() / "envt";
    const std::string script = wstest::write_script(dir, "env.sh", "echo \"K=${OPENAI_API_KEY:-none} T=${ASTRALA_ADMIN_TOKEN:-none} P=${PATH:+set}\"\n");
    ::setenv("OPENAI_API_KEY", "sk-should-not-leak-000000000000", 1);
    ::setenv("ASTRALA_ADMIN_TOKEN", "should-not-leak", 1);
    auto id = r.start("alice", dir.string(), "./env.sh", {"./env.sh"}, opts());
    REQUIRE(id.has_value());
    auto v = wait_done(r, "alice", *id);
    ::unsetenv("OPENAI_API_KEY");
    ::unsetenv("ASTRALA_ADMIN_TOKEN");
    CHECK_EQ(v["out"].str(), std::string("K=none T=none P=set\n"));
    (void)script;
}

TEST(ws_runner_output_and_time_limits) {
    World w(false);
    Runner r(w.data());
    const fs::path dir = w.scratch() / "limits";
    wstest::write_script(dir, "flood.sh", "/usr/bin/yes abcdefgh | /usr/bin/head -c 200000\n");
    auto id = r.start("alice", dir.string(), "./flood.sh", {"./flood.sh"}, opts(30s, 1000));
    REQUIRE(id.has_value());
    auto v = wait_done(r, "alice", *id);
    CHECK(v["out"].str().size() < 1200);
    CHECK(v["truncated"].bool_or(false));
    const auto t0 = std::chrono::steady_clock::now();
    auto slow = r.start("alice", dir.string(), "sleep 30", {"/bin/sleep", "30"}, opts(1s));
    REQUIRE(slow.has_value());
    auto sv = wait_done(r, "alice", *slow);
    CHECK(sv["done"].bool_or(false));
    CHECK(sv["timed_out"].bool_or(false));
    CHECK(sv["out"].str().find("\n[stopped after 1s]\n") != std::string::npos);
    CHECK(std::chrono::steady_clock::now() - t0 < 8s);
    // At most four running at once per account; another account is not affected.
    std::vector<std::string> ids;
    for (int i = 0; i < 4; ++i) ids.push_back(*r.start("alice", dir.string(), "sleep", {"/bin/sleep", "20"}, opts()));
    auto fifth = r.start("alice", dir.string(), "sleep", {"/bin/sleep", "20"}, opts());
    CHECK(!fifth.has_value());
    if (!fifth) {
        CHECK_EQ(fifth.error().status, 429);
        CHECK_EQ(fifth.error().message, std::string("At most 4 commands can run at once. Stop one first."));
    }
    auto bobs = r.start("bob", dir.string(), "true", {"/usr/bin/true"}, opts());
    CHECK(bobs.has_value());
    r.stop_user("alice");
    for (const auto& x : ids) CHECK(wait_done(r, "alice", x)["done"].bool_or(false));
}

TEST(ws_runner_kills_the_whole_group) {
    World w(false);
    const fs::path dir = w.scratch() / "group";
    // The script starts a grandchild that would outlive a plain kill of the script, and records its pid.
    wstest::write_script(dir, "tree.sh", std::format("/bin/sleep 60 &\necho $! > \"{}\"\nwait\n", (dir / "pid").string()));
    for (const char* how : {"stop", "shutdown", "account_off", "timeout"}) {
        fs::remove(dir / "pid");
        auto runner = std::make_unique<Runner>(w.data());
        auto id = runner->start("alice", dir.string(), "./tree.sh", {"./tree.sh"}, opts(std::string_view(how) == "timeout" ? 1s : 60s));
        REQUIRE(id.has_value());
        const pid_t grandchild = read_pid(dir / "pid");
        REQUIRE(grandchild > 0);
        CHECK(pid_alive(grandchild));
        const std::string_view h = how;
        if (h == "stop") CHECK(runner->stop("alice", *id));
        if (h == "shutdown") runner->shutdown();
        if (h == "account_off") runner->stop_user("alice");
        const bool gone = gone_soon(grandchild);
        if (!gone) {
            std::fprintf(stderr, "  grandchild survived: %s\n", how);
            ::kill(grandchild, SIGKILL);
        }
        CHECK(gone);
        if (h == "shutdown") CHECK(!runner->start("alice", dir.string(), "true", {"/usr/bin/true"}, opts()).has_value());
    }
}

TEST(ws_runner_account_off_through_the_server) {
    World w;
    auto runner = w.svc().find<Runner>();
    REQUIRE(runner != nullptr);
    const fs::path dir = w.scratch() / "off";
    fs::create_directories(dir);
    auto id = runner->start("alice", dir.string(), "sleep", {"/bin/sleep", "30"}, opts());
    auto other = runner->start("bob", dir.string(), "sleep", {"/bin/sleep", "30"}, opts());
    REQUIRE(id.has_value() && other.has_value());
    w.auth->switch_off("alice");
    CHECK(wait_done(*runner, "alice", *id)["done"].bool_or(false));
    CHECK(!(*runner->view("bob", *other))["done"].bool_or(true));
    runner->stop_user("bob");
}

TEST(ws_runner_concurrent_open_write_close) {
    // Many threads starting, reading, stopping and listing at once (the TSan configuration runs this).
    World w(false);
    Runner r(w.data());
    const fs::path dir = w.scratch() / "conc";
    wstest::write_script(dir, "chatty.sh", "i=0\nwhile [ $i -lt 50 ]; do echo line $i; i=$((i+1)); done\n");
    std::vector<std::jthread> threads;
    std::atomic<int> started{0};
    for (int t = 0; t < 6; ++t) {
        threads.emplace_back([&, t] {
            const std::string user = std::format("u{}", t % 3);
            for (int i = 0; i < 8; ++i) {
                auto id = r.start(user, dir.string(), "chatty", {i % 2 ? "./chatty.sh" : "/bin/sleep", i % 2 ? "" : "1"}, opts());
                if (!id) continue;
                ++started;
                (void)r.view(user, *id, 0);
                (void)r.list(user);
                if (i % 3 == 0) (void)r.stop(user, *id);
                (void)r.output(user, *id);
            }
        });
    }
    threads.clear();
    r.shutdown();
    CHECK(started.load() > 0);
    for (int u = 0; u < 3; ++u)
        for (const auto& j : r.list(std::format("u{}", u)).items()) CHECK(j["done"].bool_or(false));
}
#endif   // !ASTRALA_WINDOWS
