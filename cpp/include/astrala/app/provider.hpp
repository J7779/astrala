// Model providers and the model manager. CONTRACT header (lead): ports astrala/providers/base.py (Provider, the
// normalized stream events, REQUEST_FEATURES) and the public surface of astrala/providers/manager.py (ModelManager:
// the scheduler every generation goes through). Implementations: WP-04 (manager, OpenAI-compatible, pool),
// WP-05 (llama.cpp), WP-25 (MLX through the helper). See cpp/docs/ARCHITECTURE.md §7.1.
#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::app {

// Model ids outside a provider are "<provider id>::<name>".
struct ModelId {
    std::string provider;
    std::string name;
};
// Splits "<provider>::<name>"; "invalid" when there is no "::".
[[nodiscard]] Result<ModelId> parse_model_id(std::string_view id);
[[nodiscard]] std::string format_model_id(const ModelId& id);

// Per-request options a backend may honour natively (providers.base.REQUEST_FEATURES).
inline constexpr std::string_view kRequestFeatures[] = {"seed", "stop", "json", "json_schema", "grammar", "prefill"};

// Generation statistics (any field may be absent, as None in Python).
struct GenerationStats {
    std::optional<std::int64_t> prompt_tokens, cached_tokens, output_tokens;
    std::optional<double> tps, prompt_tps, ttft, elapsed;
    std::string finish_reason;
    bool cancelled = false;
    [[nodiscard]] Json to_json() const;     // {"prompt_tokens":…, …} with null for absent values
};

// One normalized stream event (providers.base docstring).
struct ProviderEvent {
    enum class Kind : std::uint8_t { reasoning, text, tool_call, progress, done, error };
    Kind kind = Kind::text;
    std::string text;                       // reasoning / text delta; error message
    std::string call_id, call_name;         // tool_call
    Json arguments;                         // tool_call arguments (always an object; see parse_arguments)
    std::int64_t tokens = 0;                // progress
    double tps = 0;                         // progress
    GenerationStats stats;                  // done
    [[nodiscard]] Json to_json() const;     // the Python dict form {"type": ..., ...}
};

// Receives events on the generating thread. Returning false asks the provider to stop (the consumer is gone).
using ProviderSink = std::function<bool(const ProviderEvent&)>;

// What stream() is given. `messages` use the canonical shape: role system|user|assistant|tool, content string,
// user "images" (file paths), assistant "reasoning_content" and "tool_calls"
// [{id, type:"function", function:{name, arguments: object}}], tool "tool_call_id".
struct ChatRequest {
    Json messages;                          // array
    Json tools;                             // array of OpenAI function schemas, or null
    Json params;                            // temperature, top_p, top_k, max_tokens, seed, stop, response_format,
                                            // grammar, continue_final, reasoning, num_ctx/context, ...
};

// The context a loaded local model holds for all its conversations together (llama.cpp's KV cache).
struct ContextPool {
    std::int64_t tokens = 0;             // the whole pool
    int slots = 1;                       // conversations it can hold at once
    std::int64_t per_conversation = 0;   // the most one conversation may use
    bool shared = true;                  // false: every slot has a fixed part of its own (per_conversation)
};

// One way of running models (providers.base.Provider). All methods are thread-safe; blocking calls honour the
// stop token where they take one. A provider never throws.
class Provider {
public:
    Provider() = default;
    Provider(const Provider&) = delete;
    Provider& operator=(const Provider&) = delete;
    virtual ~Provider() = default;

    [[nodiscard]] virtual std::string_view id() const noexcept = 0;      // "llamacpp", "mlx", "ollama", "custom-x", "pool"
    [[nodiscard]] virtual std::string_view kind() const noexcept = 0;    // mlx | llamacpp | ollama | lmstudio | custom | pool
    [[nodiscard]] virtual std::string_view label() const noexcept = 0;
    [[nodiscard]] virtual bool managed() const noexcept = 0;             // Astrala owns the model's memory
    [[nodiscard]] virtual bool multi() const noexcept = 0;               // several models loaded at once

    // {"available": bool, "detail": str}
    [[nodiscard]] virtual Json detect(std::stop_token stop) = 0;
    // Each: name, label, type, size, quant, vision, loaded, embedding, ... (same keys as Python).
    [[nodiscard]] virtual Result<Json> list_models(std::stop_token stop) = 0;
    // Make a model ready; may return before it is (status() reports progress). context: window to load with.
    [[nodiscard]] virtual Status load(std::string_view name, std::optional<std::int64_t> context) = 0;
    // Free one model, or everything this provider holds when name is empty.
    [[nodiscard]] virtual Status unload(std::string_view name) = 0;
    // {"state": idle|downloading|loading|ready|error, "model", "error", "progress", "memory_bytes", ...}
    [[nodiscard]] virtual Json status(std::string_view name) const = 0;
    [[nodiscard]] virtual std::vector<std::string> loaded() const = 0;
    // True once the memory is really gone (process dead, backend reports it unloaded).
    [[nodiscard]] virtual bool verify_unloaded(std::string_view name) = 0;
    [[nodiscard]] virtual std::optional<std::int64_t> context_size(std::string_view name) const = 0;
    [[nodiscard]] virtual bool supports_vision(std::string_view name) const = 0;
    [[nodiscard]] virtual std::optional<int> concurrency(std::string_view name) const = 0;
    // The pool of a model that is ready; nullopt when the backend does not say (remote providers, nothing loaded).
    [[nodiscard]] virtual std::optional<ContextPool> context_pool(std::string_view /*name*/) const { return std::nullopt; }
    [[nodiscard]] virtual std::set<std::string> request_features(std::string_view name) const = 0;
    [[nodiscard]] virtual std::optional<std::int64_t> memory_bytes() const = 0;

    // Generates; pushes events into `sink` until a done or error event (exactly one of them is always the last).
    // Blocking; returns when finished, failed or stopped (then a done event with stats.cancelled = true).
    virtual void stream(std::string_view name, const ChatRequest& request, const ProviderSink& sink,
                        std::stop_token stop) = 0;
    // Embeddings for `texts` (not normalized). "unsupported" when the provider has none.
    [[nodiscard]] virtual Result<std::vector<std::vector<float>>> embed(std::string_view name,
                                                                        const std::vector<std::string>& texts,
                                                                        std::stop_token stop) = 0;
    virtual void shutdown() noexcept = 0;
};

// Who a generation is for (scheduling fairness, per-user concurrency, metrics).
struct StreamOptions {
    std::string user = "owner";
    std::optional<std::int64_t> context;                    // per-conversation context override
    std::function<void(const Json& wait_info)> on_wait;     // queue position / loading notices ("loading" events)
    // The caller reserved part of the model's ContextPool for this request (parallel subagents): it may run beside
    // others that did, above the model's concurrency limit, but never beside an ordinary request at that limit.
    bool shared_context = false;
};

// Keeps a model resident between the steps of one run (manager.acquire -> Lease). Releasing = destruction.
class Lease {
public:
    Lease() = default;
    Lease(const Lease&) = delete;
    Lease& operator=(const Lease&) = delete;
    virtual ~Lease() = default;
    [[nodiscard]] virtual const std::string& model() const noexcept = 0;
};

// The scheduler (providers/manager.py ModelManager). The only way to generate.
class ModelManager {
public:
    ModelManager() = default;
    ModelManager(const ModelManager&) = delete;
    ModelManager& operator=(const ModelManager&) = delete;
    virtual ~ModelManager() = default;

    // Registered providers (id -> provider). Registration happens during startup only.
    virtual void add_provider(std::shared_ptr<Provider> provider) = 0;
    [[nodiscard]] virtual std::shared_ptr<Provider> provider(std::string_view id) const = 0;
    [[nodiscard]] virtual std::vector<std::shared_ptr<Provider>> providers() const = 0;

    // Unified model list (cached; force = ask every provider again).
    [[nodiscard]] virtual Result<Json> list_models(bool force, std::stop_token stop) = 0;
    // A full model id for what the user typed (manager.resolve); empty when unknown.
    [[nodiscard]] virtual std::string resolve(std::string_view wanted) const = 0;
    [[nodiscard]] virtual std::string default_model() const = 0;
    [[nodiscard]] virtual Status load(std::string_view model_id, std::optional<std::int64_t> context) = 0;
    [[nodiscard]] virtual Status unload(std::string_view model_id) = 0;
    // Waits for a slot (fair queue, eviction, memory budget) and returns a lease. "limit" (429) when the queue is full.
    [[nodiscard]] virtual Result<std::unique_ptr<Lease>> acquire(std::string_view model_id, const StreamOptions& options,
                                                                 std::stop_token stop) = 0;
    // acquire + Provider::stream + release (manager.stream).
    virtual void stream(std::string_view model_id, const ChatRequest& request, const StreamOptions& options,
                        const ProviderSink& sink, std::stop_token stop) = 0;
    [[nodiscard]] virtual Result<std::vector<std::vector<float>>> embed(std::string_view model_id,
                                                                        const std::vector<std::string>& texts,
                                                                        std::stop_token stop) = 0;
    [[nodiscard]] virtual std::optional<std::int64_t> context_size(std::string_view model_id) const = 0;
    [[nodiscard]] virtual bool supports_vision(std::string_view model_id) const = 0;
    [[nodiscard]] virtual std::set<std::string> request_features(std::string_view model_id) const = 0;
    [[nodiscard]] virtual Json status() const = 0;            // /api/status "models" part
    virtual void shutdown() noexcept = 0;
};

// providers.base.parse_arguments: tool-call arguments as an object whatever the server sent (object, JSON text,
// double-encoded text -> {"input": s}, non-object -> {"value": v}, unparsable -> {"_raw": text}).
[[nodiscard]] Json parse_arguments(const Json& raw);
// "call_" + 12 hex characters.
[[nodiscard]] std::string new_call_id();

}   // namespace astrala::app
