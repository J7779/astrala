// MCP client: one session with one server over Streamable HTTP, legacy HTTP+SSE, or stdio (a child process).
// Python reference: astrala/mcp_manager.py (_open, _run, _result_text) and astrala/mcpx.py (StdioManager._run,
// Hub resources/prompts), which use the mcp SDK. Here the protocol is written by hand:
//   - every HTTP hop goes through astrala::netclient (the SSRF guard: server mode = public addresses plus exactly
//     the configured origin; local mode = private addresses allowed but never Astrala's own listeners);
//   - a stdio server is started through astrala::proc: argument vector (no shell), an explicit environment, its own
//     process group, a Seatbelt profile that keeps it out of Astrala's data folder, killed with its whole group;
//   - every message from a server is size-capped and validated (jsonrpc.hpp); stderr goes to a capped log file.
#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"
#include "astrala/netclient/client.hpp"
#include "astrala/proc/sandbox.hpp"

namespace astrala::feat_mcp {

inline constexpr std::string_view kProtocolVersion = "2025-11-25";   // what the client asks for (SDK handshake)
inline constexpr std::string_view kProtocolVersions[] = {"2024-11-05", "2025-03-26", "2025-06-18", "2025-11-25"};
inline constexpr std::size_t kMaxTools = 500;             // mcpx._tools: listing.tools[:500]
inline constexpr std::size_t kMaxListPages = 20;          // cursor pages followed per list call
inline constexpr std::size_t kMaxSessionId = 256;
inline constexpr std::size_t kMaxPostAnswer = 64 * 1024;  // body of a legacy-SSE POST answer (202 expected)
inline constexpr std::size_t kLogMaxBytes = 1'000'000;    // mcpx.LOG_MAX_BYTES (also the stderr cap per start)
inline constexpr std::chrono::milliseconds kEndpointWait{30'000};
inline constexpr std::chrono::milliseconds kWriteTimeout{10'000};
inline constexpr std::chrono::milliseconds kCloseGrace{2'000};

// One JSON-RPC session. Implementations are thread-safe: several requests may be in flight at once.
class Connection {
public:
    Connection() = default;
    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;
    virtual ~Connection() = default;
    // Sends a request and waits for its response's result. Errors: "rpc" (server error), "timeout", "cancelled",
    // "closed", "blocked" (guard), "limit", "invalid" (protocol violation), "io".
    [[nodiscard]] virtual Result<Json> request(std::string_view method, const Json& params,
                                               std::chrono::milliseconds timeout, std::stop_token stop) = 0;
    [[nodiscard]] virtual Status notify(std::string_view method, const Json& params) = 0;
    // After initialize: the negotiated version (sent as MCP-Protocol-Version on HTTP).
    virtual void set_protocol_version(std::string version) = 0;
    // False once the transport is gone (child exited, SSE stream ended).
    [[nodiscard]] virtual bool alive() const noexcept = 0;
    // Why it is gone (empty while alive).
    [[nodiscard]] virtual std::string closed_reason() const = 0;
    // Ends the session; never blocks for long (a child gets kCloseGrace, then its group is killed).
    virtual void close() noexcept = 0;
    [[nodiscard]] virtual std::string_view transport() const noexcept = 0;   // "http" | "sse" | "stdio"
};

// Network side of HTTP transports.
struct NetOptions {
    netclient::Policy policy = netclient::Policy::public_only();
    netclient::ClientOptions client;                       // tests: resolver / seam
    std::chrono::milliseconds connect_timeout{10'000};
};
// The policy for a configured server URL: server mode = public addresses + exactly this origin (and its port);
// local mode = netguard.open_fetch rules (private allowed, Astrala's own listeners refused).
[[nodiscard]] Result<netclient::Policy> policy_for_url(std::string_view url, bool server_mode);

// Streamable HTTP (POST per message; JSON or SSE answers; Mcp-Session-Id kept).
[[nodiscard]] Result<std::unique_ptr<Connection>> open_http(std::string url, std::vector<netclient::Header> headers,
                                                            NetOptions net);
// Legacy HTTP+SSE (GET stream with an "endpoint" event, POSTs to that same-origin endpoint).
[[nodiscard]] Result<std::unique_ptr<Connection>> open_sse(std::string url, std::vector<netclient::Header> headers,
                                                           NetOptions net, std::stop_token stop);

struct StdioSpec {
    std::filesystem::path program;              // absolute, resolved
    std::vector<std::string> args;
    std::vector<std::pair<std::string, std::string>> env;   // added to HOME LOGNAME PATH SHELL TERM USER of the parent
    std::filesystem::path cwd;
    std::filesystem::path log_path;             // stderr goes here (appended, 0600), at most kLogMaxBytes per start
    std::filesystem::path profile_dir;          // where the Seatbelt profile file is written (removed at close)
    std::vector<std::filesystem::path> deny_paths;   // no read or write (Astrala's data folder)
    std::vector<std::filesystem::path> allow_paths;  // re-allowed inside a denied one (the server's own folder)
    bool sandbox = true;                        // false only where sandbox-exec does not exist (always true on Linux)
};
// Starts a stdio server. Errors: "not_found", "invalid", "io".
[[nodiscard]] Result<std::unique_ptr<Connection>> open_stdio(const StdioSpec& spec);
// The Seatbelt profile used for a stdio server (exposed for tests). "invalid" for a path SBPL cannot quote.
[[nodiscard]] Result<std::string> stdio_profile(const StdioSpec& spec);
// The sandbox of a stdio server: stdio_profile() on macOS, bubblewrap on Linux (whole file system and network as usual,
// deny_paths masked, allow_paths visible again inside them).
[[nodiscard]] Result<proc::SandboxPolicy> stdio_policy(const StdioSpec& spec);

// A tool as listed by a server.
struct ToolInfo {
    std::string name;
    std::string description;   // stripped
    Json schema;               // inputSchema, or {"type":"object","properties":{}}
};

// Initialized MCP session on top of a Connection.
class McpClient {
public:
    explicit McpClient(std::unique_ptr<Connection> connection);
    ~McpClient();
    McpClient(const McpClient&) = delete;
    McpClient& operator=(const McpClient&) = delete;

    // initialize + notifications/initialized. "invalid" for an unsupported protocol version.
    [[nodiscard]] Status initialize(std::chrono::milliseconds timeout, std::stop_token stop);
    [[nodiscard]] Result<std::vector<ToolInfo>> list_tools(std::chrono::milliseconds timeout, std::stop_token stop);
    // tools/call -> (text, is_error) as mcp_manager._result_text.
    [[nodiscard]] Result<std::pair<std::string, bool>> call_tool(std::string_view name, const Json& args,
                                                                 std::chrono::milliseconds timeout, std::stop_token stop);
    [[nodiscard]] Result<Json> list_resources(std::chrono::milliseconds timeout, std::stop_token stop);
    [[nodiscard]] Result<Json> read_resource(std::string_view uri, std::chrono::milliseconds timeout, std::stop_token stop);
    [[nodiscard]] Result<Json> list_prompts(std::chrono::milliseconds timeout, std::stop_token stop);
    [[nodiscard]] Result<Json> get_prompt(std::string_view name, const Json& args, std::chrono::milliseconds timeout,
                                          std::stop_token stop);
    [[nodiscard]] bool alive() const noexcept;
    [[nodiscard]] std::string closed_reason() const;
    [[nodiscard]] std::string_view transport() const noexcept;
    [[nodiscard]] const Json& server_info() const noexcept { return server_info_; }
    void close() noexcept;

private:
    std::unique_ptr<Connection> conn_;
    Json server_info_;
};

// mcp_manager._result_text on a tools/call result object.
[[nodiscard]] std::pair<std::string, bool> result_text(const Json& result);
// mcp_manager._describe for an Error: "<Kind>: <message>" cut to 400 code points.
[[nodiscard]] std::string describe(const Error& error);

}   // namespace astrala::feat_mcp
