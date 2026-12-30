// Port of astrala/netguard.py: resolve_public, _getaddrinfo/_resolve_all, register_own_listener,
// unregister_own_listener, own_listeners, _is_this_machine, is_own_listener; plus the per-hop decisions of
// safe_fetch / open_fetch, actions.guarded_request (allow_local for the owner's configured origin) and
// engines.check_url (host allow-list). Tests: tests/unit/test_netguard.py, tests/security/test_round5_web.py
// (WEB5-1), tests/security/test_round5_exec.py (EXEC-2).
#include "astrala/netclient/guard.hpp"

#include "netsock.hpp"   // cpp/src/http: POSIX sockets / Winsock

#include <algorithm>
#include <cstring>
#include <format>

namespace astrala::netclient {
namespace {

std::unexpected<Error> blocked(std::string message) { return fail("blocked", std::move(message), 403); }

struct AddrinfoFree {
    void operator()(addrinfo* p) const noexcept {
        if (p != nullptr) freeaddrinfo(p);
    }
};

std::string listener_key(std::string_view host) {
    std::string h;
    for (const char c : host) {
        if (c == ' ' || c == '\t' || c == '[' || c == ']') continue;
        h.push_back((c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c);
    }
    while (!h.empty() && h.back() == '.') h.pop_back();
    return h;
}

bool is_localhost_name(std::string_view n) noexcept { return n == "localhost" || n.ends_with(".localhost"); }
// An allow-list entry: an exact normalized name, or ".suffix" for any subdomain of suffix (one label at least before it).
bool host_allowed(const std::vector<std::string>& allowed, std::string_view name) noexcept {
    for (const auto& a : allowed) {
        if (a == name) return true;
        if (a.size() > 1 && a.front() == '.' && name.size() > a.size() && name.ends_with(a) && name[name.size() - a.size() - 1] != '.') return true;
    }
    return false;
}

}   // namespace

// ------------------------------------------------------------------------------------------------ resolver

Result<std::vector<IpAddress>> SystemResolver::resolve(std::string_view host, std::uint16_t port, const ResolveContext& ctx) {
    if (ctx.stop.stop_requested()) return fail("cancelled", "The request was cancelled.");
    const std::string name(host);
    if (name.empty() || name.size() > kMaxHostLength || name.find('\0') != std::string::npos)
        return fail("unresolved", "The host could not be resolved.");
    if (!netsock::startup()) return fail("unresolved", "The host could not be resolved.");
#if ASTRALA_WINDOWS
    {   // getaddrinfo refuses the short and hexadecimal IPv4 forms ("127.1", "0x7f.0.0.1") that it accepts elsewhere
        // Looked up by name: MinGW has no header for it. The export has been in ntdll.dll since Windows Vista.
        using Parse = LONG(NTAPI*)(const char*, BOOLEAN, const char**, in_addr*);
        static const auto parse = reinterpret_cast<Parse>(
            reinterpret_cast<void*>(::GetProcAddress(::GetModuleHandleW(L"ntdll.dll"), "RtlIpv4StringToAddressA")));
        in_addr v4{};
        const char* rest = nullptr;
        if (parse != nullptr && parse(name.c_str(), FALSE, &rest, &v4) == 0 && rest != nullptr && *rest == '\0')
            return std::vector<IpAddress>{IpAddress::from_v4(ntohl(v4.s_addr))};
    }
#endif
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* raw = nullptr;
    const std::string service = std::format("{}", port);
    const int rc = ::getaddrinfo(name.c_str(), service.c_str(), &hints, &raw);
    std::unique_ptr<addrinfo, AddrinfoFree> list(raw);
    if (ctx.stop.stop_requested()) return fail("cancelled", "The request was cancelled.");
    if (std::chrono::steady_clock::now() > ctx.deadline) return fail("timeout", "The request timed out.");
    if (rc != 0) return fail("unresolved", "The host could not be resolved.");
    std::vector<IpAddress> out;
    for (const addrinfo* ai = list.get(); ai != nullptr && out.size() < kMaxAddressesPerHost; ai = ai->ai_next) {
        IpAddress ip;
        // C API boundary: getaddrinfo hands sockaddr storage typed by ai_family.
        if (ai->ai_family == AF_INET && ai->ai_addrlen >= sizeof(sockaddr_in)) {
            sockaddr_in sin{};
            std::memcpy(&sin, ai->ai_addr, sizeof sin);
            ip = IpAddress::from_v4(ntohl(sin.sin_addr.s_addr));
        } else if (ai->ai_family == AF_INET6 && ai->ai_addrlen >= sizeof(sockaddr_in6)) {
            sockaddr_in6 sin6{};
            std::memcpy(&sin6, ai->ai_addr, sizeof sin6);
            ip.family = IpAddress::Family::v6;
            std::memcpy(ip.bytes.data(), &sin6.sin6_addr, 16);
        } else {
            continue;
        }
        if (std::ranges::none_of(out, [&](const IpAddress& o) { return o.same_address(ip); })) out.push_back(ip);
    }
    return out;
}

std::shared_ptr<Resolver> system_resolver() {
    static const std::shared_ptr<Resolver> instance = std::make_shared<SystemResolver>();
    return instance;
}

// ------------------------------------------------------------------------------------------------ own listeners

bool is_this_machine(const IpAddress& raw) {
    IpAddress ip = unmap_v4(raw);
    ip.scope.clear();
    const auto cls = classify(ip);
    if (cls == AddressClass::loopback) return true;
    if (ip.is_v4() && cls == AddressClass::this_network) return true;   // 0.0.0.0/8 "this host"
    if (!ip.is_v4() && std::ranges::all_of(ip.bytes, [](std::uint8_t b) { return b == 0; })) return true;   // ::
    if (cls == AddressClass::multicast) return false;
    const int family = ip.is_v4() ? AF_INET : AF_INET6;
    const netsock::Sock s = netsock::open_socket(family, SOCK_DGRAM, 0, false);
    if (!s.valid()) return false;
    int rc = -1;
    // C API boundary: bind() takes a generic sockaddr pointer.
    if (ip.is_v4()) {
        sockaddr_in sin{};
#if ASTRALA_MACOS
        sin.sin_len = sizeof sin;
#endif
        sin.sin_family = AF_INET;
        sin.sin_addr.s_addr = htonl(ip.v4());
        rc = netsock::bind_to(s.get(), reinterpret_cast<const sockaddr*>(&sin), sizeof sin);
    } else {
        sockaddr_in6 sin6{};
#if ASTRALA_MACOS
        sin6.sin6_len = sizeof sin6;
#endif
        sin6.sin6_family = AF_INET6;
        std::memcpy(&sin6.sin6_addr, ip.bytes.data(), 16);
        rc = netsock::bind_to(s.get(), reinterpret_cast<const sockaddr*>(&sin6), sizeof sin6);
    }
    return rc == 0;
}

void OwnListeners::add(std::string_view host, std::uint16_t port) {
    if (port == 0) return;
    const std::scoped_lock lock(mutex_);
    listeners_.emplace(listener_key(host), port);
}

void OwnListeners::remove(std::string_view host, std::uint16_t port) {
    const std::scoped_lock lock(mutex_);
    listeners_.erase({listener_key(host), port});
}

std::vector<std::pair<std::string, std::uint16_t>> OwnListeners::list() const {
    const std::scoped_lock lock(mutex_);
    return {listeners_.begin(), listeners_.end()};
}

bool OwnListeners::has_port(std::uint16_t port) const {
    const std::scoped_lock lock(mutex_);
    return std::ranges::any_of(listeners_, [&](const auto& l) { return l.second == port; });
}

bool OwnListeners::is_own_listener(const IpAddress& ip, std::uint16_t port) const {
    return has_port(port) && is_this_machine(ip);
}

bool OwnListeners::is_own_listener(std::string_view host, std::uint16_t port, Resolver& resolver) const {
    if (!has_port(port)) return false;
    std::string name = listener_key(host);
    if (const auto pct = name.find('%'); pct != std::string::npos) name.resize(pct);
    if (name.empty()) return true;   // no host at all: a client would fall back to the local machine
    if (is_localhost_name(name)) return true;
    if (const auto ip = parse_ip(name)) return is_this_machine(*ip);
    if (auto ascii = idna_to_ascii(name)) name = *ascii;
    auto addrs = resolver.resolve(name, port, {});
    if (!addrs) return false;   // does not resolve: it cannot be connected to either (the peer check backs this up)
    return std::ranges::any_of(*addrs, [](const IpAddress& a) { return is_this_machine(a); });
}

OwnListeners& own_listeners() {
    static OwnListeners registry;
    return registry;
}

// ------------------------------------------------------------------------------------------------ policy

Policy Policy::public_only() {
    Policy p;
    p.mode = Mode::public_only;
    p.allowed_ports = {80, 443, 8080, 8443};
    p.allowed_methods = {"GET", "HEAD", "POST"};
    return p;
}

Policy Policy::local_owner() {
    Policy p;
    p.mode = Mode::local_owner;
    p.allowed_methods = {"GET", "HEAD", "POST", "PUT", "PATCH", "DELETE", "OPTIONS"};
    return p;
}

Result<Origin> parse_origin(std::string_view origin) {
    while (origin.ends_with('/')) origin.remove_suffix(1);
    auto u = check_url(origin, {});
    if (!u) return fail("invalid", u.error().message);
    if (u->target != "/") return fail("invalid", "An origin has no path or query.");
    auto h = normalize_host(u->host, HostRules::lenient);
    if (!h) return fail("invalid", h.error().message);
    return Origin{u->scheme, h->name, u->port};
}

std::string HopPlan::request_url() const {
    const std::string h = host.literal && host.name.find(':') != std::string::npos ? "[" + host.name + "]" : host.name;
    const std::uint16_t def = url.scheme == "https" ? 443 : 80;
    const std::string port = url.port == def ? std::string() : std::format(":{}", url.port);
    return url.scheme + "://" + h + port + encode_target(url.target);
}

Result<std::vector<IpAddress>> resolve_public(std::string_view host, std::uint16_t port, Resolver& resolver,
                                              const ResolveContext& ctx) {
    auto n = normalize_host(host, HostRules::strict);
    if (!n) return std::unexpected(n.error());
    if (n->literal) {
        const auto ip = parse_ip(n->name);
        if (!ip || !is_public_ip(*ip)) return blocked("That address is on a private or reserved network.");
        return std::vector<IpAddress>{*ip};
    }
    auto addrs = resolver.resolve(n->name, port, ctx);
    if (!addrs) {
        if (addrs.error().code == "timeout" || addrs.error().code == "cancelled") return std::unexpected(addrs.error());
        return blocked("The host could not be resolved.");
    }
    if (addrs->empty()) return blocked("The host could not be resolved.");
    if (addrs->size() > kMaxAddressesPerHost) return blocked("The host returned too many addresses.");
    for (const auto& a : *addrs) {
        if (!is_public_ip(a)) return blocked("That host resolves to a private or reserved network address.");
    }
    return std::move(*addrs);
}

Status check_peer(const HopPlan& plan, const Policy& policy, const IpAddress& peer, std::uint16_t port) {
    const OwnListeners& listeners = policy.listeners != nullptr ? *policy.listeners : own_listeners();
    if (listeners.is_own_listener(peer, port)) return blocked(std::string(kOwnListenerReason));
    if (!plan.private_allowed && !is_public_ip(peer)) {
        return blocked(plan.host.literal ? "That address is on a private or reserved network."
                                         : "That host resolves to a private or reserved network address.");
    }
    if (policy.refuse_link_local && classify(unmap_v4(peer)) == AddressClass::link_local)
        return blocked("Link-local addresses (including cloud metadata) cannot be opened.");
    return {};
}

Result<HopPlan> plan_hop(std::string_view url, const Policy& policy, Resolver& resolver, const ResolveContext& ctx) {
    auto checked = check_url(url, policy.allowed_ports);
    if (!checked) return std::unexpected(checked.error());
    HopPlan plan;
    plan.url = std::move(*checked);
    auto lenient = normalize_host(plan.url.host, HostRules::lenient);
    if (!lenient) return std::unexpected(lenient.error());
    plan.origin = Origin{plan.url.scheme, lenient->name, plan.url.port};
    const bool trusted = std::ranges::find(policy.trusted_origins, plan.origin) != policy.trusted_origins.end();
    plan.private_allowed = trusted || policy.mode == Policy::Mode::local_owner;
    if (plan.private_allowed) {
        plan.host = std::move(*lenient);
    } else {
        auto strict = normalize_host(plan.url.host, HostRules::strict);
        if (!strict) return std::unexpected(strict.error());
        plan.host = std::move(*strict);
    }
    if (!policy.allowed_hosts.empty() && !host_allowed(policy.allowed_hosts, plan.host.name))
        return blocked(std::format("Host {} is not on the allow-list.", plan.host.name));
    const OwnListeners& listeners = policy.listeners != nullptr ? *policy.listeners : own_listeners();
    if (listeners.has_port(plan.url.port) && !plan.host.literal && is_localhost_name(plan.host.name))
        return blocked(std::string(kOwnListenerReason));
    if (ctx.stop.stop_requested()) return fail("cancelled", "The request was cancelled.");
    if (plan.host.literal) {
        const auto ip = parse_ip(plan.host.name);
        if (!ip) return blocked("The address is not a valid host.");
        plan.addresses = {*ip};
        if (!plan.private_allowed && !is_public_ip(*ip)) return blocked("That address is on a private or reserved network.");
    } else {
        auto addrs = resolver.resolve(plan.host.name, plan.url.port, ctx);
        if (!addrs) {
            if (addrs.error().code == "timeout" || addrs.error().code == "cancelled") return std::unexpected(addrs.error());
            return blocked("The host could not be resolved.");
        }
        if (addrs->empty()) return blocked("The host could not be resolved.");
        if (addrs->size() > kMaxAddressesPerHost) return blocked("The host returned too many addresses.");
        plan.addresses = std::move(*addrs);
        for (auto& a : plan.addresses) a.scope.clear();
        if (!plan.private_allowed) {
            for (const auto& a : plan.addresses) {
                if (!is_public_ip(a)) return blocked("That host resolves to a private or reserved network address.");
            }
        }
    }
    // Every address, not only the one used: an attacker must not be able to mix one internal record in.
    for (const auto& a : plan.addresses) {
        if (auto ok = check_peer(plan, policy, a, plan.url.port); !ok) return std::unexpected(ok.error());
    }
    if (plan.host.numeric_form) {   // 127.1 and friends: connect to, and name, the address they really mean
        plan.host = NormalizedHost{plan.addresses.front().to_string(), true, false};
        plan.addresses.resize(1);
    }
    return plan;
}

}   // namespace astrala::netclient
