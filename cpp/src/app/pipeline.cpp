// Python matched: server.py (BodyLimitMiddleware wiring + _body_limit + _credential_checks_out, guard, _deny,
// _wants_html, _KEY_APP_ROUTES / _KEY_SESSION_ONLY / _key_may_use_app, the 404 handler, ServerErrorMiddleware's
// text/plain 500), astrala/security.py (BodyLimitMiddleware refuse() bytes), astrala/web.py (html_response,
// error_response). Order of the steps: ARCHITECTURE §4.2.
#include <chrono>
#include <format>

#include "astrala/app/errors.hpp"
#include "astrala/app/limits.hpp"
#include "astrala/app/store_impl.hpp"
#include "astrala/app/version.hpp"
#include "astrala/base/ids.hpp"
#include "astrala/base/log.hpp"
#include "astrala/base/text.hpp"
#include "astrala/http/cookies.hpp"
#include "internal.hpp"

namespace astrala::app {

namespace {
std::mutex& guard_trace_mutex() {
    static std::mutex m;
    return m;
}
std::function<void(const GuardTrace&)>& guard_trace_slot() {   // guarded by guard_trace_mutex()
    static std::function<void(const GuardTrace&)> fn;
    return fn;
}
std::function<void(const GuardTrace&)> guard_trace() {
    std::lock_guard lock(guard_trace_mutex());
    return guard_trace_slot();
}
}   // namespace

void set_guard_trace(std::function<void(const GuardTrace&)> fn) {
    std::lock_guard lock(guard_trace_mutex());
    guard_trace_slot() = std::move(fn);
}


namespace {

constexpr std::string_view kLegacyCookie = "astrala_token";

bool wants_html(const http::Request& r) {
    return r.method() == "GET" && r.header("accept").value_or("").find("text/html") != std::string_view::npos;
}

bool api_like(std::string_view path) {
    return path.starts_with("/api/") || path.starts_with("/v1/") || path.starts_with("/ollama/");
}

bool safe_method(std::string_view m) { return m == "GET" || m == "HEAD" || m == "OPTIONS"; }

http::Response body_too_large() {
    auto r = http::Response::json_text(std::string(kBodyTooLargeJson), 413);
    r.header("X-Content-Type-Options", "nosniff");
    r.header("Cache-Control", "no-store");
    r.close_connection();
    return r;
}

// The bearer / x-api-key / x-astrala-key candidates of _credential_checks_out (tokens over 700 bytes ignored).
std::vector<std::string_view> key_candidates(const http::Request& r) {
    std::vector<std::string_view> out;
    const auto bearer = r.header("authorization").value_or("");
    if (bearer.size() >= 7 && text::iequals(bearer.substr(0, 7), "bearer ")) out.push_back(text::trim(bearer.substr(7)));
    out.push_back(text::trim(r.header("x-api-key").value_or("")));
    out.push_back(text::trim(r.header("x-astrala-key").value_or("")));
    std::erase_if(out, [](std::string_view t) { return t.empty() || t.size() > kMaxCredentialTokenBytes; });
    return out;
}

// server._body_limit
std::uint64_t body_limit(const http::Request& r, ContextImpl& ctx, ServicesImpl& svc) {
    const Config& cfg = svc.config();
    if (!cfg.is_server()) return kLocalBodyBytes;
    // Item 32: an in-process call carries a principal the auth service has just re-checked, which is what a
    // credential that "checks out" proves: the configured cap (a route's own smaller cap still binds below).
    if (ctx.flags.internal) return static_cast<std::uint64_t>(cfg.server.max_body_mb) * 1024ULL * 1024ULL;
    if (!(r.header("cookie") || r.header("authorization") || r.header("x-api-key") || r.header("x-astrala-key")))
        return kAnonymousBodyBytes;
    const std::uint64_t configured = static_cast<std::uint64_t>(cfg.server.max_body_mb) * 1024ULL * 1024ULL;
    for (auto token : key_candidates(r)) {
        if (token.starts_with("wk_") || token.starts_with("ws_")) {
            if (svc.publisher().authenticate(token)) return configured;
        }
    }
    // Personal API keys (ak_) and session cookies (header of at most 8 KiB): the auth package decides.
    if (svc.auth().credential_checks_out(ctx)) return configured;
    return kAnonymousBodyBytes;
}

bool key_may_use_app(ServicesImpl& svc, const Principal& p, std::string_view method, std::string_view path) {
    static const auto app_routes = PathPattern::compile(R"(^/api/runs(/|$)|^/api/(models|chats|status)$)");
    static const auto session_only = PathPattern::compile(R"(^/api/runs/schedules(/|$)|^/api/runs/[^/]+/approve/?$)");
    if (!app_routes || !session_only) return false;
    const bool read = method == "GET" || method == "HEAD";
    if (!app_routes->search(path) || (!path.starts_with("/api/runs") && !read)) return false;
    if (!read && session_only->search(path)) return false;
    if (!p.key || p.key->key_id.empty()) return false;
    auto info = svc.auth().api_key(p.key->key_id);
    if (!info || !info->truthy()) return false;
    for (const auto& s : (*info)["surfaces"].items()) {
        if (s.is_string() && s.str() == "runs") return true;
    }
    return false;
}

void finish_headers(http::Response& resp, const http::Request& r, ContextImpl& ctx) {
    const std::string_view path = r.path();
    if (!resp.headers().contains("content-security-policy")) {
        security::apply_headers(resp, ctx.is_https(), ctx.frame_ancestors());   // as the guard: sets every header
    } else {
        // A response with its own CSP (server-rendered page): every standard header it does not carry yet is added,
        // so a page never has to repeat them. X-Frame-Options DENY only when that CSP forbids framing, so a page
        // made to be embedded (frame-ancestors other than 'none') stays embeddable.
        const auto set_default = [&resp](std::string_view name, std::string_view value) {
            if (!resp.headers().contains(name)) resp.header(name, value);
        };
        set_default("X-Content-Type-Options", "nosniff");
        set_default("Referrer-Policy", "same-origin");
        set_default("Permissions-Policy", security::kPermissionsPolicy);
        set_default("Cross-Origin-Opener-Policy", "same-origin");
        if (resp.headers().get_or("content-security-policy", "").find("frame-ancestors 'none'") != std::string_view::npos)
            set_default("X-Frame-Options", "DENY");
        if (ctx.is_https()) set_default("Strict-Transport-Security", security::kHsts);
    }
    if (!resp.headers().contains("content-security-policy") &&
        resp.headers().get_or("content-type", "").starts_with("text/html"))
        resp.header("Content-Security-Policy", security::kStaticHtmlCsp);
    if (path.starts_with("/static/vendor/")) {
        resp.header("Cache-Control", "public, max-age=31536000, immutable");
    } else if (path.starts_with("/static/")) {
        resp.header("Cache-Control", "no-cache");
    } else if (path.starts_with("/api/") || path.starts_with("/v1/") || path.starts_with("/ollama") ||
               path.starts_with("/auth/") || path == "/") {
        if (!resp.headers().contains("cache-control")) resp.header("Cache-Control", "no-store");
    }
}

}   // namespace

RequestFlags request_flags(const Context& ctx) noexcept {
    const auto* impl = dynamic_cast<const ContextImpl*>(&ctx);
    return impl != nullptr ? impl->flags : RequestFlags{};
}

bool access_token_matches(const Context& ctx, std::string_view presented) noexcept {
    const auto* impl = dynamic_cast<const ContextImpl*>(&ctx);
    if (impl == nullptr || impl->access_token == nullptr || presented.empty()) return false;
    return ids::constant_time_equals(presented, *impl->access_token);
}

ContextImpl* context_of(http::Request& request) noexcept {
    auto* p = request.context_as<std::shared_ptr<ContextImpl>>();
    return p != nullptr ? p->get() : nullptr;
}

http::Response html_page(const http::Request& request, Services& services, std::string_view name, int status, Json context,
                         std::string_view nonce_in) {
    const Config& cfg = services.config();
    const std::string nonce = nonce_in.empty() ? security::new_nonce() : std::string(nonce_in);
    Json ctx = Json::object({
        {"app_name", cfg.branding.app_name.empty() ? std::string("Astrala") : cfg.branding.app_name},
        {"logo", cfg.branding.logo},
        {"accent", cfg.branding.accent},
        {"on_accent", cfg.branding.accent.empty() ? std::string() : on_accent(cfg.branding.accent)},
        {"nonce", nonce},
        {"title", ""},
    });
    for (const auto& [k, v] : context.members()) ctx.set(k, v);
    auto page = render_page(services.paths().root + "/resources/templates", name, ctx);
    if (!page) {
        services.log().write(LogLevel::error, "astrala.web", std::format("template {} failed: {}", name, page.error().message));
        return http::Response::text("Internal Server Error", 500);
    }
    auto resp = http::Response::html(std::move(*page), status);
    security::apply_headers(resp, security::is_https(request, cfg), "'none'", nonce);
    resp.header("Cache-Control", "no-store");
    return resp;
}

http::Response error_page(const http::Request& request, Services& services, int status, std::string_view message) {
    const auto [title, text] = error_text(status);
    return html_page(request, services, "error.html", status,
                     Json::object({{"code", status}, {"title", title}, {"message", message.empty() ? text : message},
                                   {"action_url", "/"}, {"action_label", "Back to start"}}));
}

http::Response deny(const http::Request& request, Services& services, int status, std::string_view message) {
    if (wants_html(request) && !api_like(request.path())) return error_page(request, services, status, message);
    return json_response(Json::object({{"error", message}, {"detail", message}}), status);
}

// Item 33: the answer while a critical feature has failed. Only /healthz and /readyz (both 503, not ready) and, in
// local mode, GET /api/status (the owner reads features.errors) pass; nothing else reaches the guard or a handler.
// Every refusal is logged at error level, at most once per 10 seconds (with the count since the last line).
namespace {
std::optional<Result<http::Response>> refuse_degraded(http::Request& r, ServicesImpl& svc) {
    const std::string_view path = r.path();
    if (!svc.config().is_server() && path == "/api/status" && r.method() == "GET") return std::nullopt;
    const std::string message = svc.critical_message();
    http::Response resp = (path == "/healthz" || path == "/readyz")
                              ? json_response(Json::object({{"ok", false}, {"error", message}}), 503)
                              : http::Response::text(message, 503);
    resp.header("Cache-Control", "no-store");
    resp.header("X-Content-Type-Options", "nosniff");
    if (const auto count = svc.note_refusal())
        svc.log().write(LogLevel::error, "astrala.features", std::format("refused {} request(s): {}", *count, message));
    return Result<http::Response>(std::move(resp));
}
}   // namespace

void install_pipeline(http::Router& router, ServicesImpl& svc, Runtime& rt) {
    router.set_match_order(http::MatchOrder::literal_first);
    router.set_error_renderer([&svc](const http::Request& r, int status, std::string_view message) -> http::Response {
        if (status == 413) return body_too_large();
        if (status == 404 && wants_html(r) && !api_like(r.path())) return error_page(r, svc, 404);
        if (status == 500) return http::Response::text("Internal Server Error", 500);
        return json_response(Json::object({{"detail", message}}), status);
    });
    const http::Router* router_ptr = &router;
    auto guarded = [&svc, &rt, router_ptr](http::Request& r, const http::Next& next) -> Result<http::Response> {
        const Config& cfg = svc.config();
        // Item 32: an in-process call (Services::dispatch) is marked before Router::handle; read it before the
        // context is replaced. A request from a socket never has the marker.
        std::shared_ptr<const InternalCall> internal = internal_call_of(r);
        auto ctx = std::make_shared<ContextImpl>(r, svc);
        r.context() = ctx;
        ctx->internal = internal;
        ctx->flags.internal = internal != nullptr;
        const std::string path(r.path());
        const std::string method(r.method());

        // 2. the raw shell is never served under /static
        if (path.starts_with("/static/") && text::to_lower_ascii(path) == "/static/index.html")
            return http::Response::redirect("/", 307);
        const bool keyed_api = path.starts_with("/api/pub/") || path.starts_with("/v1/") || path.starts_with("/embed/") ||
                               path.starts_with("/a/");
        const bool legacy_token = rt.args.token.has_value() && !cfg.is_server();
        const bool lan = r.listener_tag() == "lan";
        // 3-5 are network-origin checks: skipped for an in-process call (core.md "Item 32" gives the reasons).
        if (internal) {
            ctx->flags.token_mode = legacy_token;
            ctx->flags.token_ok = legacy_token;   // the token admits a connection; an in-process call has none
            if (legacy_token) ctx->access_token = &*rt.args.token;
        } else {
        // 3. Host
        bool host_ok = false;
        if (lan) {
            const auto gate = svc.find<LanGate>();
            host_ok = gate && gate->host_ok(r);
        } else {
            host_ok = security::host_allowed(r, cfg);
        }
        if ((lan || !legacy_token) && !host_ok) return deny(r, svc, 403, "Unexpected Host header.");
        // 3a. HTTPS only behind a proxy: before any cookie is read or set
        if (!lan && security::plain_http_via_proxy(r, cfg)) {
            const auto target = (method == "GET" || method == "HEAD") ? security::https_redirect_target(r, cfg) : std::nullopt;
            if (target) {
                auto resp = http::Response::redirect(*target, 308);
                resp.header("Cache-Control", "no-store");
                return resp;
            }
            return deny(r, svc, 403, "HTTPS is required.");
        }
        // 4. Origin / fetch metadata
        const bool cross_origin = r.header("origin").has_value() && !security::origin_allowed(r, cfg);
        ctx->flags.cross_origin = cross_origin;
        if (cross_origin && !safe_method(method) && !keyed_api) return deny(r, svc, 403, "Cross-origin request refused.");
        const std::string site = text::to_lower_ascii(text::trim(r.header("sec-fetch-site").value_or("")));
        const bool cross_site = site == "cross-site" || site == "same-site";
        ctx->flags.cross_site = cross_site;
        if ((cross_site || security::foreign_origin(r, cfg)) && (path.starts_with("/api/") || path.starts_with("/ollama/")) && !keyed_api)
            return deny(r, svc, 403, "Cross-origin request refused.");
        // 5. legacy shared token (local mode opened to the network)
        if (legacy_token) {
            const std::string& token = *rt.args.token;
            ctx->flags.token_mode = true;
            ctx->access_token = &token;
            const auto supplied = r.query_param("token");
            if (supplied && ids::constant_time_equals(*supplied, token) && method == "GET") {
                auto resp = http::Response::redirect(http::encode_path(path), 307);
                http::SetCookie c;
                c.name = std::string(kLegacyCookie);
                c.value = token;
                c.http_only = true;
                c.same_site = "strict";
                c.max_age = 86400LL * 365;
                resp.set_cookie(c);
                return resp;
            }
            const auto bearer = r.header("authorization").value_or("");
            const std::string_view candidate = bearer.size() >= 7 && text::iequals(bearer.substr(0, 7), "bearer ")
                                                   ? bearer.substr(7) : r.cookie(kLegacyCookie).value_or("");
            const auto api_key = r.header("x-api-key").value_or("");
            const bool token_ok = (!candidate.empty() && ids::constant_time_equals(candidate, token)) ||
                                  (!api_key.empty() && ids::constant_time_equals(api_key, token));
            ctx->flags.token_ok = token_ok;
            if (!token_ok && !(keyed_api || path == "/healthz" || path == "/readyz"))
                return json_response(Json::object({{"error", "Unauthorized. Open the link with ?token=… printed at startup."}}), 401);
        }
        }
        // 6. authenticate
        std::optional<Principal> principal;
        if (internal) {
            principal = internal->principal;   // re-checked against the user store by dispatch
        } else if (!lan) {
            auto who = svc.auth().authenticate(*ctx);
            if (!who) {
                const HttpError e = to_http_error(who.error());
                return deny(r, svc, e.status, e.detail.is_string() ? e.detail.str() : who.error().message);
            }
            principal = std::move(*who);
            // Item 31: a run's principal is built in-process only; one coming back from an authenticator is a bug
            // there, so the request goes on anonymous (fail closed: 401 / sign-in redirect where a role is needed).
            if (principal && principal->via == Via::run) {
                svc.log().write(LogLevel::error, "astrala.auth", "authenticator returned a run principal for a request; ignored");
                principal.reset();
            }
        }
        // Item 31 / 32: a run's principal only reads, whatever the route's role (public ones included).
        if (internal && principal && principal->via == Via::run && method != "GET")
            return deny(r, svc, 403, "Your account is not allowed to do this.");
        // 7. policy
        const Role need = svc.policy().required_role(method, path);
        // Item 34: an in-process call that opted in (DispatchOptions::key_may_use_app_routes) skips this one rule,
        // and only for an API key (as Python's call_route, which never passes the guard).
        const bool key_opt_in = internal && internal->key_app_routes && principal && principal->via == Via::api_key;
        if (principal && principal->via == Via::api_key && !key_opt_in && !path.starts_with("/v1/") && !path.starts_with("/ollama/") &&
            !key_may_use_app(svc, *principal, method, path))
            return deny(r, svc, 403, "API keys work on /v1 and /ollama only. Sign in to use the app.");
        if (need != Role::public_) {
            if (!principal) {
                if (wants_html(r)) {
                    ctx->set_principal(std::nullopt);
                    return http::Response::redirect(svc.auth().login_url(*ctx), 303);
                }
                return deny(r, svc, 401, "Sign in first.");
            }
            if (!allowed(&*principal, need)) return deny(r, svc, 403, "Your account is not allowed to do this.");
            // 8. CSRF (a network-origin check: an in-process call has no browser and no token to present)
            if (auto st = internal ? Status{} : svc.auth().check_csrf(*ctx, *principal); !st) {
                const HttpError e = to_http_error(st.error());
                return deny(r, svc, e.status, st.error().message);
            }
        }
        ctx->set_principal(std::move(principal));
        // 9. licence gate (WP-23)
        if (const RequestGate* gate = svc.request_gate(); gate != nullptr && *gate) {
            if (auto reply = (*gate)(*ctx)) {
                auto resp = json_response(reply->body, reply->status);
                apply_reply_headers(resp, reply->headers);
                finish_headers(resp, r, *ctx);
                return resp;
            }
        }
        if (auto raw = svc.check_response_gate(*ctx)) {   // the full-response gate (app lock: 303 to /lock)
            http::Response resp = to_http_response(HandlerResult(Reply(std::move(*raw))), ctx.get(), false);
            finish_headers(resp, r, *ctx);
            return resp;
        }
        // 1. body limit. Python's BodyLimitMiddleware sits inside the guard (Starlette runs the guard first), so the
        // cap is decided only after Host / Origin / sign-in / policy / CSRF have passed: a forged credential on a
        // guarded path is answered 401, never 413. The small cap holds unless a credential checks out; a declared
        // Content-Length over it is refused at once, a chunked body is counted while the handler reads it (a path
        // no route matches never reads it and keeps its 404/405, as in Python). The 413 gets the step-11 headers.
        if (!safe_method(method)) {
            std::uint64_t limit = body_limit(r, *ctx, svc);
            if (const auto* route = r.route(); route != nullptr && route->body_limit && *route->body_limit < limit) {
                limit = *route->body_limit;   // the route's own cap binds: its 413 text, if it has one
                ctx->too_large_text = svc.too_large_message(route->pattern);
            }
            if (const auto cl = r.content_length(); cl && *cl > limit) {
                http::Response resp = ctx->too_large_text.empty()
                                          ? body_too_large()
                                          : http_error_response(HttpError{413, Json(ctx->too_large_text), {}});
                finish_headers(resp, r, *ctx);
                return resp;
            }
            r.set_body_limit(limit);
        }
        // 10. router -> handler
        auto result = next(r);
        if (auto trace = guard_trace()) {
            GuardTrace t{path, need, r.route() != nullptr ? r.route()->pattern : std::string(), std::string(r.path()),
                         r.path_params(), result ? result->status() : result.error().status};
            trace(t);
        }
        http::Response resp = result ? std::move(*result)
                                     : router_ptr->error_response(r, result.error().status >= 400 && result.error().status <= 599
                                                                         ? result.error().status : 500,
                                                                  result.error().status >= 400 ? std::string_view(result.error().message)
                                                                                               : std::string_view("Internal Server Error"));
        // 11. response headers
        finish_headers(resp, r, *ctx);
        return resp;
    };
    // Every response the pipeline produces gets uvicorn's access line in server mode, guard and gate refusals and the
    // body-cap 413 included (uvicorn logs every response). Parser errors (400 before a request exists) and the
    // HTTP-to-HTTPS redirect port are not seen here; Python logs neither (its redirector has no access log).
    router.use([&svc, guarded](http::Request& r, const http::Next& next) -> Result<http::Response> {
        const auto call = internal_call_of(r);   // read before the guard replaces the context
        const bool internal = call != nullptr;
        const bool key_opt_in = call && call->key_app_routes;   // item 34
        std::optional<Result<http::Response>> refused;
        // Item 35: nothing from the network is served before this server's own listeners are declared to the
        // guarded clients (a request accepted in the instant between bind and registration waits here).
        if (!internal && !svc.wait_listeners_ready(std::chrono::seconds(5))) {
            http::Response stopping = http::Response::text("The server is stopping.", 503);
            stopping.header("Cache-Control", "no-store");
            refused = Result<http::Response>(std::move(stopping));
        }
        if (!refused && svc.degraded()) refused = refuse_degraded(r, svc);   // item 33
        auto resp = refused ? std::move(*refused) : guarded(r, next);
        if (svc.config().is_server()) {
            const int status = resp ? resp->status() : 500;
            // The client is the socket peer (proxy_headers=False). The target is the request's own, so a secret in
            // the query is masked by the redactor (secret-named parameters); headers (cookies, Authorization) never
            // appear. text: AccessFormatter appends the reason phrase; json: record.getMessage().
            std::string target = http::encode_path(r.path());
            if (!r.raw_query().empty()) target += "?" + std::string(r.raw_query());
            // Item 32: an in-process call is marked "internal" where the client address would be.
            // Item 34: "internal(key)" when an API key was let past the app-surface rule.
            std::string line = internal ? std::format("{} - \"{} {} HTTP/1.1\" {}", key_opt_in ? "internal(key)" : "internal",
                                                      r.method(), target, status)
                                        : std::format("{}:{} - \"{} {} HTTP/1.1\" {}", r.remote_address(), r.remote_port(),
                                                      r.method(), target, status);
            if (log::options().format == log::Format::text) line += std::format(" {}", http::reason_phrase(status));
            svc.access_log().write(std::move(line));
        }
        return resp;
    });
}

// ---------------------------------------------------------------- Routes for features

RoutesImpl::RoutesImpl(http::Router& router, ServicesImpl& services, std::string feature)
    : router_(router), services_(services), feature_(std::move(feature)) {}

Status RoutesImpl::add(MethodSet methods, std::string_view path_template, Handler handler, RouteOptions options) {
    if (!handler) return fail("invalid", "empty handler");
    std::vector<std::string> names;
    const std::pair<Method, const char*> all[] = {{Method::get, "GET"}, {Method::head, "HEAD"}, {Method::post, "POST"},
                                                  {Method::put, "PUT"}, {Method::del, "DELETE"}, {Method::patch, "PATCH"},
                                                  {Method::options, "OPTIONS"}};
    for (const auto& [m, n] : all) {
        if ((methods & static_cast<MethodSet>(m)) != 0) names.emplace_back(n);
    }
    if (names.empty()) return fail("invalid", "no method");
    for (const auto& existing : router_.routes()) {
        if (existing.pattern != path_template) continue;
        for (const auto& n : names) {
            if (std::ranges::find(existing.methods, n) != existing.methods.end())
                return fail("conflict", std::format("{} {} is already registered", n, path_template), 409);
        }
    }
    http::RouteOptions ro;
    ro.tag = feature_;
    if (options.max_body != 0) ro.body_limit = options.max_body;
    ro.streaming_body = options.streaming_body;
    if (!options.too_large_message.empty())
        services_.set_too_large_message(std::string(path_template), std::string(options.too_large_message));
    const bool stream = options.stream;
    if (stream) services_.set_stream_route(std::string(path_template));   // item 32: never dispatched in-process
    ServicesImpl* svc = &services_;
    return router_.add(std::move(names), path_template,
                       [handler = std::move(handler), stream, svc](http::Request& r) -> Result<http::Response> {
                           ContextImpl* ctx = context_of(r);
                           if (ctx == nullptr) return http::Response::text("Internal Server Error", 500);
                           try {
                               return to_http_response(handler(*ctx), ctx, stream);
                           } catch (const std::exception& e) {
                               svc->log().write(LogLevel::error, "astrala.http",
                                                std::format("{} {} failed: {}", r.method(), r.path(), e.what()));
                           } catch (...) {
                               svc->log().write(LogLevel::error, "astrala.http", std::format("{} {} failed", r.method(), r.path()));
                           }
                           return http::Response::text("Internal Server Error", 500);
                       },
                       std::move(ro));
}

}   // namespace astrala::app
