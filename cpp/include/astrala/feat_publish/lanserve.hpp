// WP-09 feat_publish: "Agents on your network" — a second listener that exposes ONLY the published-agent surface.
// Python reference: astrala/lanserve.py (LanGate, HostPolicy, host names, LanServer), astrala/features/lanserve.py.
//
// The LAN listener is its own http::Server with its own router: only the allow-listed routes exist there, so the
// main port's routes are not reachable through it at all. Every request first passes the gate (deny by default:
// method + decoded path + raw target must be on the list, else 404 before any handler; then exactly one Host header
// naming this machine with the listener's port, else 403; cookies, personal API keys and forwarded headers are
// hidden from the handlers; /v1/ needs a web key; bodies are capped at kBodyLimit).
#pragma once

#include <atomic>
#include <functional>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "astrala/app/store_impl.hpp"
#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::http {
class Request;
class Server;
}   // namespace astrala::http

namespace astrala::app {
class Services;
}
namespace astrala::feat_publish {
class PublishApi;
}

namespace astrala::feat_publish::lan {

inline constexpr std::uint16_t kDefaultPort = 8790;
inline constexpr std::uint64_t kBodyLimit = 512 * 1024;          // BODY_LIMIT
inline constexpr std::size_t kMaxExtraHosts = 10;
inline constexpr std::size_t kMaxConnections = 200;              // uvicorn limit_concurrency
inline constexpr int kRefreshSeconds = 30;                       // address refresh while running

// One gate verdict.
enum class Verdict { pass, not_found, bad_host, need_web_key };

// route_allowed(method, path): the allow-list (ROUTES + STATIC_FILES).
[[nodiscard]] bool route_allowed(std::string_view method, std::string_view path);
// allow_list(): human-readable rules (for the settings page).
[[nodiscard]] Json allow_list();
// split_host(value): (host, port) of a Host header, nullopt when malformed (IPv6 literals refused).
[[nodiscard]] std::optional<std::pair<std::string, std::string>> split_host(std::string_view value);
// clean_name(value): a host name the owner may add (lower-case DNS name or IPv4 address), or nullopt.
[[nodiscard]] std::optional<std::string> clean_name(const Json& value);
// host_names(interface, extra, addresses, hostname).
[[nodiscard]] std::set<std::string> host_names(std::string_view interface, const Json& extra, const Json& addresses,
                                               const std::optional<std::string>& hostname);
// This machine's IPv4 addresses other than loopback / link-local: [{"ip","iface","private"}], ordered as Python.
[[nodiscard]] Json lan_addresses();
// The multicast-DNS name ("name.local") or nullopt.
[[nodiscard]] std::optional<std::string> local_hostname();
// Headers the gate hides from handlers on the LAN listener (DROP_HEADERS), plus the token filters.
[[nodiscard]] bool header_dropped(std::string_view lower_name, std::string_view value) noexcept;

// Which Host headers the listener answers to. Thread-safe; the name set is replaced as a whole.
class HostPolicy {
public:
    HostPolicy(std::uint16_t port, std::set<std::string> names);
    [[nodiscard]] bool check(std::string_view header) const;
    void replace(std::set<std::string> names);
    [[nodiscard]] std::uint16_t port() const noexcept { return port_; }

private:
    std::uint16_t port_;
    mutable std::mutex mu_;                 // guards names_
    std::set<std::string> names_;
};

// The gate's decision for one request (pure; used by the LAN router's middleware and by the core's LanGate).
[[nodiscard]] Verdict gate(const http::Request& request, const HostPolicy& policy);

// The core's LanGate interface (Host verdict for requests the core itself accepts on a "lan" listener).
class CoreLanGate final : public app::LanGate {
public:
    explicit CoreLanGate(std::shared_ptr<const HostPolicy> policy) : policy_(std::move(policy)) {}
    [[nodiscard]] bool host_ok(const http::Request& request) const override;
    void set(std::shared_ptr<const HostPolicy> policy);

private:
    mutable std::mutex mu_;                 // guards policy_
    std::shared_ptr<const HostPolicy> policy_;
};

// The second server (LanServer). start/stop are serialised; the address refresh runs on its own jthread.
class LanServer {
public:
    explicit LanServer(std::shared_ptr<PublishApi> api);
    LanServer(const LanServer&) = delete;
    LanServer& operator=(const LanServer&) = delete;
    ~LanServer();

    // Binds `interface` ("all" = 0.0.0.0, or an IPv4 address) : port. Errors carry Python's LanError texts.
    [[nodiscard]] Status start(std::string interface, std::uint16_t port, std::vector<std::string> extra_hosts,
                               app::Services& svc);
    void stop() noexcept;
    [[nodiscard]] bool running() const;
    // (bound host, port) while running.
    [[nodiscard]] std::optional<std::pair<std::string, std::uint16_t>> bound() const;
    // For tests: replace the address/hostname source used by start() and the refresh loop.
    void set_address_source(std::function<std::pair<Json, std::optional<std::string>>()> source);
    [[nodiscard]] std::shared_ptr<const HostPolicy> policy() const;

private:
    void stop_locked() noexcept;
    std::shared_ptr<PublishApi> api_;
    mutable std::mutex mu_;                  // guards everything below
    std::unique_ptr<http::Server> server_;
    std::shared_ptr<HostPolicy> policy_;
    std::optional<std::pair<std::string, std::uint16_t>> bound_;
    std::vector<std::string> extra_;
    std::string interface_;
    std::function<std::pair<Json, std::optional<std::string>>()> source_;
    std::jthread refresher_;
};

}   // namespace astrala::feat_publish::lan
