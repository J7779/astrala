// The SSRF guard (port of astrala/netguard.py): which destinations an outbound request may reach, decided for the
// first URL and again for every redirect hop, and the address each connection is pinned to.
//
//   Policy::public_only()  netguard.safe_fetch — server mode, non-admin users, published agents, update feed:
//                          ports 80/443/8080/8443, strict host rules, EVERY resolved address must be public.
//   Policy::local_owner()  netguard.open_fetch — the local owner's tools: private and loopback addresses allowed,
//                          any port, except this app's own listeners (OwnListeners).
//   trusted_origins        the owner's configured endpoints (model servers, actions with allow_local, MCP servers):
//                          exactly these scheme://host:port origins may resolve to private addresses in either mode
//                          (still never to the app's own listeners).
//   allowed_hosts          if not empty, only these host names (engines.py ALLOWED_HOSTS style allow-list); an entry
//                          that starts with "." (".hf.co") allows every subdomain of it, not the name itself.
#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/base/result.hpp"
#include "astrala/netclient/address.hpp"
#include "astrala/netclient/url.hpp"

namespace astrala::netclient {

inline constexpr std::size_t kMaxAddressesPerHost = 64;   // more DNS answers than this are refused
inline constexpr std::size_t kAddressesTried = 3;         // netguard: addrs[:3]

struct ResolveContext {
    std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max();
    std::stop_token stop;
};

// Name resolution. Implementations return every address (IPv4 and IPv6) for the name, duplicates removed, zone ids
// dropped; error code "unresolved" when the name does not resolve. Tests replace it.
class Resolver {
public:
    Resolver() = default;
    Resolver(const Resolver&) = delete;
    Resolver& operator=(const Resolver&) = delete;
    virtual ~Resolver() = default;
    [[nodiscard]] virtual Result<std::vector<IpAddress>> resolve(std::string_view host, std::uint16_t port,
                                                                 const ResolveContext& ctx) = 0;
};

// getaddrinfo(3). It cannot be interrupted: a stop request or the deadline is honoured when it returns.
class SystemResolver final : public Resolver {
public:
    [[nodiscard]] Result<std::vector<IpAddress>> resolve(std::string_view host, std::uint16_t port,
                                                         const ResolveContext& ctx) override;
};

// The process-wide shared system resolver.
[[nodiscard]] std::shared_ptr<Resolver> system_resolver();

// This app's own listening sockets (netguard.register_own_listener / is_own_listener). Thread-safe.
class OwnListeners {
public:
    // Declares (host, port) as one of this app's listeners; ports outside 1..65535 are ignored.
    void add(std::string_view host, std::uint16_t port);
    // The listener was closed.
    void remove(std::string_view host, std::uint16_t port);
    // Registered (host, port) pairs, sorted.
    [[nodiscard]] std::vector<std::pair<std::string, std::uint16_t>> list() const;
    // True when a listener is registered on this port.
    [[nodiscard]] bool has_port(std::uint16_t port) const;
    // True when (host, port) leads to one of the listeners: the port is registered and the host is this machine
    // (loopback, unspecified, 0.0.0.0/8, an IPv4-mapped form of those, an address of one of this machine's
    // interfaces, "localhost"/"*.localhost", or a name that resolves to ANY such address). No host = true.
    [[nodiscard]] bool is_own_listener(std::string_view host, std::uint16_t port, Resolver& resolver) const;
    // Same for an address the connection really reached.
    [[nodiscard]] bool is_own_listener(const IpAddress& ip, std::uint16_t port) const;

private:
    mutable std::mutex mutex_;
    std::set<std::pair<std::string, std::uint16_t>> listeners_;   // guarded by mutex_; host lower case, no brackets
};

// The process-wide registry (what server.py registers at startup).
[[nodiscard]] OwnListeners& own_listeners();

// Is this address one that a connection from this machine delivers to this machine (netguard._is_this_machine)?
// Decided for interface addresses by binding a UDP socket to it (nothing is sent).
[[nodiscard]] bool is_this_machine(const IpAddress& ip);

struct Origin {
    std::string scheme, host;
    std::uint16_t port = 0;
    friend bool operator==(const Origin&, const Origin&) = default;
};

// Parses "scheme://host[:port]" into an origin with a normalized host (lenient rules). Error code "invalid".
[[nodiscard]] Result<Origin> parse_origin(std::string_view origin);

struct Policy {
    enum class Mode : std::uint8_t { public_only, local_owner };
    Mode mode = Mode::public_only;
    std::vector<std::uint16_t> allowed_ports;      // empty = any port (local_owner default)
    std::vector<std::string> allowed_methods;      // upper case
    std::vector<std::string> allowed_hosts;        // empty = any; exact normalized names, ".suffix" = its subdomains
    std::vector<Origin> trusted_origins;           // may be private (see the file comment)
    bool refuse_link_local = false;                // browser_tool._LINK_LOCAL rule, also in local_owner mode
    const OwnListeners* listeners = nullptr;       // nullptr = the process-wide registry

    // netguard.safe_fetch: ports 80/443/8080/8443, GET/HEAD/POST, public addresses only.
    [[nodiscard]] static Policy public_only();
    // netguard.open_fetch: any port, GET/HEAD/POST/PUT/PATCH/DELETE/OPTIONS, private allowed, own listeners refused.
    [[nodiscard]] static Policy local_owner();
};

// One checked hop: where the request goes and which addresses it may connect to.
struct HopPlan {
    CheckedUrl url;
    NormalizedHost host;
    Origin origin;
    std::vector<IpAddress> addresses;   // all checked; the connection is pinned to one of the first kAddressesTried
    bool private_allowed = false;       // a trusted origin or local_owner mode
    [[nodiscard]] std::string request_url() const;   // scheme://host[:port]/target with the normalized host
};

// netguard.resolve_public: addresses of `host`, every one public, or error "blocked" (literal and names alike).
[[nodiscard]] Result<std::vector<IpAddress>> resolve_public(std::string_view host, std::uint16_t port, Resolver& resolver,
                                                            const ResolveContext& ctx = {});

// Static checks, resolution and address checks for one URL under `policy`. Error code "blocked" (refused),
// "timeout" or "cancelled".
[[nodiscard]] Result<HopPlan> plan_hop(std::string_view url, const Policy& policy, Resolver& resolver,
                                       const ResolveContext& ctx = {});

// May a connection made for `plan` go to `peer:port`? (checked again in the socket-open callback with the address
// the connection really uses).
[[nodiscard]] Status check_peer(const HopPlan& plan, const Policy& policy, const IpAddress& peer, std::uint16_t port);

inline constexpr std::string_view kOwnListenerReason = "That address is this app's own interface; tools cannot read it.";

}   // namespace astrala::netclient
