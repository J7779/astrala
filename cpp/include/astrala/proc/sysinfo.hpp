// System information for the status area, the engines and the licence binding (macOS public C APIs only:
// sysctl, Mach host statistics, libproc, statfs, IOKit).
//
// Python reference: astrala/sysinfo.py (system_memory, process_footprint), astrala/imagegen.py (_watch_memory: peak
// resident size of an engine, polled every second), astrala/insights.py (disk free).
#pragma once

#include <sys/types.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <thread>

#include "astrala/base/result.hpp"

namespace astrala::proc {

struct SystemMemory {
    std::uint64_t total = 0;          // hw.memsize
    std::uint64_t used = 0;           // sysinfo.py: total - (free + speculative + file-backed) pages, clamped
    std::uint64_t available = 0;      // total - used
    std::uint64_t free = 0;           // free + speculative pages
    std::uint64_t file_backed = 0;    // file cache (reclaimable)
    std::uint64_t wired = 0;
    std::uint64_t compressed = 0;     // pages held by the compressor
    std::uint64_t page_size = 0;
};
// System memory as sysinfo.py system_memory() computes it ("Memory Used" of Activity Monitor). Not cached.
[[nodiscard]] Result<SystemMemory> system_memory();

enum class MemoryPressure { normal, warning, critical, unknown };
// kern.memorystatus_vm_pressure_level (1 normal, 2 warning, 4 critical).
[[nodiscard]] MemoryPressure memory_pressure() noexcept;
[[nodiscard]] std::string_view to_string(MemoryPressure p) noexcept;

struct ProcessMemory {
    std::uint64_t footprint = 0;                 // ri_phys_footprint
    std::uint64_t resident = 0;                  // ri_resident_size
    std::uint64_t lifetime_max_footprint = 0;    // ri_lifetime_max_phys_footprint (kernel-tracked peak)
    // sysinfo.py process_footprint(): the larger of footprint and resident size (llama.cpp maps its weights).
    [[nodiscard]] std::uint64_t held() const noexcept { return footprint > resident ? footprint : resident; }
};
// Linux: /proc/<pid>/status; for a bubblewrap process (sandbox.hpp) the sum over the processes of its sandbox.
// Memory of one process of this user (proc_pid_rusage). Error "not_found" if it does not exist / is not visible.
[[nodiscard]] Result<ProcessMemory> process_memory(pid_t pid);
// sysinfo.py process_footprint(pid): bytes held, or nullopt.
[[nodiscard]] std::optional<std::uint64_t> process_footprint(pid_t pid);

// Records the peak resident size of a process by sampling it (imagegen.py _watch_memory: `ps -o rss=` every second;
// here proc_pid_rusage). Stops when destroyed or when the process is gone.
class PeakMemoryWatch {
public:
    explicit PeakMemoryWatch(pid_t pid, std::chrono::milliseconds interval = std::chrono::milliseconds(1000));
    PeakMemoryWatch(const PeakMemoryWatch&) = delete;
    PeakMemoryWatch& operator=(const PeakMemoryWatch&) = delete;
    // Largest resident size seen so far (bytes).
    [[nodiscard]] std::uint64_t peak_resident() const noexcept { return peak_.load(std::memory_order_relaxed); }

private:
    std::atomic<std::uint64_t> peak_{0};
    std::jthread thread_;
};

struct CpuInfo {
    unsigned logical = 0;         // hw.logicalcpu
    unsigned physical = 0;        // hw.physicalcpu
    unsigned performance = 0;     // hw.perflevel0.physicalcpu (0 if the machine has no levels)
    unsigned efficiency = 0;      // hw.perflevel1.physicalcpu
    std::string brand;            // machdep.cpu.brand_string, e.g. "Apple M4"
    std::string model;            // hw.model, e.g. "Mac16,1"
};
[[nodiscard]] CpuInfo cpu_info();

// kern.osproductversion, e.g. "26.1" ("" if unknown).
[[nodiscard]] std::string os_version();

struct DiskSpace {
    std::uint64_t total = 0;
    std::uint64_t free = 0;        // shutil.disk_usage(...).free: blocks available to this user
};
// Space on the volume holding `path` (statfs). Error "not_found"/"io".
[[nodiscard]] Result<DiskSpace> disk_space(const std::filesystem::path& path);

struct GpuMemory {
    std::optional<std::uint64_t> in_use;        // IOAccelerator PerformanceStatistics "In use system memory"
    std::optional<std::uint64_t> allocated;     // "Alloc system memory"
    std::optional<std::uint64_t> wired_limit;   // sysctl iogpu.wired_limit_mb (nullopt when 0 = system default)
    // Metal's recommendedMaxWorkingSetSize has only an Objective-C interface (needs a cpp/src/platform shim).
};
// GPU memory figures available through public C APIs (unified memory: these are parts of system memory).
[[nodiscard]] GpuMemory gpu_memory();

// IOPlatformUUID of this Mac (IOKit IOPlatformExpertDevice), upper-case with dashes. For the licence binding.
[[nodiscard]] Result<std::string> hardware_uuid();

}   // namespace astrala::proc
