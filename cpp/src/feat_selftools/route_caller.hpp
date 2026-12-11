// The in-process route call selftools needs (Python selftools.call_route, the part after its own checks): run the
// route handler the UI calls for (method, path) with `principal` as me(), no middleware, and return what it answers.
//
// SHIM: this interface belongs in the core (requested from the lead: an `app::RouteCaller` the core provides with
// `svc.provide<>` after every feature is installed, implemented with http::Request::synthetic, a ContextImpl whose
// principal is set, and a router call that matches and runs the handler without the guard middleware). When the
// core provides it, this file becomes `using RouteCaller = app::RouteCaller;`. Until then nothing in production
// provides it and every route-backed tool answers Python's "That is not available in this Astrala.".
#pragma once

#include <expected>
#include <string>
#include <string_view>

#include "astrala/app/principal.hpp"
#include "astrala/app/services.hpp"
#include "astrala/base/json.hpp"

namespace astrala::feat_selftools {

struct RouteFailure {
    int status = 500;
    Json detail;              // the handler's HTTPException detail (string or JSON)
    bool no_route = false;    // no route matches (method, path)
};

// What call_route decided for this call, after its own checks passed.
struct RouteCallOptions {
    // True only for an API key calling a management tool over /v1/mcp whose call passed call_route's key rules
    // (route role, the schedule/trigger refusal, the key's model list). Python's call_route runs the handler
    // directly, so such a key is not held to the HTTP "API keys work on /v1 and /ollama only" rule.
    bool key_app_routes = false;
};

// The DispatchOptions the production RouteCaller passes (core item 34). key_may_use_app_routes is set only when
// call_route allowed it AND the principal is an API key; never for a session, the local owner, a run or a web key.
[[nodiscard]] inline app::DispatchOptions dispatch_options_for(const app::Principal& principal, const RouteCallOptions& o) {
    app::DispatchOptions d;
    d.key_may_use_app_routes = o.key_app_routes && principal.via == app::Via::api_key;
    return d;
}

class RouteCaller {
public:
    RouteCaller() = default;
    RouteCaller(const RouteCaller&) = delete;
    RouteCaller& operator=(const RouteCaller&) = delete;
    virtual ~RouteCaller() = default;
    // `query`: object of scalar values (null values are left out); `body`: the JSON body ({} when null).
    // The reply body parsed as JSON, or as a string when it is not JSON (Python _resp_json).
    [[nodiscard]] virtual std::expected<Json, RouteFailure> call(const app::Principal& principal, std::string_view method,
                                                                 std::string_view path, const Json& body, const Json& query,
                                                                 const RouteCallOptions& options) = 0;
};

}   // namespace astrala::feat_selftools
