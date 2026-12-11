// WP-16 concurrency (the ThreadSanitizer run): git calls from several threads (shared global-settings cache), and
// interpreter jobs starting, being cancelled and the registry shutting down while they run.
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

#include "astrala/feat_devtools/gitops.hpp"
#include "astrala/feat_devtools/interpreter.hpp"
#include "rig.hpp"
#include "test.hpp"

namespace git = astrala::feat_devtools::git;
namespace ip = astrala::feat_devtools::interpreter;
using astrala::Json;
using namespace wp16;
using namespace std::chrono_literals;

TEST(concurrent_git_calls) {
    std::vector<stdfs::path> repos;
    for (int i = 0; i < 3; ++i) repos.push_back(make_repo("conc"));
    const auto data = fresh("conc-data");
    std::atomic<int> failures{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 6; ++t) {
        threads.emplace_back([&, t] {
            const auto& repo = repos[static_cast<std::size_t>(t) % repos.size()];
            for (int i = 0; i < 4; ++i) {
                if (t == 0 && i == 2) git::clear_global_cache();
                if (!git::status(repo)) failures.fetch_add(1);
                if (!git::log(repo, 5, std::nullopt)) failures.fetch_add(1);
                if (!git::diff(repo, false, std::nullopt, data)) failures.fetch_add(1);
            }
        });
    }
    for (auto& th : threads) th.join();
    CHECK_EQ(failures.load(), 0);
}

TEST(concurrent_interpreter_start_cancel_shutdown) {
    auto [ok, why] = ip::Interpreter::available();
    const std::string prog = ASTRALA_INTERPRETER_PROGRAM;
    if (!ok || prog.empty() || ::access(prog.c_str(), X_OK) != 0) {
        std::fprintf(stderr, "SKIP: %s\n", why.c_str());
        return;
    }
    ip::Runtime rt;
    rt.program = prog;
    const auto base = fresh("conc-interp");
    rt.data_dir = (base / "data").string();
    rt.temp_root = base / "tmp";
    rt.profile_dir = base / "profiles";
    stdfs::create_directories(rt.temp_root);
    stdfs::create_directories(rt.profile_dir);
    ip::Interpreter in;
    std::vector<std::thread> threads;
    std::atomic<int> finished{0};
    std::vector<std::stop_source> stops(4);
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&, t] {
            auto r = in.run(rt, Json(t % 2 ? "while (true) {}\n" : "let s = 0; for (let i = 0; i < 1000; i++) s += i; console.log(s);\n"), Json(), 30, 1024,
                            stops[static_cast<std::size_t>(t)].get_token());
            ip::cleanup(r);
            finished.fetch_add(1);
        });
    }
    std::this_thread::sleep_for(1500ms);
    stops[1].request_stop();
    std::this_thread::sleep_for(300ms);
    in.shutdown();   // kills job 3 (still sleeping)
    for (auto& th : threads) th.join();
    CHECK_EQ(finished.load(), 4);
    CHECK_EQ(in.running(), 0u);
}
