// Fitting llama.cpp models into the Mac's memory (memfit.hpp) and the running memory watch of the provider: the
// 1 GiB reserve. The estimator and the memory reading are fakes, so every decision is checked exactly.
#include <algorithm>
#include <format>
#include <thread>

#include "astrala/base/text.hpp"
#include "astrala/feat_localmodels/llamacpp.hpp"
#include "astrala/feat_localmodels/memfit.hpp"
#include "astrala/proc/memguard.hpp"
#include "fakes.hpp"
#include "support.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::feat_localmodels;
namespace fs = std::filesystem;

namespace {

constexpr std::uint64_t MiB = std::uint64_t{1} << 20;
constexpr std::uint64_t GiB = std::uint64_t{1} << 30;

struct FakeMemory {
    std::uint64_t available;
    explicit FakeMemory(std::uint64_t avail) : available(avail) {
        proc::set_memory_source([this]() -> Result<proc::SystemMemory> {
            proc::SystemMemory m;
            m.total = 64 * GiB;
            m.available = available;
            m.used = m.total - available;
            m.page_size = 16384;
            return m;
        });
    }
    ~FakeMemory() { proc::set_memory_source({}); }
    FakeMemory(const FakeMemory&) = delete;
    FakeMemory& operator=(const FakeMemory&) = delete;
};

// A model like Qwen4-35B-A3B as llama-fit-params measured it: 34 GiB of weights, 25 KiB of context per token, 2 GiB
// of compute. Records every call.
struct FakeEstimator {
    std::vector<std::vector<std::string>> calls;
    std::uint64_t weights = 34 * GiB;
    FitEstimator fn() {
        return [this](const std::vector<std::string>& args) -> std::optional<FitEstimate> {
            calls.push_back(args);
            const std::int64_t ctx = last_ctx(args).value_or(262144);
            return FitEstimate{weights, static_cast<std::uint64_t>(ctx) * 25 * 1024, 2 * GiB};
        };
    }
};

std::uint64_t need_at(std::int64_t ctx, std::uint64_t extras = 0) {
    return 34 * GiB + static_cast<std::uint64_t>(ctx) * 25 * 1024 + 2 * GiB + extras;
}

FitRequest request(std::uint64_t spare, std::int64_t ctx) {
    FitRequest r;
    r.server_args = {"--model", "/m.gguf", "--ctx-size", std::to_string(ctx), "--host", "127.0.0.1", "--mmproj", "/p.gguf"};
    r.spare = spare;
    r.default_ctx = 262144;
    r.model_file = 34 * GiB;
    return r;
}

}   // namespace

TEST(parse_fit_print_sums_devices_and_host) {
    auto e = parse_fit_print("MTL0 20628 3263 2163 \nHost 13700 0 420 \n");
    REQUIRE(e.has_value());
    CHECK_EQ(e->model, (20628 + 13700) * MiB);
    CHECK_EQ(e->context, 3263 * MiB);
    CHECK_EQ(e->compute, (2163 + 420) * MiB);
    CHECK_EQ(e->total(), (20628 + 13700 + 3263 + 2163 + 420) * MiB);
    // Log lines and malformed lines are ignored; no device line at all is no answer.
    auto noisy = parse_fit_print("0.00.058 I llama_fit_params: printing\nMTL0 1 2 3\nweird 1 2\nHost x 1 1\n");
    REQUIRE(noisy.has_value());
    CHECK_EQ(noisy->total(), 6 * MiB);
    CHECK(!parse_fit_print("").has_value());
    CHECK(!parse_fit_print("0.00.060 E gguf_init_from_file: failed to open GGUF file\n").has_value());
}

TEST(fit_args_keeps_only_options_the_estimator_takes) {
    const std::vector<std::string> server{"--model", "/m.gguf", "--host", "127.0.0.1", "--port", "1234", "--ctx-size", "8192",
                                          "--mmproj", "/p.gguf", "--spec-draft-model", "/d.gguf", "-ub", "2048", "--kv-unified",
                                          "--cache-type-k", "q8_0", "--swa-full", "--api-key-file", "/k", "--parallel", "4",
                                          "--cache-ram", "100", "--flash-attn", "on", "-ngl", "99"};
    const std::vector<std::string> want{"--model", "/m.gguf", "--ctx-size", "8192", "-ub", "2048", "--cache-type-k", "q8_0",
                                        "--swa-full", "--parallel", "4", "--flash-attn", "on", "-ngl", "99"};
    CHECK(fit_args(server) == want);
    CHECK_EQ(last_ctx(std::vector<std::string>{"-c", "100", "--ctx-size", "4096"}).value_or(0), 4096);
    CHECK(!last_ctx(std::vector<std::string>{"--model", "x"}).has_value());
    // An option at the very end without its value is dropped, never read past the end.
    CHECK(fit_args(std::vector<std::string>{"--ctx-size"}).empty());
}

TEST(plan_keeps_the_context_and_gives_the_cache_what_is_left) {
    FakeEstimator est;
    auto r = request(need_at(131072) + 20 * GiB, 131072);
    auto p = plan_fit(r, est.fn(), "big");
    REQUIRE(p.has_value());
    CHECK_EQ(p->ctx, 131072);
    CHECK(p->estimated);
    CHECK_EQ(p->need, need_at(131072));
    CHECK_EQ(p->cache_ram_mib, kDefaultCacheRamMiB);   // 20 GiB left: the full 8 GiB prompt cache
    CHECK(p->warnings.empty());
    // The estimator saw only the options it accepts (no --host / --mmproj).
    REQUIRE(!est.calls.empty());
    CHECK(std::ranges::find(est.calls.front(), "--host") == est.calls.front().end());
    CHECK(std::ranges::find(est.calls.front(), "--mmproj") == est.calls.front().end());

    // 3 GiB left: the cache gets 3072 MiB and says so.
    auto tight = plan_fit(request(need_at(131072) + 3 * GiB, 131072), est.fn(), "big");
    REQUIRE(tight.has_value());
    CHECK_EQ(tight->ctx, 131072);
    CHECK_EQ(tight->cache_ram_mib, 3072);
    REQUIRE(tight->warnings.size() == 1u);
    CHECK(tight->warnings[0].find("Prompt cache limited to 3072 MiB") != std::string::npos);

    // 100 MiB left: under kMinCacheRamMiB, the cache is off.
    auto off = plan_fit(request(need_at(131072) + 100 * MiB, 131072), est.fn(), "big");
    REQUIRE(off.has_value());
    CHECK_EQ(off->cache_ram_mib, 0);
    CHECK(off->warnings.back().find("switched off") != std::string::npos);

    // The preset's own smaller cache is kept; "no limit" (-1) is capped at llama.cpp's default.
    auto own = request(need_at(131072) + 20 * GiB, 131072);
    own.cache_ram_mib = 1024;
    CHECK_EQ(plan_fit(own, est.fn(), "big")->cache_ram_mib, 1024);
    own.cache_ram_mib = -1;
    CHECK_EQ(plan_fit(own, est.fn(), "big")->cache_ram_mib, kDefaultCacheRamMiB);
}

TEST(plan_lowers_the_context_to_the_largest_that_fits) {
    FakeEstimator est;
    // The user's case: 131072 tokens asked, but only room for about 40000.
    const std::uint64_t spare = need_at(40000);
    auto p = plan_fit(request(spare, 131072), est.fn(), "Qwen4-35B");
    REQUIRE(p.has_value());
    CHECK_EQ(p->ctx % 1024, 0);
    CHECK(p->ctx >= 40000 - 1024 && p->ctx <= 40000);
    CHECK(p->need <= spare);
    CHECK(need_at(p->ctx + 1024) > spare);               // the next step up would not fit
    CHECK_EQ(p->cache_ram_mib, 0);                       // nothing left for the prompt cache
    REQUIRE(!p->warnings.empty());
    CHECK(p->warnings[0].find("Context lowered from 131072 to") != std::string::npos);
    CHECK(est.calls.size() < 25u);                       // a binary search, not a scan

    // With extras (projector, draft model) the context has to shrink further.
    auto with_extras = request(spare, 131072);
    with_extras.extras = 512 * MiB;
    auto q = plan_fit(with_extras, est.fn(), "Qwen4-35B");
    REQUIRE(q.has_value());
    CHECK(q->ctx < p->ctx);
    CHECK(q->need <= spare);

    // No context in the args: the model's trained context is the starting point.
    auto r = request(need_at(65536), 0);
    r.server_args = {"--model", "/m.gguf"};
    auto d = plan_fit(r, est.fn(), "m");
    REQUIRE(d.has_value());
    CHECK(d->ctx <= 65536 && d->ctx > 60000);
    CHECK(d->warnings[0].find("from 262144") != std::string::npos);
}

TEST(plan_refuses_a_model_that_cannot_fit) {
    FakeEstimator est;
    auto p = plan_fit(request(30 * GiB, 131072), est.fn(), "Qwen4-35B");   // the weights alone are 34 GiB
    REQUIRE(!p.has_value());
    CHECK_EQ(p.error().code, std::string("memory"));
    CHECK(p.error().message.find("Qwen4-35B") != std::string::npos);
    CHECK(p.error().message.find("4096-token context") != std::string::npos);
    CHECK(p.error().message.find("1 GB free") != std::string::npos);
    // A context already under the floor is not raised to it.
    auto small = plan_fit(request(need_at(2048) - 1, 2048), est.fn(), "m");
    REQUIRE(!small.has_value());
    CHECK(small.error().message.find("2048-token context") != std::string::npos);
    CHECK(plan_fit(request(need_at(2048), 2048), est.fn(), "m").has_value());
}

TEST(plan_without_an_estimate_checks_the_files) {
    FitEstimator none = [](const std::vector<std::string>&) -> std::optional<FitEstimate> { return std::nullopt; };
    auto r = request(40 * GiB, 131072);
    r.extras = GiB;
    auto p = plan_fit(r, none, "m");
    REQUIRE(p.has_value());
    CHECK(!p->estimated);
    CHECK_EQ(p->ctx, 0);                                 // the context is left as it was
    CHECK_EQ(p->need, 35 * GiB);
    CHECK(p->warnings[0].find("could not estimate") != std::string::npos);
    r.spare = 34 * GiB;
    CHECK(!plan_fit(r, none, "m").has_value());
    CHECK(!plan_fit(r, FitEstimator{}, "m").has_value());   // no estimator at all: the same file check
}

TEST(apply_fit_appends_the_last_word) {
    FitPlan p;
    p.ctx = 40960;
    p.cache_ram_mib = 0;
    const auto args = apply_fit({"--ctx-size", "131072"}, p);
    CHECK(args == (std::vector<std::string>{"--ctx-size", "131072", "--ctx-size", "40960", "--cache-ram", "0"}));
    CHECK_EQ(last_ctx(args).value_or(0), 40960);
    p.ctx = 0;
    CHECK(apply_fit({}, p) == (std::vector<std::string>{"--cache-ram", "0"}));
}

namespace {

struct Rig {
    fs::path root;
    std::shared_ptr<Presets> presets;
    LlamaRuntimeConfig config;
    std::unique_ptr<LlamaCppProvider> provider;
    FakeEstimator est;

    Rig(const std::string& name, bool watch) : root(wp05::scratch(name)) {
        fs::create_directories(root / "models");
        presets = std::make_shared<Presets>(root / "data" / "models.ini");
        config.root = root;
        config.runtime = root / "data" / "runtime";
        config.logs = root / "data" / "logs";
        config.command_override = LlamaCommand{{wp05::fake_llama()}, "fake"};
        config.memory_watch = watch;
        config.fit_estimator = est.fn();
        provider = std::make_unique<LlamaCppProvider>(presets, config);
    }
    ~Rig() {
        if (provider) provider->shutdown();
    }
    void add(const std::string& name, KeyValues extra = {}) {
        const auto file = root / "models" / (text::replace_all(name, "/", "_") + ".gguf");
        wp05::write(file, "GGUF");
        KeyValues kv{{"model", file.string()}, {"ctx-size", "131072"}};
        for (auto& e : extra) kv.push_back(std::move(e));
        (void)presets->ensure(name, kv, "");
    }
    std::string wait_state(const std::string& name, const std::string& leaving = "loading") {
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(15);
        std::string s;
        while (std::chrono::steady_clock::now() < until) {
            s = provider->status(name)["state"].str();
            if (s != leaving) return s;
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        return s;
    }
};

}   // namespace

TEST(provider_fits_the_command_line) {
    Rig rig("memfit_cmd", false);
    wp05::write(rig.root / "models" / "proj.gguf", std::string(1000, 'p'));
    wp05::write(rig.root / "models" / "lora.gguf", std::string(500, 'l'));
    rig.add("org/big", {{"mmproj", (rig.root / "models" / "proj.gguf").string()},
                        {"lora-scaled", (rig.root / "models" / "lora.gguf").string() + ":1.5"}});
    FakeMemory mem(need_at(40000, kProcessOverhead + kProjectorCompute + 1500) + GiB);   // + the reserve
    const std::vector<std::string> argv{wp05::fake_llama(), "--model", "/x.gguf", "--ctx-size", "131072", "--port", "1"};
    auto f = rig.provider->fit_memory("org/big", argv);
    REQUIRE(f.has_value());
    const auto& out = f->first;
    CHECK_EQ(out.front(), wp05::fake_llama());              // the program stays first
    const auto ctx = last_ctx(std::vector<std::string>(out.begin() + 1, out.end()));
    REQUIRE(ctx.has_value());
    CHECK(*ctx >= 40000 - 1024 && *ctx <= 40000);           // extras counted: projector + compute + LoRA + overhead
    CHECK(std::ranges::find(out, "--cache-ram") != out.end());
    CHECK(!f->second.empty());

    // Plenty of memory: the command keeps its context and gets the whole prompt cache.
    mem.available = 60 * GiB;
    auto roomy = rig.provider->fit_memory("org/big", argv);
    REQUIRE(roomy.has_value());
    CHECK_EQ(last_ctx(roomy->first).value_or(0), 131072);
    CHECK(roomy->second.empty());

    // memory_fit off: unchanged.
    rig.config.memory_fit = false;
    LlamaCppProvider off(rig.presets, rig.config);
    CHECK(off.fit_memory("org/big", argv)->first == argv);
}

TEST(provider_refuses_to_load_what_does_not_fit) {
    Rig rig("memfit_refuse", false);
    rig.add("org/huge");
    FakeMemory mem(20 * GiB);
    REQUIRE(rig.provider->load("org/huge", std::nullopt).has_value());
    CHECK_EQ(rig.wait_state("org/huge"), std::string("error"));
    const std::string err = rig.provider->status("org/huge")["error"].str();
    CHECK(err.starts_with("MemoryError: Not enough free memory for the model org/huge"));
    CHECK(!rig.provider->status("org/huge")["pid"].is_number());   // nothing was started
}

TEST(memory_watch_stops_the_largest_model_when_the_reserve_is_reached) {
    Rig rig("memfit_watch", false);
    rig.est.weights = GiB;   // small enough to load in 60 GiB
    rig.add("org/a");
    FakeMemory mem(60 * GiB);
    REQUIRE(rig.provider->load("org/a", 4096).has_value());
    REQUIRE(rig.wait_state("org/a") == "ready");
    proc::LowMemoryWatch watch(std::chrono::milliseconds(1), 2);
    mem.available = GiB + GiB / 2;   // settled near the reserve (a fast fall would stop it at once: memguard_test)
    CHECK(!rig.provider->memory_watch_pass(watch).has_value());   // over the reserve
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    mem.available = GiB - 1;
    CHECK(!rig.provider->memory_watch_pass(watch).has_value());   // one reading under the reserve: not yet
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    auto stopped = rig.provider->memory_watch_pass(watch);
    REQUIRE(stopped.has_value());
    CHECK_EQ(*stopped, std::string("org/a"));
    const Json st = rig.provider->status("org/a");
    CHECK_EQ(st["state"].str(), std::string("error"));
    CHECK(st["error"].str().find("less than 1 GB of memory free") != std::string::npos);
    CHECK(!st["pid"].is_number());
    CHECK(rig.provider->loaded().empty());
    // With nothing running the watch has nothing to stop.
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    CHECK(!rig.provider->memory_watch_pass(watch).has_value());
}

TEST(memory_watch_thread_runs_on_its_own) {
    Rig rig("memfit_thread", true);
    rig.est.weights = GiB;
    rig.add("org/b");
    FakeMemory mem(60 * GiB);
    REQUIRE(rig.provider->load("org/b", 4096).has_value());
    REQUIRE(rig.wait_state("org/b") == "ready");
    mem.available = GiB / 2;
    CHECK_EQ(rig.wait_state("org/b", "ready"), std::string("error"));   // within ~2-3 s of the drop
    CHECK(rig.provider->status("org/b")["error"].str().find("less than 1 GB") != std::string::npos);
}

TEST(plan_makes_room_for_subagents_only_from_spare_memory) {
    FakeEstimator est;
    auto rq = request(need_at(100 * 1024) + 40 * GiB, 100 * 1024);
    rq.extra_slots = 8;
    rq.extra_tokens = 8 * 64'000;
    rq.max_pool = 524'288;
    auto p = plan_fit(rq, est.fn(), "m");
    REQUIRE(p.has_value());
    CHECK_EQ(p->ctx, 100 * 1024);         // one conversation keeps its own size
    CHECK_EQ(p->pool, 524'288);
    CHECK_EQ(p->slots, 9);
    CHECK_EQ(p->need, need_at(524'288));
    CHECK_EQ(est.calls.back()[est.calls.back().size() - 1], std::string("9"));   // measured with the slots
    const auto args = apply_fit({"--ctx-size", "0"}, *p);
    CHECK(args == (std::vector<std::string>{"--ctx-size", "0", "--ctx-size", "524288", "--parallel", "9", "--kv-unified",
                                            "--kv-unified-per-slot", "102400", "--cache-ram", "8192"}));

    // Less memory: as much as leaves a quarter of it (at least 4 GiB) free.
    for (std::uint64_t spare = need_at(100 * 1024); spare < need_at(524'288) + 30 * GiB; spare += GiB) {
        rq.spare = spare;
        p = plan_fit(rq, est.fn(), "m");
        REQUIRE(p.has_value());
        CHECK_EQ(p->ctx, 100 * 1024);
        if (p->pool > 0) {
            CHECK(p->need + std::max(kPoolKeepFree, spare / 4) <= spare);
            CHECK(p->pool >= p->ctx + kMinPoolGain && p->pool <= 524'288);
        }
    }
    rq.spare = need_at(100 * 1024) + 2 * GiB;
    CHECK_EQ(plan_fit(rq, est.fn(), "m")->pool, 0);
    // A context that had to be lowered leaves no room; nor is any made unless asked for.
    rq.spare = need_at(50 * 1024);
    CHECK_EQ(plan_fit(rq, est.fn(), "m")->pool, 0);
    CHECK_EQ(plan_fit(request(200 * GiB, 100 * 1024), est.fn(), "m")->pool, 0);
}

TEST(provider_starts_a_shared_pool_and_reports_it) {
    Rig rig("memfit_pool", false);
    rig.est.weights = 2 * GiB;
    rig.config.subagent_room = [] { return LlamaRuntimeConfig::SubagentRoom{8, 64'000, 524'288}; };
    rig.provider = std::make_unique<LlamaCppProvider>(rig.presets, rig.config);
    FakeMemory mem(60 * GiB);
    rig.add("org/pool");
    rig.add("org/own", {{"parallel", "2"}});
    rig.add("org/embed", {{"embedding", "true"}});
    CHECK(!rig.provider->context_pool("org/pool").has_value());   // nothing is loaded
    REQUIRE(rig.provider->load("org/pool", std::nullopt).has_value());
    REQUIRE(rig.wait_state("org/pool") == "ready");
    auto pool = rig.provider->context_pool("org/pool");
    REQUIRE(pool.has_value());
    CHECK_EQ(pool->tokens, 524'288);
    CHECK_EQ(pool->slots, 9);
    CHECK_EQ(pool->per_conversation, 131'072);
    CHECK(pool->shared);
    CHECK_EQ(rig.provider->context_size("org/pool").value_or(0), 131'072);   // the chat page's context meter

    // The preset's own slots, and embedding models, are left alone.
    const std::vector<std::string> argv{wp05::fake_llama(), "--model", "/x.gguf", "--ctx-size", "131072"};
    for (const char* name : {"org/own", "org/embed"}) {
        std::int64_t size = -1;
        auto f = rig.provider->fit_memory(name, argv, &size);
        REQUIRE(f.has_value());
        CHECK(std::ranges::find(f->first, "--kv-unified") == f->first.end());
        CHECK_EQ(size, -1);
    }
}
