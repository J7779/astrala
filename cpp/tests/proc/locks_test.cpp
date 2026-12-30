// Heavy-job gate and file locks. Ported: tests/unit/test_gpu_jobs.py (one at a time in arrival order; released
// when a job fails), tools/gpu_lock.py behaviour (cross-process flock, owner text).
#include <atomic>
#include <fstream>
#include <mutex>
#include <sstream>

#include "astrala/proc/locks.hpp"
#include "common.hpp"

using namespace astrala::proc;
using namespace std::chrono_literals;

TEST(heavy_jobs_run_one_at_a_time_in_arrival_order) {
    HeavyGate gate;
    std::mutex mu;
    std::vector<std::string> order;
    std::atomic<bool> release{false};   // a holds the gate until both others wait
    const auto job = [&](std::string name) {
        auto lease = gate.acquire("image", name);
        if (!lease) return;
        {
            std::lock_guard l(mu);
            order.push_back("start " + name);
        }
        const auto st = gate.status();
        if (!st.busy || st.kind != "image" || st.label != name) {
            std::lock_guard l(mu);
            order.push_back("bad status");
        }
        while (name == "a" && !release) std::this_thread::sleep_for(1ms);
        std::lock_guard l(mu);
        order.push_back("end " + name);
    };
    {
        const auto until = [&](auto ready) {
            for (int i = 0; i < 10000 && !ready(gate.status()); ++i) std::this_thread::sleep_for(1ms);
        };
        std::jthread a(job, "a");
        until([](const auto& st) { return st.busy; });
        std::jthread b(job, "b");
        until([](const auto& st) { return st.waiting == 1; });
        std::jthread c(job, "c");
        until([](const auto& st) { return st.waiting == 2; });
        CHECK_EQ(gate.status().waiting, std::size_t{2});
        release = true;
    }
    const std::vector<std::string> want = {"start a", "end a", "start b", "end b", "start c", "end c"};
    CHECK(order == want);
    const auto st = gate.status();
    CHECK(!st.busy);
    CHECK_EQ(st.waiting, std::size_t{0});
}

TEST(heavy_gate_is_released_when_a_job_fails) {
    HeavyGate gate;
    const auto failing = [&]() -> astrala::Status {
        auto lease = gate.acquire("video", "x");
        if (!lease) return astrala::fail("x", "x");
        return astrala::fail("boom", "the job failed");   // the lease is released on the way out
    };
    CHECK(!failing());
    auto next = gate.acquire("audio", "y", 1s);
    REQUIRE(next.has_value());
    CHECK_EQ(gate.status().kind, std::string("audio"));
    next->release();
    next->release();   // idempotent
    CHECK(!gate.status().busy);
}

TEST(heavy_gate_timeout_cancel_and_try_acquire) {
    HeavyGate gate;
    auto held = gate.try_acquire("image", "first");
    REQUIRE(held.has_value());
    CHECK(!gate.try_acquire("image", "second").has_value());
    auto t = gate.acquire("image", "late", 100ms);
    REQUIRE(!t);
    CHECK_EQ(t.error().code, std::string("timeout"));
    std::stop_source src;
    std::jthread stopper([&] {
        std::this_thread::sleep_for(100ms);
        src.request_stop();
    });
    auto c = gate.acquire("image", "stopped", std::chrono::milliseconds::max(), src.get_token());
    REQUIRE(!c);
    CHECK_EQ(c.error().code, std::string("cancelled"));
    // a waiter queued after the two that left still gets its turn
    std::atomic<bool> got{false};
    std::jthread waiter([&] {
        auto l = gate.acquire("image", "third", 5s);
        got = l.has_value();
    });
    std::this_thread::sleep_for(100ms);
    CHECK_EQ(gate.status().waiting, std::size_t{1});
    held->release();
    waiter.join();
    CHECK(got.load());
    auto again = gate.try_acquire("3d", "free again");
    CHECK(again.has_value());
    HeavyLease moved = std::move(*again);
    CHECK(moved.held());
    CHECK(!again->held());
}

TEST(heavy_label_is_cut_to_120_characters) {
    HeavyGate gate;
    std::string label;
    for (int i = 0; i < 200; ++i) label += "é";
    auto l = gate.acquire("image", label);
    REQUIRE(l.has_value());
    const auto st = gate.status();
    CHECK_EQ(st.label.size(), std::size_t{240});   // 120 two-byte characters, none cut in half
    CHECK(st.seconds >= 0.0);
    CHECK(&heavy_gate() == &heavy_gate());
}

TEST(heavy_gate_under_contention) {
    HeavyGate gate;
    std::atomic<int> inside{0};
    std::atomic<int> max_inside{0};
    std::atomic<int> done{0};
    {
        std::vector<std::jthread> threads;
        for (int t = 0; t < 8; ++t) {
            threads.emplace_back([&, t] {
                for (int i = 0; i < 25; ++i) {
                    auto l = (i % 5 == 4) ? gate.acquire("x", "y", 1ms) : gate.acquire("x", "y");
                    if (!l) continue;
                    const int now = ++inside;
                    int prev = max_inside.load();
                    while (now > prev && !max_inside.compare_exchange_weak(prev, now)) {
                    }
                    --inside;
                    ++done;
                    (void)t;
                }
            });
        }
    }
    CHECK_EQ(max_inside.load(), 1);
    CHECK(done.load() >= 160);
    CHECK(!gate.status().busy);
    CHECK_EQ(gate.status().waiting, std::size_t{0});
}

TEST(file_lock_in_one_process) {
    const auto path = proctest::scratch() / "test.lock";
    auto a = FileLock::try_lock(path);
    REQUIRE(a.has_value());
    auto b = FileLock::try_lock(path);
    REQUIRE(!b);
    CHECK_EQ(b.error().code, std::string("busy"));
    auto t = FileLock::lock(path, LockMode::exclusive, 150ms);
    REQUIRE(!t);
    CHECK_EQ(t.error().code, std::string("timeout"));
    CHECK(a->write_owner("4242 python demo").has_value());
    std::stringstream ss;
    ss << std::ifstream(path).rdbuf();
    CHECK_EQ(ss.str(), std::string("4242 python demo"));
    a->unlock();
    CHECK(!a->held());
    auto s1 = FileLock::try_lock(path, LockMode::shared);
    auto s2 = FileLock::try_lock(path, LockMode::shared);
    CHECK(s1.has_value());
    CHECK(s2.has_value());
    CHECK(!FileLock::try_lock(path, LockMode::exclusive));
    CHECK(!FileLock::try_lock(""));
    CHECK_EQ(gpu_lock_path("/r"), std::filesystem::path("/r/.test-data/gpu.lock"));
}

TEST(file_lock_across_processes) {
    const auto path = proctest::scratch() / "cross.lock";
    auto o = proctest::py({"flock_hold", path.string()});
    o.in = Stdio::pipe();
    o.out = Stdio::pipe();
    auto p = Process::spawn(o);
    REQUIRE(p.has_value());
    UniqueFd in = p->take_stdin();
    LineReader r(p->take_stdout());
    auto locked = r.next(30s);
    REQUIRE(locked && *locked);
    CHECK(!FileLock::try_lock(path));
    std::jthread release([&] {
        std::this_thread::sleep_for(300ms);
        in.reset();   // the child's stdin closes: it exits and the kernel drops its lock
    });
    const auto t0 = std::chrono::steady_clock::now();
    auto mine = FileLock::lock(path, LockMode::exclusive, 10s);
    REQUIRE(mine.has_value());
    CHECK(std::chrono::steady_clock::now() - t0 >= 250ms);
    CHECK(p->wait().success());
}
