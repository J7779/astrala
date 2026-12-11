// Core side of the custom_tool helper's http question (was feat_helpers in the engine-conversion snapshot). No Python reference: Python custom tools opened
// connections themselves (astrala/customtools.py); here the guarded client of netclient (netguard.safe_fetch rules)
// makes every request. See the header for the rules.
#include "astrala/helperkit/customtool_http.hpp"

#include <format>

#include "astrala/base/text.hpp"
#include "astrala/helperkit/customtool.hpp"

namespace astrala::helperkit::customtool {

namespace ct = astrala::helperkit::customtool;

Result<Json> answer_http(const Json& data, const HttpOptions& options, std::stop_token stop) {
    auto q = ct::validate_http_request(data);
    if (!q) return std::unexpected(q.error());
    netclient::Request req;
    req.method = (*q)["method"].str();
    req.url = (*q)["url"].str();
    for (const auto& h : (*q)["headers"].items()) req.headers.push_back({h.items()[0].str(), h.items()[1].str()});
    req.body = (*q)["body"].str();
    netclient::Limits limits;
    limits.max_body = ct::kMaxResponseBody;
    limits.truncate_oversize = true;
    limits.total_timeout = std::chrono::milliseconds((*q)["timeout_ms"].int_or(ct::kDefaultHttpTimeout.count()));
    const netclient::Client client(netclient::Policy::public_only(), options.client);
    auto r = client.fetch(req, limits, stop);
    if (!r) return std::unexpected(r.error());
    Json headers = Json::object();
    for (const auto& h : r->headers) {
        if (h.name == "set-cookie") continue;   // never handed to tool code
        if (const Json* prev = headers.find(h.name)) headers.set(h.name, std::format("{}, {}", prev->str(), h.value));
        else headers.set(h.name, h.value);
    }
    return Json::object({{"status", r->status}, {"url", r->url}, {"headers", std::move(headers)},
                         {"body", text::repair_utf8(r->body)}, {"truncated", r->truncated}});
}

std::function<Result<Json>(std::string_view, const Json&)> on_ask(HttpOptions options, std::stop_token stop) {
    return [options = std::move(options), stop](std::string_view question, const Json& data) -> Result<Json> {
        if (question != ct::kHttpQuestion) return fail("denied", "The core does not answer that question.");
        return answer_http(data, options, stop);
    };
}

}   // namespace astrala::helperkit::customtool
