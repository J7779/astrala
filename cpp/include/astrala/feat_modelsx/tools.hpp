// WP-19 modelsx: the stateful model tools — chat-template rendering through the sandboxed `template` helper, the
// benchmark job (astrala/bench.py), and the memory / scheduler side of astrala/features/modelsx.py (estimates, admission,
// measurements, pressure unloads, preload schedule).
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "astrala/app/helper.hpp"
#include "astrala/app/provider.hpp"
#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"
#include "astrala/feat_modelsx/logic.hpp"
#include "astrala/feat_providers/modelinfo.hpp"

namespace astrala::db {
class Database;
}
namespace astrala::feat_providers {
class ProviderManager;
}

namespace astrala::feat_modelsx {

inline constexpr std::chrono::milliseconds kRenderCallTimeout{8'000};            // RENDER_SECONDS + 3 s (parent kill)
inline constexpr std::uint64_t kRenderHelperMemory = 1024ULL * 1024 * 1024;     // host backstop over RENDER_MEMORY
inline constexpr double kEstimateCacheSeconds = 30.0;                            // ST["est_cache"] lifetime
inline constexpr std::size_t kEstimateCacheMax = 500;
inline constexpr std::chrono::milliseconds kBenchSample{200};                    // _sample_memory period
inline constexpr std::string_view kSettingsKey = "modelsx.settings";             // KV_SETTINGS
inline constexpr std::int64_t kArenaKeep = 500;                                  // ARENA_KEEP

// --------------------------------------------------------------------------------------------- template preview
struct RenderRequest {
    std::string template_text;
    Json messages;                       // null = the sample conversation
    bool add_generation_prompt = true;
    std::string bos_token = "<s>", eos_token = "</s>";
    Json extra;                          // null or an object of extra variables
};
// modelsx.render_template: renders ONLY inside a one-shot `template` helper process (sandboxed, no network, the
// helper's own CPU / alarm / memory limits, killed by the host after kRenderCallTimeout). Errors are "invalid"
// (400) with Python's texts. `program` overrides the helper program (tests).
[[nodiscard]] Result<std::string> render_template(app::HelperHost& host, const RenderRequest& request,
                                                  const std::string& program = {});

// --------------------------------------------------------------------------------------------- benchmark
struct BenchDeps {
    db::Database* db = nullptr;
    std::shared_ptr<feat_providers::ProviderManager> manager;
    std::function<double()> now;                                         // time.time()
    // Licence gate (Services::check_before_start("load", ...)); a refusal ends the job with its text.
    std::function<std::optional<std::string>(const Json& info)> before_start;
};
// astrala/bench.py Bench: one benchmark at a time through the scheduler (acquire / stream). Thread-safe.
class Bench {
public:
    explicit Bench(BenchDeps deps);
    ~Bench();
    Bench(const Bench&) = delete;
    Bench& operator=(const Bench&) = delete;

    [[nodiscard]] bool busy() const;
    // Starts a job; "conflict" (409) "A benchmark is already running." Returns the job.
    [[nodiscard]] Result<Json> start(std::string_view model_id, std::string_view user, std::optional<std::string> quant);
    [[nodiscard]] bool cancel();
    [[nodiscard]] Json job() const;                                      // null before the first job
    [[nodiscard]] Result<Json> history(std::optional<std::string> model_id, std::int64_t limit) const;
    [[nodiscard]] Result<Json> table() const;
    // Waits until the job thread has ended (tests, shutdown).
    void join();

private:
    void run(std::string model_id, std::string user, std::optional<std::string> quant, std::stop_token stop);
    void step(std::optional<std::string> s);
    BenchDeps d_;
    mutable std::mutex mu_;      // guards job_ and running_
    Json job_;
    bool running_ = false;
    std::jthread worker_;        // last: joined first
};

// --------------------------------------------------------------------------------------------- memory tools
struct ToolsDeps {
    db::Database* db = nullptr;
    std::shared_ptr<feat_providers::ProviderManager> manager;
    std::function<double()> now;                                                     // Services clock
    std::function<Json()> store_settings;                                            // store.settings
    std::function<std::map<std::string, std::string, std::less<>>(std::string_view)> preset_values;   // presets.effective
    std::function<std::optional<feat_providers::ModelInfo>(std::string_view)> info;  // meta.info (nullopt = failed)
    std::function<std::optional<std::int64_t>(std::string_view, const feat_providers::ModelInfo&)> default_context;
    std::function<std::optional<std::int64_t>(std::string_view name)> mlx_library_size;
    std::function<std::optional<std::pair<std::int64_t, std::int64_t>>()> memory;   // (total, used) or nullopt
    std::function<std::string()> pressure;                                           // "normal"|"warn"|"critical"|"unknown"
    std::function<Json()> power;                                                     // parse_pmset shape
    std::function<std::optional<std::string>(const Json& info)> before_start;        // licence gate for loads
};

// astrala/features/modelsx.py ST + estimate_model / fit_payload / admit / install_hooks / record_measurements /
// pressure_step / preload_step. Thread-safe. The scheduler hooks never call the manager (it holds its lock when it
// calls them): they read the caches this object keeps (model entries, model info, loaded contexts, estimates).
class Tools {
public:
    explicit Tools(ToolsDeps deps);

    [[nodiscard]] Json settings() const;                                  // settings(svc)
    [[nodiscard]] Status save_settings(const Json& settings);
    [[nodiscard]] std::pair<std::int64_t, std::string> current_limit() const;
    // estimate_model(svc, model_id, context, calibrated). Calls the manager: never from a scheduler hook.
    [[nodiscard]] Json estimate_model(std::string_view model_id, std::optional<std::int64_t> context, bool calibrated = true);
    [[nodiscard]] Json fit_payload(std::string_view model_id, std::optional<std::int64_t> context);
    // admit(): nullopt = may load; otherwise the refusal. Uses cached data only (safe inside a scheduler hook).
    [[nodiscard]] std::optional<std::string> admit(std::string_view model_id, std::optional<std::int64_t> context);
    // The estimator hook value (bytes, 0 = unknown). Cached data only.
    [[nodiscard]] std::int64_t hook_estimate(std::string_view model_id);
    // install_hooks: sets the manager's estimator and admission hooks. Returns "hooks" (or "already").
    std::string install_hooks();
    [[nodiscard]] bool hooked() const;
    // Refreshes the caches the hooks read from (model list, info, loaded contexts). Calls the manager.
    void refresh_caches();
    [[nodiscard]] std::int64_t record_measurements();
    [[nodiscard]] std::vector<std::string> pressure_step(const std::string& level, std::optional<double> now = std::nullopt);
    [[nodiscard]] std::vector<std::string> preload_step(std::optional<LocalTime> now = std::nullopt);
    // One monitor tick (every 5 s): power every 12th tick, pressure, measurements, preloads.
    void monitor_tick();
    void clear_estimates();
    void event(std::string_view kind, std::optional<std::string> model, const Json& detail);
    [[nodiscard]] Json pressure_state() const;
    [[nodiscard]] Json power_state() const;
    void set_power(Json power);
    void set_pressure_state(Json st, double last_unload);
    void reset_fired();
    [[nodiscard]] const ToolsDeps& deps() const noexcept { return d_; }

private:
    struct Gathered;
    [[nodiscard]] Json estimate_from(const Gathered& g, std::string_view model_id, std::optional<std::int64_t> context, bool calibrated);
    [[nodiscard]] Json estimate_cached(std::string_view model_id, std::optional<std::int64_t> context, bool calibrated);
    [[nodiscard]] std::vector<std::pair<std::int64_t, std::int64_t>> samples(std::string_view model_id, std::string_view provider);

    ToolsDeps d_;
    mutable std::mutex mu_;   // guards everything below
    Json pressure_ = Json::object({{"level", "unknown"}});
    Json power_ = Json::object();
    std::map<std::string, std::string> fired_;
    double last_pressure_unload_ = 0;
    std::int64_t tick_ = 0;
    struct CacheKey {
        std::string model;
        std::optional<std::int64_t> context;
        bool calibrated;
        auto operator<=>(const CacheKey&) const = default;
    };
    std::map<CacheKey, std::pair<double, Json>> est_cache_;
    std::map<std::string, std::shared_ptr<const Gathered>, std::less<>> gathered_;  // model id -> last live inputs
    std::set<std::string, std::less<>> managed_;                                    // managed provider ids
    std::map<std::string, std::optional<std::int64_t>, std::less<>> loaded_ctx_;    // model -> context of its slot
    std::map<std::string, double, std::less<>> first_ready_;                       // model -> first tick seen ready
    bool hooked_ = false;
};

}   // namespace astrala::feat_modelsx

namespace astrala::feat_modelsx {

// Optional overrides for the feature (provided by a test feature with Services::provide<ModelsxOptions> before
// "modelsx" installs). Production uses none of them.
struct ModelsxOptions {
    std::string template_program;                                                   // a fake template program
    std::function<std::optional<std::pair<std::int64_t, std::int64_t>>()> memory;  // (total, used)
    std::function<std::string()> pressure;
    std::function<Json()> power;
    std::optional<std::filesystem::path> home;                                      // for the Ollama / LM Studio roots
    std::optional<std::string> ollama_models;                                       // OLLAMA_MODELS
    bool monitor = true;                                                            // start the 5 s monitor
};

// The live objects of the feature (found with svc.find<ModelsxState>() after install; tests use them).
struct ModelsxState {
    std::shared_ptr<Tools> tools;
    std::shared_ptr<Bench> bench;
};

}   // namespace astrala::feat_modelsx
