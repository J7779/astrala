// System information: the parts that are the same on every system (see sysinfo_apple.cpp / sysinfo_linux.cpp).
#include <condition_variable>
#include <mutex>

#include "astrala/proc/sysinfo.hpp"

namespace astrala::proc {

std::string_view to_string(MemoryPressure p) noexcept {
    switch (p) {
    case MemoryPressure::normal: return "normal";
    case MemoryPressure::warning: return "warning";
    case MemoryPressure::critical: return "critical";
    case MemoryPressure::unknown: break;
    }
    return "unknown";
}


std::optional<std::uint64_t> process_footprint(pid_t pid) {
    auto m = process_memory(pid);
    if (!m) return std::nullopt;
    return m->held();
}

PeakMemoryWatch::PeakMemoryWatch(pid_t pid, std::chrono::milliseconds interval)
    : thread_([this, pid, interval](std::stop_token stop) {
          std::mutex mu;
          std::condition_variable_any cv;
          while (!stop.stop_requested()) {
              auto m = process_memory(pid);
              if (!m) return;
              std::uint64_t prev = peak_.load(std::memory_order_relaxed);
              while (m->resident > prev && !peak_.compare_exchange_weak(prev, m->resident, std::memory_order_relaxed)) {
              }
              std::unique_lock lock(mu);
              cv.wait_for(lock, stop, interval, [] { return false; });
          }
      }) {}


}   // namespace astrala::proc
