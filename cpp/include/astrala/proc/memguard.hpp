// The memory rule of every engine Astrala starts (llama.cpp, stable-diffusion.cpp, whisper.cpp, acestep.cpp):
// the Mac always keeps kMemoryReserve (1 GiB) of memory free.
//
//   * before a start: what the engine will hold must fit in the memory that is available now minus the reserve
//     (spare_memory, check_fits; llama.cpp models are fitted by feat_localmodels/memfit);
//   * while it runs: LowMemoryWatch reports when the available memory has stayed under the reserve for
//     kLowMemorySamples readings in a row; the caller then stops its engine (low_memory_message says why).
//
// "Available" is SystemMemory::available (total - used, as Activity Monitor's Memory Used counts it): free and
// file-cache pages are available, wired pages are not. Measured on this Mac (2026-12-10): a Metal llama.cpp model's
// weights are wired while it is loaded (+8.9 GB wired for the 8.1 GiB Qwen3-VL-8B Q8_0), so a loaded model counts as
// used and its memory is back once the process has exited.
#pragma once

#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "astrala/base/result.hpp"
#include "astrala/proc/sysinfo.hpp"

namespace astrala::proc {

inline constexpr std::uint64_t kMemoryReserve = std::uint64_t{1} << 30;            // 1 GiB always left free
// Readings every 100 ms. Stop when two readings in a row are under the reserve (0.1 s), or at once when memory is
// falling fast toward it: under kFallingTrip and down by more than kFallingDrop within kFallingWindow. Measured
// 2026-12-10: a runaway copy took memory down by 5-8 GB a second, faster than a one-second watch could stop it,
// while a model that settles close to the reserve does not fall and is left running.
inline constexpr std::chrono::milliseconds kLowMemoryInterval{100};
inline constexpr int kLowMemorySamples = 2;
inline constexpr std::uint64_t kFallingTrip = kMemoryReserve * 3;                   // 3 GiB
inline constexpr std::uint64_t kFallingDrop = kMemoryReserve;                       // 1 GiB ...
inline constexpr std::chrono::milliseconds kFallingWindow{500};                     // ... within half a second

// The reading every check uses. Tests replace it (an empty function restores system_memory()).
using MemorySource = std::function<Result<SystemMemory>()>;
void set_memory_source(MemorySource source);
[[nodiscard]] Result<SystemMemory> read_memory();

// Bytes an engine may still take: available - kMemoryReserve, 0 when the Mac is already under the reserve.
[[nodiscard]] Result<std::uint64_t> spare_memory();

// Sum of the sizes of the argv entries that name existing regular .gguf / .safetensors files (the weights an engine
// will load; symlinks are followed as the engine would). Entries that are not such files are ignored.
[[nodiscard]] std::uint64_t weight_file_bytes(std::span<const std::string> argv);

// Ok when `need` bytes fit in spare_memory(); otherwise Error{"memory", message naming `what`}. A failed reading is
// not a refusal (the running watch still applies).
[[nodiscard]] Status check_fits(std::uint64_t need, std::string_view what);
// The same check against a given spare amount (tests, and callers that already read the memory).
[[nodiscard]] Status check_fits_in(std::uint64_t need, std::uint64_t spare, std::string_view what);

// "12.3 GB" (decimal gigabytes with one decimal, as Activity Monitor shows them).
[[nodiscard]] std::string format_gb(std::uint64_t bytes);

// The message an engine's error carries when a LowMemoryWatch stopped it.
[[nodiscard]] std::string low_memory_message(std::string_view what);

// Call low() from the engine's wait loop (it reads the memory at most once per `interval`). True once the last
// `samples` readings were all under kMemoryReserve (a reading at or over the reserve starts the count again), or as
// soon as a reading is under kFallingTrip after a fall of more than kFallingDrop within kFallingWindow.
class LowMemoryWatch {
public:
    explicit LowMemoryWatch(std::chrono::milliseconds interval = kLowMemoryInterval, int samples = kLowMemorySamples);
    [[nodiscard]] bool low(std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now());
    // Forget the readings so far (after the caller stopped its engine, or when nothing of it runs).
    void reset() noexcept {
        under_ = 0;
        read_once_ = false;
        recent_.clear();
    }
    // The available bytes of the last reading (0 before the first).
    [[nodiscard]] std::uint64_t last_available() const noexcept { return last_available_; }

private:
    std::chrono::milliseconds interval_;
    int samples_;
    int under_ = 0;
    bool read_once_ = false;
    std::chrono::steady_clock::time_point last_{};
    std::uint64_t last_available_ = 0;
    // readings of the last kFallingWindow, oldest first
    std::deque<std::pair<std::chrono::steady_clock::time_point, std::uint64_t>> recent_;
};

}   // namespace astrala::proc
