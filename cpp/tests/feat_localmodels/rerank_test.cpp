// Rerank mode (imagegen.py Reranker) against the fake llama binary (fake_llama.cpp --rerank; never a real model).
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <format>
#include <thread>

#include "http/testenv.hpp"
#include "astrala/base/text.hpp"
#include "astrala/feat_localmodels/llamacpp.hpp"
#include "astrala/netclient/client.hpp"
#include "astrala/netclient/guard.hpp"
#include "fakes.hpp"
#include "support.hpp"
#include "util.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::feat_localmodels;
namespace sfs = std::filesystem;

namespace {

struct RerankRig {
    sfs::path root;
    std::atomic<int> starts{0};
    std::optional<app::Refusal> refusal;
    std::unique_ptr<LlamaReranker> rr;

    explicit RerankRig(const std::string& name, bool with_binary = true) : root(wp05::scratch(name)) {
        sfs::create_directories(root / "models");
        LlamaRerankerOptions o;
        o.runtime.root = root;
        o.runtime.runtime = root / "data" / "runtime";
        o.runtime.logs = root / "data" / "logs";
        o.runtime.no_engine_lookup = true;   // "not installed" even when a dev build of llama-server exists
        if (with_binary)
            o.runtime.command_override = LlamaCommand{{wp05::fake_llama()},
                                                      "fake"};
        o.model_roots = [r = root] { return std::vector<sfs::path>{r / "models"}; };
        o.before_start = [this](const Json&) {
            starts.fetch_add(1);
            return refusal;
        };
        o.ready_timeout = std::chrono::milliseconds(15000);
        o.stop_grace = std::chrono::milliseconds(500);
        rr = std::make_unique<LlamaReranker>(std::move(o));
    }
    ~RerankRig() {
        if (rr) rr->stop();
    }
    std::string model(const std::string& name = "r.gguf", const std::string& mode = "") {
        const auto p = root / "models" / name;
        wp05::write(p, "GGUF" + std::string(64, '\0'));
        if (!mode.empty()) wp05::write(sfs::path(p.string() + ".mode"), mode);
        return p.string();
    }
    std::string log() const { return wp05::read(root / "data" / "logs" / "rerank.log"); }
};

const std::vector<std::string> kDocs{"a cat sat", "dog", "x"};

void check_scores(const std::vector<double>& s) {
    REQUIRE(s.size() == 3u);
    CHECK(std::abs(s[0] - (0.09 + 0.5)) < 1e-9);   // input order although the server answers in reverse
    CHECK(std::abs(s[1] - 0.03) < 1e-9);
    CHECK(std::abs(s[2] - 0.01) < 1e-9);
}

bool gone(int pid) {
    for (int i = 0; i < 60; ++i) {
        if (test_kill0(pid) != 0) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return false;
}

}   // namespace

TEST(rerank_scores_key_guardian_and_gate) {
    RerankRig rig("rerank_basic");
    const auto m = rig.model();
    auto s = rig.rr->scores(m, "cat", kDocs, {});
    REQUIRE(s.has_value());
    check_scores(*s);
    CHECK_EQ(rig.starts.load(), 1);   // check_before_start("load", ...) before the child started
    const auto pid = rig.rr->pid();
    REQUIRE(pid.has_value());
    // Same model again: the same child, no second start.
    REQUIRE(rig.rr->scores(m, "cat", kDocs, {}).has_value());
    CHECK_EQ(rig.starts.load(), 1);
    CHECK(rig.rr->pid() == pid);
    CHECK(sfs::is_directory(rig.root / "data" / "runtime" / "engine-config"));   // its own llama.cpp configuration folder
    // The key file is 0600 under runtime/ and the child refuses requests without the key (another loopback client).
    sfs::path key;
    for (const auto& e : sfs::directory_iterator(rig.root / "data" / "runtime"))
        if (e.path().extension() == ".key") key = e.path();
    REQUIRE(!key.empty());
#if ASTRALA_WINDOWS   // no POSIX mode bits: the key file is private through its DACL
    CHECK(sfs::is_regular_file(key));
#else
    struct stat sb {};
    REQUIRE(::stat(key.c_str(), &sb) == 0);
    CHECK_EQ(sb.st_mode & 0777, 0600u);
#endif
    auto pol = netclient::Policy::local_owner();
    pol.allowed_hosts = {"127.0.0.1"};
    netclient::Client other(std::move(pol));
    netclient::Request r;
    r.method = "POST";
    r.url = std::format("http://127.0.0.1:{}/v1/rerank", rig.rr->port());
    r.headers.push_back({"Content-Type", "application/json"});
    r.body = R"({"query": "cat", "documents": ["a"]})";
    auto no_key = other.fetch(r, netclient::Limits{});
    REQUIRE(no_key.has_value());
    CHECK_EQ(no_key->status, 401);
    r.headers.push_back({"Authorization", "Bearer guessed"});
    auto wrong = other.fetch(r, netclient::Limits{});
    REQUIRE(wrong.has_value());
    CHECK_EQ(wrong->status, 401);
    // Loopback only, with the rerank flags and the key file on its command line; a guardian watches it.
    proc::SpawnOptions o;
    o.argv = {"/bin/ps", "-axo", "pid=,command="};
    o.env = proc::Environment::engine();
    proc::CaptureLimits lim;
    lim.head_bytes = 16u << 20;
    auto ps = proc::run_capture(o, lim);
    REQUIRE(ps.has_value());
    CHECK(ps->head.find(std::format("--astrala-guardian {} {}", ::getpid(), *pid)) != std::string::npos);
    CHECK(ps->head.find(std::format("--rerank --host 127.0.0.1 --port {} --api-key-file {}", rig.rr->port(), key.string())) !=
          std::string::npos);
    // Another model restarts the child (and passes the gate again).
    const auto m2 = rig.model("r2.gguf");
    REQUIRE(rig.rr->scores(m2, "cat", kDocs, {}).has_value());
    CHECK_EQ(rig.starts.load(), 2);
    CHECK(gone(*pid));
    CHECK(!sfs::exists(key));
    rig.rr->stop();
    CHECK(!rig.rr->alive());
}

TEST(rerank_refusals_before_any_process) {
    RerankRig rig("rerank_refuse");
    auto expect = [&](const std::string& path, int status, std::string_view text) {
        auto s = rig.rr->scores(path, "q", kDocs, {});
        REQUIRE(!s.has_value());
        CHECK_EQ(s.error().status, status);
        if (s.error().message.find(text) == std::string::npos) std::fprintf(stderr, "  %s -> %s\n", path.c_str(), s.error().message.c_str());
        CHECK(s.error().message.find(text) != std::string::npos);
    };
    const std::string forbidden = "The reranker model must be a GGUF file in the model library.";
    wp05::write(rig.root / "outside" / "x.gguf", "GGUF");
    expect((rig.root / "outside" / "x.gguf").string(), 403, forbidden);                 // outside the model folders
    expect((rig.root / "models" / ".." / "outside" / "x.gguf").string(), 403, forbidden);
    sfs::create_symlink(rig.root / "outside" / "x.gguf", rig.root / "models" / "link.gguf");
    expect((rig.root / "models" / "link.gguf").string(), 403, forbidden);               // a link that leaves the folder
    wp05::write(rig.root / "models" / "w.safetensors", "x");
    expect((rig.root / "models" / "w.safetensors").string(), 403, forbidden);           // not GGUF
    wp05::write(rig.root / "models" / "w.bin", "\x80\x04N.");
    expect((rig.root / "models" / "w.bin").string(), 403, forbidden);                   // pickle format
    expect("https://huggingface.co/org/r/resolve/main/r.gguf", 403, forbidden);        // remote path
    expect("models/r.gguf", 403, forbidden);                                            // relative
    expect((rig.root / "models" / "missing.gguf").string(), 403, forbidden);
    wp05::write(rig.root / "models" / "pickled.gguf", std::string("\x80\x04N.", 4) + "rest");
    expect((rig.root / "models" / "pickled.gguf").string(), 422, "pickle");             // pickle content under a .gguf name
    CHECK_EQ(rig.starts.load(), 0);
    CHECK(!rig.rr->pid().has_value());
    CHECK(!sfs::exists(rig.root / "data" / "logs" / "rerank.log"));
    // The licence gate's refusal: nothing starts.
    rig.refusal = app::Refusal{402, "This licence does not include local models."};
    const auto m = rig.model();
    expect(m, 402, "This licence does not include local models.");
    CHECK(!rig.rr->pid().has_value());
    CHECK(!sfs::exists(rig.root / "data" / "logs" / "rerank.log"));
}

TEST(rerank_without_llama_cpp) {
    RerankRig rig("rerank_nobin", false);
    auto s = rig.rr->scores(rig.model(), "q", kDocs, {});
    REQUIRE(!s.has_value());
    CHECK_EQ(s.error().status, 503);
    CHECK_EQ(s.error().message, std::string("llama.cpp is not installed, so reranking is not available."));
}

TEST(rerank_start_failures) {
    RerankRig rig("rerank_fail");
    auto s = rig.rr->scores(rig.model("crash.gguf", "crash_start"), "q", kDocs, {});
    REQUIRE(!s.has_value());
    CHECK_EQ(s.error().status, 500);
    CHECK_EQ(s.error().message, std::string("The reranker failed to start (see logs/rerank.log)."));
    CHECK(rig.log().find("failed to load model") != std::string::npos);
    CHECK(!rig.rr->alive());
    RerankRig slow("rerank_never");
    LlamaRerankerOptions o;   // a child that never answers /health: 504 and stopped
    o.runtime.root = slow.root;
    o.runtime.runtime = slow.root / "data" / "runtime";
    o.runtime.logs = slow.root / "data" / "logs";
    o.runtime.command_override = LlamaCommand{{wp05::fake_llama()}, "fake"};
    o.model_roots = [r = slow.root] { return std::vector<sfs::path>{r / "models"}; };
    o.ready_timeout = std::chrono::milliseconds(1500);
    o.stop_grace = std::chrono::milliseconds(300);
    LlamaReranker never(std::move(o));
    auto t = never.scores(slow.model("w.gguf", "wrong_port"), "q", kDocs, {});
    REQUIRE(!t.has_value());
    CHECK_EQ(t.error().status, 504);
    CHECK_EQ(t.error().message, std::string("The reranker did not become ready in time."));
    CHECK(!never.alive());
}

TEST(rerank_child_is_sandboxed) {
    RerankRig rig("rerank_probe");
    REQUIRE(rig.rr->scores(rig.model("p.gguf", "probe"), "q", kDocs, {}).has_value());
    const auto log = rig.log();
    CHECK(log.find("probe write denied") != std::string::npos);   // the data folder is not writable
    CHECK(log.find("probe net denied") != std::string::npos);     // no outbound network beyond loopback
    CHECK(!sfs::exists(rig.root / "data" / "probe.txt"));
}

TEST(rerank_idle_reap_and_group_kill) {
    RerankRig rig("rerank_reap");
    REQUIRE(rig.rr->scores(rig.model(), "q", kDocs, {}).has_value());
    const int pid = rig.rr->pid().value_or(0);
    CHECK(!rig.rr->reap(0));                          // 0 = keep
    CHECK(!rig.rr->reap(3600));                       // not idle long enough
    CHECK(rig.rr->reap(1, now_seconds() + 100));
    CHECK(!rig.rr->alive());
    CHECK(gone(pid));
    // A child that ignores SIGTERM and has a grandchild: both are killed (its own session, whole group).
    REQUIRE(rig.rr->scores(rig.model("g.gguf", "grandchild"), "q", kDocs, {}).has_value());
    const int child = rig.rr->pid().value_or(0);
    int grand = 0;
    for (auto line : text::split(rig.log(), '\n'))
        if (line.starts_with("grandchild ")) grand = text::parse_int<int>(line.substr(11)).value_or(0);
#if ASTRALA_LINUX
    // In the bubblewrap sandbox the printed pid is one of the sandbox's own pid namespace: find the real `sleep`.
    if (grand > 0) {
        grand = 0;
        std::vector<pid_t> todo = astrala::proc::child_pids(child);
        while (!todo.empty() && grand == 0) {
            const pid_t p = todo.back();
            todo.pop_back();
            std::error_code ec;
            if (sfs::read_symlink(std::format("/proc/{}/exe", p), ec).filename() == "sleep") grand = p;
            for (pid_t k : astrala::proc::child_pids(p)) todo.push_back(k);
        }
    }
#endif
    REQUIRE(grand > 0);
    CHECK(test_kill0(grand) == 0);
    rig.rr->stop();
    CHECK(gone(child));
    CHECK(gone(grand));
}

TEST(rerank_concurrent_calls) {
    RerankRig rig("rerank_threads");
    const auto m = rig.model();
    std::atomic<int> ok{0};
    {
        std::vector<std::jthread> ts;
        for (int t = 0; t < 4; ++t)
            ts.emplace_back([&] {
                for (int i = 0; i < 5; ++i) {
                    auto s = rig.rr->scores(m, "cat", kDocs, {});
                    if (s && s->size() == 3 && std::abs((*s)[0] - 0.59) < 1e-9) ok.fetch_add(1);
                }
            });
        std::jthread reaper([&] {
            for (int i = 0; i < 20; ++i) (void)rig.rr->reap(3600);
        });
    }
    CHECK_EQ(ok.load(), 20);
    CHECK_EQ(rig.starts.load(), 1);
}
