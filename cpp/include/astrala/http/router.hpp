// Routes by method and path pattern. Among the routes whose pattern matches, the most specific wins: compared segment
// by segment from the left, a literal beats {name:int}, which beats {name}, which beats {name:path}; equally specific
// routes keep registration order (MatchOrder::literal_first, the default, docs/ARCHITECTURE.md section 16).
// MatchOrder::registration is Starlette's rule (the first matching route in registration order wins).
// If some pattern matched but no route has the method, 405 with Allow; HEAD is
// answered by every GET route; with redirect_slashes (default on, as FastAPI) a miss whose trailing-slash twin
// matches gets a 307 to that twin.
//
// Pattern syntax: literal segments and whole-segment parameters: "{name}" (one non-empty segment), "{name:int}"
// (digits), "{name:path}" (the rest of the path including '/', possibly empty; last segment only). Patterns are
// matched against the normal-form path (parser.hpp).
//
// Middleware: the FIRST middleware added with use() is the OUTERMOST (it runs first and sees the final response).
// Note Starlette's add_middleware is the reverse (last added = outermost): port server.py's stack outermost first. Middleware runs for every request, 404/405 included
// (request.route() is already set when it runs, nullptr on a miss).
#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/result.hpp"
#include "astrala/http/request.hpp"
#include "astrala/http/response.hpp"

namespace astrala::http {

using Handler = std::function<Result<Response>(Request&)>;
using Next = std::function<Result<Response>(Request&)>;
using Middleware = std::function<Result<Response>(Request&, const Next&)>;
// Renders an error status for a request (404, 405, 413, 500, an Error from a handler). Must not throw.
using ErrorRenderer = std::function<Response(const Request&, int status, std::string_view message)>;

struct RouteOptions {
    std::string tag;                           // free text for the application (e.g. the access policy class)
    std::optional<std::uint64_t> body_limit;   // default: Limits::default_body_limit
    // Since 2026-12-09. The route reads its body as a stream (Request::read_body, save_body_to_temp, read_form):
    // Request::body() is refused for it (500, so a multi-GiB upload is never buffered by mistake). The cap
    // (body_limit) and the read timeout apply while reading; 413 at the cap.
    bool streaming_body = false;
    // Since 2026-12-09. Minimum average upload rate after a 10 s grace (0 = off): a slow drip that falls behind gets
    // 408 even though each read is within the read timeout, so a large body has a total time bound.
    std::uint64_t min_body_bytes_per_second = 0;
};

struct RouteInfo {
    std::vector<std::string> methods;   // as registered, plus HEAD when GET is present
    std::string pattern;
    std::string tag;
    std::optional<std::uint64_t> body_limit;
    bool streaming_body = false;                  // RouteOptions::streaming_body
    std::uint64_t min_body_bytes_per_second = 0;  // RouteOptions::min_body_bytes_per_second
};

enum class MatchOrder { literal_first, registration };

class Router {
public:
    Router();

    void set_match_order(MatchOrder order) noexcept { order_ = order; }

    // Registration transaction: checkpoint() before a feature registers its routes and middleware; rollback(cp)
    // removes everything registered after it (a feature whose setup failed). Not while a server uses the router.
    struct Checkpoint {
        std::size_t routes = 0;
        std::size_t middleware = 0;
    };
    [[nodiscard]] Checkpoint checkpoint() const noexcept { return {routes_.size(), middleware_.size()}; }
    void rollback(Checkpoint cp);
    // Removes every route with this tag; returns how many.
    std::size_t remove_tag(std::string_view tag);

    // Registers a route. Refused: a pattern not starting with '/', a malformed or duplicate parameter, a "path"
    // parameter that is not last, an unknown converter, a method that is not a token, an empty handler.
    [[nodiscard]] Status add(std::vector<std::string> methods, std::string_view pattern, Handler handler,
                             RouteOptions options = {});
    [[nodiscard]] Status get(std::string_view p, Handler h, RouteOptions o = {}) { return add({"GET"}, p, std::move(h), std::move(o)); }
    [[nodiscard]] Status post(std::string_view p, Handler h, RouteOptions o = {}) { return add({"POST"}, p, std::move(h), std::move(o)); }
    [[nodiscard]] Status put(std::string_view p, Handler h, RouteOptions o = {}) { return add({"PUT"}, p, std::move(h), std::move(o)); }
    [[nodiscard]] Status patch(std::string_view p, Handler h, RouteOptions o = {}) { return add({"PATCH"}, p, std::move(h), std::move(o)); }
    [[nodiscard]] Status del(std::string_view p, Handler h, RouteOptions o = {}) { return add({"DELETE"}, p, std::move(h), std::move(o)); }
    [[nodiscard]] Status options(std::string_view p, Handler h, RouteOptions o = {}) { return add({"OPTIONS"}, p, std::move(h), std::move(o)); }

    // Adds a middleware inside the ones added before (first added = outermost).
    void use(Middleware mw);
    void set_error_renderer(ErrorRenderer renderer);
    void set_redirect_slashes(bool on) noexcept { redirect_slashes_ = on; }
    // Answer OPTIONS on a known path with 204 + Allow when no route handles OPTIONS (off by default, as FastAPI).
    void set_auto_options(bool on) noexcept { auto_options_ = on; }
    void set_default_body_limit(std::uint64_t limit) noexcept { default_body_limit_ = limit; }
    [[nodiscard]] std::uint64_t default_body_limit() const noexcept { return default_body_limit_; }

    // Every route in registration order (for the application's route-policy test).
    [[nodiscard]] std::vector<RouteInfo> routes() const;

    struct Match {
        enum class Kind { found, method_not_allowed, not_found, redirect };
        Kind kind = Kind::not_found;
        const RouteInfo* route = nullptr;
        Params params;
        std::vector<std::string> allow;   // for method_not_allowed (and auto OPTIONS)
        std::string location;             // for redirect
    };
    // Pure matching, no side effects.
    [[nodiscard]] Match match(std::string_view method, std::string_view path) const;

    // Full dispatch: match, middleware chain, handler, error rendering. Never throws: an exception or an Error with
    // status 0 becomes a 500 without detail; an Error with a status renders that status with its message.
    [[nodiscard]] Response handle(Request& request) const;

    // The error response the renderer makes (default: {"detail": message} as application/json).
    [[nodiscard]] Response error_response(const Request& request, int status, std::string_view message) const;

private:
    struct Segment {
        enum class Kind { literal, str, integer, path };
        Kind kind = Kind::literal;
        std::string text;   // literal text or parameter name
    };
    struct Route {
        RouteInfo info;
        std::vector<int> rank;   // specificity per segment (literal 3, int 2, str 1, path 0)
        std::vector<Segment> segments;
        Handler handler;
    };
    [[nodiscard]] static bool match_route(const Route& r, std::string_view path, Params* params);
    [[nodiscard]] Response finish(const Request& request, Result<Response> result) const;
    [[nodiscard]] Response dispatch(Request& request, const Match& m) const;

    std::vector<Route> routes_;
    // Wrapped in a plain struct: a vector of std::function<Result<Response>...> trips a libc++ constraint recursion
    // (ADL finds std::expected's operator== through the element type's template arguments).
    struct MiddlewareSlot {
        Middleware fn;
    };
    std::vector<MiddlewareSlot> middleware_;
    ErrorRenderer renderer_;
    MatchOrder order_ = MatchOrder::literal_first;
    bool redirect_slashes_ = true;
    bool auto_options_ = false;
    std::uint64_t default_body_limit_;
};

// Percent-encodes a decoded path for a Location header (keeps unreserved, sub-delims, ':', '@', '/').
[[nodiscard]] std::string encode_path(std::string_view path);

}   // namespace astrala::http
