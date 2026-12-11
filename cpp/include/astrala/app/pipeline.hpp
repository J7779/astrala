// The request pipeline and the application object (ARCHITECTURE §1.4, §4.2). Python sources: server.py (guard,
// _body_limit, _credential_checks_out, _deny, _key_may_use_app, lifespan, main), astrala/security.py (every
// function below), astrala/web.py (error pages), astrala/selfcheck.py.
//
// The security functions are the ONE place X-Forwarded-For / -Proto / -Host are interpreted, and only when the TCP
// peer is in server.trusted_proxies (the http library never interprets them).
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/app/config.hpp"
#include "astrala/app/feature.hpp"
#include "astrala/app/services.hpp"
#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"
#include "astrala/http/request.hpp"
#include "astrala/http/response.hpp"
#include "astrala/http/server.hpp"

namespace astrala::app {

// ---------------------------------------------------------------- astrala/security.py
namespace security {

inline constexpr std::string_view kPermissionsPolicy = "camera=(), microphone=(self), geolocation=(), payment=(), usb=()";
inline constexpr std::string_view kHsts = "max-age=31536000";
inline constexpr std::string_view kStaticHtmlCsp =
    "default-src 'self'; script-src 'self'; style-src 'self' 'unsafe-inline'; img-src 'self' data: blob:; "
    "font-src 'self'; media-src 'self' blob:; connect-src 'self'; object-src 'none'; base-uri 'none'; "
    "form-action 'self'; frame-ancestors 'none'";

// A fresh CSP nonce: 128 random bits, base64url without padding (secrets.token_urlsafe(16)).
[[nodiscard]] std::string new_nonce();
// The strict CSP of a rendered page (security.csp). "invalid" for a malformed nonce / frame-ancestors / source.
[[nodiscard]] Result<std::string> csp(std::string_view nonce, std::string_view frame_ancestors = "'none'",
                                      std::span<const std::string> extra_connect = {});
// security.apply_headers: nosniff, Referrer-Policy, Permissions-Policy, COOP, X-Frame-Options (when 'none'), HSTS on
// https, and the CSP when a nonce is given.
void apply_headers(http::Response& response, bool is_https, std::string_view frame_ancestors = "'none'",
                   std::optional<std::string_view> nonce = std::nullopt);

[[nodiscard]] bool peer_is_trusted_proxy(const http::Request& request, const Config& config);
// The real client address (right-most untrusted X-Forwarded-For hop behind a trusted proxy, else the socket peer).
[[nodiscard]] std::string client_ip(const http::Request& request, const Config& config);
// (scheme, host[:port]) as the browser sees them; host lower-cased.
[[nodiscard]] std::pair<std::string, std::string> request_scheme_host(const http::Request& request, const Config& config);
[[nodiscard]] bool is_https(const http::Request& request, const Config& config);
[[nodiscard]] bool plain_http_via_proxy(const http::Request& request, const Config& config);
[[nodiscard]] std::optional<std::string> https_redirect_target(const http::Request& request, const Config& config);
[[nodiscard]] bool origin_allowed(const http::Request& request, const Config& config);
[[nodiscard]] bool foreign_origin(const http::Request& request, const Config& config);
[[nodiscard]] bool host_allowed(const http::Request& request, const Config& config);
// Config.cookie_secure(request_is_https): whether cookies get Secure (and then the __Host- prefix, WP-02).
[[nodiscard]] bool cookie_secure(const Config& config, bool request_is_https);
// "a.b.c.d" / "[v6]:port" / ... -> the canonical address text (IPv4-mapped IPv6 as IPv4), or nullopt.
[[nodiscard]] std::optional<std::string> parse_ip(std::string_view value);
// ipaddress.ip_network(entry, strict=False) accepts the entry.
[[nodiscard]] bool valid_network(std::string_view entry);
// Loopback host names / addresses (config._is_loopback_host).
[[nodiscard]] bool is_loopback_host(std::string_view host);

}   // namespace security

// ---------------------------------------------------------------- astrala/selfcheck.py
namespace selfcheck {
// Findings {"id","level","title","detail","fix"} sorted critical, warning, info, ok (selfcheck.run).
[[nodiscard]] std::vector<Json> run(const Config& config, std::string_view host, std::optional<std::string_view> token,
                                    db::Database* db, std::string_view data_dir);
// The findings that refuse a start (selfcheck.fatal; allow_insecure_http drops "transport" in server mode).
[[nodiscard]] std::vector<Json> fatal(const Config& config, const std::vector<Json>& findings);
// Data folder 0700, secrets 0600 (selfcheck.harden_data_dir). Returns the names it changed.
std::vector<std::string> harden_data_dir(std::string_view data_dir);
}   // namespace selfcheck

// ---------------------------------------------------------------- per-request flags (server.py request.state)
// What the guard decided about the request, for handlers that apply their own rule (WP-10's /v1 refuses
// cross-origin and needs token_ok in --token mode). Outside the pipeline every flag is false.
struct RequestFlags {
    bool cross_origin = false;   // Origin present and not allowed (request.state.cross_origin)
    bool cross_site = false;     // Sec-Fetch-Site cross-site / same-site (request.state.cross_site)
    bool token_ok = false;       // --token mode: the shared token was presented (request.state.token_ok)
    // Added 2026-12-09: access-token mode is on (`--token` given and local mode: server.py `ARGS.token and not
    // CFG.is_server`). With token_ok false a handler answers as _v1_principal: 401 "Send the access token as a
    // Bearer token.".
    bool token_mode = false;
    // Added 2026-12-09 (item 32): the request is an in-process call (Services::dispatch), not from the network.
    bool internal = false;
};
[[nodiscard]] RequestFlags request_flags(const Context& ctx) noexcept;
// Added 2026-12-09: in access-token mode, true if `presented` is the access token (constant-time comparison; the
// token itself is never handed out). False when the mode is off, outside the pipeline, or for an empty value.
[[nodiscard]] bool access_token_matches(const Context& ctx, std::string_view presented) noexcept;

// ---------------------------------------------------------------- the application
struct ServerArgs {
    std::string host;                       // effective bind host (--host, else server.host)
    int port = 8080;                        // effective port (--port, else server.port)
    std::optional<std::string> token;       // local mode legacy shared token (--token / generated)
    bool no_load = true;
    std::string model;                      // --model
    bool in_memory = false;                 // --routes: database and settings in memory, nothing written
    bool take_lock = true;                  // false for --create-admin (Python's command runs beside a server)
    bool host_given = false;                // added 2026-12-09: --host was on the command line (Services::listen_info)
};

// Added 2026-12-09 (additive): a step that runs before the database is opened (Python server.py runs
// datamigrate.run() right after loading the config, before Store() and DB()). A package registers it from its
// accessor (`astrala_feature_<name>()`, which the server calls before Application::create) with its feature's name
// and order. Application::create runs the steps of the features it was given, in (order, name) order, after the
// data folders exist and the data-folder lock is held, and before settings and database are opened; in-memory runs
// (tests, --routes) skip them. A failing step is fatal: create returns
// "<feature>: <message>" (code "io") and the server prints it and exits 1. A second registration for the same
// feature name replaces the first.
using BeforeDatabaseFn = std::function<Status(const Paths& paths)>;

// Added 2026-12-09: names the feature whose hook crashed the process. Installs SIGSEGV / SIGBUS / SIGILL / SIGFPE
// handlers that write "astrala-server crashed in the <hook> hook of feature \"<name>\" (signal N)." to stderr while
// a feature's install / startup / shutdown hook runs, then hand the signal to the previous handler (a sanitizer's
// report, or the default core dump). Call once from main() before Application::create.
void install_crash_reporter() noexcept;

// ---- added 2026-12-09 (item 35): this process's own listening sockets ------------------------------------------
// Every socket this process listens on is declared in the guarded clients' registry (netclient::own_listeners(),
// Python netguard.register_own_listener), so no guarded fetch (web fetch, crawler, browser, actions, remote MCP,
// providers...) can reach this app's own API, directly or through a redirect or a DNS answer. Declare it before
// the socket can serve a request and remove it once it is closed. Error "io" when it cannot be declared (port 0).
// Without the netclient library in the build there is no guarded client to protect and these do nothing.
[[nodiscard]] Status register_own_listener(std::string_view host, std::uint16_t port);
void unregister_own_listener(std::string_view host, std::uint16_t port) noexcept;
// The declared (host, port) pairs, sorted (empty without netclient).
[[nodiscard]] std::vector<std::pair<std::string, std::uint16_t>> own_listener_list();
// The TCP ports this process has a listening socket on right now (every open descriptor with SO_ACCEPTCONN), for
// the structural test that each one is declared.
[[nodiscard]] std::vector<std::uint16_t> listening_ports_of_this_process();
void add_before_database(std::string_view feature, int order, BeforeDatabaseFn fn);

// Status of one start-up of the whole server. Owns Services, the router and the http server.
class Application {
public:
    Application(const Application&) = delete;
    Application& operator=(const Application&) = delete;
    ~Application();   // stops everything still running (same as shutdown())

    // Startup steps 2–3 of ARCHITECTURE §1.4: database + core schema, settings store, Services, the pipeline, core
    // routes, then every feature (policy, schema, install) sorted by (order, name). A failing feature is skipped and
    // reported. Errors: "db", "io" (data folder), "busy" (another server holds <data>/runtime/server.lock).
    [[nodiscard]] static Result<std::unique_ptr<Application>> create(Config config, Paths paths, ServerArgs args,
                                                                     std::span<const Feature* const> features);

    [[nodiscard]] Services& services() noexcept;
    [[nodiscard]] const FeatureReport& feature_report() const noexcept;
    // [{"method","path","role","feature"}] sorted by (path, method), HEAD and OPTIONS left out (tools/route_table.py).
    [[nodiscard]] Json route_table() const;

    // Step 5: binds the main listener (plain, or wrapped by `stream_factory` with is_tls). Bind failure: "io".
    [[nodiscard]] Status listen(http::StreamFactory stream_factory = {}, bool is_tls = false);
    // For built-in TLS (astrala_tls accepts and hands streams to serve_stream): starts the HTTP machinery without a
    // usable plain listener. http::Server always binds one socket, so this binds 127.0.0.1:0 with a stream factory
    // that refuses every connection (nothing is ever served on it). Contract request: a listener-less Server.
    [[nodiscard]] Status listen_streams_only();
    // Serves a connection accepted elsewhere (a TLS listener) through the same router and limits.
    [[nodiscard]] Status serve_stream(std::unique_ptr<ByteStream> stream, std::string peer_address,
                                      std::uint16_t peer_port, bool is_tls);
    [[nodiscard]] std::uint16_t port() const noexcept;
    // Added 2026-12-09 (item 35): declares another socket this server listens on (the built-in TLS listener, the
    // HTTP-to-HTTPS redirect port) until shutdown(). The main plain listener is declared by listen() itself. In
    // TLS mode (listen_streams_only) no request is served before the first call. Error "io": the server must stop.
    [[nodiscard]] Status add_own_listener(std::string_view host, std::uint16_t port);
    // Startup hooks (core loops, then each feature's startup), then /readyz turns ready.
    void startup();
    // Orderly stop (ARCHITECTURE §1.4 shutdown). Idempotent.
    void shutdown() noexcept;

    struct Impl;

private:
    explicit Application(std::unique_ptr<Impl> impl);
    [[nodiscard]] Status start_server(http::StreamFactory stream_factory, bool is_tls, bool internal_only);
    std::unique_ptr<Impl> impl_;
};

}   // namespace astrala::app
