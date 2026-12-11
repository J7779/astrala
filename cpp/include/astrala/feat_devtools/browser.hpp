// WP-16 feat_devtools: the browser tool, core side. Python reference: astrala/browser_tool.py (2026-12-09):
// check_url, url_refusal / local_refusal (own listeners, link-local), and on_route's fetch (netguard.safe_fetch when
// guarded, _local_fetch otherwise). Rendering is the `browser` helper (cpp/helpers/browser.py, WP-25): every request
// the page makes is asked of the core with ask("fetch", {method, url, headers, body_path, navigation, timeout}) and
// answered {status, headers, body_path, final_url}; any error answer is a refusal.
//
// The broker treats the helper as untrusted: every URL and every redirect hop goes through the netclient guard
// (guarded: public addresses only, DNS pinned, ports 80/443/8080/8443; both modes: never this app's own listeners,
// never link-local / metadata addresses; http and https only), response size and time are capped, the number of
// requests and total bytes per render are capped, a body_path the helper sends is accepted only inside its own temp
// folder (device + inode of every ancestor), bodies are written only there (O_EXCL, no symlink followed), and the
// page text comes back as data.
#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"
#include "astrala/netclient/client.hpp"
#include "astrala/netclient/guard.hpp"

namespace astrala::app {
class HelperHost;
}

namespace astrala::feat_devtools::browser {

inline constexpr double kDefaultTimeout = 25.0, kMaxTimeout = 120.0;
inline constexpr double kRequestTimeout = 15.0;                       // min(15.0, timeout) per request
inline constexpr std::size_t kMaxText = 40'000;
inline constexpr std::size_t kMaxRequests = 300;
inline constexpr std::size_t kMaxTotalBytes = 25u * 1024 * 1024;
inline constexpr std::size_t kMaxResponseBytes = 8u * 1024 * 1024;
inline constexpr int kMaxRedirects = 5;
inline constexpr std::size_t kMaxUrl = 8192;
inline constexpr std::size_t kMaxRequestHeaders = 64;
inline constexpr std::size_t kMaxBlocked = 50;
inline constexpr std::size_t kMaxScreenshotBytes = 16u * 1024 * 1024;
inline constexpr std::chrono::seconds kAskTimeout{20};

// browser_tool.check_url: "https://" added when there is no scheme; http/https only; netguard._check_url (any port).
// Error code "blocked" with Python's texts.
[[nodiscard]] Result<std::string> check_url(const Json& url);

// A path the helper sent, accepted only if it names an existing regular file (not a symlink) inside `root`, every
// ancestor up to root identified by device + inode and none a symlink. Fails closed ("forbidden" 403).
[[nodiscard]] Result<std::filesystem::path> contained_file(const std::filesystem::path& root, std::string_view path);

struct BrokerOptions {
    bool guarded = true;                                 // server mode or a non-admin: safe_fetch rules
    std::filesystem::path temp_dir;                      // the helper's private temp folder
    double timeout = kDefaultTimeout;
    std::shared_ptr<netclient::Resolver> resolver;       // nullptr = system resolver
    netclient::TestSeam test;                            // tests only
    const netclient::OwnListeners* listeners = nullptr;  // nullptr = the process-wide registry
};

// Answers the helper's fetch questions for one render. Thread-safe.
class FetchBroker {
public:
    explicit FetchBroker(BrokerOptions options);
    // CallOptions::on_ask. Any error is a refusal the helper turns into an aborted request.
    [[nodiscard]] Result<Json> answer(std::string_view question, const Json& data, std::stop_token stop = {});
    [[nodiscard]] std::size_t requests() const noexcept { return requests_.load(); }
    [[nodiscard]] std::size_t bytes() const noexcept { return bytes_.load(); }
    [[nodiscard]] std::size_t refused() const noexcept { return refused_.load(); }
    [[nodiscard]] const netclient::Policy& policy() const noexcept { return policy_; }

private:
    [[nodiscard]] Result<Json> fetch(const Json& data, std::stop_token stop);
    BrokerOptions options_;
    netclient::Policy policy_;
    std::atomic<std::size_t> requests_{0}, bytes_{0}, refused_{0};
    std::atomic<std::uint64_t> counter_{0};
};

// Why the browser may not open `url` at all (own listeners, link-local, and when guarded a non-public address), or
// nullopt. Called for the address the model asked for, before the helper is started.
[[nodiscard]] std::optional<std::string> url_refusal(std::string_view url, const BrokerOptions& options);

struct RenderResult {
    Json info;               // {url, final_url, title, text, truncated, blocked, requests, bytes, error, sandbox}
    std::string screenshot;  // PNG bytes (empty when none)
};
// browser_tool.render through the helper. Errors: "blocked" (the URL), "unavailable" (no helper / no browser).
[[nodiscard]] Result<RenderResult> render(app::HelperHost& host, const Json& url, bool guarded, double timeout,
                                          bool screenshot, BrokerOptions base = {}, std::stop_token stop = {});

}   // namespace astrala::feat_devtools::browser
