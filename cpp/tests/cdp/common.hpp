// Shared test helpers: the browser under test, ports 19700-19749, scratch folders.
#pragma once

#if !ASTRALA_WINDOWS
#include <signal.h>
#endif

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>

#include "astrala/cdp/browser.hpp"
#if !ASTRALA_WINDOWS
#include "os.hpp"   // src/cdp (process listing for the leak checks)
#endif

namespace cdptest {

using namespace std::chrono_literals;

// Ports (brief: 19700-19749).
inline constexpr std::uint16_t kPortPages = 19700;
inline constexpr std::uint16_t kPortOwn = 19701;      // plays "the app's own listener"
inline constexpr std::uint16_t kPortOther = 19702;
inline constexpr std::uint16_t kPortHelper = 19710;
inline constexpr std::uint16_t kPortHelperOwn = 19711;
inline constexpr std::uint16_t kPortBroker = 19720;
inline constexpr std::uint16_t kPortBrokerOwn = 19721;

inline std::filesystem::path scratch(const std::string& name) {
    const std::filesystem::path p = std::filesystem::path(CDP_SCRATCH) / name;
    std::filesystem::create_directories(p);
    return p;
}

// The browser used by every real-browser test (find_browser's normal search; ASTRALA_BROWSER overrides).
inline const std::optional<astrala::cdp::FoundBrowser>& browser_exe() {
    static const std::optional<astrala::cdp::FoundBrowser> found = [] {
        auto f = astrala::cdp::find_browser();
        return f ? std::optional(*f) : std::nullopt;
    }();
    return found;
}

inline astrala::cdp::LaunchOptions launch_options(const std::string& name) {
    astrala::cdp::LaunchOptions o;
    o.temp_root = scratch(name);
    o.log_path = scratch(name) / "browser.log";
    return o;
}

#if !ASTRALA_WINDOWS
inline bool pid_alive(pid_t pid) { return pid > 0 && (::kill(pid, 0) == 0 || errno == EPERM); }

inline std::size_t group_members(pid_t pgid) { return astrala::cdp::os::group_pids(pgid, 4096).size(); }
#endif

}   // namespace cdptest

#if ASTRALA_WINDOWS   // Browser::launch is unavailable on Windows (core.cpp)
#define NEED_BROWSER()                                                                                    \
    do {                                                                                                  \
        std::fputs("  SKIPPED: Browser::launch is unavailable on Windows (no headless browser yet)\n", stderr); \
        return;                                                                                           \
    } while (0)
#else
#define NEED_BROWSER()                                                              \
    do {                                                                            \
        if (!cdptest::browser_exe()) {                                              \
            std::fputs("  SKIPPED: no Chromium-family browser on this machine\n", stderr); \
            return;                                                                 \
        }                                                                           \
    } while (0)
#endif
