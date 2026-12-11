// The model scheduler (WP-04): one model list across every provider, and the queue that decides what is in memory.
// Ports astrala/providers/manager.py (ModelManager) and astrala/modelmeta.py (ModelMeta). Implements
// app::ModelManager (Services::models()); packages that need more than the contract find it with
// `svc.find<astrala::feat_providers::ProviderManager>()`.
//
// Scheduling (as Python): requests wait in arrival order; a model that is not loaded is loaded when its request
// reaches the front, unloading what has to leave memory (every other managed model unless the memory budget says
// several fit) once it has finished the generations it runs. The loaded model may first serve requests already
// waiting for it for at most one time slice (slice_seconds); after that nothing newer starts on it. Per-model
// concurrency (provider concurrency(), else max_concurrent_per_model / remote_concurrency), per-user cap
// (per_user_concurrent), queue_max ("limit"/429 "The server is busy: ..."). Idle models are unloaded after
// idle_unload_seconds (per-model astrala-idle-unload), holds keep a model between the steps of a run.
//
// Threads: every method is thread-safe. One mutex guards the scheduler state; provider calls that block (load,
// unload, verify, list, detect, stream) are made without it. Loads run on their own threads; start() runs the idle
// reaper / timer thread. Queue notices (on_wait) are delivered on the waiting thread, never under the lock.
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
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

#include "astrala/app/provider.hpp"
#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"
#include "astrala/feat_providers/modelinfo.hpp"
#include "astrala/feat_providers/scheduler.hpp"

namespace astrala::feat_providers {

inline constexpr double kHoldPauseGrace = 60.0;     // manager.HOLD_PAUSE_GRACE
inline constexpr double kHoldStale = 900.0;         // manager.HOLD_STALE
inline constexpr double kModelsTtl = 4.0;           // list_models cache
inline constexpr double kDetectTtl = 8.0;           // detect cache
inline constexpr std::size_t kEventLog = 200;       // manager.events maxlen
inline constexpr double kDefaultModelBytes = 4e9;   // estimate when nothing is known

// SchedulerLimits, SlotInfo, SchedulerView, Reranking: scheduler.hpp.

// split_id: ("", id) without "::"; ("", "") is never returned for a string.
[[nodiscard]] std::pair<std::string, std::string> split_id(std::string_view model_id);

// Per-model settings (data/models.ini, astrala/presets.py; WP-05 owns the real store and provides it with
// `svc.provide<PresetStore>`). Values are strings.
class PresetStore {
public:
    virtual ~PresetStore() = default;
    [[nodiscard]] virtual std::map<std::string, std::string> effective(std::string_view model_id) const = 0;
    [[nodiscard]] virtual bool has(std::string_view section) const = 0;
    // presets.update: "" removes a key.
    [[nodiscard]] virtual Status update(std::string_view section, const std::map<std::string, std::string>& values) = 0;
};
// presets.section_for: "llamacpp::x" -> "x", "p::x" -> "p:x".
[[nodiscard]] std::string section_for(std::string_view model_id);
// A PresetStore over an ini file (base/ini.hpp Document; presets.get/effective/update semantics). Used when no other
// package provides one.
[[nodiscard]] std::shared_ptr<PresetStore> ini_presets(std::string path);

// Settings the scheduler reads (data/config.json): idle_unload_seconds, memory_budget_gb, default_model, model.
struct SchedulerSettings {
    std::function<Json()> settings;   // store.settings
    std::function<Json()> config;     // store.config
};

// Optional capability of a provider: per-model info that only the provider knows (WP-05 llama.cpp: GGUF header and
// live /props; WP-25 MLX: the model folder). Used by ModelMeta before the remote metadata rules.
class ModelInfoSource {
public:
    virtual ~ModelInfoSource() = default;
    [[nodiscard]] virtual std::optional<ModelInfo> static_info(std::string_view name) = 0;
    [[nodiscard]] virtual std::optional<ModelInfo> live_info(std::string_view name) = 0;   // llama.cpp /props
};

// Per-model status for /api/status?model= (core request): what Python's status route reads, i.e.
// manager.status(manager.resolve(model) if model else None). Found with svc.find<ModelStatusQuery>().
class ModelStatusQuery {
public:
    virtual ~ModelStatusQuery() = default;
    // `wanted` empty = the model most recently asked for; else resolved like manager.resolve (unknown -> as if empty
    // resolve failed: Python passes None and describes the active model).
    [[nodiscard]] virtual Json status_of(std::string_view wanted) const = 0;
};

// Model files on disk (hub.Library.delete; WP-05 provides it with `svc.provide<ModelLibrary>`).
// POST /api/models/delete answers 503 until one is provided.
class ModelLibrary {
public:
    virtual ~ModelLibrary() = default;
    // kind gguf | mlx | embedding | stt | tts. Errors: "not_found" (404), "forbidden" (403). Result merged into {"ok": true}.
    [[nodiscard]] virtual Result<Json> delete_model(std::string_view kind, std::string_view name) = 0;
};

// A running agent turn: "I will need this model again in a moment" (manager.Hold).
struct Hold {
    std::string model_id;
    double touched = 0;
    std::optional<double> paused_at;
};

class ModelMeta;

class ProviderManager final : public app::ModelManager, public ModelStatusQuery, public SchedulerView {
public:
    struct Options {
        SchedulerLimits limits;
        SchedulerSettings store;
        std::shared_ptr<PresetStore> presets;          // null = empty presets
        std::function<double()> clock;                 // default time.time()
        // Saves config["providers"] (store.save()); null = in memory only (tests).
        std::function<Status(const Json&)> save_providers;
        // Builds a remote provider from its config entry (default: OpenAICompatProvider over the real network).
        std::function<std::shared_ptr<app::Provider>(std::string_view id, const Json& cfg)> make_remote;
        std::string runtime_dir;                       // modelinfo.json lives here ("" = no disk cache)
    };
    explicit ProviderManager(Options options);
    ~ProviderManager() override;

    // ---- app::ModelManager
    void add_provider(std::shared_ptr<app::Provider> provider) override;
    [[nodiscard]] std::shared_ptr<app::Provider> provider(std::string_view id) const override;
    [[nodiscard]] std::vector<std::shared_ptr<app::Provider>> providers() const override;
    [[nodiscard]] Result<Json> list_models(bool force, std::stop_token stop) override;
    [[nodiscard]] std::string resolve(std::string_view wanted) const override;
    [[nodiscard]] std::string default_model() const override;
    // Starts loading (returns at once; poll status). Error "invalid" (400) "Unknown provider in model id: ...".
    [[nodiscard]] Status load(std::string_view model_id, std::optional<std::int64_t> context) override;
    [[nodiscard]] Status unload(std::string_view model_id) override;
    [[nodiscard]] Result<std::unique_ptr<app::Lease>> acquire(std::string_view model_id, const app::StreamOptions& options,
                                                              std::stop_token stop) override;
    // acquire + Provider::stream (+ release). A "ready" notice ({"type":"ready","model","waited"}) goes to
    // options.on_wait (ProviderEvent has no such kind; Python yields it into the stream).
    void stream(std::string_view model_id, const app::ChatRequest& request, const app::StreamOptions& options,
                const app::ProviderSink& sink, std::stop_token stop) override;
    [[nodiscard]] Result<std::vector<std::vector<float>>> embed(std::string_view model_id, const std::vector<std::string>& texts,
                                                                std::stop_token stop) override;
    [[nodiscard]] std::optional<std::int64_t> context_size(std::string_view model_id) const override;
    [[nodiscard]] bool supports_vision(std::string_view model_id) const override;
    [[nodiscard]] std::set<std::string> request_features(std::string_view model_id) const override;
    [[nodiscard]] Json status() const override;
    void shutdown() noexcept override;
    // ---- ModelStatusQuery
    [[nodiscard]] Json status_of(std::string_view wanted) const override;

    // ---- the rest of manager.py
    void start();                                                           // idle reaper + queue timer thread
    [[nodiscard]] Json status(std::string_view model_id) const;            // manager.status(model_id) ("" = active)
    [[nodiscard]] std::optional<std::int64_t> context_size(std::string_view model_id, std::optional<std::int64_t> override_) const;
    // load(model, context, user, polite): polite gives up rather than disturb a model in use.
    [[nodiscard]] Status load(std::string_view model_id, std::optional<std::int64_t> context, std::string_view user, bool polite);
    // Unload one model ("" = everything, then sweep(force)); returns how many slots went.
    int unload(std::string_view model_id, std::string_view reason);
    bool sleep(std::string_view model_id);                                  // manager.sleep ("" = every idle model)
    std::vector<std::string> reap(std::optional<double> now = std::nullopt);
    std::vector<std::string> sweep(bool force = false);
    [[nodiscard]] Json detect(bool force, std::stop_token stop = {});       // provider_list after detecting
    [[nodiscard]] Json provider_list() const;
    [[nodiscard]] Json loaded_public() const;
    [[nodiscard]] Json events() const override;                             // the load / unload log (oldest first)
    [[nodiscard]] double unload_after(std::string_view model_id) const;
    [[nodiscard]] int limit_for(std::string_view model_id) const;
    [[nodiscard]] std::optional<Json> model_entry(std::string_view model_id) const;
    [[nodiscard]] std::string active() const;
    void invalidate_models();                                               // manager._models_at = 0
    [[nodiscard]] int queued() const override;                              // non-preload waiters
    [[nodiscard]] int generating() const override;
    // SchedulerView (scheduler.hpp).
    [[nodiscard]] std::vector<SlotInfo> slots() const override;
    [[nodiscard]] SchedulerLimits limits() const override;
    void log_event(std::string_view action, std::string_view model, const Json& extra) override;
    [[nodiscard]] Result<std::vector<double>> rerank(std::string_view model_id, std::string_view query,
                                                     const std::vector<std::string>& texts, std::stop_token stop) override;
    // Remote endpoints (POST/PUT/DELETE /api/providers). Errors: "invalid" (400, Python ValueError texts),
    // "not_found" (404 "No such provider").
    [[nodiscard]] Result<Json> save_provider(std::optional<std::string_view> pid, const Json& body);
    [[nodiscard]] Status remove_provider(std::string_view pid);
    // Re-reads config["providers"] (manager._load_remote_config).
    void reload_remote_config();

    std::shared_ptr<Hold> hold(std::string_view model_id);
    void unhold(const std::shared_ptr<Hold>& h);
    void pause_hold(const std::shared_ptr<Hold>& h, bool paused);          // waiting for an approval

    // Hooks (startup only): bytes a model needs; admission (nullopt = may load, else why not); idle sweepers;
    // capability lookup (ModelMeta installs itself).
    void set_estimator(std::function<std::int64_t(std::string_view)> fn);
    void set_admission(std::function<std::optional<std::string>(std::string_view, std::optional<std::int64_t>)> fn);
    void add_sweeper(std::function<void(double)> fn) override;
    // GET /api/models/loaded extras: WP-05 sets "llama_processes", WP-25 "mlx_bytes", WP-08 "embedders" (each
    // reporter may overwrite its own keys of the payload; defaults [], 0, []).
    void add_loaded_reporter(std::function<void(Json&)> fn);
    [[nodiscard]] Json loaded_report() const;   // the whole GET /api/models/loaded payload
    void set_meta(std::shared_ptr<ModelMeta> meta);
    [[nodiscard]] std::shared_ptr<ModelMeta> meta() const;
    [[nodiscard]] PresetStore* presets() const noexcept { return o_.presets.get(); }
    // Test hook: replace the clock-dependent hold grace (Python monkeypatches HOLD_PAUSE_GRACE).
    void set_hold_pause_grace(double seconds);

    struct Core;   // the scheduler state (opaque; defined in manager.cpp)

private:
    static void reap_core(Core& core);
    static std::vector<std::string> sweep_core(Core& core, bool force);
    std::shared_ptr<Core> core_;
    Options o_;
    std::jthread ticker_;
};

// ModelMeta (astrala/modelmeta.py): capabilities and context per model from the best source, cached.
class ModelMeta {
public:
    explicit ModelMeta(ProviderManager& manager, std::string runtime_dir);
    void invalidate(std::string_view model_id = {});
    [[nodiscard]] ModelInfo info(std::string_view model_id);
    ModelInfo refresh(std::string_view model_id, std::stop_token stop = {});   // Ollama: /api/show first
    void observe(std::string_view model_id, bool saw_reasoning, bool saw_tool_call);
    [[nodiscard]] std::optional<std::int64_t> default_context(std::string_view model_id, const ModelInfo& info);
    [[nodiscard]] Json context_payload(std::string_view model_id, std::optional<std::int64_t> override_);
    [[nodiscard]] static bool reasoning_known(const ModelInfo& info);
    [[nodiscard]] Json public_info(std::string_view model_id);              // meta.public

private:
    [[nodiscard]] ModelInfo static_info(std::string_view model_id);
    ProviderManager& manager_;
    std::unique_ptr<InfoCache> disk_;
    std::mutex mu_;   // guards mem_ / observed_
    std::map<std::string, std::pair<double, ModelInfo>, std::less<>> mem_;
    std::map<std::string, ModelInfo, std::less<>> observed_;
};

}   // namespace astrala::feat_providers
