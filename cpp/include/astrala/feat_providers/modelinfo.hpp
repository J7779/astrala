// Model introspection and capability detection (WP-04). Ports astrala/modelinfo.py: what a model can do (context,
// reasoning style, tools, vision, audio) from GGUF headers, MLX/HF folders, chat templates and the JSON local servers
// report; folding in runtime evidence; the reasoning plan sent to a backend; KV-cache memory estimates; the
// fingerprinted disk cache (runtime/modelinfo.json). Pure functions except InfoCache (thread-safe) and the file readers.
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::feat_providers {

inline constexpr std::int64_t kMinContext = 512;                                  // modelinfo.MIN_CONTEXT
inline constexpr std::string_view kEffortOrder[] = {"none", "minimal", "low", "medium", "high", "xhigh", "max"};
// The `reasoning` setting of the app, of a chat, an agent and a model preset ("" = the default). Every place that
// checks the setting uses this list; reasoning_params maps it to what the model has.
inline constexpr std::array<std::string_view, 6> kReasoningSettings{"off", "low", "medium", "high", "xhigh", "max"};
[[nodiscard]] constexpr bool is_reasoning_setting(std::string_view v) noexcept {
    return std::ranges::find(kReasoningSettings, v) != kReasoningSettings.end();
}
// The largest context a model gets without being asked: newer models are trained for 1M tokens, which costs memory and
// time few chats need. A larger one is a choice (ctx-size, or the context control of a chat).
inline constexpr std::int64_t kDefaultContextCap = 262'144;
// Sliding-window layers keep the window of each slot plus one batch: llama-server's own four slots and 512 tokens.
inline constexpr std::int64_t kSwaSlots = 4, kSwaBatch = 512, kSwaPad = 256;
inline constexpr std::uint64_t kGgufMaxString = 64ULL * 1024 * 1024;              // _MAX_STR
inline constexpr std::uint64_t kGgufMaxArray = 1ULL << 28;                        // _MAX_ARRAY
inline constexpr std::uint64_t kGgufMaxKv = 1ULL << 20;                           // _MAX_KV
inline constexpr std::uint64_t kGgufDimArrayLimit = 4096;                         // _DIM_ARRAY_LIMIT
inline constexpr std::size_t kGgufMaxNesting = 64;                                // nested arrays (Python: recursion limit)
inline constexpr std::size_t kModelConfigMaxBytes = 32 * 1024 * 1024;             // config.json / tokenizer_config.json

struct Reasoning {
    bool supported = false;
    std::string mode = "none";          // none | toggle | effort | always
    std::vector<std::string> levels;
    std::string control;                // enable_thinking | reasoning_effort | thinking | think | /no_think | ""
                                        // "reasoning_effort, enable_thinking": levels, and "none" is enable_thinking = false
    std::string evidence;
    [[nodiscard]] Json to_json() const;
};

// modelinfo.ModelInfo. Optional booleans are Python's None / True / False.
struct ModelInfo {
    std::optional<std::int64_t> context_max, context_default;
    std::optional<std::string> template_;
    Reasoning reasoning;
    std::optional<bool> tools, vision, audio;
    Json arch = Json::object();
    std::vector<std::string> sources;

    [[nodiscard]] Json to_dict() const;      // asdict (field order of the dataclass)
    [[nodiscard]] Json to_public() const;    // to_dict without "template"
    [[nodiscard]] static ModelInfo from_dict(const Json& d);
    // A new ModelInfo where `other` fills unknowns and upgrades (ModelInfo.merge rules).
    [[nodiscard]] ModelInfo merge(const ModelInfo& other) const;
    [[nodiscard]] bool has_source(std::string_view s) const noexcept;
};

// Reasoning style and tool support from a chat template (Jinja or Go). Tools: nullopt when there is no template.
[[nodiscard]] std::pair<Reasoning, std::optional<bool>> detect_from_template(const std::optional<std::string>& tpl);

// GGUF key/value header (never tensor data) as Json: wanted prefixes + every dimension key + "__gguf__".
// Skipped arrays are {"__array__": type, "count": n}. Errors: "invalid" (not GGUF / truncated / absurd sizes), "io".
[[nodiscard]] Result<Json> read_gguf_metadata(const std::filesystem::path& path, std::uint64_t max_array = 0);
// The same over bytes in memory (tests, mutation loop).
[[nodiscard]] Result<Json> parse_gguf_metadata(std::string_view bytes, std::uint64_t max_array = 0);

[[nodiscard]] Result<ModelInfo> from_gguf(const std::filesystem::path& path, const std::optional<std::filesystem::path>& mmproj);
[[nodiscard]] ModelInfo from_mlx_dir(const std::filesystem::path& dir);
[[nodiscard]] ModelInfo from_ollama_show(const Json& obj);
[[nodiscard]] ModelInfo from_llamacpp_props(const Json& obj);
[[nodiscard]] ModelInfo from_lmstudio_model(const Json& obj);
[[nodiscard]] ModelInfo from_openai_model(const Json& obj);

// Folds runtime evidence (reasoning output / a tool call seen) into a copy.
[[nodiscard]] ModelInfo observe(const ModelInfo& info, bool saw_reasoning, bool saw_tool_call);
// modelinfo.reasoning_params: {"send", "effective", "enable_thinking", "reasoning_effort", "note"}.
[[nodiscard]] Json reasoning_params(const ModelInfo& info, std::string_view requested);
// Bytes of KV cache for n_ctx tokens; nullopt when the architecture is unknown. Layers with a sliding window (arch
// n_layer_swa / n_head_kv_swa, sliding_window) count for their window only, as llama.cpp and MLX allocate them.
[[nodiscard]] std::optional<std::int64_t> estimate_context_memory(const ModelInfo& info, std::int64_t n_ctx, int kv_bits = 16);
// (clamped value, problem text or nullopt) — modelinfo.clamp_context for an integer request.
[[nodiscard]] std::pair<std::int64_t, std::optional<std::string>> clamp_context(std::int64_t requested, const ModelInfo& info);
// The context to run with when none was chosen: the trained one, at most kDefaultContextCap.
[[nodiscard]] std::optional<std::int64_t> default_context_max(const ModelInfo& info);
// "size:mtime_ns" of a file, "d<size>:<max mtime_ns>" over a folder's top-level files; nullopt on error.
[[nodiscard]] std::optional<std::string> fingerprint_path(const std::filesystem::path& path);

// modelinfo.InfoCache: model_id -> (fingerprint, info) in one JSON file ({"version": 1, "entries": {...}}).
class InfoCache {
public:
    explicit InfoCache(std::filesystem::path path) : path_(std::move(path)) {}
    [[nodiscard]] std::optional<ModelInfo> get(std::string_view model_id, const std::optional<std::string>& fingerprint);
    [[nodiscard]] Status put(std::string_view model_id, const ModelInfo& info, const std::optional<std::string>& fingerprint);
    [[nodiscard]] Status invalidate(std::optional<std::string_view> model_id);

private:
    void load_locked();
    [[nodiscard]] Status save_locked();
    std::filesystem::path path_;
    std::mutex mu_;           // guards data_ and the file
    std::optional<Json> data_;
};

}   // namespace astrala::feat_providers
