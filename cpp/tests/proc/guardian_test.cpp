// Guardian (children die with the server even on SIGKILL), parent watch, built-in modes.
// Ported behaviour: astrala/guardian.py, tests/unit/test_bundled_app.py (ASTRALA_PARENT_PID of a gone process).
#include <signal.h>
#include <stdlib.h>
#include <unistd.h>

#include <atomic>

#include "astrala/proc/guardian.hpp"
#include "common.hpp"

using namespace astrala::proc;
using namespace std::chrono_literals;

TEST(guardian_kills_the_grandchild_when_the_parent_is_sigkilled) {
    auto self = current_executable();
    REQUIRE(self.has_value());
    SpawnOptions o;
    o.argv = {self->string(), "--test-guardian-parent"};
    o.out = Stdio::pipe();
    o.group = Group::new_session;
    o.kill_group_on_exit = false;   // prove the guardian, not the group kill, does the work
    auto parent = Process::spawn(o);
    REQUIRE(parent.has_value());
    LineReader r(parent->take_stdout());
    auto line = r.next(30s);
    REQUIRE(line && *line);
    const auto pids = proctest::parse_pids((*line)->text);
    REQUIRE(pids.size() == 2);
    const pid_t child = pids[0];
    const pid_t guardian = pids[1];
    CHECK(pid_alive(child));
    CHECK(pid_alive(guardian));
    CHECK(parent->signal(SIGKILL).has_value());
    CHECK_EQ(parent->wait().signal, SIGKILL);
    const bool child_gone = proctest::gone_within(child, 15s);
    CHECK(child_gone);
    const bool guardian_gone = proctest::gone_within(guardian, 10s);
    CHECK(guardian_gone);
    if (!child_gone) ::kill(child, SIGKILL);
    if (!guardian_gone) ::kill(guardian, SIGKILL);
}

TEST(guardian_exits_quietly_when_the_child_ends_first) {
    SpawnOptions o;
    o.argv = {"/bin/sleep", "0.3"};
    auto child = Process::spawn(o);
    REQUIRE(child.has_value());
    auto g = launch_guardian(child->pid());
    REQUIRE(g.has_value());
    CHECK(child->wait().success());
    auto st = g->wait_for(10s);
    REQUIRE(st.has_value());
    CHECK(st->success());
}

TEST(guardian_stops_child_group_when_parent_is_already_gone) {
    // run_guardian in-process with a parent pid that has exited: the child (a group leader) is stopped at once.
    SpawnOptions gone;
    gone.argv = {"/usr/bin/true"};
    auto dead = Process::spawn(gone);
    REQUIRE(dead.has_value());
    const pid_t dead_pid = dead->pid();
    (void)dead->wait();
    SpawnOptions o;
    o.argv = {"/bin/sleep", "30"};
    auto child = Process::spawn(o);
    REQUIRE(child.has_value());
    if (pid_alive(dead_pid)) return;   // pid reused at once (very unlikely): nothing to prove
    CHECK_EQ(run_guardian(dead_pid, child->pid()), 0);
    auto st = child->wait_for(5s);
    REQUIRE(st.has_value());
    CHECK_EQ(st->signal, SIGTERM);
}

TEST(builtin_modes_dispatch) {
    std::array<char, 8> a0{"prog"};
    std::array<char, 8> a1{"--other"};
    std::array<char*, 3> plain{a0.data(), a1.data(), nullptr};
    CHECK(!run_builtin_mode(2, plain.data()).has_value());
    CHECK(!run_builtin_mode(1, plain.data()).has_value());
    std::string g(kGuardianMode);
    std::string bad = "12x";
    std::string one = "1";
    std::array<char*, 5> invalid{a0.data(), g.data(), bad.data(), one.data(), nullptr};
    CHECK_EQ(run_builtin_mode(4, invalid.data()).value_or(-1), 2);
    std::array<char*, 4> short_args{a0.data(), g.data(), one.data(), nullptr};
    CHECK_EQ(run_builtin_mode(3, short_args.data()).value_or(-1), 2);
    CHECK_EQ(run_guardian(1, 5), 2);
}

TEST(parent_pid_from_env_rules) {
    ::unsetenv("ASTRALA_PARENT_PID");
    CHECK(!parent_pid_from_env());
    for (const char* bad : {"", "1", "0", "-5", "12a", " 12", "99999999999"}) {
        ::setenv("ASTRALA_PARENT_PID", bad, 1);
        CHECK(!parent_pid_from_env());
    }
    ::setenv("ASTRALA_PARENT_PID", "4242", 1);
    CHECK_EQ(parent_pid_from_env().value_or(0), 4242);
    ::unsetenv("ASTRALA_PARENT_PID");
}

TEST(parent_watch_fires_when_the_process_exits) {
    SpawnOptions o;
    o.argv = {"/bin/sleep", "0.3"};
    auto p = Process::spawn(o);
    REQUIRE(p.has_value());
    std::atomic<int> calls{0};
    const auto t0 = std::chrono::steady_clock::now();
    {
        ParentWatch w(p->pid(), [&] { ++calls; });
        // The exit event wakes the watcher although the process stays a zombie until we reap it below.
        while (calls.load() == 0 && std::chrono::steady_clock::now() - t0 < 10s) std::this_thread::sleep_for(20ms);
    }
    CHECK_EQ(calls.load(), 1);
    CHECK(std::chrono::steady_clock::now() - t0 < 3s);
    (void)p->wait();
    // a pid that is already gone fires at once (test_bundled_app.py: the server stops)
    std::atomic<int> gone{0};
    {
        ParentWatch w(p->pid(), [&] { ++gone; }, 50ms);
        const auto t1 = std::chrono::steady_clock::now();
        while (gone.load() == 0 && std::chrono::steady_clock::now() - t1 < 5s) std::this_thread::sleep_for(20ms);
    }
    CHECK_EQ(gone.load(), 1);
}

TEST(parent_watch_of_a_live_process_stops_promptly) {
    std::atomic<int> calls{0};
    const auto t0 = std::chrono::steady_clock::now();
    {
        ParentWatch w(::getpid(), [&] { ++calls; });
        std::this_thread::sleep_for(150ms);
    }
    CHECK_EQ(calls.load(), 0);
    CHECK(std::chrono::steady_clock::now() - t0 < 1s);
}
