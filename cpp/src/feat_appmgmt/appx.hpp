// App shell extras (astrala/features/appx.py): per-user preferences, the WCAG palette generator, the local-mode
// app lock (enforced in the request gate), the service worker and the launch-at-login LaunchAgent.
#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/app/context.hpp"
#include "astrala/app/feature.hpp"
#include "astrala/app/services.hpp"
#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::appmgmt {

inline constexpr std::string_view kLaunchLabel = "com.astrala.server";
inline constexpr std::size_t kLockPassMax = 1024;          // str(...)[:1024] before comparing
inline constexpr std::int64_t kLockMaxFreeFails = 5;       // AppLock.MAX_FREE_FAILS
inline constexpr double kLockMaxBackoff = 300.0;
inline constexpr double kWcagAA = 4.5;                     // AA

// ---- preferences
[[nodiscard]] Json default_prefs();
// clean_prefs: the validated patch, or the ValueError text.
[[nodiscard]] Result<Json> clean_prefs(const Json& patch);
[[nodiscard]] Json load_prefs(app::Services& svc, std::string_view user_id);
[[nodiscard]] Result<Json> save_prefs(app::Services& svc, std::string_view user_id, const Json& patch);

// ---- colour
[[nodiscard]] bool hex_colour_ok(std::string_view hex) noexcept;   // HEX_RE.match (Python `$` allows a final "\n")
[[nodiscard]] double contrast(std::string_view a, std::string_view b);
[[nodiscard]] Json tonal_palette(std::string_view hex);
[[nodiscard]] Json palette_checks(const Json& palette);

// ---- LaunchAgent
struct LaunchAgentSpec {
    std::string program;        // the astrala-server binary
    std::string root;           // working directory (program resources)
    std::string host;
    std::optional<int> port;
    std::optional<std::string> data_dir;
    std::string home;           // for the log path in ~/Library/Logs (a string in the plist; nothing is written there)
};
// The plist (XML, keys sorted as plistlib writes them).
[[nodiscard]] std::string launch_agent_plist(const LaunchAgentSpec& spec);

struct AppxOptions {
    std::string launch_agents_dir;   // where the plist is written (tests: a scratch folder)
    // Runs /bin/launchctl with these arguments (production); tests pass a recorder. Empty = never run.
    std::function<void(const std::vector<std::string>&)> launchctl;
#if defined(__APPLE__)
    bool darwin = true;              // launch at login (a LaunchAgent) exists only on macOS
#else
    bool darwin = false;             // elsewhere the launcher answers "supported": false and refuses (400)
#endif
    std::string program;             // this executable
};
// Production options: ASTRALA_LAUNCHAGENTS_DIR or ~/Library/LaunchAgents; launchctl unless ASTRALA_NO_LAUNCHCTL.
[[nodiscard]] AppxOptions default_appx_options();

// ---- the lock
class AppLock {
public:
    explicit AppLock(app::Services& svc);
    [[nodiscard]] Json config();
    void save(const Json& cfg);
    [[nodiscard]] bool active();
    [[nodiscard]] bool is_locked();
    void set_locked(bool locked);
    void touch();                                    // last_activity = now
    void activity();
    // (ok, retry_after_seconds): the one place the passphrase is compared.
    [[nodiscard]] std::pair<bool, double> check(std::string_view passphrase);
    [[nodiscard]] std::pair<bool, double> unlock(std::string_view passphrase);
    [[nodiscard]] Json state();
    // Is this request refused because the app is locked?
    [[nodiscard]] bool refuses(const app::Context& ctx);
    // The lock part of the request gate: 423 for refused API calls (not "/").
    [[nodiscard]] std::optional<app::JsonReply> gate(const app::Context& ctx);
    // The response gate: the shell at "/" answers 303 to /lock while locked (LockGate).
    [[nodiscard]] std::optional<app::RawReply> page_gate(const app::Context& ctx);

private:
    void check_idle_locked();
    [[nodiscard]] bool web_key_request(const app::Context& ctx);
    app::Services& svc_;
    std::recursive_mutex mutex_;   // guards everything below
    bool locked_ = false;
    std::chrono::steady_clock::time_point last_activity_;
    std::int64_t fails_ = 0;
    std::chrono::steady_clock::time_point retry_at_{};
    std::optional<Json> cfg_;
};

[[nodiscard]] std::string lock_page_html(std::string_view nonce);
// sw_source(): static/sw.js with the cache version filled in.
[[nodiscard]] Result<std::string> sw_source(std::string_view root, std::string_view version);

[[nodiscard]] Status install_appx_routes(app::Routes& routes, app::Services& svc, std::shared_ptr<AppLock> lock,
                                         std::shared_ptr<AppxOptions> options);

}   // namespace astrala::appmgmt
