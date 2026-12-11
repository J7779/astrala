// Python matched: astrala/lanserve.py (ROUTES / STATIC_FILES, route_allowed, allow_list, split_host, clean_name,
// HostPolicy, LanGate, lan_addresses, local_hostname, host_names, LanServer). The LAN listener is our own
// http::Server with its own router (only the allow-listed routes exist on it), a gate middleware and a Context
// implementation that never carries a principal (Python: auth.authenticate returns nobody for LAN requests).
#include "astrala/feat_publish/lanserve.hpp"

#if !ASTRALA_WINDOWS
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <cerrno>
#include <format>
#include <condition_variable>
#include <cstring>
#include <regex>

#include "astrala/app/context.hpp"
#include "astrala/app/pipeline.hpp"
#include "astrala/app/services.hpp"
#include "astrala/base/fs.hpp"
#include "astrala/base/text.hpp"
#include "astrala/feat_publish/publish.hpp"
#include "astrala/http/request.hpp"
#include "astrala/http/response.hpp"
#include "astrala/http/router.hpp"
#include "astrala/http/server.hpp"
#include "astrala/http/static_files.hpp"
#include "astrala/proc/process.hpp"
#include "internal.hpp"

// After the app headers: <windows.h> defines macros (DELETE, ERROR, ...) that would clash with them.
#if ASTRALA_WINDOWS
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>
#undef interface   // a COM macro of some SDK headers; a parameter name here
#endif

namespace astrala::feat_publish::lan {

namespace {


struct RouteRule {
    std::vector<std::string_view> methods;
    std::string_view pattern;
};

const std::vector<RouteRule>& rules() {
    static const std::vector<RouteRule> r = {
        {{"GET", "HEAD"}, "^/a/" "[a-z0-9](?:[a-z0-9]|-(?=[a-z0-9])){1,46}[a-z0-9]" "$"},
        {{"GET", "HEAD"}, "^/embed/" "[a-z0-9](?:[a-z0-9]|-(?=[a-z0-9])){1,46}[a-z0-9]" "$"},
        {{"GET", "HEAD"}, R"(^/icons/[a-f0-9]{32}(?:-64)?\.(?:png|svg)$)"},
        {{"GET", "HEAD"}, "^/healthz$"},
        {{"GET", "HEAD"}, R"(^/favicon\.ico$)"},
        {{"POST", "OPTIONS"}, "^/api/pub/(?:session|chat|feedback)$"},
        {{"GET", "HEAD", "OPTIONS"}, "^/api/pub/agent$"},
        {{"GET", "HEAD", "OPTIONS"}, "^/api/pub/conversations/c_[A-Za-z0-9_-]{24,48}$"},
        {{"POST", "OPTIONS"}, "^/v1/chat/completions$"},
    };
    return r;
}

const std::vector<std::regex>& compiled() {
    static const std::vector<std::regex> c = [] {
        std::vector<std::regex> out;
        for (const auto& r : rules()) out.emplace_back(std::string(r.pattern), std::regex::ECMAScript);
        return out;
    }();
    return c;
}

constexpr std::array<std::string_view, 11> kStaticFiles = {
    "/static/brand/favicon.svg", "/static/css/publish.css", "/static/css/tokens.css", "/static/js/core.js",
    "/static/js/md.js", "/static/js/pub-chat.js", "/static/vendor/fonts/jetbrains-mono.woff2",
    "/static/vendor/fonts/material-symbols-rounded.woff2", "/static/vendor/fonts/roboto-flex.woff2",
    "/static/vendor/fonts/space-grotesk.woff2", "/static/widget.js"};

// _NAME_RE: ^(?=.{1,253}$)[a-z0-9](?:[a-z0-9-]{0,61}[a-z0-9])?(?:\.[a-z0-9](?:[a-z0-9-]{0,61}[a-z0-9])?)*$
bool name_re(std::string_view v) {
    if (v.empty() || v.size() > 253) return false;
    std::size_t start = 0;
    for (;;) {
        const auto dot = v.find('.', start);
        const std::string_view label = v.substr(start, dot == std::string_view::npos ? std::string_view::npos : dot - start);
        if (label.empty() || label.size() > 63) return false;
        const auto alnum = [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'); };
        if (!alnum(label.front()) || !alnum(label.back())) return false;
        if (!std::ranges::all_of(label, [&](char c) { return alnum(c) || c == '-'; })) return false;
        if (dot == std::string_view::npos) return true;
        start = dot + 1;
    }
}

// WEB_TOKEN ^w[ks]_[A-Za-z0-9_.\-]{8,600}$ / BROWSER_TOKEN ^w[bks]_...
bool token_re(std::string_view v, std::string_view kinds) {
    if (v.size() < 3 + 8 || v.size() > 3 + 600 || v[0] != 'w' || kinds.find(v[1]) == std::string_view::npos || v[2] != '_') return false;
    return std::ranges::all_of(v.substr(3), [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '.' || c == '-'; });
}

std::string bearer_of(const http::Headers& headers) {
    for (const auto& f : headers.fields())
        if (text::iequals(f.first, "authorization")) {
            const std::string_view v = f.second;
            const auto sp = v.find(' ');
            if (text::iequals(v.substr(0, sp), "bearer")) return std::string(detail::py_strip(sp == std::string_view::npos ? "" : v.substr(sp + 1)));
            break;   // Python: only the first authorization header is looked at
        }
    for (const auto& f : headers.fields())
        if (text::iequals(f.first, "x-astrala-key")) return std::string(detail::py_strip(f.second));
    return {};
}

bool is_ipv4(std::string_view v) {
#if ASTRALA_WINDOWS
    // inet_pton(AF_INET) without Winsock: exactly four dot-separated decimal parts of 1..3 digits, each <= 255.
    {
        int parts = 0;
        for (std::string_view part : text::split(v, '.')) {
            if (++parts > 4 || part.empty() || part.size() > 3) return false;
            int n = 0;
            for (const char c : part) {
                if (c < '0' || c > '9') return false;
                n = n * 10 + (c - '0');
            }
            if (n > 255) return false;
        }
        if (parts != 4) return false;
    }
#else
    in_addr a{};
    const std::string s(v);
    if (inet_pton(AF_INET, s.c_str(), &a) != 1) return false;
#endif
    // ipaddress.IPv4Address refuses leading zeros; inet_pton accepts only dotted-decimal without them on macOS too
    for (std::string_view part : text::split(v, '.'))
        if (part.size() > 1 && part[0] == '0') return false;
    return true;
}

}   // namespace

bool route_allowed(std::string_view method, std::string_view path) {
    if ((method == "GET" || method == "HEAD") && std::ranges::find(kStaticFiles, path) != kStaticFiles.end()) return true;
    const std::string p(path);
    for (std::size_t i = 0; i < rules().size(); ++i)
        if (std::ranges::find(rules()[i].methods, method) != rules()[i].methods.end() && std::regex_search(p, compiled()[i])) return true;
    return false;
}

Json allow_list() {
    Json out = Json::array();
    for (const auto& r : rules()) {
        std::vector<std::string> m(r.methods.begin(), r.methods.end());
        out.push_back(std::format("{} {}", text::join(m, "/"), r.pattern));
    }
    for (std::string_view f : kStaticFiles) out.push_back(std::format("GET/HEAD {}", f));
    return out;
}

std::optional<std::pair<std::string, std::string>> split_host(std::string_view raw) {
    const std::string value = detail::lower(detail::py_strip(raw));
    if (value.empty() || value.front() == '[' || std::ranges::count(value, ':') > 1) return std::nullopt;
    const auto colon = value.find(':');
    std::string host = value.substr(0, colon);
    const std::string port = colon == std::string::npos ? std::string() : value.substr(colon + 1);
    if (!port.empty() && !(port.size() <= 5 && std::ranges::all_of(port, [](char c) { return c >= '0' && c <= '9'; }))) return std::nullopt;
    if (!host.empty() && host.back() == '.') host.pop_back();
    if (host.empty() || !name_re(host)) return std::nullopt;
    return std::pair<std::string, std::string>(host, port);
}

std::optional<std::string> clean_name(const Json& value) {
    if (!value.is_string()) return std::nullopt;
    std::string v = detail::lower(detail::py_strip(value.str()));
    while (!v.empty() && v.back() == '.') v.pop_back();
    if (v.empty() || v.size() > 253 || v == "localhost" || !name_re(v)) return std::nullopt;
    if (std::ranges::all_of(v, [](char c) { return (c >= '0' && c <= '9') || c == '.'; }) && !is_ipv4(v)) return std::nullopt;
    return v;
}

std::set<std::string> host_names(std::string_view interface, const Json& extra, const Json& addresses, const std::optional<std::string>& hostname) {
    std::set<std::string> names;
    for (const Json& x : extra.items())
        if (auto n = clean_name(x)) names.insert(*n);
    if (hostname) names.insert(*hostname);
    if (interface == "all") {
        for (const Json& a : addresses.items()) names.insert(a["ip"].str());
        names.insert("127.0.0.1");
        names.insert("localhost");
    } else {
        names.insert(std::string(interface));
        if (interface == "127.0.0.1") names.insert("localhost");
    }
    return names;
}

#if ASTRALA_WINDOWS
// Windows: the IPv4 unicast addresses of the adapters that are up (GetAdaptersAddresses), the adapter's friendly name
// as the interface name; the same filters and order as below.
Json lan_addresses() {
    struct Found {
        std::string ip, iface;
        bool priv;
    };
    std::vector<Found> found;
    ULONG size = 16 * 1024;
    std::vector<std::byte> storage;
    ULONG rc = ERROR_BUFFER_OVERFLOW;
    for (int attempt = 0; attempt < 4 && rc == ERROR_BUFFER_OVERFLOW; ++attempt) {
        storage.assign(size, std::byte{0});
        rc = ::GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                    nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES*>(storage.data()), &size);   // C API buffer
    }
    if (rc == NO_ERROR) {
        for (auto* ad = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(storage.data()); ad != nullptr; ad = ad->Next) {   // C API
            if (ad->OperStatus != IfOperStatusUp) continue;
            std::string iface;
            if (ad->FriendlyName != nullptr) {
                const int n = ::WideCharToMultiByte(CP_UTF8, 0, ad->FriendlyName, -1, nullptr, 0, nullptr, nullptr);
                if (n > 1) {
                    iface.resize(static_cast<std::size_t>(n));
                    ::WideCharToMultiByte(CP_UTF8, 0, ad->FriendlyName, -1, iface.data(), n, nullptr, nullptr);
                    iface.resize(static_cast<std::size_t>(n - 1));
                }
            }
            for (auto* u = ad->FirstUnicastAddress; u != nullptr; u = u->Next) {
                if (u->Address.lpSockaddr == nullptr || u->Address.lpSockaddr->sa_family != AF_INET) continue;
                in_addr a{};
                std::memcpy(&a, &reinterpret_cast<const sockaddr_in*>(u->Address.lpSockaddr)->sin_addr, sizeof a);   // sockaddr cast (C API)
                const std::uint32_t v = ntohl(a.s_addr);
                const auto in = [v](std::uint32_t net, int bits) { return (v >> (32 - bits)) == (net >> (32 - bits)); };
                if (in(0x7F000000, 8) || in(0xA9FE0000, 16) || v == 0 || in(0xE0000000, 4)) continue;
                std::array<char, INET_ADDRSTRLEN> buf{};
                if (inet_ntop(AF_INET, &a, buf.data(), buf.size()) == nullptr) continue;
                const std::string ip(buf.data());
                if (std::ranges::any_of(found, [&ip](const Found& f) { return f.ip == ip; })) continue;
                const bool priv = in(0x00000000, 8) || in(0x0A000000, 8) || in(0xAC100000, 12) || in(0xC0A80000, 16) ||
                                  in(0xC0000000, 24) || in(0xC0000200, 24) || in(0xC6120000, 15) || in(0xC6336400, 24) ||
                                  in(0xCB007100, 24) || in(0xF0000000, 4) || v == 0xFFFFFFFF;
                found.push_back(Found{ip, iface, priv});
            }
        }
    }
#else
Json lan_addresses() {
    struct Found {
        std::string ip, iface;
        bool priv;
    };
    std::vector<Found> found;
    ifaddrs* list = nullptr;
    if (::getifaddrs(&list) == 0) {
        for (ifaddrs* it = list; it != nullptr; it = it->ifa_next) {
            if (it->ifa_addr == nullptr || it->ifa_addr->sa_family != AF_INET) continue;
            in_addr a{};
            std::memcpy(&a, &reinterpret_cast<const sockaddr_in*>(it->ifa_addr)->sin_addr, sizeof a);   // sockaddr cast (C API)
            const std::uint32_t v = ntohl(a.s_addr);
            const auto in = [v](std::uint32_t net, int bits) { return (v >> (32 - bits)) == (net >> (32 - bits)); };
            if (in(0x7F000000, 8) || in(0xA9FE0000, 16) || v == 0 || in(0xE0000000, 4)) continue;
            std::array<char, INET_ADDRSTRLEN> buf{};
            if (inet_ntop(AF_INET, &a, buf.data(), buf.size()) == nullptr) continue;
            const std::string ip(buf.data());
            if (std::ranges::any_of(found, [&ip](const Found& f) { return f.ip == ip; })) continue;
            // ipaddress.IPv4Address.is_private (Python 3.12 table)
            const bool priv = in(0x00000000, 8) || in(0x0A000000, 8) || in(0xAC100000, 12) || in(0xC0A80000, 16) ||
                              in(0xC0000000, 24) || in(0xC0000200, 24) || in(0xC6120000, 15) || in(0xC6336400, 24) ||
                              in(0xCB007100, 24) || in(0xF0000000, 4) || v == 0xFFFFFFFF;
            found.push_back(Found{ip, it->ifa_name != nullptr ? std::string(it->ifa_name) : std::string(), priv});
        }
        ::freeifaddrs(list);
    }
#endif
    std::ranges::stable_sort(found, [](const Found& a, const Found& b) {
        const auto key = [](const Found& f) { return std::tuple(!f.priv, !f.iface.starts_with("en"), f.iface, f.ip); };
        return key(a) < key(b);
    });
    Json out = Json::array();
    for (const Found& f : found) out.push_back(Json::object({{"ip", f.ip}, {"iface", f.iface}, {"private", f.priv}}));
    return out;
}

std::optional<std::string> local_hostname() {
    std::string name;
#if ASTRALA_WINDOWS
    // Windows: the computer's DNS host name (there is no scutil; gethostname would need Winsock started).
    std::array<wchar_t, 256> wbuf{};
    DWORD wn = static_cast<DWORD>(wbuf.size());
    if (::GetComputerNameExW(ComputerNameDnsHostname, wbuf.data(), &wn) && wn > 0) {
        const int n = ::WideCharToMultiByte(CP_UTF8, 0, wbuf.data(), static_cast<int>(wn), nullptr, 0, nullptr, nullptr);
        name.resize(static_cast<std::size_t>(n > 0 ? n : 0));
        if (n > 0) ::WideCharToMultiByte(CP_UTF8, 0, wbuf.data(), static_cast<int>(wn), name.data(), n, nullptr, nullptr);
        name = name.substr(0, name.find('.'));
    }
#else
    proc::SpawnOptions o;
    o.argv = {"/usr/sbin/scutil", "--get", "LocalHostName"};
    o.env.set("PATH", "/usr/bin:/bin");
    proc::CaptureLimits lim;
    lim.timeout = std::chrono::milliseconds(3000);
    lim.head_bytes = 1024;
    lim.tail_bytes = 0;
    if (auto r = proc::run_capture(std::move(o), lim); r && !r->timed_out) name = std::string(detail::py_strip(r->head));
    if (name.empty()) {
        std::array<char, 256> buf{};
        if (::gethostname(buf.data(), buf.size() - 1) == 0) {
            name = buf.data();
            name = name.substr(0, name.find('.'));
        }
    }
#endif
    name = detail::lower(detail::py_strip(name));
    if (!name.empty() && name_re(name)) return name + ".local";
    return std::nullopt;
}

bool header_dropped(std::string_view n, std::string_view value) noexcept {
    for (std::string_view d : {"cookie", "x-api-key", "forwarded", "x-real-ip", "x-forwarded-for", "x-forwarded-host", "x-forwarded-proto",
                               "x-forwarded-port", "x-forwarded-prefix"})
        if (n == d) return true;
    if (n == "authorization") {
        const auto sp = value.find(' ');
        const std::string_view cred = sp == std::string_view::npos ? std::string_view() : value.substr(sp + 1);
        return !text::iequals(value.substr(0, sp), "bearer") || !token_re(detail::py_strip(cred), "bks");
    }
    if (n == "x-astrala-key") return !token_re(detail::py_strip(value), "ks");
    return false;
}

// ------------------------------------------------------------------------------------------------ HostPolicy, gate

HostPolicy::HostPolicy(std::uint16_t port, std::set<std::string> names) : port_(port), names_(std::move(names)) {}

bool HostPolicy::check(std::string_view header) const {
    auto parsed = split_host(header);
    if (!parsed) return false;
    const auto& [host, port] = *parsed;
    const int p = port.empty() ? 80 : std::stoi(port);
    if (p != port_) return false;
    std::lock_guard lock(mu_);
    return names_.contains(host);
}

void HostPolicy::replace(std::set<std::string> names) {
    std::lock_guard lock(mu_);
    names_ = std::move(names);
}

Verdict gate(const http::Request& r, const HostPolicy& policy) {
    const std::string_view method = r.method(), path = r.path();
    if (r.raw_target() != path || r.path_has_encoded_separator() || !route_allowed(method, path)) return Verdict::not_found;
    const auto hosts = r.headers().get_all("host");
    if (hosts.size() != 1 || !policy.check(hosts.front())) return Verdict::bad_host;
    if (path.starts_with("/v1/") && method != "OPTIONS") {
        std::string kept_token;
        http::Headers kept;
        for (const auto& f : r.headers().fields())
            if (!header_dropped(detail::lower(f.first), f.second)) (void)kept.add(f.first, f.second);
        if (!token_re(bearer_of(kept), "ks")) return Verdict::need_web_key;
    }
    return Verdict::pass;
}

bool CoreLanGate::host_ok(const http::Request& request) const {
    std::shared_ptr<const HostPolicy> p;
    {
        std::lock_guard lock(mu_);
        p = policy_;
    }
    return p && gate(request, *p) == Verdict::pass;
}

void CoreLanGate::set(std::shared_ptr<const HostPolicy> policy) {
    std::lock_guard lock(mu_);
    policy_ = std::move(policy);
}

// ------------------------------------------------------------------------------------------------ the LAN context

namespace {

// A request on the LAN listener as handlers see it: no principal, the dropped headers hidden, the client address
// always the socket peer, plain http.
class LanContext final : public app::Context {
public:
    LanContext(http::Request& r, app::Services& svc, std::string nonce) : r_(r), svc_(svc), nonce_(std::move(nonce)) {}

    std::string_view method() const noexcept override { return r_.method(); }
    std::string_view path() const noexcept override { return r_.path(); }
    std::string_view raw_query() const noexcept override { return r_.raw_query(); }
    std::optional<std::string_view> header(std::string_view name) const noexcept override {
        const std::string n = detail::lower(name);
        for (const auto& f : r_.headers().fields())
            if (text::iequals(f.first, n)) {
                if (header_dropped(n, f.second)) continue;
                return std::string_view(f.second);
            }
        return std::nullopt;
    }
    std::optional<std::string_view> cookie(std::string_view) const noexcept override { return std::nullopt; }
    std::string_view client_ip() const noexcept override { return r_.remote_address(); }
    bool is_https() const noexcept override { return false; }
    std::string_view listener() const noexcept override { return "lan"; }
    const http::Request& raw() const noexcept override { return r_; }
    std::string_view path_param(std::string_view name) const noexcept override {
        if (name == "slug" && r_.path().starts_with("/a/")) return r_.path().substr(3);
        if (name == "slug" && r_.path().starts_with("/embed/")) return r_.path().substr(7);
        if (name == "name" && r_.path().starts_with("/icons/")) return r_.path().substr(7);
        if (name == "cid" && r_.path().starts_with("/api/pub/conversations/")) return r_.path().substr(23);
        return r_.path_param(name);
    }
    std::optional<std::string_view> query(std::string_view name) const noexcept override { return r_.query_param(name); }
    std::expected<std::optional<std::int64_t>, app::HttpError> query_int(std::string_view) const override { return std::nullopt; }
    std::expected<std::optional<double>, app::HttpError> query_float(std::string_view) const override { return std::nullopt; }
    std::expected<std::optional<bool>, app::HttpError> query_bool(std::string_view) const override { return std::nullopt; }
    std::expected<std::int64_t, app::HttpError> path_int(std::string_view) const override {
        return std::unexpected(app::http_error(404, "Not Found"));
    }
    std::expected<Json, app::HttpError> json_object() override {
        auto j = json_any();
        if (!j) return j;
        if (!j->is_object()) return std::unexpected(app::http_error(400, "Send a JSON object."));
        return j;
    }
    std::expected<Json, app::HttpError> json_any() override {
        auto b = bytes(kBodyLimit);
        if (!b) return std::unexpected(b.error());
        auto j = Json::parse(*b);
        if (!j) return std::unexpected(app::http_error(400, "The request body is not valid JSON."));
        return std::move(*j);
    }
    std::expected<std::string, app::HttpError> bytes(std::size_t limit) override {
        r_.set_body_limit(std::min<std::uint64_t>(limit, kBodyLimit));
        auto b = r_.body();
        if (!b) return std::unexpected(app::http_error(413, "Request body too large."));
        return std::string(*b);
    }
    std::expected<Form, app::HttpError> form(std::span<const std::string_view>, std::size_t) override {
        return std::unexpected(app::http_error(404, "Not found"));
    }
    const app::Principal* principal() const noexcept override { return nullptr; }
    const app::Principal& me() const noexcept override {
        static const app::Principal nobody{};
        return nobody;   // never used: no LAN route reads me()
    }
    std::string_view uid() const noexcept override { return {}; }
    std::string_view csp_nonce() const noexcept override { return nonce_; }
    void set_frame_ancestors(std::string) override {}
    void add_response_header(std::string name, std::string value) override { extra_.emplace_back(std::move(name), std::move(value)); }
    app::Services& services() const noexcept override { return svc_; }
    const std::vector<std::pair<std::string, std::string>>& extra() const noexcept { return extra_; }

private:
    http::Request& r_;
    app::Services& svc_;
    std::string nonce_;
    std::vector<std::pair<std::string, std::string>> extra_;
};

http::Response json_response(int status, const Json& body) {
    return http::Response::json_text(python_json_dumps(body, {.separators = std::pair<std::string_view, std::string_view>{",", ":"}}), status);
}

void base_headers(http::Response& resp, std::string_view path) {
    if (!resp.headers().get("X-Content-Type-Options")) resp.header("X-Content-Type-Options", "nosniff");
    if (!resp.headers().get("Referrer-Policy")) resp.header("Referrer-Policy", "same-origin");
    if (!resp.headers().get("Permissions-Policy")) resp.header("Permissions-Policy", app::security::kPermissionsPolicy);
    if (!resp.headers().get("Cross-Origin-Opener-Policy")) resp.header("Cross-Origin-Opener-Policy", "same-origin");
    if ((path.starts_with("/api/") || path.starts_with("/v1/")) && !resp.headers().get("Cache-Control")) resp.header("Cache-Control", "no-store");
}

// HandlerResult -> http::Response (JSON, raw, file, SSE).
http::Response to_response(app::HandlerResult result, http::Request& r, const LanContext& ctx) {
    http::Response resp = http::Response::text("", 200);
    if (!result) {
        const app::HttpError& e = result.error();
        resp = json_response(e.status, Json::object({{"detail", e.detail}}));
        for (const auto& [k, v] : e.headers) resp.header(k, v);
    } else if (auto* j = std::get_if<app::JsonReply>(&*result)) {
        resp = json_response(j->status, j->body);
        for (const auto& [k, v] : j->headers) resp.header(k, v);
    } else if (auto* raw = std::get_if<app::RawReply>(&*result)) {
        if (auto* fb = std::get_if<app::FileBody>(&raw->body)) {
            auto f = http::serve_file(r, fb->path, raw->content_type);
            resp = f ? std::move(*f) : json_response(404, Json::object({{"detail", "Not found"}}));
        } else {
            resp = http::Response::text(std::get<std::string>(raw->body), raw->status, raw->content_type);
            if (raw->content_type.empty()) resp.remove_header("Content-Type");
        }
        for (const auto& [k, v] : raw->headers) resp.header(k, v);
    } else if (auto* s = std::get_if<app::StreamReply>(&*result)) {
        auto run = std::shared_ptr<app::RunHandle>(std::move(s->run));
        const bool ping = s->idle_ping;
        const bool raw_mode = s->raw;
        resp = http::Response::sse([run, ping, raw_mode](http::StreamWriter& w) -> Status {
            std::stop_source never;
            auto last_write = std::chrono::steady_clock::now();
            for (;;) {
                if (!w.client_connected() || w.stop_requested()) {
                    run->request_stop();
                    return {};
                }
                auto ev = run->events().pop(std::chrono::milliseconds(200), never.get_token());
                if (!ev) {
                    if (ping && std::chrono::steady_clock::now() - last_write >= std::chrono::seconds(15)) {
                        if (auto st = w.write(app::sse_ping()); !st) {
                            run->request_stop();
                            return {};
                        }
                        last_write = std::chrono::steady_clock::now();
                    }
                    continue;
                }
                const bool done = (*ev)["type"].is_string() && (*ev)["type"].str() == "done";
                std::string frame;
                if (raw_mode) {   // only sse_raw_event / sse_comment_event are written (StreamReply::raw)
                    static const std::string raw_type = app::sse_raw_event("")["type"].str();
                    static const std::string comment_type = app::sse_comment_event("")["type"].str();
                    const std::string& t = (*ev)["type"].str();
                    if (t == raw_type) frame = app::sse_raw_frame((*ev)["data"].str(), (*ev)["event"].str());
                    else if (t == comment_type) frame = app::sse_comment_frame((*ev)["text"].str());
                } else {
                    frame = app::sse_frame(*ev);
                }
                if (!frame.empty()) {
                    if (auto st = w.write(frame); !st) {
                        run->request_stop();
                        return {};
                    }
                    last_write = std::chrono::steady_clock::now();
                }
                if (done) return {};
            }
        });
        resp.header("Cache-Control", "no-cache");
        resp.header("X-Accel-Buffering", "no");
        for (const auto& [k, v] : s->headers) resp.header(k, v);
    }
    for (const auto& [k, v] : ctx.extra()) resp.header(k, v);
    base_headers(resp, r.path());
    return resp;
}

std::shared_ptr<http::Router> make_router(std::shared_ptr<PublishApi> api, app::Services& svc, std::shared_ptr<HostPolicy> policy) {
    auto router = std::make_shared<http::Router>();
    router->set_default_body_limit(kBodyLimit);
    // The gate: deny by default (404 before any handler), Host check (403), web key on /v1/ (401).
    router->use([policy](http::Request& r, const http::Next& next) -> Result<http::Response> {
        const auto plain = [](int status, std::string_view message) {
            http::Response resp = http::Response::json_text(std::format(R"({{"error":"{}","detail":"{}"}})", message, message), status);
            resp.header("X-Content-Type-Options", "nosniff");
            resp.header("Cache-Control", "no-store");
            return resp;
        };
        switch (gate(r, *policy)) {
            case Verdict::not_found: {
                http::Response resp = http::Response::json_text(R"({"detail":"Not found"})", 404);
                resp.header("X-Content-Type-Options", "nosniff");
                resp.header("Cache-Control", "no-store");
                return resp;
            }
            case Verdict::bad_host: return plain(403, "Unexpected Host header.");
            case Verdict::need_web_key: return plain(401, "Send a published agent's web key as a Bearer token.");
            case Verdict::pass: break;
        }
        r.set_body_limit(std::min<std::uint64_t>(r.body_limit(), kBodyLimit));
        return next(r);
    });
    const auto wrap = [api, &svc](auto fn) {
        app::Services* s = &svc;
        return [api, s, fn](http::Request& r) -> Result<http::Response> {
            LanContext ctx(r, *s, app::security::new_nonce());
            return to_response(fn(*api, ctx), r, ctx);
        };
    };
    using A = PublishApi;
    using C = app::Context;
    Status st;
    const auto add = [&](std::vector<std::string> m, std::string_view p, http::Handler h) {
        if (st) st = router->add(std::move(m), p, std::move(h));
    };
    add({"GET", "HEAD"}, "/a/{slug}", wrap([](A& a, C& c) { return a.hosted_page(c); }));
    add({"GET", "HEAD"}, "/embed/{slug}", wrap([](A& a, C& c) { return a.embed_page(c); }));
    add({"GET", "HEAD"}, "/icons/{name}", wrap([](A& a, C& c) { return a.icon_file(c); }));
    add({"POST"}, "/api/pub/session", wrap([](A& a, C& c) { return a.pub_session(c); }));
    add({"POST"}, "/api/pub/chat", wrap([](A& a, C& c) { return a.pub_chat(c); }));
    add({"POST"}, "/api/pub/feedback", wrap([](A& a, C& c) { return a.pub_feedback(c); }));
    add({"GET", "HEAD"}, "/api/pub/agent", wrap([](A& a, C& c) { return a.pub_agent(c); }));
    add({"GET", "HEAD"}, "/api/pub/conversations/{cid}", wrap([](A& a, C& c) { return a.pub_conversation(c); }));
    for (std::string_view p : {"/api/pub/session", "/api/pub/chat", "/api/pub/feedback", "/api/pub/agent", "/api/pub/conversations/{cid}",
                               "/v1/chat/completions"})
        add({"OPTIONS"}, p, wrap([](A& a, C& c) { return a.preflight(c); }));
    add({"POST"}, "/v1/chat/completions", wrap([](A& a, C& c) -> app::HandlerResult {
            auto body = c.json_any();
            if (!body) return std::unexpected(body.error());
            if (!body->is_object()) return std::unexpected(app::http_error(400, "Send a JSON object."));
            if (auto r = a.v1_chat(c, *body)) return std::move(*r);
            return std::unexpected(app::http_error(401, "Send a published agent's web key as a Bearer token."));
        }));
    add({"GET", "HEAD"}, "/healthz", [](http::Request&) -> Result<http::Response> { return json_response(200, Json::object({{"ok", true}})); });
    const std::filesystem::path root = svc.paths().root;
    add({"GET", "HEAD"}, "/favicon.ico", [root](http::Request& r) -> Result<http::Response> {
        return http::serve_file(r, root / "static" / "brand" / "favicon.svg", "image/svg+xml");
    });
    for (std::string_view f : kStaticFiles) {
        const std::filesystem::path file = root / std::string(f.substr(1));
        const std::string type(http::content_type_for(f));
        add({"GET", "HEAD"}, f, [file, type](http::Request& r) -> Result<http::Response> {
            http::FileOptions o;
            o.cache_control = "no-cache";
            auto resp = http::serve_file(r, file, type, o);
            if (resp) base_headers(*resp, r.path());
            return resp;
        });
    }
    if (!st) return nullptr;
    return router;
}

}   // namespace

// ------------------------------------------------------------------------------------------------ LanServer

LanServer::LanServer(std::shared_ptr<PublishApi> api) : api_(std::move(api)) {
    source_ = [] { return std::pair<Json, std::optional<std::string>>(lan_addresses(), local_hostname()); };
}

LanServer::~LanServer() { stop(); }

void LanServer::set_address_source(std::function<std::pair<Json, std::optional<std::string>>()> source) {
    std::lock_guard lock(mu_);
    source_ = std::move(source);
}

Status LanServer::start(std::string interface, std::uint16_t port, std::vector<std::string> extra_hosts, app::Services& svc) {
    std::lock_guard lock(mu_);
    stop_locked();
    const std::string host = interface == "all" ? std::string("0.0.0.0") : interface;
#if ASTRALA_WINDOWS
    {   // probe bind: Python's error texts by the Winsock error. SO_EXCLUSIVEADDRUSE: a port someone else holds is
        // refused, as bind() refuses a busy port on POSIX (Windows' SO_REUSEADDR would let two listeners share it).
        static const bool wsa_ready = [] {
            WSADATA d{};
            return ::WSAStartup(MAKEWORD(2, 2), &d) == 0;
        }();
        if (!wsa_ready) return fail("io", std::format("Could not listen on {}:{}: Winsock is not available", host, port), 409);
        const SOCKET s = ::WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_NO_HANDLE_INHERIT);
        if (s == INVALID_SOCKET) return fail("io", std::format("Could not listen on {}:{}: error {}", host, port, ::WSAGetLastError()), 409);
        struct Closer {
            SOCKET s;
            ~Closer() { ::closesocket(s); }
        } closer{s};
        BOOL one = TRUE;
        (void)::setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&one), sizeof one);   // C API
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(port);
        if (inet_pton(AF_INET, host.c_str(), &a.sin_addr) != 1)
            return fail("io", std::format("This computer has no address {} right now.", host), 409);
        if (::bind(s, reinterpret_cast<const sockaddr*>(&a), sizeof a) != 0) {   // sockaddr cast (C API)
            const int e = ::WSAGetLastError();
            if (e == WSAEADDRINUSE) return fail("io", std::format("Port {} is already in use on {}. Choose another port.", port, host), 409);
            if (e == WSAEADDRNOTAVAIL) return fail("io", std::format("This computer has no address {} right now.", host), 409);
            if (e == WSAEACCES) return fail("io", std::format("Not allowed to listen on port {}. Use a port above 1023.", port), 409);
            return fail("io", std::format("Could not listen on {}:{}: error {}", host, port, e), 409);
        }
    }
#else
    {   // probe bind: Python's error texts by errno
        fs::Fd fd(::socket(AF_INET, SOCK_STREAM, 0));
        if (!fd.valid()) return fail("io", std::format("Could not listen on {}:{}: {}", host, port, std::strerror(errno)), 409);
        int one = 1;
        (void)::setsockopt(fd.get(), SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(port);
        if (inet_pton(AF_INET, host.c_str(), &a.sin_addr) != 1)
            return fail("io", std::format("This computer has no address {} right now.", host), 409);
        if (::bind(fd.get(), reinterpret_cast<const sockaddr*>(&a), sizeof a) != 0) {   // sockaddr cast (C API)
            const int e = errno;
            if (e == EADDRINUSE) return fail("io", std::format("Port {} is already in use on {}. Choose another port.", port, host), 409);
            if (e == EADDRNOTAVAIL) return fail("io", std::format("This computer has no address {} right now.", host), 409);
            if (e == EACCES) return fail("io", std::format("Not allowed to listen on port {}. Use a port above 1023.", port), 409);
            return fail("io", std::format("Could not listen on {}:{}: {}", host, port, std::strerror(e)), 409);
        }
    }
#endif
    auto [addresses, hostname] = source_();
    Json extra = Json::array();
    for (const auto& e : extra_hosts) extra.push_back(e);
    auto policy = std::make_shared<HostPolicy>(port, host_names(interface, extra, addresses, hostname));
    auto router = make_router(api_, svc, policy);
    if (!router) return fail("io", "The network listener did not start.", 409);
    http::ServerOptions o;
    o.listeners = {http::ListenerOptions{.host = host, .port = port, .tag = "lan", .is_tls = false, .stream_factory = {}}};
    o.max_connections = kMaxConnections;
    o.shutdown_grace = std::chrono::milliseconds(3000);
    auto server = std::make_unique<http::Server>(std::move(router), std::move(o));
    // Core item 35 (2026-12-09): the LAN listener is one of this app's own listeners while it runs (Python's
    // netguard reads LanServer.bound), so no guarded fetch can reach it. Declared before it can serve a request;
    // removed in stop_locked() once the socket is closed. If it cannot be declared, the listener does not start.
    if (port != 0) {
        if (auto st = app::register_own_listener(host, port); !st) return fail("io", "The network listener did not start.", 409);
    }
    if (auto st = server->start(); !st) {
        if (port != 0) app::unregister_own_listener(host, port);
        if (st.error().message.find("in use") != std::string::npos)
            return fail("io", std::format("Port {} is already in use on {}. Choose another port.", port, host), 409);
        return fail("io", std::format("Could not listen on {}:{}: {}", host, port, st.error().message), 409);
    }
    const std::uint16_t actual = server->port(0);
    if (actual != port) {   // port 0: the system picked one
        if (auto st = app::register_own_listener(host, actual); !st) {
            server->stop(std::chrono::milliseconds(0));
            return fail("io", "The network listener did not start.", 409);
        }
    }
    server_ = std::move(server);
    policy_ = policy;
    bound_ = std::pair<std::string, std::uint16_t>(host, actual);
    extra_ = std::move(extra_hosts);
    interface_ = std::move(interface);
    auto source = source_;
    const std::string iface = interface_;
    refresher_ = std::jthread([policy, source, iface, extra](std::stop_token st) {
        std::mutex m;
        std::condition_variable_any cv;
        for (;;) {
            std::unique_lock lk(m);
            if (cv.wait_for(lk, st, std::chrono::seconds(kRefreshSeconds), [] { return false; }) || st.stop_requested()) return;
            auto [addrs, name] = source();
            policy->replace(host_names(iface, extra, addrs, name));
        }
    });
    return {};
}

void LanServer::stop_locked() noexcept {
    if (refresher_.joinable()) {
        refresher_.request_stop();
        refresher_.join();
    }
    if (server_) {
        server_->stop(std::chrono::milliseconds(3000));
        server_.reset();
    }
    if (bound_) app::unregister_own_listener(bound_->first, bound_->second);   // core item 35: the socket is closed
    policy_.reset();
    bound_.reset();
}

void LanServer::stop() noexcept {
    std::lock_guard lock(mu_);
    stop_locked();
}

bool LanServer::running() const {
    std::lock_guard lock(mu_);
    return server_ != nullptr;
}

std::optional<std::pair<std::string, std::uint16_t>> LanServer::bound() const {
    std::lock_guard lock(mu_);
    return bound_;
}

std::shared_ptr<const HostPolicy> LanServer::policy() const {
    std::lock_guard lock(mu_);
    return policy_;
}

}   // namespace astrala::feat_publish::lan
