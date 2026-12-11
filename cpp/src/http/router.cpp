// Router and middleware chain. Python reference: starlette.routing.Router (first full match wins, partial match ->
// 405 with Allow, HEAD added to GET routes, redirect_slashes), fastapi's default error bodies ({"detail": "Not
// Found"}, {"detail": "Method Not Allowed"}), server.py's exception handlers (no detail on 500).
#include "astrala/http/router.hpp"

#include <algorithm>
#include <exception>
#include <format>

namespace astrala::http {

namespace {

bool all_digits(std::string_view s) noexcept {
    return !s.empty() && std::ranges::all_of(s, [](char c) { return c >= '0' && c <= '9'; });
}

bool valid_param_name(std::string_view s) noexcept {
    if (s.empty() || (s.front() >= '0' && s.front() <= '9')) return false;
    return std::ranges::all_of(s, [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
    });
}

}   // namespace

std::string encode_path(std::string_view path) {
    constexpr std::string_view keep = "-._~!$&'()*+,;=:@/";
    std::string out;
    for (char ch : path) {
        const auto c = static_cast<unsigned char>(ch);
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            keep.find(ch) != std::string_view::npos) {
            out.push_back(ch);
        } else {
            out += std::format("%{:02X}", static_cast<unsigned>(c));
        }
    }
    return out;
}

Router::Router() : default_body_limit_(kDefaultBodyLimit) {
    renderer_ = [](const Request&, int status, std::string_view message) { return Response::detail(status, message); };
}

Status Router::add(std::vector<std::string> methods, std::string_view pattern, Handler handler, RouteOptions options) {
    if (!handler) return fail("invalid", "Route without handler.");
    if (methods.empty()) return fail("invalid", "Route without methods.");
    for (const auto& m : methods) {
        if (!is_token(m)) return fail("invalid", std::format("Invalid method {:?}.", m));
    }
    if (pattern.empty() || pattern.front() != '/') return fail("invalid", "Pattern must start with '/'.");
    Route r;
    std::string_view rest = pattern.substr(1);
    std::vector<std::string> names;
    for (;;) {
        const auto slash = rest.find('/');
        const auto seg = rest.substr(0, slash);
        Segment s;
        if (seg.find_first_of("{}") == std::string_view::npos) {
            s.kind = Segment::Kind::literal;
            s.text = std::string(seg);
        } else {
            if (seg.size() < 3 || seg.front() != '{' || seg.back() != '}') {
                return fail("invalid", "Parameters must fill a whole segment.");
            }
            const auto inner = seg.substr(1, seg.size() - 2);
            const auto colon = inner.find(':');
            const auto name = inner.substr(0, colon);
            const auto conv = colon == std::string_view::npos ? std::string_view("str") : inner.substr(colon + 1);
            if (!valid_param_name(name)) return fail("invalid", "Invalid parameter name.");
            if (std::ranges::find(names, name) != names.end()) return fail("invalid", "Duplicate parameter.");
            names.emplace_back(name);
            if (conv == "str") s.kind = Segment::Kind::str;
            else if (conv == "int") s.kind = Segment::Kind::integer;
            else if (conv == "path") s.kind = Segment::Kind::path;
            else return fail("invalid", "Unknown parameter converter.");
            s.text = std::string(name);
            if (s.kind == Segment::Kind::path && slash != std::string_view::npos) {
                return fail("invalid", "A path parameter must be last.");
            }
        }
        r.rank.push_back(s.kind == Segment::Kind::literal ? 3 : s.kind == Segment::Kind::integer ? 2
                         : s.kind == Segment::Kind::str ? 1 : 0);
        r.segments.push_back(std::move(s));
        if (slash == std::string_view::npos) break;
        rest.remove_prefix(slash + 1);
    }
    if (std::ranges::find(methods, "GET") != methods.end() && std::ranges::find(methods, "HEAD") == methods.end()) {
        methods.emplace_back("HEAD");
    }
    r.info = RouteInfo{std::move(methods), std::string(pattern), std::move(options.tag), options.body_limit,
                       options.streaming_body, options.min_body_bytes_per_second};
    r.handler = std::move(handler);
    routes_.push_back(std::move(r));
    return {};
}

void Router::rollback(Checkpoint cp) {
    if (cp.routes < routes_.size()) routes_.erase(routes_.begin() + static_cast<std::ptrdiff_t>(cp.routes), routes_.end());
    if (cp.middleware < middleware_.size()) {
        middleware_.erase(middleware_.begin() + static_cast<std::ptrdiff_t>(cp.middleware), middleware_.end());
    }
}

std::size_t Router::remove_tag(std::string_view tag) {
    return static_cast<std::size_t>(std::erase_if(routes_, [&](const Route& r) { return r.info.tag == tag; }));
}

void Router::use(Middleware mw) {
    if (mw) middleware_.push_back(MiddlewareSlot{std::move(mw)});
}

void Router::set_error_renderer(ErrorRenderer renderer) {
    if (renderer) renderer_ = std::move(renderer);
}

std::vector<RouteInfo> Router::routes() const {
    std::vector<RouteInfo> out;
    out.reserve(routes_.size());
    for (const auto& r : routes_) out.push_back(r.info);
    return out;
}

bool Router::match_route(const Route& r, std::string_view p, Params* params) {
    for (const auto& seg : r.segments) {
        if (p.empty() || p.front() != '/') return false;
        p.remove_prefix(1);
        if (seg.kind == Segment::Kind::path) {
            if (params) params->emplace_back(seg.text, std::string(p));
            p = {};
            break;
        }
        const auto part = p.substr(0, p.find('/'));
        switch (seg.kind) {
            case Segment::Kind::literal:
                if (part != seg.text) return false;
                break;
            case Segment::Kind::str:
                if (part.empty()) return false;
                if (params) params->emplace_back(seg.text, std::string(part));
                break;
            case Segment::Kind::integer:
                if (!all_digits(part)) return false;
                if (params) params->emplace_back(seg.text, std::string(part));
                break;
            case Segment::Kind::path:
                break;
        }
        p.remove_prefix(part.size());
    }
    return p.empty();
}

Router::Match Router::match(std::string_view method, std::string_view path) const {
    Match m;
    bool partial = false;
    const Route* best = nullptr;
    Params best_params;
    for (const auto& r : routes_) {
        Params params;
        if (!match_route(r, path, &params)) continue;
        if (std::ranges::find(r.info.methods, method) != r.info.methods.end()) {
            if (order_ == MatchOrder::registration) {
                m.kind = Match::Kind::found;
                m.route = &r.info;
                m.params = std::move(params);
                return m;
            }
            if (best == nullptr || std::ranges::lexicographical_compare(best->rank, r.rank)) {
                best = &r;
                best_params = std::move(params);
            }
            continue;
        }
        partial = true;
        for (const auto& x : r.info.methods) {
            if (std::ranges::find(m.allow, x) == m.allow.end()) m.allow.push_back(x);
        }
    }
    if (best != nullptr) {
        m.kind = Match::Kind::found;
        m.route = &best->info;
        m.params = std::move(best_params);
        m.allow.clear();
        return m;
    }
    if (partial) {
        m.kind = Match::Kind::method_not_allowed;
        return m;
    }
    if (redirect_slashes_ && path != "/" && !path.empty() && path.front() == '/') {
        std::string other = path.ends_with('/') ? std::string(path.substr(0, path.size() - 1)) : std::string(path) + "/";
        for (const auto& r : routes_) {
            if (match_route(r, other, nullptr)) {
                m.kind = Match::Kind::redirect;
                m.location = encode_path(other);
                return m;
            }
        }
    }
    m.allow.clear();
    m.kind = Match::Kind::not_found;
    return m;
}

Response Router::error_response(const Request& request, int status, std::string_view message) const {
    try {
        return renderer_(request, status, message);
    } catch (...) {
        return Response::detail(status, message);
    }
}

Response Router::finish(const Request& request, Result<Response> result) const {
    if (result) return std::move(*result);
    const Error& e = result.error();
    if (e.status >= 400 && e.status <= 599) {
        Response r = error_response(request, e.status, e.message);
        if (e.status == 413) r.close_connection();   // the rest of the body is not read
        return r;
    }
    return error_response(request, 500, "Internal Server Error");
}

Response Router::dispatch(Request& request, const Match& m) const {
    switch (m.kind) {
        case Match::Kind::found: {
            const Route* route = nullptr;
            for (const auto& r : routes_) {
                if (&r.info == m.route) route = &r;
            }
            if (route == nullptr) return error_response(request, 500, "Internal Server Error");
            try {
                return finish(request, route->handler(request));
            } catch (...) {
                return error_response(request, 500, "Internal Server Error");
            }
        }
        case Match::Kind::method_not_allowed: {
            std::string allow;
            for (const auto& a : m.allow) {
                if (!allow.empty()) allow += ", ";
                allow += a;
            }
            if (auto_options_ && request.method() == "OPTIONS") {
                Response r(204);
                r.header("Allow", allow);
                return r;
            }
            Response r = error_response(request, 405, "Method Not Allowed");
            r.header("Allow", allow);
            return r;
        }
        case Match::Kind::redirect: {
            std::string location = m.location;
            if (!request.raw_query().empty()) location += "?" + std::string(request.raw_query());
            return Response::redirect(location, 307);
        }
        case Match::Kind::not_found:
            break;
    }
    return error_response(request, 404, "Not Found");
}

Response Router::handle(Request& request) const {
    try {
        // A path with an encoded separator never matches a route: the not-found path answers (after middleware).
        Match m = request.path_has_encoded_separator() ? Match{} : match(request.method(), request.path());
        request.set_route(m.route, m.kind == Match::Kind::found ? std::move(m.params) : Params{});
        if (m.route != nullptr) {
            request.set_body_limit(m.route->body_limit.value_or(default_body_limit_));
            request.set_streaming_body(m.route->streaming_body);
            request.set_min_body_rate(m.route->min_body_bytes_per_second);
        } else {
            request.set_body_limit(default_body_limit_);
        }

        // Build the chain from the inside out: chain[i] runs middleware i with chain[i+1] as next.
        struct Link {
            Next fn;
        };
        std::vector<Link> chain(middleware_.size() + 1);
        chain.back().fn = [this, &m](Request& r) -> Result<Response> { return dispatch(r, m); };
        for (std::size_t i = middleware_.size(); i-- > 0;) {
            const Middleware& mw = middleware_[i].fn;
            const Next& inner = chain[i + 1].fn;
            chain[i].fn = [this, &mw, &inner](Request& r) -> Result<Response> {
                try {
                    return finish(r, mw(r, inner));
                } catch (...) {
                    return error_response(r, 500, "Internal Server Error");
                }
            };
        }
        return finish(request, chain.front().fn(request));
    } catch (...) {
        return error_response(request, 500, "Internal Server Error");
    }
}

}   // namespace astrala::http
