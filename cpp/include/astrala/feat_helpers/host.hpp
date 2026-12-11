// WP-25: the app-level helper host (app/helper.hpp implemented over proc::Helper) and the checks the core applies to
// everything a helper sends back. See cpp/docs/ARCHITECTURE.md §8 and cpp/docs/status/helpers.md.
//
// No model runs in a helper any more (MLX, the audiogen / threed workers and mlx_speech were removed 2026-12-10).
// Python reference: astrala/modelsafety.py harden_env, astrala/tools.py inside_any (file identity by device + inode).
#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "astrala/app/helper.hpp"
#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"
#include "astrala/proc/helper.hpp"

namespace astrala::feat_helpers {

inline constexpr std::chrono::minutes kHelperBlockedFor{10};        // after the restart budget is spent
inline constexpr std::chrono::milliseconds kIdleSweep{1'000};       // how often idle long-lived helpers are checked
inline constexpr std::size_t kMaxHelperNameBytes = 64;
inline constexpr std::size_t kMaxHelperEnv = 64;                    // HelperSpec::env entries
inline constexpr std::size_t kMaxHelperExtraArgs = 64;
inline constexpr std::string_view kSandboxExec = "/usr/bin/sandbox-exec";
// No helper may open network connections (custom_tool asks the core, helperkit/customtool_http.hpp). Names whose
// helper may not create processes either: they run code written by the model or the customer.
inline constexpr std::string_view kNoForkHelpers[] = {"custom_tool", "interpreter", "template"};
// The helpers that run JavaScript (JavaScriptCore, a macOS system framework). Elsewhere they are not built and the host
// answers "unavailable" with kNoJavaScript.
inline constexpr std::string_view kJavaScriptHelpers[] = {"custom_tool", "interpreter"};
inline constexpr std::string_view kNoJavaScript =
    "JavaScript tools need JavaScriptCore, which is only part of macOS; they are not available on this system.";
// Overrides the folder of the C++ helper programs (absolute; read only when HostOptions::read_environment).
inline constexpr std::string_view kHelpersDirEnv = "ASTRALA_HELPERS_DIR";
// Names the host does NOT wrap in sandbox-exec: Chromium (browser) applies its own Seatbelt sandbox, and Seatbelt
// profiles cannot be nested. The browser helper makes no request itself: every page request is asked of the core.
inline constexpr std::string_view kSelfSandboxedHelpers[] = {"browser"};
// An extra folder the sandbox lets a helper write to: set in HelperSpec::env by the caller (absolute, an existing
// directory, no symlink); the helper reads it too.
inline constexpr std::string_view kWritableDirEnv = "ASTRALA_HELPER_WRITE_DIR";

struct HostOptions {
    std::filesystem::path root;            // program resources: static/ and resources/
    // Folder of the C++ helper programs (interpreter, custom_tool, template, browser). Empty: ASTRALA_HELPERS_DIR,
    // else <exe dir>/../Helpers (app bundle), else <exe dir>/../../helpers (build tree: <build>/src/server/astrala-server).
    std::filesystem::path helpers_dir;
    std::filesystem::path logs;            // <data>/logs: helper-<name>.log
    std::filesystem::path work;            // host-owned folder: sandbox profiles and the helpers' temp roots (0700)
    bool read_environment = true;          // read ASTRALA_HELPERS_DIR from this process's environment
    bool sandbox = true;                   // run every helper under sandbox-exec with the host's profile
    // Applied to every proc::HelperConfig before the helper is made (tests shorten timeouts here).
    std::function<void(proc::HelperConfig&)> tune;
    // Steady clock for the restart budget (tests); default std::chrono::steady_clock::now.
    std::function<std::chrono::steady_clock::time_point()> now;
};

// The HelperHost the server plugs in with Services::set_helpers(). Thread-safe.
class ProcessHelperHost final : public app::HelperHost {
public:
    explicit ProcessHelperHost(HostOptions options);
    ~ProcessHelperHost() override;

    // Long-lived helper (first spec wins); "unavailable" (503) inside the restart block or without the program.
    [[nodiscard]] Result<std::shared_ptr<proc::Helper>> shared(const app::HelperSpec& spec) override;
    // One-job helper, started (hello received) before it is returned; shut down when destroyed.
    [[nodiscard]] Result<std::unique_ptr<proc::Helper>> once(const app::HelperSpec& spec) override;
    // <helpers_dir()>/<name>.
    [[nodiscard]] std::string program(std::string_view name) const override;
    // The folder of the C++ helper programs (see HostOptions::helpers_dir); empty if none can be determined.
    [[nodiscard]] std::filesystem::path helpers_dir() const;
    [[nodiscard]] Json status() const override;
    void stop_all() noexcept override;

    // Admin action: lifts the restart block of one helper (and forgets its crash history).
    void reset(std::string_view name);
    // The proc::HelperConfig the host would use for `spec` (tests and diagnostics). Writes no file.
    [[nodiscard]] Result<proc::HelperConfig> config_for(const app::HelperSpec& spec, bool for_once) const;
    // The Seatbelt profile text the host uses for a helper (deny network unless allowed, deny writes outside the
    // temp root, the writable folder and the system's per-user cache folders).
    [[nodiscard]] static std::string sandbox_profile(const std::filesystem::path& temp_root,
                                                     const std::optional<std::filesystem::path>& writable,
                                                     bool network, bool fork = true);

private:
    struct Entry;
    [[nodiscard]] Result<proc::HelperConfig> build(const app::HelperSpec& spec, bool for_once, bool write_profile) const;
    [[nodiscard]] std::chrono::steady_clock::time_point now() const;
    void sweep(std::stop_token stop);

    HostOptions options_;
    mutable std::mutex mu_;   // guards entries_ and blocked_; never held while a helper starts or stops
    std::map<std::string, std::shared_ptr<Entry>, std::less<>> entries_;
    std::map<std::string, std::chrono::steady_clock::time_point, std::less<>> blocked_until_;
    std::map<std::string, std::vector<std::chrono::steady_clock::time_point>, std::less<>> crash_times_;
    mutable std::uint64_t profile_counter_ = 0;   // guarded by mu_
    std::jthread sweeper_;    // last member: stopped and joined first
};

// --------------------------------------------------------------------------------------------- untrusted replies

// A path a helper returned, accepted only if it names an existing regular file (not a symlink) whose every ancestor
// up to `root` is identified by device + inode as `root` itself (astrala/tools.py inside_any, but failing closed:
// anything that cannot be resolved or stat'ed is refused). Errors: "forbidden" (403), "not_found".
[[nodiscard]] Result<std::filesystem::path> contained_file(const std::filesystem::path& root, std::string_view path);

}   // namespace astrala::feat_helpers
