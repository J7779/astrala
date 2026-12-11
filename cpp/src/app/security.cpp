// Python matched: astrala/security.py (new_nonce, csp, apply_headers, _parse_ip, _is_trusted, peer_is_trusted_proxy,
// client_ip, _split_host, request_scheme_host, is_https, plain_http_via_proxy, https_redirect_target, _origin_tuple,
// origin_allowed, foreign_origin, _origin_is_own, host_allowed), astrala/config.py (cookie_secure, _is_loopback_host,
// ipaddress.ip_network(strict=False) for trusted_proxies).
#if ASTRALA_WINDOWS
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#endif

#include <algorithm>
#include <array>
#include <cstring>
#include <format>

#include "astrala/app/pipeline.hpp"
#include "astrala/base/encoding.hpp"
#include "astrala/base/ids.hpp"
#include "astrala/base/text.hpp"
#include "internal.hpp"

namespace astrala::app::security {

namespace {

constexpr std::array<std::string_view, 3> kLoopbackNames = {"localhost", "127.0.0.1", "::1"};
constexpr std::array<std::string_view, 4> kWildcardHosts = {"", "0.0.0.0", "::", "*"};

struct Ip {
    int version = 4;
    std::array<std::uint8_t, 16> bytes{};   // v4 uses the first 4
};

#if ASTRALA_WINDOWS
// The dotted-quad rule glibc and macOS inet_pton apply (and Python ipaddress): four decimal parts 0..255, no leading
// zero. Windows' inet_pton is checked against it first so no platform accepts "010.0.0.1" or similar.
bool strict_dotted_quad(std::string_view s) noexcept {
    int parts = 0;
    while (true) {
        const auto dot = s.find('.');
        const auto part = s.substr(0, dot);
        if (part.empty() || part.size() > 3 || (part.size() > 1 && part.front() == '0')) return false;
        int v = 0;
        for (const char c : part) {
            if (c < '0' || c > '9') return false;
            v = v * 10 + (c - '0');
        }
        if (v > 255 || ++parts > 4) return false;
        if (dot == std::string_view::npos) return parts == 4;
        s.remove_prefix(dot + 1);
    }
}
#endif

std::optional<Ip> parse_literal(std::string_view text) {
    if (text.empty() || text.size() > 64) return std::nullopt;
#if ASTRALA_WINDOWS
    if (text.find(':') == std::string_view::npos) {
        if (!strict_dotted_quad(text)) return std::nullopt;
    } else if (const auto last = text.rfind(':'); text.find('.', last) != std::string_view::npos) {
        if (!strict_dotted_quad(text.substr(last + 1))) return std::nullopt;   // the embedded IPv4 tail
    }
#endif
    const std::string s(text);
    Ip ip;
    in_addr a4{};
    if (s.find(':') == std::string::npos) {
        // Python ipaddress refuses leading zeros ("010.0.0.1") and short forms; inet_pton refuses them too.
        if (inet_pton(AF_INET, s.c_str(), &a4) != 1) return std::nullopt;
        std::memcpy(ip.bytes.data(), &a4, 4);
        return ip;
    }
    in6_addr a6{};
    if (inet_pton(AF_INET6, s.c_str(), &a6) != 1) return std::nullopt;
    ip.version = 6;
    std::memcpy(ip.bytes.data(), &a6, 16);
    return ip;
}

#if ASTRALA_WINDOWS
using NtopLen = std::size_t;   // Winsock inet_ntop takes a size_t length
#else
using NtopLen = socklen_t;
#endif

std::string to_text(const Ip& ip) {
    std::array<char, INET6_ADDRSTRLEN> buf{};
    if (ip.version == 4) {
        in_addr a{};
        std::memcpy(&a, ip.bytes.data(), 4);
        inet_ntop(AF_INET, &a, buf.data(), static_cast<NtopLen>(buf.size()));
    } else {
        in6_addr a{};
        std::memcpy(&a, ip.bytes.data(), 16);
        inet_ntop(AF_INET6, &a, buf.data(), static_cast<NtopLen>(buf.size()));
    }
    return std::string(buf.data());
}

// IPv4-mapped IPv6 (::ffff:a.b.c.d) -> IPv4, as `ip.ipv4_mapped or ip`.
Ip unmap(Ip ip) {
    if (ip.version != 6) return ip;
    for (int i = 0; i < 10; ++i) {
        if (ip.bytes[static_cast<std::size_t>(i)] != 0) return ip;
    }
    if (ip.bytes[10] != 0xff || ip.bytes[11] != 0xff) return ip;
    Ip v4;
    std::copy_n(ip.bytes.begin() + 12, 4, v4.bytes.begin());
    return v4;
}

// security._parse_ip
std::optional<Ip> parse_ip_value(std::string_view value) {
    value = text::trim(value);
    value = text::trim_chars(value, "\"");
    std::string v(value);
    if (v.starts_with("[")) {
        const auto end = v.find(']');
        if (end == std::string::npos) return std::nullopt;
        v = v.substr(1, end - 1);
    } else if (std::ranges::count(v, ':') == 1) {
        v = v.substr(0, v.find(':'));
    }
    if (const auto pct = v.find('%'); pct != std::string::npos) v.resize(pct);
    auto ip = parse_literal(v);
    if (!ip) return std::nullopt;
    return unmap(*ip);
}

struct Network {
    Ip base;
    int prefix = 0;
};

std::optional<Network> parse_network(std::string_view entry) {
    std::string_view addr = entry;
    std::optional<int> prefix;
    if (const auto slash = entry.find('/'); slash != std::string_view::npos) {
        addr = entry.substr(0, slash);
        auto p = text::parse_int<int>(entry.substr(slash + 1));
        if (!p || entry.substr(slash + 1).empty() || !std::ranges::all_of(entry.substr(slash + 1), [](char c) { return c >= '0' && c <= '9'; }))
            return std::nullopt;
        prefix = *p;
    }
    auto ip = parse_literal(addr);
    if (!ip) return std::nullopt;
    const int max = ip->version == 4 ? 32 : 128;
    const int pf = prefix.value_or(max);
    if (pf < 0 || pf > max) return std::nullopt;
    return Network{*ip, pf};
}

bool contains(const Network& net, const Ip& ip) {
    if (net.base.version != ip.version) return false;
    int bits = net.prefix;
    for (std::size_t i = 0; bits > 0; ++i, bits -= 8) {
        const unsigned mask = bits >= 8 ? 0xFFU : (0xFFU << (8 - bits)) & 0xFFU;
        if ((net.base.bytes[i] & mask) != (ip.bytes[i] & mask)) return false;
    }
    return true;
}

bool is_trusted(const std::optional<Ip>& ip, const Config& cfg) {
    if (!ip) return false;
    for (const auto& entry : cfg.server.trusted_proxies) {
        if (auto net = parse_network(entry); net && contains(*net, *ip)) return true;
    }
    return false;
}

std::vector<std::string> header_values(const http::Request& r, std::string_view name) {
    std::vector<std::string> out;
    for (auto item : r.headers().get_all(name)) {
        for (auto part : text::split(item, ',')) {
            auto t = text::trim(part);
            if (!t.empty()) out.emplace_back(t);
        }
    }
    return out;
}

std::pair<std::string, std::string> split_host(std::string_view raw) {
    const std::string value = text::to_lower_ascii(text::trim(raw));
    if (value.starts_with("[")) {
        const auto end = value.find(']');
        if (end == std::string::npos) return {"", ""};
        const std::string rest = value.substr(end + 1);
        return {value.substr(1, end - 1), rest.starts_with(":") ? rest.substr(1) : std::string()};
    }
    if (std::ranges::count(value, ':') == 1) {
        const auto c = value.find(':');
        return {value.substr(0, c), value.substr(c + 1)};
    }
    return {value, ""};
}

struct Origin {
    std::string scheme, host;
    int port = 0;
    friend bool operator==(const Origin&, const Origin&) = default;
};

std::optional<Origin> origin_tuple(std::string_view origin) {
    auto u = encoding::parse_url(text::trim(origin));
    if (!u) return std::nullopt;
    if ((u->scheme != "http" && u->scheme != "https") || u->host.empty()) return std::nullopt;
    if (u->has_userinfo) return std::nullopt;
    int port = u->port ? static_cast<int>(*u->port) : (u->scheme == "https" ? 443 : 80);
    return Origin{u->scheme, text::to_lower_ascii(u->host), port};
}

bool origin_is_own(std::string_view origin, const http::Request& r, const Config& cfg) {
    const auto parsed = origin_tuple(origin);
    if (!parsed) return false;
    if (!cfg.server.public_url.empty()) {
        if (const auto pub = origin_tuple(cfg.server.public_url); pub && *pub == *parsed) return true;
    }
    const auto [h, p] = split_host(request_scheme_host(r, cfg).second);
    if (h.empty() || parsed->host != h) return false;
    const int def = parsed->scheme == "https" ? 443 : 80;
    int req_port = def;
    if (!p.empty()) {
        std::string t(text::trim(p));
        auto n = text::parse_int<int>(t);
        if (!n) return false;
        req_port = *n;
    }
    return parsed->port == req_port;
}

bool host_re(std::string_view h) {
    // ^[a-z0-9]([a-z0-9._-]{0,251}[a-z0-9])?$
    if (h.empty() || h.size() > 253) return false;
    auto alnum = [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'); };
    if (!alnum(h.front()) || !alnum(h.back())) return false;
    return std::ranges::all_of(h, [&](char c) { return alnum(c) || c == '.' || c == '_' || c == '-'; });
}

bool is_ip_literal(std::string_view h) { return parse_literal(h).has_value(); }

bool valid_nonce(std::string_view n) {
    if (n.size() < 16 || n.size() > 128) return false;
    return std::ranges::all_of(n, [](char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-' ||
               c == '+' || c == '/' || c == '=';
    });
}

bool source_char(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '+' || c == '.' ||
           c == '-' || c == ':' || c == '/' || c == '*' || c == '[' || c == ']' || c == '_';
}
bool source_token(std::string_view t) {
    if (t.empty()) return false;
    const char f = t.front();
    if (!((f >= 'A' && f <= 'Z') || (f >= 'a' && f <= 'z') || (f >= '0' && f <= '9') || f == '*')) return false;
    return std::ranges::all_of(t, source_char);
}
bool valid_frame_ancestors(std::string_view v) {
    if (v == "'none'") return true;
    const auto parts = text::split(v, ' ');
    for (std::size_t i = 0; i < parts.size(); ++i) {
        const auto p = parts[i];
        if (p == "'self'") continue;
        if (!source_token(p)) return false;
    }
    return !parts.empty();
}

}   // namespace

std::string new_nonce() { return ids::token_urlsafe(16); }

Result<std::string> csp(std::string_view nonce, std::string_view frame_ancestors, std::span<const std::string> extra_connect) {
    if (!valid_nonce(nonce)) return fail("invalid", "invalid CSP nonce");
    if (!valid_frame_ancestors(frame_ancestors)) return fail("invalid", "invalid frame-ancestors value");
    std::string connect = "'self'";
    for (const auto& s : extra_connect) {
        if (s.size() > 255 || !source_token(s)) return fail("invalid", std::format("invalid connect-src source: {}", py_repr(s)));
        connect += ' ';
        connect += s;
    }
    return std::format(
        "default-src 'self'; script-src 'self' 'nonce-{}'; style-src 'self' 'unsafe-inline'; img-src 'self' data: blob:; "
        "font-src 'self'; media-src 'self' blob:; frame-src 'self'; connect-src {}; object-src 'none'; base-uri 'none'; "
        "form-action 'self'; frame-ancestors {}",
        nonce, connect, frame_ancestors);
}

void apply_headers(http::Response& response, bool https, std::string_view frame_ancestors, std::optional<std::string_view> nonce) {
    if (nonce) {
        if (auto c = csp(*nonce, frame_ancestors)) response.header("Content-Security-Policy", *c);
    }
    response.header("X-Content-Type-Options", "nosniff");
    response.header("Referrer-Policy", "same-origin");
    response.header("Permissions-Policy", kPermissionsPolicy);
    response.header("Cross-Origin-Opener-Policy", "same-origin");
    if (text::trim(frame_ancestors) == "'none'") response.header("X-Frame-Options", "DENY");
    if (https) response.header("Strict-Transport-Security", kHsts);
}

bool peer_is_trusted_proxy(const http::Request& r, const Config& cfg) {
    if (cfg.server.trusted_proxies.empty()) return false;
    return is_trusted(parse_ip_value(r.remote_address()), cfg);
}

std::string client_ip(const http::Request& r, const Config& cfg) {
    const std::string_view peer = r.remote_address();
    const auto peer_ip = parse_ip_value(peer);
    if (cfg.server.trusted_proxies.empty() || !is_trusted(peer_ip, cfg)) return peer_ip ? to_text(*peer_ip) : std::string(peer);
    Ip candidate = *peer_ip;
    const auto hops = header_values(r, "x-forwarded-for");
    for (auto it = hops.rbegin(); it != hops.rend(); ++it) {
        const auto ip = parse_ip_value(*it);
        if (!ip) break;
        candidate = *ip;
        if (!is_trusted(ip, cfg)) break;
    }
    return to_text(candidate);
}

std::pair<std::string, std::string> request_scheme_host(const http::Request& r, const Config& cfg) {
    std::string scheme = r.is_tls() ? "https" : "http";
    std::string host(r.header("host").value_or(""));
    if (peer_is_trusted_proxy(r, cfg)) {
        const auto protos = header_values(r, "x-forwarded-proto");
        if (!protos.empty()) {
            const std::string last = text::to_lower_ascii(protos.back());
            if (last == "http" || last == "https") scheme = last;
        }
        const auto hosts = header_values(r, "x-forwarded-host");
        if (!hosts.empty()) host = hosts.back();
    }
    return {scheme, text::to_lower_ascii(text::trim(host))};
}

bool is_https(const http::Request& r, const Config& cfg) { return request_scheme_host(r, cfg).first == "https"; }

bool plain_http_via_proxy(const http::Request& r, const Config& cfg) {
    if (!cfg.is_server() || cfg.server.allow_insecure_http) return false;
    if (!peer_is_trusted_proxy(r, cfg)) return false;
    const auto protos = header_values(r, "x-forwarded-proto");
    return !protos.empty() && text::to_lower_ascii(protos.back()) == "http";
}

std::optional<std::string> https_redirect_target(const http::Request& r, const Config& cfg) {
    std::optional<std::string> base;
    if (auto u = encoding::parse_url(cfg.server.public_url); u && u->scheme == "https" && !u->host.empty()) {
        base = "https://" + u->netloc;
    } else {
        const auto host = request_scheme_host(r, cfg).second;
        if (!host.empty() && host_allowed(r, cfg)) base = "https://" + host;
    }
    if (!base) return std::nullopt;
    // request.url.path is the decoded path; the http library's normal form is the closest equivalent.
    std::string path(r.path().empty() ? "/" : r.path());
    const bool bad_path = path.starts_with("//") || path.find('\\') != std::string::npos ||
                          std::ranges::any_of(path, [](char c) {
                              const auto u = static_cast<unsigned char>(c);
                              return u < 0x21 || u > 0x7e;
                          });
    if (bad_path) path = "/";
    const std::string_view query = r.raw_query();
    const bool query_ok = !query.empty() && std::ranges::all_of(query, [](char c) {
        const auto u = static_cast<unsigned char>(c);
        return u >= 0x21 && u <= 0x7e;
    });
    return *base + path + (query_ok ? "?" + std::string(query) : std::string());
}

bool origin_allowed(const http::Request& r, const Config& cfg) {
    const std::string method = text::to_upper_ascii(r.method());
    if (method == "GET" || method == "HEAD" || method == "OPTIONS") return true;
    const auto origin = r.header("origin");
    if (!origin) return text::to_lower_ascii(text::trim(r.header("sec-fetch-site").value_or(""))) != "cross-site";
    return origin_is_own(*origin, r, cfg);
}

bool foreign_origin(const http::Request& r, const Config& cfg) {
    const auto origin = r.header("origin");
    return origin.has_value() && !origin_is_own(*origin, r, cfg);
}

bool host_allowed(const http::Request& r, const Config& cfg) {
    const auto [host, port] = split_host(request_scheme_host(r, cfg).second);
    if (host.empty() || (!port.empty() && !std::ranges::all_of(port, [](char c) { return c >= '0' && c <= '9'; })))
        return false;
    if (!(host_re(host) || is_ip_literal(host))) return false;
    if (std::ranges::find(kLoopbackNames, host) != kLoopbackNames.end()) return true;
    if (!cfg.is_server()) return false;
    std::string bind = text::to_lower_ascii(text::trim(cfg.server.host));
    bind = std::string(text::trim_chars(bind, "[]"));
    const bool wildcard = std::ranges::find(kWildcardHosts, bind) != kWildcardHosts.end();
    if (!wildcard && host == bind) return true;
    if (!cfg.server.public_url.empty()) {
        const auto pub = origin_tuple(cfg.server.public_url);
        return pub.has_value() && host == pub->host;
    }
    return wildcard && is_ip_literal(host);
}

bool cookie_secure(const Config& cfg, bool request_is_https) {
    if (cfg.auth.cookie_secure == "true") return true;
    if (cfg.auth.cookie_secure == "false") return false;
    return request_is_https || text::istarts_with(cfg.server.public_url, "https://");
}

std::optional<std::string> parse_ip(std::string_view value) {
    auto ip = parse_ip_value(value);
    if (!ip) return std::nullopt;
    return to_text(*ip);
}

bool valid_network(std::string_view entry) { return parse_network(entry).has_value(); }

bool is_loopback_host(std::string_view host) {
    const std::string h = text::to_lower_ascii(host);
    if (std::ranges::find(kLoopbackNames, h) != kLoopbackNames.end()) return true;
    auto ip = parse_literal(h);
    if (!ip) return false;
    if (ip->version == 4) return ip->bytes[0] == 127;
    // ::1 only (Python: IPv6Address.is_loopback); IPv4-mapped loopback is not loopback for ipaddress.
    for (std::size_t i = 0; i < 15; ++i) {
        if (ip->bytes[i] != 0) return false;
    }
    return ip->bytes[15] == 1;
}

}   // namespace astrala::app::security
