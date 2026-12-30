// Fitting a llama.cpp model into the Mac's memory before it is loaded (the 1 GiB reserve of proc/memguard.hpp).
//
// llama.cpp's own --fit cannot do this on a Mac: its Metal "free memory" is recommendedMaxWorkingSetSize minus what the
// process itself allocated, blind to every other app. Astrala asks `astrala-engine llama-fit-params --fit-print on`
// instead (a dry run that reads only the GGUF headers, ~0.2 s: MiB per device of weights, context and compute) and
// compares the total with proc::spare_memory():
//
//   1. need = estimate(ctx) + extras (vision projector, draft model, LoRA files, process overhead);
//   2. need > spare: the context is lowered (largest multiple of 1024, never under kMinFitContext) until it fits, else
//      the load is refused;
//   3. llama.cpp's host prompt cache (--cache-ram, 8192 MiB by default, grows during long chats) gets only what is left,
//      capped at the preset's value; under 256 MiB it is switched off;
//   4. room for parallel subagents: when the model fits with memory to spare, the context pool is made larger than one
//      conversation's context (--kv-unified, each slot capped with --kv-unified-per-slot), but only as far as a quarter
//      of the spare memory (at least kPoolKeepFree) stays free.
//
// Measured with the bundled engine (2026-12-10), Qwen4-35B-A3B-Heretic Q4_K_M: weights 34.3 GB at every context;
// context 3.3 GB at 131072 tokens, 0.9 GB at 32768, 0.2 GB at 4096; compute 2.2-2.6 GB.
#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/result.hpp"

namespace astrala::feat_localmodels {

inline constexpr std::int64_t kMinFitContext = 4096;
inline constexpr std::int64_t kDefaultCacheRamMiB = 8192;          // llama-server's --cache-ram default
inline constexpr std::int64_t kMinCacheRamMiB = 256;               // less than this: the prompt cache is switched off
inline constexpr std::uint64_t kProcessOverhead = std::uint64_t{512} << 20;   // Metal, threads, HTTP server
inline constexpr std::uint64_t kProjectorCompute = std::uint64_t{512} << 20;  // vision encoder work buffers

inline constexpr std::uint64_t kPoolKeepFree = std::uint64_t{4} << 30;        // never taken for subagents
inline constexpr std::int64_t kMinPoolGain = 32'000;               // a smaller gain is not worth the memory

// One answer of llama-fit-params --fit-print on, summed over the devices and the host (bytes).
struct FitEstimate {
    std::uint64_t model = 0, context = 0, compute = 0;
    [[nodiscard]] std::uint64_t total() const noexcept { return model + context + compute; }
};
// Lines "<device> <model MiB> <context MiB> <compute MiB>"; other lines are ignored. nullopt when there is none.
[[nodiscard]] std::optional<FitEstimate> parse_fit_print(std::string_view out);

// The options of a llama-server argument list (without the program) that llama-fit-params also accepts and that
// change the memory: the model, context, batch sizes, cache types, flash attention, GPU layers, slots and the like.
[[nodiscard]] std::vector<std::string> fit_args(std::span<const std::string> server_args);
// The value of the last `--ctx-size` / `-c` in args (nullopt when there is none).
[[nodiscard]] std::optional<std::int64_t> last_ctx(std::span<const std::string> args);

// estimate(args) runs llama-fit-params with these arguments; nullopt when it gives no answer.
using FitEstimator = std::function<std::optional<FitEstimate>(const std::vector<std::string>& args)>;

struct FitRequest {
    std::vector<std::string> server_args;   // the llama-server arguments, without the program
    std::uint64_t spare = 0;                // proc::spare_memory(): what may be used with the reserve kept
    std::int64_t default_ctx = 0;           // the model's trained context (used when the args set none or 0)
    std::uint64_t extras = 0;               // projector, draft model, LoRA files, overhead (extras_for)
    std::uint64_t model_file = 0;           // the model file's size (the fallback when there is no estimate)
    std::int64_t cache_ram_mib = kDefaultCacheRamMiB;   // the preset's --cache-ram (-1 = no limit)
    // Room for conversations beside the main one (parallel subagents); 0 = the pool is one conversation's context.
    int extra_slots = 0;
    std::int64_t extra_tokens = 0;          // the most tokens to add for them
    std::int64_t max_pool = 0;              // the pool is never made larger than this
};

struct FitPlan {
    std::int64_t ctx = 0;                   // the context to run with (0: the args' own, unchanged)
    std::int64_t cache_ram_mib = 0;         // --cache-ram to pass
    std::int64_t pool = 0;                  // the shared context pool (> ctx), 0 = none: `ctx` is the whole context
    int slots = 0;                          // with `pool`: --parallel
    std::uint64_t need = 0;                 // bytes the model takes without the prompt cache
    bool estimated = false;                 // false: llama-fit-params gave no answer, file sizes were used
    std::vector<std::string> warnings;
};

// Error{"memory", ...} when even kMinFitContext (or the args' smaller context) does not fit.
[[nodiscard]] Result<FitPlan> plan_fit(const FitRequest& request, const FitEstimator& estimate, std::string_view model_name);

// The server args with the plan applied: --ctx-size (and the pool's options) and --cache-ram appended (llama.cpp takes the last value).
[[nodiscard]] std::vector<std::string> apply_fit(std::vector<std::string> server_args, const FitPlan& plan);

}   // namespace astrala::feat_localmodels
