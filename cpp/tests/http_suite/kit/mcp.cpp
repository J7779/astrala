#include "kit/mcp.hpp"

#include <format>
#include <stdexcept>

#include "kit/client.hpp"
#include "kit/env.hpp"
#include "kit/http.hpp"
#include "kit/json.hpp"

namespace astrala::kit {

Json McpHttp::call(std::string_view method, const Json& params, bool notify) {
    Json msg = obj({{"jsonrpc", Json("2.0")}, {"method", Json(std::string(method))}});
    const int id = next++;
    if (!notify) msg.set("id", Json(id));
    if (!params.is_null()) msg.set("params", params);
    RequestOptions o{.json = msg,
                     .headers = {{"Authorization", "Bearer " + key},
                                 {"Accept", "application/json, text/event-stream"},
                                 {"MCP-Protocol-Version", protocol}},
                     .timeout = 60};
    if (!session.empty()) o.headers.push_back({"Mcp-Session-Id", session});
    const Response r = http_post(url, o);
    if (r.status_code >= 400) throw std::runtime_error(std::format("MCP {} -> {} {}", method, r.status_code, r.text));
    if (auto s = r.header("mcp-session-id")) session = *s;
    if (notify) return Json();
    if (r.headers.value("content-type").find("text/event-stream") != std::string::npos) {
        for (const auto& f : sse_frames(r.text)) {
            auto j = Json::parse(f.data);
            if (j && (*j)["id"] == Json(id)) return *j;
        }
        throw std::runtime_error(std::format("MCP {}: no answer in the event stream", method));
    }
    return r.json();
}

Json McpHttp::tool(std::string_view name, const Json& args) {
    const Json a = call("tools/call", obj({{"name", Json(std::string(name))}, {"arguments", args}}));
    if (a.contains("error")) throw std::runtime_error("MCP error " + a["error"].dump());
    return a["result"];
}

Json McpHttp::initialize(std::string_view client) {
    const Json a = call("initialize", obj({{"protocolVersion", Json(protocol)}, {"capabilities", Json::object()},
                                           {"clientInfo", obj({{"name", Json(std::string(client))}, {"version", Json("1")}})}}));
    call("notifications/initialized", Json(), true);
    return a["result"];
}

Json fake_mcp_stdio_spec(std::string_view name) {
    return obj({{"name", Json(std::string(name))}, {"command", Json(tool_path("fake-mcp-stdio"))}, {"args", Json::array()}});
}

}   // namespace astrala::kit
