// llama.cpp managed by Astrala (port of astrala/providers/llamacpp.py and presets.llama_binary / llama_options):
// one `llama-server` (or `llama serve`) process per loaded model, stopped on unload. Every server listens on
// 127.0.0.1 on a free port, requires the API key Astrala writes to <data>/runtime/llama-<slug>.key (0600), is
// recorded in <data>/runtime/llama-servers.json, has a guardian process that stops it if Astrala dies, runs under
// a Seatbelt profile (no outbound network beyond loopback, writes only to the logs/runtime folders and temp), and is
// looked for by the key-file path on its command line when Astrala starts (orphans are reaped).
#pragma once

#include <chrono>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <atomic>
#include <mutex>
#include <optional>
#include <thread>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/app/provider.hpp"
#include "astrala/app/services.hpp"
#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"
#include "astrala/netclient/client.hpp"
#include "astrala/proc/memguard.hpp"
#include "astrala/proc/process.hpp"
#include "astrala/proc/sandbox.hpp"
#include "astrala/feat_localmodels/memfit.hpp"
#include "astrala/feat_localmodels/presets.hpp"
#include "astrala/feat_localmodels/rerank.hpp"
#include "astrala/feat_providers/manager.hpp"

namespace astrala::feat_localmodels {

inline constexpr std::string_view kLlamaRegistry = "llama-servers.json";
inline constexpr std::chrono::milliseconds kLlamaStopGrace{6'000};     // terminate, wait 6 s, then kill
inline constexpr std::chrono::milliseconds kLlamaHealthPoll{300};      // _wait_ready sleep
inline constexpr std::chrono::milliseconds kLlamaHealthTimeout{3'000}; // httpx.AsyncClient(timeout=3)
inline constexpr std::chrono::milliseconds kLlamaHelpTimeout{30'000};  // `--help` for the option table
inline constexpr std::size_t kLlamaLogTailLines = 12;

// The command prefix that starts the server and a label ("bundled (bin/llama)", "llama-server on PATH (...)").
struct LlamaCommand {
    std::vector<std::string> prefix;
    std::string label;
};

struct LlamaRuntimeConfig {
    std::filesystem::path root;       // paths.ROOT: working directory of the server
    std::filesystem::path runtime;    // <data>/runtime (key files, registry, option cache)
    std::filesystem::path logs;       // <data>/logs (llama-<slug>.log, rotated to .log.1)
    std::optional<LlamaCommand> command_override;   // tests: the fake server
    bool no_engine_lookup = false;                  // tests: behave as if no llama-server were installed
    bool guardian = true;                           // ASTRALA_NO_GUARDIAN switches it off (tests of the reaper)
    std::filesystem::path guardian_exe;             // default: the running executable (--astrala-guardian mode)
    bool sandbox = true;                            // run the server under sandbox-exec with the profile below
    // The 1 GiB memory reserve (memfit.hpp, proc/memguard.hpp): every model is fitted into the spare memory before it
    // starts, and a model is stopped when the Mac stays under the reserve while it runs. fit_estimator: tests; empty =
    // astrala-engine llama-fit-params (with command_override and no fit_estimator only the model files are checked).
    bool memory_fit = true;
    bool memory_watch = true;
    FitEstimator fit_estimator;
    // Room for parallel subagents (settings subagent_parallel, subagent_context), asked for at every load: how many
    // conversations beside the main one, and the tokens for each. Empty or slots 0: the pool is one conversation.
    struct SubagentRoom {
        int slots = 0;
        std::int64_t tokens_each = 0;
        std::int64_t max_pool = 0;
    };
    std::function<SubagentRoom()> subagent_room;
};

// presets.llama_binary: command_override, else platform::engine_command("llama-server") = {astrala-engine, "llama-server"}
// (never PATH).
[[nodiscard]] std::optional<LlamaCommand> llama_binary(const LlamaRuntimeConfig& config);
// presets.llama_options: the option table of the build (`--help`), cached in runtime/llama-options.json by
// "<exe>:<size>:<mtime>". Empty when there is no runtime or the help cannot be read.
[[nodiscard]] LlamaOptions llama_options(const LlamaRuntimeConfig& config);
// The Seatbelt profile the server runs under (exposed for tests and review).
[[nodiscard]] std::string llama_sandbox_profile(const LlamaRuntimeConfig& config);
// The sandbox of llama-server / llama-fit-params for `argv` (the full command): llama_sandbox_profile() on macOS; on
// Linux (bubblewrap) the engine, every existing absolute path named in argv, root and the model caches read-only,
// runtime/ and logs/ writable, the host network (llama-server answers on loopback; --offline: it never downloads).
[[nodiscard]] proc::SandboxPolicy llama_sandbox_policy(const LlamaRuntimeConfig& config, const std::vector<std::string>& argv);

// A running llama.cpp server of this data folder (find_servers).
struct LlamaServerInfo {
    int pid = 0, ppid = 0;
    std::optional<std::int64_t> owner;
    std::optional<std::string> model;
    std::optional<std::int64_t> memory_bytes;
    // {"pid", "ppid", "owner", "model", "memory_bytes"} (find_servers' dict; GET /api/models/loaded "llama_processes").
    [[nodiscard]] Json to_json() const;
};
[[nodiscard]] std::vector<LlamaServerInfo> find_servers(const std::filesystem::path& runtime);
// Stops servers whose Astrala is gone (parent is launchd or the recorded owner is dead), and those owned by
// `include_owned_by`. Returns the pids stopped. Also stops the pid files of Orrery 2.x.
std::vector<int> reap_orphans(const std::filesystem::path& runtime, std::optional<int> include_owned_by = std::nullopt);

// How the provider talks to one running server (OpenAI-compatible HTTP on 127.0.0.1). An interface so tests can
// substitute it; the built-in one uses WP-04's OpenAI-compatible client and stream parser for chat.
class LlamaTransport {
public:
    LlamaTransport() = default;
    LlamaTransport(const LlamaTransport&) = delete;
    LlamaTransport& operator=(const LlamaTransport&) = delete;
    virtual ~LlamaTransport() = default;
    // HTTP status of GET /health (no key), or an error when nothing answers.
    [[nodiscard]] virtual Result<int> health(std::uint16_t port, std::stop_token stop) = 0;
    // GET /props with the key.
    [[nodiscard]] virtual Result<Json> props(std::uint16_t port, std::string_view key, std::stop_token stop) = 0;
    // POST /v1/chat/completions (stream) for `request`; events into `sink` ending with exactly one done or error.
    virtual void chat(std::uint16_t port, std::string_view key, std::string_view model, const app::ChatRequest& request,
                      bool vision, const app::ProviderSink& sink, std::stop_token stop) = 0;
    // POST /v1/embeddings.
    [[nodiscard]] virtual Result<std::vector<std::vector<float>>> embed(std::uint16_t port, std::string_view key,
                                                                        std::string_view model,
                                                                        const std::vector<std::string>& texts,
                                                                        std::stop_token stop) = 0;
};
// The built-in transport (netclient on 127.0.0.1; chat through feat_providers::chat_stream).
[[nodiscard]] std::shared_ptr<LlamaTransport> builtin_llama_transport();

class LlamaServer;

class LlamaCppProvider final : public app::Provider, public feat_providers::ModelInfoSource {
public:
    LlamaCppProvider(std::shared_ptr<Presets> presets, LlamaRuntimeConfig config,
                     std::shared_ptr<LlamaTransport> transport = builtin_llama_transport());
    ~LlamaCppProvider() override;

    [[nodiscard]] std::string_view id() const noexcept override { return "llamacpp"; }
    [[nodiscard]] std::string_view kind() const noexcept override { return "llamacpp"; }
    [[nodiscard]] std::string_view label() const noexcept override { return "llama.cpp"; }
    [[nodiscard]] bool managed() const noexcept override { return true; }
    [[nodiscard]] bool multi() const noexcept override { return true; }

    [[nodiscard]] Json detect(std::stop_token stop) override;
    [[nodiscard]] Result<Json> list_models(std::stop_token stop) override;
    [[nodiscard]] Status load(std::string_view name, std::optional<std::int64_t> context) override;
    [[nodiscard]] Status unload(std::string_view name) override;
    [[nodiscard]] Json status(std::string_view name) const override;
    [[nodiscard]] std::vector<std::string> loaded() const override;
    [[nodiscard]] bool verify_unloaded(std::string_view name) override;
    [[nodiscard]] std::optional<std::int64_t> context_size(std::string_view name) const override;
    [[nodiscard]] bool supports_vision(std::string_view name) const override;
    [[nodiscard]] std::optional<int> concurrency(std::string_view name) const override;
    [[nodiscard]] std::optional<app::ContextPool> context_pool(std::string_view name) const override;
    [[nodiscard]] std::set<std::string> request_features(std::string_view name) const override;
    [[nodiscard]] std::optional<std::int64_t> memory_bytes() const override;
    void stream(std::string_view name, const app::ChatRequest& request, const app::ProviderSink& sink,
                std::stop_token stop) override;
    [[nodiscard]] Result<std::vector<std::vector<float>>> embed(std::string_view name, const std::vector<std::string>& texts,
                                                                std::stop_token stop) override;
    void shutdown() noexcept override;

    // Python's public(): {"id", "kind", "label", "url", "enabled", "available", "detail", "has_key", "managed", "models"}.
    [[nodiscard]] Json public_info() const;
    // The server's /props answer ({} when not loaded).
    [[nodiscard]] Json props(std::string_view name) const;
    // ModelInfoSource: the GGUF header of the preset's model (+ mmproj); the running server's /props.
    [[nodiscard]] std::optional<feat_providers::ModelInfo> static_info(std::string_view name) override;
    [[nodiscard]] std::optional<feat_providers::ModelInfo> live_info(std::string_view name) override;
    // manager.sweep()'s llama.cpp part: servers of this process that no LlamaServer knows are stopped. Returns
    // "llamacpp::<model>" for each.
    std::vector<std::string> sweep_strays();
    [[nodiscard]] const LlamaRuntimeConfig& runtime() const noexcept { return config_; }
    // Pids reaped when the provider was created.
    [[nodiscard]] const std::vector<int>& reaped() const noexcept { return reaped_; }
    // The command line a load would use (for tests and the preset editor): argv and warnings.
    [[nodiscard]] Result<std::pair<std::vector<std::string>, std::vector<std::string>>> command_for(
        std::string_view name, std::optional<std::int64_t> context, std::uint16_t port, const std::filesystem::path& key_file) const;
    // The memory plan of a start (memfit.hpp): `argv` (program + server args) with --ctx-size / --cache-ram set so the
    // model fits in the spare memory, and the warnings; Error{"memory"} when it cannot fit. Unchanged when memory_fit
    // is off. `pool` gets the size of the shared context pool, 0 when it is one conversation's context.
    [[nodiscard]] Result<std::pair<std::vector<std::string>, std::vector<std::string>>> fit_memory(
        std::string_view name, std::vector<std::string> argv, std::int64_t* pool = nullptr) const;
    // One pass of the running watch (tests call it directly): when the Mac has been under the reserve for
    // kLowMemorySamples readings, the model holding the most memory is stopped. Returns the stopped model's name.
    std::optional<std::string> memory_watch_pass(proc::LowMemoryWatch& watch);

private:
    [[nodiscard]] std::shared_ptr<LlamaServer> server(std::string_view name) const;
    void note_stop() noexcept;
    void settle_after_stop() const;

    std::shared_ptr<Presets> presets_;
    LlamaRuntimeConfig config_;
    std::shared_ptr<LlamaTransport> transport_;
    std::vector<int> reaped_;
    mutable std::mutex mu_;   // guards servers_ (each server has its own lock for its state)
    std::map<std::string, std::shared_ptr<LlamaServer>, std::less<>> servers_;
    std::atomic<std::int64_t> last_stop_ms_{0};   // steady clock: the last time a server was stopped
    std::jthread memwatch_;                        // last member: stopped and joined before the servers go
};

// ------------------------------------------------------------------ rerank mode (imagegen.py Reranker)

inline constexpr std::chrono::milliseconds kRerankReadyPoll{250};        // asyncio.sleep(0.25)
inline constexpr std::chrono::milliseconds kRerankReadyTimeout{60'000};  // 240 polls
inline constexpr std::chrono::milliseconds kRerankStopGrace{5'000};      // imagegen._stop: SIGTERM 5 s, SIGKILL
inline constexpr std::chrono::milliseconds kRerankRequestTimeout{300'000};

struct LlamaRerankerOptions {
    LlamaRuntimeConfig runtime;   // binary, runtime/ (key + profile files), logs/ (rerank.log), sandbox, guardian
    // The folders a reranker model may come from (Library::roots() + models/); checked at every call.
    std::function<std::vector<std::filesystem::path>()> model_roots;
    // Services::check_before_start("load", info); nullopt = allowed. Called before every child start.
    std::function<std::optional<app::Refusal>(const Json& info)> before_start;
    std::chrono::milliseconds ready_timeout = kRerankReadyTimeout;
    std::chrono::milliseconds stop_grace = kRerankStopGrace;
    std::chrono::milliseconds request_timeout = kRerankRequestTimeout;
};

// One `llama serve -m <gguf> --rerank` child on 127.0.0.1 (free port) with a per-launch API key in a 0600 file
// under runtime/ that only the child reads; the same Seatbelt profile and guardian as the chat servers; its own
// session, so stop() kills the whole process group (grandchildren included). Stopped after the idle time by
// reap(), on a model change, at shutdown and (when a killed Astrala left it running) by reap_rerank_strays().
class LlamaReranker final : public Reranker {
public:
    explicit LlamaReranker(LlamaRerankerOptions options);
    ~LlamaReranker() override;

    [[nodiscard]] Result<std::vector<double>> scores(std::string_view model_path, std::string_view query,
                                                     const std::vector<std::string>& documents, std::stop_token stop) override;
    // Reranker.reap: stops an idle child (idle_seconds > 0, no request running, idle for at least idle_seconds).
    bool reap(double idle_seconds, std::optional<double> now = std::nullopt);
    void stop() noexcept;
    [[nodiscard]] bool alive() const;
    [[nodiscard]] std::optional<int> pid() const;
    [[nodiscard]] std::uint16_t port() const;   // 0 when not running (tests)

private:
    [[nodiscard]] Status start_locked(const std::filesystem::path& path);
    void stop_locked() noexcept;
    [[nodiscard]] Result<std::filesystem::path> check_model(std::string_view model_path) const;

    LlamaRerankerOptions o_;
    std::shared_ptr<const netclient::Client> client_;
    std::mutex call_mu_;                   // one request (and start) at a time: Python's asyncio.Lock
    mutable std::mutex mu_;                // guards the fields below
    mutable std::optional<proc::Process> proc_;   // mutable: running() reaps
    std::optional<proc::Process> guardian_;
    std::string path_;                     // the model the child serves
    std::uint16_t port_ = 0;
    std::string key_;
    std::filesystem::path key_file_, profile_file_;
    double last_used_ = 0;
};

// Rerank children of this data folder whose Astrala is gone (parent is launchd): stopped (process group). Pids.
std::vector<int> reap_rerank_strays(const std::filesystem::path& runtime);

}   // namespace astrala::feat_localmodels
