// MCP helpers for ported tests (moved into the kit from i4's tests/conformance/integration/test_mcpx_server.cpp):
//   McpHttp       a streamable-HTTP MCP client (the Python tests' `mcp` SDK client): call(), tool()
//   fake_mcp_stdio_spec(name)   an MCP server entry {"name", "command", "args"} that runs astrala-fake-mcp-stdio
//                               (tests/fake_mcp_stdio.py; see cpp/tests/kit/tools/fake_mcp_stdio.cpp)
#pragma once

#include <string>
#include <string_view>

#include "astrala/base/json.hpp"

namespace astrala::kit {

struct McpHttp {
    std::string url, key, session;
    int next = 1;
    std::string protocol = "2025-06-18";
    // One request; returns the JSON-RPC answer (a JSON body, or the matching SSE data event). Throws on HTTP >= 400.
    Json call(std::string_view method, const Json& params = Json::object(), bool notify = false);
    // tools/call; throws on a JSON-RPC error (McpError in the SDK); returns "result".
    Json tool(std::string_view name, const Json& args);
    // initialize + notifications/initialized; returns the initialize result.
    Json initialize(std::string_view client = "astrala-kit");
};

[[nodiscard]] Json fake_mcp_stdio_spec(std::string_view name);

}   // namespace astrala::kit
