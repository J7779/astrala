// Helper processes (the C++ helper programs: interpreter, custom_tool, template, browser), app level. CONTRACT header
// (lead). The wire protocol and the supervised client are the `proc` foundation library's (astrala/proc/helper.hpp,
// cpp/docs/HELPER_PROTOCOL.md); this header only decides which helper runs which program with which environment, and keeps the
// long-lived ones. WP-25 implements it and plugs it in with Services::set_helpers(). See ARCHITECTURE §8.
#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"
#include "astrala/proc/helper.hpp"

namespace astrala::app {

inline constexpr int kHelperMaxRestarts = 3;                    // per kHelperRestartWindow, then "unavailable"
inline constexpr std::chrono::minutes kHelperRestartWindow{5};

// How a helper is started. `program` is a C++ helper program in the helpers folder (or a test fake); the environment is minimal and hardened (no ASTRALA_* secrets, HF_HUB_OFFLINE=1, no telemetry).
struct HelperSpec {
    std::string name;                         // "custom_tool", "template", "interpreter", "browser"
    std::string program;                      // absolute path of the helper program
    std::vector<std::string> extra_args;
    std::vector<std::pair<std::string, std::string>> env;   // added to the hardened environment
    std::chrono::seconds idle_stop{600};      // long-lived helpers are shut down after this much idle time
    std::chrono::milliseconds request_timeout{600'000};
    std::optional<std::uint64_t> max_resident_bytes;        // watchdog (template renderer, interpreter)
};

// Starts and keeps helpers. Owned by Services; thread-safe.
class HelperHost {
public:
    HelperHost() = default;
    HelperHost(const HelperHost&) = delete;
    HelperHost& operator=(const HelperHost&) = delete;
    virtual ~HelperHost() = default;

    // The long-lived helper registered under spec.name (created on first use; the spec of the first call wins).
    // "unavailable" when the restart budget is spent or the helper program is missing.
    [[nodiscard]] virtual Result<std::shared_ptr<proc::Helper>> shared(const HelperSpec& spec) = 0;
    // A helper for one job (memory returned when it exits): started now, shut down when the object is destroyed.
    [[nodiscard]] virtual Result<std::unique_ptr<proc::Helper>> once(const HelperSpec& spec) = 0;
    // The program path for a helper name: <helpers folder>/<name>.
    [[nodiscard]] virtual std::string program(std::string_view name) const = 0;
    // [{"name","running","pid","starts","crashes","last_error"}] for the admin status page.
    [[nodiscard]] virtual Json status() const = 0;
    // Shuts every helper down (shutdown of the server).
    virtual void stop_all() noexcept = 0;
};

}   // namespace astrala::app
