// The 1 GiB memory reserve of every engine Astrala starts (see memguard.hpp). New in the C++ core (2026-12-10): the
// Python app had no such rule.
#include "astrala/proc/memguard.hpp"

#include <sys/stat.h>

#include <algorithm>
#include <cstdlib>
#include <format>
#include <mutex>
#include <utility>

namespace astrala::proc {

namespace {

std::mutex g_source_mu;
MemorySource g_source;   // empty: system_memory()

bool weight_name(std::string_view s) {
    const auto ends = [&](std::string_view ext) {
        if (s.size() < ext.size()) return false;
        const auto tail = s.substr(s.size() - ext.size());
        for (std::size_t i = 0; i < ext.size(); ++i) {
            const char c = tail[i] >= 'A' && tail[i] <= 'Z' ? static_cast<char>(tail[i] + 32) : tail[i];
            if (c != ext[i]) return false;
        }
        return true;
    };
    return ends(".gguf") || ends(".safetensors");
}

}   // namespace

void set_memory_source(MemorySource source) {
    std::lock_guard lock(g_source_mu);
    g_source = std::move(source);
}

Result<SystemMemory> read_memory() {
    MemorySource src;
    {
        std::lock_guard lock(g_source_mu);
        src = g_source;
    }
    if (src) return src();
    auto m = system_memory();
#ifndef NDEBUG
    // Debug builds only (a release build does not contain this): the tests' stand-in engines need almost no memory, but
    // the checks count what the real engine would take, more than a small build machine has free.
    static const std::uint64_t test_available = [] {
        const char* v = std::getenv("ASTRALA_TEST_AVAILABLE_GB");
        return v != nullptr ? static_cast<std::uint64_t>(std::strtoul(v, nullptr, 10)) << 30 : std::uint64_t{0};
    }();
    if (m && m->available < test_available) {
        m->available = test_available;
        m->total = std::max(m->total, m->used + test_available);
    }
#endif
    return m;
}

Result<std::uint64_t> spare_memory() {
    auto m = read_memory();
    if (!m) return std::unexpected(m.error());
    return m->available > kMemoryReserve ? m->available - kMemoryReserve : 0;
}

std::uint64_t weight_file_bytes(std::span<const std::string> argv) {
    std::uint64_t total = 0;
    for (const auto& a : argv) {
        if (a.empty() || a.front() == '-' || !weight_name(a)) continue;
        struct stat st {};
        if (::stat(a.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) total += static_cast<std::uint64_t>(st.st_size);
    }
    return total;
}

std::string format_gb(std::uint64_t bytes) {
    return std::format("{:.1f} GB", static_cast<double>(bytes) / 1e9);
}

Status check_fits(std::uint64_t need, std::string_view what) {
    auto spare = spare_memory();
    if (!spare) return {};
    return check_fits_in(need, *spare, what);
}

Status check_fits_in(std::uint64_t need, std::uint64_t spare, std::string_view what) {
    if (need <= spare) return {};
    return fail("memory", std::format("Not enough free memory for {}: it needs about {}, and only {} can be used while keeping "
                                      "1 GB free for macOS. Close other apps or unload other models, or use a smaller model.",
                                      what, format_gb(need), format_gb(spare)));
}

std::string low_memory_message(std::string_view what) {
    return std::format("Astrala stopped {} because the Mac had less than 1 GB of memory free. Close other apps or "
                       "use a smaller model or context.", what);
}

LowMemoryWatch::LowMemoryWatch(std::chrono::milliseconds interval, int samples)
    : interval_(interval), samples_(samples < 1 ? 1 : samples) {}

bool LowMemoryWatch::low(std::chrono::steady_clock::time_point now) {
    if (read_once_ && now - last_ < interval_) return under_ >= samples_;
    read_once_ = true;
    last_ = now;
    auto m = read_memory();
    if (!m) return under_ >= samples_;   // no reading: keep the count as it was
    last_available_ = m->available;
    if (m->available < kMemoryReserve) ++under_;
    else under_ = 0;
    while (!recent_.empty() && now - recent_.front().first > kFallingWindow) recent_.pop_front();
    bool falling = false;
    for (const auto& [t, a] : recent_)
        if (a > m->available && a - m->available > kFallingDrop) falling = true;
    recent_.emplace_back(now, m->available);
    if (falling && m->available < kFallingTrip) under_ = std::max(under_, samples_);
    return under_ >= samples_;
}

}   // namespace astrala::proc
