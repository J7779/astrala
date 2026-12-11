// WP-25: one update check for Astrala itself (Settings -> Updates). Port of astrala/appupdate.py; the routes are in
// the "appupdate" feature (astrala/features/appupdate.py), registered by this library.
//
// Nothing is downloaded or installed: the feed is fetched (https/443 only through netclient's guard, no redirects,
// 256 KB, 10 s), its Ed25519 signature is verified (crypto::verify_update_feed) before any field is read, then it is
// parsed strictly and checked against the last accepted feed (no rollback), its issue time (no future) and expiry.
#pragma once

#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::db {
class Database;
}

namespace astrala::feat_helpers::appupdate {

inline constexpr std::size_t kMaxFeed = 256 * 1024;                   // MAX_FEED
inline constexpr double kTimeoutSeconds = 10.0;                       // TIMEOUT
inline constexpr double kDay = 24 * 3600;                             // DAY
inline constexpr double kRemindSeconds = kDay;                        // REMIND_SECONDS
inline constexpr double kFutureSlack = kDay;                          // FUTURE_SLACK
inline constexpr std::string_view kKvKey = "appupdate.state";         // KV
inline constexpr std::size_t kMaxNotes = 20'000;                      // code points
inline constexpr std::size_t kMaxUrl = 2048;
inline constexpr std::int64_t kMaxSize = std::int64_t{20} * 1024 * 1024 * 1024;
inline constexpr std::size_t kMaxVersionLength = 40;
inline constexpr std::size_t kMaxHosts = 20;
inline constexpr std::size_t kMaxDownloads = 20;
inline constexpr double kCheckEvery = 3600.0;                         // features/appupdate.py CHECK_EVERY
inline constexpr std::size_t kMaxBody = 2048;                         // features/appupdate.py _body

inline constexpr std::string_view kNotSetUp = "Update checks are not set up for this build.";
inline constexpr std::string_view kNoKey =
    "Update checks are not set up for this build: it has no signing key, so update information could not be trusted.";
inline constexpr std::string_view kRedirected =
    "The update address answered with a redirect. Redirects are not followed; publish the file at its final address.";
inline constexpr std::string_view kTooLarge = "The update information is larger than 256 KB; it was not read.";

// A version sort key: (major, minor, patch, 0 for a pre-release / 1 for a release, identifiers) where an identifier
// is (0, number, "") or (1, 0, text). Python version_key.
struct VersionKey {
    std::int64_t major = 0, minor = 0, patch = 0, release = 1;
    std::vector<std::tuple<int, std::int64_t, std::string>> ids;
    auto operator<=>(const VersionKey&) const = default;
};
// X.Y.Z[-pre.release] (each number 0 or 1..9999 without a leading zero, at most 5 identifiers of 1..16 ASCII
// alphanumerics, at most 40 bytes); nullopt otherwise.
[[nodiscard]] std::optional<VersionKey> version_key(std::string_view v);
// True only if both parse and candidate sorts after current.
[[nodiscard]] bool is_newer(std::string_view current, std::string_view candidate);
// "YYYY-MM-DDTHH:MM:SSZ" (a valid UTC time) -> POSIX seconds; nullopt otherwise.
[[nodiscard]] std::optional<double> parse_stamp(const Json& s);
// "macos-arm64" style (Python platform_key()).
[[nodiscard]] std::string platform_key();
// "Astrala/<version> (<platform>)".
[[nodiscard]] std::string user_agent(std::string_view version);
// Host names of the download allow-list: comma-separated text or an array, at most 20, lowercased, trailing dot
// removed, invalid names dropped (Python _hosts).
[[nodiscard]] std::vector<std::string> parse_hosts(const Json& value);

struct FeedConfig {
    std::string url, public_key;
    std::vector<std::string> download_hosts;
    std::string source;   // "build" | "astrala.toml" | "environment"
};
// Sources in Python's order, a later one winning: <root>/resources/update_feed.json, astrala.toml [updates], then the
// environment (ASTRALA_UPDATE_URL / _PUBKEY / _DOWNLOAD_HOSTS). Never the settings store.
struct ConfigSources {
    Json build;                              // the build file's object (or null)
    std::string toml_url, toml_key;
    std::vector<std::string> toml_hosts;
    std::optional<std::string> env_url, env_key, env_hosts;
};
[[nodiscard]] FeedConfig resolve_config(const ConfigSources& sources);
// True for the loopback test seam: from the environment, not bundled, http(s)://127.0.0.1:<port> without credentials.
[[nodiscard]] bool loopback_test(std::string_view url, std::string_view source, bool bundled);

// Strict field checks on a VERIFIED feed (Python parse_feed). Error code "feed", message shown to the person.
[[nodiscard]] Result<Json> parse_feed(const Json& data, std::string_view feed_url,
                                      const std::vector<std::string>& download_hosts);
// Refuses a feed older than the accepted floor, issued in the future, or expired (Python check_fresh).
[[nodiscard]] Status check_fresh(const Json& feed, const Json& floor, double now);
// Python _clean_text: control characters except \n and \t removed, then Python str.strip().
[[nodiscard]] std::string clean_text(std::string_view s);

// Fetches the feed bytes for (url, source). Error code "feed" carries the person-facing message.
using Fetch = std::function<Result<std::string>(const std::string& url, const std::string& source)>;
// The real fetch: loopback seam or https/443 through netclient (no redirects, 256 KB, 10 s).
[[nodiscard]] Result<std::string> fetch_feed(const std::string& url, const std::string& source, std::string_view version,
                                             bool bundled);

struct UpdaterOptions {
    db::Database* db = nullptr;                    // nullptr: state kept in memory
    std::function<FeedConfig()> config;            // called for every check/status (the environment may change)
    Fetch fetch;
    std::function<double()> now;                   // time.time()
    std::string version;                           // astrala.__version__
    std::string platform;                          // platform_key()
    std::string os_version;                        // "" off macOS
    std::function<void(std::string_view)> log_error;
};

// Python Updater: the state lives in kv["appupdate.state"].
class Updater {
public:
    explicit Updater(UpdaterOptions options);
    [[nodiscard]] Json state() const;
    [[nodiscard]] bool auto_enabled() const;
    // The automatic check: configured, switched on, last automatic check at least a day ago.
    [[nodiscard]] bool due(std::optional<double> now = std::nullopt) const;
    // Fetches, verifies, parses and stores; returns status(true). Never fails (errors are stored in the state).
    [[nodiscard]] Json check(bool automatic = false);
    // Error "invalid" (400, "That is not the version on offer.") or "conflict" (409, critical update).
    [[nodiscard]] Result<Json> skip(const Json& version);
    [[nodiscard]] Json remind();
    [[nodiscard]] Json set_auto(bool on);
    [[nodiscard]] Json status(bool admin) const;

private:
    void save(const Json& st);
    UpdaterOptions o_;
    std::mutex check_mu_;          // one check at a time (Python asyncio.Lock)
    mutable std::mutex mem_mu_;    // guards mem_
    Json mem_ = Json::object();
};

}   // namespace astrala::feat_helpers::appupdate
