// WP-19 modelsx: the pure logic of the model tools (no routes, no I/O except the read-only folder scans).
//
// Python reference: astrala/modelsx.py (settings, memory estimates, verdicts, auto context, pressure / power parsers,
// preload schedule, Elo replay, routing rules, fallback order, disk report, Ollama / LM Studio scans, benchmark
// prompts); the HF -> MLX conversion was removed with MLX.
// Every function returns what the Python function returns (same JSON keys and key order, same error texts).
#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::feat_modelsx {

// ------------------------------------------------------------------------------------------------ constants
inline constexpr double kGB = 1e9;
inline constexpr double kOverheadFixedLlamacpp = 4.5e8;          // OVERHEAD_FIXED["llamacpp"]
inline constexpr double kOverheadFixedMlx = 6e8;                 // OVERHEAD_FIXED["mlx"]
inline constexpr double kOverheadFixedOther = 5e8;               // OVERHEAD_FIXED.get(provider, 5e8)
inline constexpr double kOverheadFraction = 0.02;                // OVERHEAD_FRACTION
inline constexpr std::int64_t kFallbackKvPerToken = 131072;      // FALLBACK_KV_PER_TOKEN
inline constexpr std::size_t kMaxModelIdChars = 300;
inline constexpr std::size_t kMaxPreloadEntries = 16;
inline constexpr std::size_t kMaxFallback = 8;
inline constexpr std::int64_t kMaxRoutingTokens = 10'000'000;
inline constexpr std::size_t kMaxTemplateChars = 200'000;        // MAX_TEMPLATE_CHARS
inline constexpr std::size_t kMaxRenderedChars = 400'000;        // MAX_RENDERED_CHARS
inline constexpr double kRenderSeconds = 5.0;                    // RENDER_SECONDS
inline constexpr std::uint64_t kRenderMemory = 768ULL * 1024 * 1024;   // RENDER_MEMORY
inline constexpr std::size_t kMaxRenderRequestChars = 4'000'000; // render_template: "The messages are too long."
inline constexpr std::int64_t kBenchMaxTokens = 128;             // BENCH_MAX_TOKENS
inline constexpr std::size_t kScanLimit = 200;                   // scan_ollama / scan_lmstudio limit
inline constexpr std::uintmax_t kMaxManifestBytes = 1'000'000;   // scan_ollama: manifests above this are skipped
inline constexpr std::int64_t kMaxSplitParts = 99'999;           // five digits in "-00001-of-00009.gguf"
inline constexpr std::string_view kVotes[] = {"left", "right", "tie", "bad"};

// BENCH_PROMPTS = {"short": 128, "long": 1536} (in this order).
inline constexpr std::pair<std::string_view, std::int64_t> kBenchPrompts[] = {{"short", 128}, {"long", 1536}};

// --------------------------------------------------------------------------------------- Python helpers
// str(x) of a JSON-decoded value as Python prints it (None, True, 1.5, 'a', [1, 'b'], {'k': 1}).
[[nodiscard]] std::string py_str(const Json& v);
// repr(str) as Python writes it (quote choice and escapes; printable non-ASCII is kept).
[[nodiscard]] std::string py_repr(std::string_view s);
// round(x, ndigits) with Python's result (correctly rounded, ties to even on the exact binary value).
[[nodiscard]] double py_round(double x, int ndigits) noexcept;
// float(v) for a JSON value: numbers, booleans and numeric strings (whitespace, sign, underscores, inf/nan);
// nullopt where Python raises TypeError / ValueError.
[[nodiscard]] std::optional<double> py_float(const Json& v);
// int(v) for a JSON value: integers, booleans, floats (truncated), integer strings; nullopt where Python raises.
[[nodiscard]] std::optional<std::int64_t> py_int(const Json& v);
// The first n code points of a UTF-8 string (Python s[:n]).
[[nodiscard]] std::string py_head(std::string_view s, std::size_t n);
// len(s) in code points.
[[nodiscard]] std::size_t py_len(std::string_view s) noexcept;
// f"{n:,}" for an integer.
[[nodiscard]] std::string thousands(std::int64_t n);

// ------------------------------------------------------------------------------------------------ settings
// DEFAULT_SETTINGS, in Python's key order.
[[nodiscard]] Json default_settings();
// clean_settings(patch, current): validated settings or an "invalid" error with Python's message.
[[nodiscard]] Result<Json> clean_settings(const Json& patch, const Json& current);
// model_id_or_empty: "" for null / "", the id when valid, else "Not a model id: '...'".
[[nodiscard]] Result<std::string> model_id_or_empty(const Json& v);
[[nodiscard]] Result<Json> clean_preload(const Json& v);
[[nodiscard]] Result<Json> clean_routing(const Json& v);

// ------------------------------------------------------------------------------------------------ memory estimates
// All files of a (possibly split) GGUF model, given its first part ("~" expanded).
[[nodiscard]] std::vector<std::filesystem::path> gguf_parts(std::string_view path);
// Size of a file in bytes (symlinks followed); 0 when it cannot be read.
[[nodiscard]] std::int64_t file_size(std::string_view path) noexcept;
// lora_paths(values): "lora" and "lora-scaled" entries (the ":<scale>" suffix removed).
[[nodiscard]] std::vector<std::string> lora_paths(const std::map<std::string, std::string, std::less<>>& values);
// calibration(samples): median measured/estimated ratio clamped to [0.7, 1.6]; 1.0 without data.
[[nodiscard]] double calibration(const std::vector<std::pair<std::int64_t, std::int64_t>>& samples) noexcept;

struct EstimateInput {
    std::int64_t weights = 0;
    std::string provider;
    std::optional<std::int64_t> kv_bytes;     // None = unknown architecture
    std::optional<std::int64_t> context;
    std::int64_t projector = 0, draft = 0, lora = 0;
    double factor = 1.0;
};
// estimate(...): {"weights","kv","projector","draft","lora","overhead","raw","factor","total","context","approximate"}.
[[nodiscard]] Json estimate(const EstimateInput& in);
// limit_bytes(...): (bytes, reason).
[[nodiscard]] std::pair<std::int64_t, std::string> limit_bytes(std::optional<std::int64_t> total_ram, double budget_gb,
                                                               double ram_fraction, bool on_battery = false,
                                                               bool battery_mode = false, double battery_max_gb = 0.0);
// verdict(total, limit): "unknown" | "ok" | "tight" | "too-large".
[[nodiscard]] std::string verdict(std::int64_t total, std::int64_t limit);
// auto_context(...): the largest context that fits, or nullopt.
[[nodiscard]] std::optional<std::int64_t> auto_context(std::optional<std::int64_t> kv_per_1k, std::int64_t fixed,
                                                       std::int64_t free, std::optional<std::int64_t> ctx_max,
                                                       std::int64_t floor = 4096, std::int64_t step = 1024);
// fit_for_size(size, params, context, limit): estimate + "verdict", approximate.
[[nodiscard]] Json fit_for_size(std::int64_t size, std::optional<std::int64_t> params, std::optional<std::int64_t> context,
                                std::int64_t limit);

// ------------------------------------------------------------------------------------------------ pressure / power
[[nodiscard]] std::optional<std::string> parse_pressure_sysctl(std::string_view text);
[[nodiscard]] std::optional<std::string> parse_memory_pressure(std::string_view text);
// parse_pmset: {"source","on_battery","has_battery","percent"}.
[[nodiscard]] Json parse_pmset(std::string_view text);

// ------------------------------------------------------------------------------------------------ preload schedule
// The broken-down local time due_preloads looks at (time.struct_time fields it uses).
struct LocalTime {
    int year = 1970, month = 1, day = 1, hour = 0, minute = 0;
    int wday = 0;   // Monday = 0 (tm_wday of Python)
};
// The local time of a Unix timestamp (localtime_r).
[[nodiscard]] LocalTime local_time(double unix_seconds) noexcept;
// due_preloads(entries, now, fired): entries due this minute that have not fired today; `fired` is updated.
[[nodiscard]] Json due_preloads(const Json& entries, const LocalTime& now, std::map<std::string, std::string>& fired);

// ------------------------------------------------------------------------------------------------ arena / Elo
struct Battle {
    std::optional<std::string> left, right, vote;
};
// elo_table(battles, k, start): [{"model","rating","battles","win","loss","tie","bad"}] sorted as Python.
[[nodiscard]] Json elo_table(const std::vector<Battle>& battles, double k = 32.0, double start = 1000.0);
// pick_pair(pool): two different models drawn at random (system randomness); "invalid" with Python's text.
[[nodiscard]] Result<std::pair<std::string, std::string>> pick_pair(const std::vector<std::string>& pool,
                                                                    const std::function<std::uint64_t(std::uint64_t)>& below = {});

// ------------------------------------------------------------------------------------------------ routing / fallback
[[nodiscard]] std::int64_t rough_tokens(std::string_view text) noexcept;
struct RouteInput {
    Json rules;                                     // settings["routing"]
    bool has_image = false;
    std::int64_t tokens = 0;
    std::set<std::string, std::less<>> available;
    std::function<bool(std::string_view)> vision_ok;
    std::optional<std::string> default_model;       // manager.default_model() (None/"" = none)
    bool on_battery = false;
    std::string battery_model;
};
// route(...): {"model","reason","note"}.
[[nodiscard]] Json route(const RouteInput& in);
[[nodiscard]] std::vector<std::string> fallback_order(std::string_view primary, const Json& chain,
                                                      const std::set<std::string, std::less<>>& available);

// ------------------------------------------------------------------------------------------------ disk usage
// disk_report(entries, last_used, now, unused_days).
[[nodiscard]] Json disk_report(const Json& entries, const std::map<std::string, double, std::less<>>& last_used, double now,
                               std::int64_t unused_days = 30);

// ------------------------------------------------------------------------------------------------ external GGUF
[[nodiscard]] bool is_gguf(const std::filesystem::path& path) noexcept;
[[nodiscard]] Json scan_ollama(const std::filesystem::path& root, std::size_t limit = kScanLimit);
[[nodiscard]] Json scan_lmstudio(const std::vector<std::filesystem::path>& roots, std::size_t limit = kScanLimit);
struct ExternalRoots {
    std::filesystem::path ollama;
    std::vector<std::filesystem::path> lmstudio;
};
// external_roots(home): OLLAMA_MODELS (when given non-empty) or <home>/.ollama/models; the two LM Studio folders.
[[nodiscard]] ExternalRoots external_roots(const std::filesystem::path& home, std::optional<std::string> ollama_env);
[[nodiscard]] std::string import_section_name(const Json& item);

// ------------------------------------------------------------------------------------------------ chat templates
[[nodiscard]] Json sample_conversation();

// ------------------------------------------------------------------------------------------------ benchmark prompt
[[nodiscard]] std::string bench_prompt(std::int64_t target_tokens);

}   // namespace astrala::feat_modelsx
