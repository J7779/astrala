// The core side (library astrala_helperkit_net, linked into the server, never into a helper) of the JavaScript custom_tool helper's network access (helperkit/customtool.hpp). The helper
// runs with (deny network*) and asks the core {"question": "http"}; this answers with the guarded client.
//
// SECURITY REVIEW: this is the only network path of customer-written tool code. Rules: the request is validated again
// (customtool::validate_http_request: GET/HEAD/POST, no Host/Cookie/framing headers, body <= 256 KiB, timeout <=
// 30 s); the client uses the server-mode policy (netclient::Policy::public_only: public addresses only, ports
// 80/443/8080/8443, every redirect hop re-resolved and re-checked, the address really connected to checked again) in
// every mode, so the app's own listeners, loopback, the LAN and link-local are refused; the response body is cut at
// 512 KiB (truncated: true) and returned as text (invalid UTF-8 replaced); at most kMaxHttpRequests per call are
// counted in the helper. Python's custom tools had the user's full network access (customtools.py); this is stricter.
#pragma once

#include <functional>
#include <stop_token>
#include <string_view>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"
#include "astrala/netclient/client.hpp"

namespace astrala::helperkit::customtool {

struct HttpOptions {
    netclient::ClientOptions client;   // tests: resolver and connect seam; production: defaults
};

// One answer to ask("http"): {status, url (final), headers: {lower-case name: value}, body, truncated}. Every error
// is a refusal the tool sees as an exception ("blocked", "invalid", "timeout", "limit", "io").
[[nodiscard]] Result<Json> answer_http(const Json& data, const HttpOptions& options = {},
                                                   std::stop_token stop = {});
// A proc::CallOptions::on_ask for the custom_tool helper: answers "http", refuses every other question.
[[nodiscard]] std::function<Result<Json>(std::string_view, const Json&)> on_ask(
    HttpOptions options = {}, std::stop_token stop = {});

}   // namespace astrala::helperkit::customtool
