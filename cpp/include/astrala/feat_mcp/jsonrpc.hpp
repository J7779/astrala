// JSON-RPC 2.0 framing for MCP (client and server side) and the table of calls waiting for an answer.
// Everything an MCP server sends is hostile input: messages are size- and depth-capped, ids must be integers or
// strings, a response must carry exactly one of result / error, batches are refused (MCP 2025-06-18 removed them).
// Python reference: the mcp SDK's JSONRPCMessage validation as used by astrala/mcp_manager.py and astrala/mcpx.py.
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::feat_mcp {

inline constexpr std::size_t kMaxMessageBytes = 8 * 1024 * 1024;   // one JSON-RPC message from a server
inline constexpr std::size_t kMaxMessageDepth = 64;                // nesting of one message
inline constexpr std::size_t kMaxMethodBytes = 256;
inline constexpr std::size_t kMaxIdBytes = 256;                    // string ids
inline constexpr std::size_t kMaxPendingCalls = 256;               // calls waiting on one connection

enum class MessageKind { request, notification, response, error_response };

struct RpcMessage {
    MessageKind kind = MessageKind::notification;
    Json id;                       // integer or string; null for notifications (and for error responses without id)
    std::string method;            // requests / notifications
    Json params;                   // object, array or null
    Json result;                   // response
    std::int64_t error_code = 0;   // error response
    std::string error_message;
    Json error_data;
};

// Parses one message. Errors: "limit" (too large / too deep), "parse" (not JSON), "invalid" (not a JSON-RPC 2.0
// message; batches included). Never throws, never crashes on any input.
[[nodiscard]] Result<RpcMessage> parse_message(std::string_view text);
// Validates an already parsed value the same way.
[[nodiscard]] Result<RpcMessage> classify(const Json& value);

// Compact JSON texts of the four message shapes (one line, no newline inside).
[[nodiscard]] std::string request_text(std::int64_t id, std::string_view method, const Json& params);
[[nodiscard]] std::string notification_text(std::string_view method, const Json& params);
[[nodiscard]] std::string response_text(const Json& id, const Json& result);
[[nodiscard]] std::string error_text(const Json& id, std::int64_t code, std::string_view message);

// The answer a client gives to a request the server sends it: ping -> {}, anything else -> -32601.
[[nodiscard]] std::string answer_server_request(const RpcMessage& request);

// Calls waiting for their responses on one connection. Thread-safe. A response is delivered once: unknown ids,
// duplicates, ids of the wrong type and responses after a timeout are dropped (and counted).
class PendingCalls {
public:
    // A new request id (1, 2, 3, ...).
    [[nodiscard]] std::int64_t next_id() noexcept;
    // Registers a waiter; "limit" when kMaxPendingCalls are waiting, "closed" after fail_all.
    [[nodiscard]] Status expect(std::int64_t id);
    // Hands a response / error response to its waiter. False when nobody waits for it.
    bool deliver(const RpcMessage& response);
    // Waits for the answer of `id` and forgets the waiter. The result of a response, or an error: "rpc" (the
    // server's error, message kept), "timeout", "cancelled", "closed" (connection gone).
    [[nodiscard]] Result<Json> wait(std::int64_t id, std::chrono::milliseconds timeout, std::stop_token stop);
    // Stops waiting for `id` (the request could not be sent).
    void forget(std::int64_t id) noexcept;
    // Every waiter (and every later expect) gets this error.
    void fail_all(const Error& error);
    [[nodiscard]] std::size_t dropped() const noexcept;

private:
    struct Slot {
        bool done = false;
        Result<Json> value = Json();
    };
    mutable std::mutex mu_;   // guards everything below
    std::condition_variable_any cv_;
    std::map<std::int64_t, Slot> slots_;
    std::int64_t next_ = 0;
    std::optional<Error> closed_;
    std::size_t dropped_ = 0;
};

}   // namespace astrala::feat_mcp
