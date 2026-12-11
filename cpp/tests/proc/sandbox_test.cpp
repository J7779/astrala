// The sandbox of untrusted programs (sandbox.hpp), run for real: Seatbelt on macOS, bubblewrap on Linux.
#include <unistd.h>

#include <algorithm>
#include <fstream>
#include <optional>
#include <sstream>

#include "astrala/proc/sandbox.hpp"
#include "common.hpp"

using namespace astrala::proc;
using namespace std::chrono_literals;
namespace stdfs = std::filesystem;

namespace {

stdfs::path fresh_dir(std::string_view name) {
    const auto d = proctest::scratch() / "sandbox-policy" / std::string(name);
    std::error_code ec;
    stdfs::remove_all(d, ec);
    stdfs::create_directories(d);
    return stdfs::canonical(d);
}

void write_text(const stdfs::path& p, std::string_view text) {
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out << text;
}

struct Ran {
    bool started = false;
    ExitStatus status;
    std::string out;
};

// Runs argv in the sandbox (profile file in `dir`), stdout+stderr captured.
Ran run_in(const SandboxPolicy& policy, std::vector<std::string> argv, const stdfs::path& dir, std::string_view tag) {
    SpawnOptions o;
    o.argv = std::move(argv);
    o.env.set("PATH", "/usr/bin:/bin");
    const auto profile = dir / (std::string(tag) + ".profile");
    std::error_code ec;
    stdfs::remove(profile, ec);
    auto w = wrap_in_sandbox(o, policy, profile);
    Ran r;
    if (!w) {
        std::fputs(std::format("wrap_in_sandbox: {} {}\n", w.error().code, w.error().message).c_str(), stderr);
        return r;
    }
    if (stdfs::exists(profile)) {   // Linux writes one only for a seccomp filter
        CHECK_EQ(stdfs::status(profile).permissions() & stdfs::perms::all, stdfs::perms::owner_read | stdfs::perms::owner_write);
    }
#if ASTRALA_MACOS
    CHECK(stdfs::exists(profile));
#else
    CHECK_EQ(stdfs::exists(profile), !policy.fork || policy.network == SandboxPolicy::Network::loopback);
#endif
    auto c = run_capture(*w, {.timeout = 30s});
    stdfs::remove(profile, ec);
    if (!c) return r;
    r.started = true;
    r.status = c->status;
    r.out = c->head + c->tail;
    return r;
}

std::string q(const stdfs::path& p) { return "\"" + p.string() + "\""; }

}   // namespace

TEST(sandbox_is_available_here) {
    auto st = sandbox_available();
    if (!st) std::fputs(std::format("sandbox unavailable: {}\n", st.error().message).c_str(), stderr);
    REQUIRE(st.has_value());
}

TEST(sandbox_policy_limits_writes) {
    const auto dir = fresh_dir("writes");
    const auto ok_dir = dir / "ok";
    const auto ro_dir = dir / "ro";
    stdfs::create_directories(ok_dir);
    stdfs::create_directories(ro_dir);
    SandboxPolicy p;
    p.files = SandboxPolicy::Files::read_all;
    p.write = {ok_dir};
    p.seatbelt = "(version 1)\n(allow default)\n(deny file-write*)\n(allow file-write* (subpath " + q(ok_dir) +
                 ") (literal \"/dev/null\"))\n";
    auto a = run_in(p, {"/usr/bin/touch", (ok_dir / "x").string()}, dir, "a");
    REQUIRE(a.started);
    CHECK(a.status.success());
    CHECK(stdfs::exists(ok_dir / "x"));
    auto b = run_in(p, {"/usr/bin/touch", (ro_dir / "x").string()}, dir, "b");
    REQUIRE(b.started);
    CHECK(!b.status.success());
    CHECK(!stdfs::exists(ro_dir / "x"));
}

TEST(sandbox_policy_hides_paths) {
    const auto dir = fresh_dir("hide");
    const auto secret = dir / "secret";
    const auto open = dir / "open";
    stdfs::create_directories(secret / "again");
    stdfs::create_directories(open);
    write_text(secret / "key.txt", "SECRET-CONTENT");
    write_text(secret / "again" / "fine.txt", "FINE-CONTENT");
    write_text(open / "a.txt", "OPEN-CONTENT");
    SandboxPolicy p;
    p.files = SandboxPolicy::Files::write_all;
    p.hide = {secret};
    p.write = {secret / "again"};   // a more specific rule wins
    p.seatbelt = "(version 1)\n(allow default)\n(deny file-read* file-write* (subpath " + q(secret) +
                 "))\n(allow file-read* file-write* (subpath " + q(secret / "again") + "))\n";
    auto a = run_in(p, {"/bin/cat", (secret / "key.txt").string()}, dir, "a");
    REQUIRE(a.started);
    CHECK(!a.status.success());
    CHECK(a.out.find("SECRET-CONTENT") == std::string::npos);
    auto b = run_in(p, {"/bin/cat", (open / "a.txt").string()}, dir, "b");
    REQUIRE(b.started);
    CHECK(b.status.success());
    CHECK(b.out.find("OPEN-CONTENT") != std::string::npos);
    auto c = run_in(p, {"/bin/cat", (secret / "again" / "fine.txt").string()}, dir, "c");
    REQUIRE(c.started);
    CHECK(c.status.success());
    CHECK(c.out.find("FINE-CONTENT") != std::string::npos);
    auto d = run_in(p, {"/usr/bin/touch", (open / "new").string()}, dir, "d");   // write_all: writes elsewhere work
    REQUIRE(d.started);
    CHECK(d.status.success());
    auto e = run_in(p, {"/usr/bin/touch", (secret / "again" / "new").string()}, dir, "e");
    REQUIRE(e.started);
    CHECK(e.status.success());
    auto f = run_in(p, {"/usr/bin/touch", (secret / "new").string()}, dir, "f");
    REQUIRE(f.started);
    CHECK(!f.status.success());
    CHECK(!stdfs::exists(secret / "new"));
}

TEST(sandbox_profile_file_is_exclusive_and_paths_are_checked) {
    const auto dir = fresh_dir("exclusive");
    SandboxPolicy p;
    p.files = SandboxPolicy::Files::read_all;
    p.fork = false;   // (Linux writes a profile file only for a seccomp filter)
    p.seatbelt = "(version 1)\n(allow default)\n";
    SpawnOptions o;
    o.argv = {"/usr/bin/true"};
    write_text(dir / "exists.profile", "x");
    CHECK(!wrap_in_sandbox(o, p, dir / "exists.profile"));   // never overwrites an existing file
    CHECK(!wrap_in_sandbox(o, p, "relative.profile"));
    SpawnOptions none;
    CHECK(!wrap_in_sandbox(none, p, dir / "p.profile"));
    SpawnOptions missing;
    missing.argv = {"/definitely/not/here"};
    auto m = wrap_in_sandbox(missing, p, dir / "m.profile");
    REQUIRE(!m);
    CHECK_EQ(m.error().code, std::string("not_found"));
}

#if ASTRALA_LINUX
// --------------------------------------------------------------------------------------------- Linux (bubblewrap)

TEST(linux_listed_policy_shows_only_what_it_names) {
    const auto dir = fresh_dir("listed");
    const auto readable = dir / "readable";
    const auto unlisted = dir / "unlisted";
    const auto out = dir / "out";
    stdfs::create_directories(readable);
    stdfs::create_directories(unlisted);
    stdfs::create_directories(out);
    write_text(readable / "r.txt", "READABLE");
    write_text(unlisted / "u.txt", "UNLISTED");
    SandboxPolicy p;   // Files::listed
    p.read = {readable};
    p.write = {out};
    auto a = run_in(p, {"/bin/cat", (readable / "r.txt").string()}, dir, "a");
    REQUIRE(a.started);
    CHECK(a.status.success());
    CHECK(a.out.find("READABLE") != std::string::npos);
    auto b = run_in(p, {"/bin/cat", (unlisted / "u.txt").string()}, dir, "b");
    REQUIRE(b.started);
    CHECK(!b.status.success());
    CHECK(b.out.find("UNLISTED") == std::string::npos);
    auto c = run_in(p, {"/usr/bin/touch", (readable / "w").string()}, dir, "c");   // read-only
    REQUIRE(c.started);
    CHECK(!c.status.success());
    CHECK(!stdfs::exists(readable / "w"));
    auto d = run_in(p, {"/usr/bin/touch", (out / "w").string()}, dir, "d");
    REQUIRE(d.started);
    CHECK(d.status.success());
    CHECK(stdfs::exists(out / "w"));
    // The sandbox's own root and the folders bubblewrap made for the mount points are read-only (as Seatbelt refuses).
    auto r = run_in(p, {"/usr/bin/touch", "/escape", (dir / "escape").string()}, dir, "r");
    REQUIRE(r.started);
    CHECK(!r.status.success());
    CHECK(!stdfs::exists(dir / "escape"));
    // No home folder, no /etc beyond the loader's files, a private /tmp.
    if (const char* home = std::getenv("HOME"); home != nullptr && *home == '/' && std::string_view(home) != "/") {
        auto e = run_in(p, {"/bin/ls", home}, dir, "e");
        REQUIRE(e.started);
        CHECK(!e.status.success());
    }
    auto f = run_in(p, {"/bin/cat", "/etc/passwd"}, dir, "f");
    REQUIRE(f.started);
    CHECK(!f.status.success());
    auto g = run_in(p, {"/bin/ls", "-A", "/tmp"}, dir, "g");
    REQUIRE(g.started);
    CHECK(g.status.success());
    CHECK(g.out.empty());
}

TEST(linux_network_none_has_only_loopback) {
    // A private network namespace: no routes at all (the host has at least its default route), and no interface
    // that is up besides loopback (/proc/net/route lists routes of up interfaces only).
    const auto dir = fresh_dir("net");
    const auto routes = [](const std::string& text) {
        std::size_t n = 0;
        std::istringstream lines(text);
        std::string line;
        while (std::getline(lines, line)) {
            if (!line.empty() && !line.starts_with("Iface")) ++n;
        }
        return n;
    };
    std::ifstream host_in("/proc/net/route");
    const std::string host((std::istreambuf_iterator<char>(host_in)), std::istreambuf_iterator<char>());
    SandboxPolicy p;
    auto a = run_in(p, {"/bin/cat", "/proc/net/route"}, dir, "a");
    REQUIRE(a.started);
    CHECK(a.status.success());
    CHECK_EQ(routes(a.out), std::size_t{0});
    p.network = SandboxPolicy::Network::full;   // the host network: the same routes as outside
    auto b = run_in(p, {"/bin/cat", "/proc/net/route"}, dir, "b");
    REQUIRE(b.started);
    CHECK(b.status.success());
    CHECK_EQ(routes(b.out), routes(host));
    if (routes(host) == 0) std::fputs("NOTE linux_network_none_has_only_loopback: the host has no routes\n", stderr);
}

TEST(linux_fork_denied_by_seccomp_but_threads_work) {
    const auto dir = fresh_dir("fork");
    SandboxPolicy p;
    p.fork = false;
    auto a = run_in(p, {"/bin/sh", "-c", "echo SHELL-RAN; /usr/bin/true && echo FORKED"}, dir, "a");
    REQUIRE(a.started);
    CHECK(a.out.find("SHELL-RAN") != std::string::npos);   // the shell itself starts
    CHECK(a.out.find("FORKED") == std::string::npos);      // but cannot start another program
    CHECK(!a.status.success());
    p.fork = true;
    auto b = run_in(p, {"/bin/sh", "-c", "/usr/bin/true && echo FORKED"}, dir, "b");
    REQUIRE(b.started);
    CHECK(b.status.success());
    CHECK(b.out.find("FORKED") != std::string::npos);
    // An ordinary program runs normally under the filter (the C library and loader need no new processes).
    p.fork = false;
    p.read = {stdfs::path(proctest::child_program()).parent_path()};
    auto c = run_in(p, {proctest::child_program(), "exit", "7"}, dir, "c");
    REQUIRE(c.started);
    CHECK_EQ(c.status.returncode(), 7);
}

TEST(linux_sandbox_survives_nothing_after_kill) {
    const auto dir = fresh_dir("kill");
    SandboxPolicy p;
    p.read = {stdfs::path(proctest::child_program()).parent_path()};
    SpawnOptions o;
    o.argv = {proctest::child_program(), "fork_stay"};
    o.out = Stdio::pipe();
    auto w = wrap_in_sandbox(o, p, dir / "k.profile");
    REQUIRE(w.has_value());
    auto proc = Process::spawn(*w);
    REQUIRE(proc.has_value());
    LineReader r(proc->take_stdout());
    auto line = r.next(30s);
    REQUIRE(line && *line);
    // The pids printed are those of the sandbox's own pid namespace: find the real ones below bwrap.
    std::vector<pid_t> all;
    std::vector<pid_t> frontier{proc->pid()};
    while (!frontier.empty()) {
        std::vector<pid_t> next;
        for (pid_t q2 : frontier) {
            for (pid_t c : child_pids(q2)) {
                all.push_back(c);
                next.push_back(c);
            }
        }
        frontier = std::move(next);
    }
    CHECK(all.size() >= 4);   // bwrap's init, the child, its three forks (bwrap may run the program as pid 1)
    (void)proc->stop(200ms);
    for (pid_t pid : all) CHECK(proctest::gone_within(pid, 5s));
}

TEST(linux_sandbox_outlives_the_thread_that_started_it) {
    // bubblewrap's --die-with-parent is a per-thread death signal: a sandbox started from a worker thread must not
    // die when that thread ends (process.cpp starts sandboxes from a thread that lasts as long as the process).
    SandboxPolicy p;
    SpawnOptions o;
    o.argv = {"/bin/sh", "-c", "echo up; while :; do sleep 0.1; done"};
    o.out = Stdio::pipe();
    auto w = wrap_in_sandbox(o, p, proctest::scratch() / "thread.profile");
    REQUIRE(w.has_value());
    std::optional<Process> proc;
    std::thread([&] {
        auto s = Process::spawn(*w);
        if (s) proc.emplace(std::move(*s));
    }).join();
    REQUIRE(proc.has_value());
    LineReader r(proc->take_stdout());
    auto line = r.next(30s);
    REQUIRE(line && *line);
    std::this_thread::sleep_for(500ms);
    CHECK(proc->running());
    (void)proc->stop(2s);
    CHECK(!proc->running());
}

TEST(linux_stop_gives_the_sandboxed_program_its_sigterm) {
    // A SIGTERM to bubblewrap would end the sandbox at once; stop() sends it to the program inside, which shuts
    // down cleanly (its exit code comes back through bubblewrap).
    SandboxPolicy p;
    SpawnOptions o;
    o.argv = {"/bin/sh", "-c", "trap 'echo TERM; exit 7' TERM; echo up; while :; do sleep 0.1; done"};
    o.out = Stdio::pipe();
    auto w = wrap_in_sandbox(o, p, proctest::scratch() / "term.profile");
    REQUIRE(w.has_value());
    auto proc = Process::spawn(*w);
    REQUIRE(proc.has_value());
    LineReader r(proc->take_stdout());
    auto line = r.next(30s);
    REQUIRE(line && *line);
    const auto st = proc->stop(10s);
    CHECK(st.exited);
    CHECK_EQ(st.code, 7);
    auto term = r.next(5s);
    CHECK(term && *term && (*term)->text == "TERM");
}

TEST(linux_seatbelt_text_is_refused) {
    SpawnOptions o;
    o.argv = {"/usr/bin/true"};
    auto w = wrap_in_sandbox(o, std::string_view("(version 1)\n(allow default)\n"), proctest::scratch() / "never.sb");
    REQUIRE(!w);
    CHECK_EQ(w.error().code, std::string("unavailable"));
    CHECK(!stdfs::exists(proctest::scratch() / "never.sb"));
}

TEST(linux_bubblewrap_arguments) {
    SandboxPolicy p;
    p.read = {"/opt/models"};
    p.write = {"/var/tmp/job"};
    p.hide = {"/"};
    CHECK(!bubblewrap_arguments(p, "/usr/bin/true", {}, -1));   // hiding everything is not a policy
    p.hide = {"relative"};
    CHECK(!bubblewrap_arguments(p, "/usr/bin/true", {}, -1));
    p.hide.clear();
    auto a = bubblewrap_arguments(p, "/usr/bin/true", "/var/tmp/job", 3);
    REQUIRE(a.has_value());
    const auto has = [&](std::initializer_list<std::string_view> seq) {
        const std::vector<std::string_view> want(seq);
        for (std::size_t i = 0; i + want.size() <= a->size(); ++i) {
            bool same = true;
            for (std::size_t j = 0; j < want.size(); ++j) same = same && (*a)[i + j] == want[j];
            if (same) return true;
        }
        return false;
    };
    for (auto flag : {"--die-with-parent", "--new-session", "--unshare-user", "--unshare-pid", "--unshare-ipc",
                      "--unshare-uts", "--unshare-net"}) {
        CHECK(has({flag}));
    }
    CHECK(has({"--ro-bind-try", "/opt/models", "/opt/models"}));
    CHECK(has({"--bind-try", "/var/tmp/job", "/var/tmp/job"}));
    CHECK(has({"--proc", "/proc", "--dev", "/dev", "--tmpfs", "/tmp"}));
    CHECK(has({"--chdir", "/var/tmp/job"}));
    CHECK(has({"--seccomp", "3"}));
    CHECK(!has({"--ro-bind", "/", "/"}));
    CHECK(!has({"--bind", "/", "/"}));
    CHECK_EQ(a->back(), std::string("--"));
    p.network = SandboxPolicy::Network::loopback;
    auto b = bubblewrap_arguments(p, "/usr/bin/true", {}, -1);
    REQUIRE(b.has_value());
    CHECK(std::ranges::find(*b, std::string("--unshare-net")) == b->end());
    CHECK(std::ranges::find(*b, std::string("--seccomp")) == b->end());
}
#endif

#if ASTRALA_LINUX
TEST(linux_network_loopback_may_answer_but_not_connect) {
    // bash's /dev/tcp opens a connection with connect(): refused by the filter (EPERM) under Network::loopback,
    // "connection refused" by the closed port under Network::full.
    const auto dir = fresh_dir("loopback");
    if (::access("/usr/bin/bash", X_OK) != 0) {
        std::fputs("SKIP linux_network_loopback_may_answer_but_not_connect: no /usr/bin/bash\n", stderr);
        return;
    }
    SandboxPolicy p;
    p.network = SandboxPolicy::Network::loopback;
    auto a = run_in(p, {"/usr/bin/bash", "-c", "exec 3<>/dev/tcp/127.0.0.1/1"}, dir, "a");
    REQUIRE(a.started);
    CHECK(!a.status.success());
    CHECK(a.out.find("not permitted") != std::string::npos);
    p.network = SandboxPolicy::Network::full;
    auto b = run_in(p, {"/usr/bin/bash", "-c", "exec 3<>/dev/tcp/127.0.0.1/1"}, dir, "b");
    REQUIRE(b.started);
    CHECK(!b.status.success());
    CHECK(b.out.find("refused") != std::string::npos);
}
#endif
