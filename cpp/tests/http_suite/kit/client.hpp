// Test kit (NP-08): tests/client.py (Client: JSON helpers that raise on HTTP errors, load(), chat()) and the
// stream parsers of tests/helpers.py (sse_events) plus NDJSON.
//
//   Client c(srv.base());                                     // Client(base) (timeout 600 s)
//   Json st = c.get("/api/status");                           // raises HttpStatusError on 4xx/5xx
//   ChatResult r = c.chat(msgs, obj({{"model", FAKE}, {"session_id", "s1"}}), {.decide = deny});
//   r.text, r.thinking, r.calls, r.results, r.permissions, r.errors, r.notices, r.events, ...
#pragma once

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "kit/http.hpp"
#include "kit/json.hpp"

namespace astrala::kit {

class Client;

// What chat() collected (the dict tests/client.py Client.chat returns).
struct ChatResult {
    std::vector<Json> events, calls, results, permissions, stats, sub, sources;
    std::string text, thinking;
    std::vector<std::string> errors, notices;
    Json todos;                       // None = null
    Json topic;                       // None = null
    std::string topic_state = "unset";
    int progress = 0;
    std::string request_id;
    int status_code = 0;              // of the POST (raise_for_status already passed)
};

// Answer to a permission event: "allow", "deny", ... or "" to leave it pending (decide(ev) in Python).
using Decide = std::function<std::string(const Json& event)>;
// decide="allow" / decide="deny" as functions.
[[nodiscard]] Decide always(std::string decision);

struct ChatOptions {
    Decide decide = always("allow");
    std::string path = "/api/chat";
    std::function<void(const Json& event, Client& client)> on_event;
    std::optional<std::string> request_id;   // default: a fresh uuid4 hex
};

class Client {
public:
    explicit Client(std::string base = "http://127.0.0.1:8080", HttpOptions options = {});
    explicit Client(Http http) : http_(std::move(http)) {}
    virtual ~Client() = default;
    Client(const Client&) = default;
    Client& operator=(const Client&) = delete;

    // r.raise_for_status(); r.json() — as tests/client.py.
    Json get(std::string_view path, const RequestOptions& o = {});
    Json post(std::string_view path, const Json& body = Json::object(), const RequestOptions& o = {});
    Json put(std::string_view path, const Json& body = Json::object());
    Json del(std::string_view path);   // Client.delete
    // POST /api/models/load, then polls /api/status until ready (throws on "error" or after `timeout`).
    Json load(std::string_view model, double timeout = 600);
    // One chat turn over SSE (Client.chat): payload {"request_id", "messages", **body}.
    ChatResult chat(const Json& messages, const Json& body = Json::object(), const ChatOptions& o = {});

    [[nodiscard]] Http& http() noexcept { return http_; }
    [[nodiscard]] const Http& http() const noexcept { return http_; }
    [[nodiscard]] std::string base() const { return http_.base_url(); }

protected:
    Http http_;
};

// The data: events of an SSE body, without "[DONE]" (helpers.sse_events). Invalid JSON throws (the test fails).
[[nodiscard]] std::vector<Json> sse_events(std::string_view body);
// One JSON value per non-empty line (NDJSON / x-ndjson).
[[nodiscard]] std::vector<Json> ndjson_lines(std::string_view body);
// Raw SSE frames: (event name or "", data joined with "\n", id or "") per blank-line separated block.
struct SseFrame {
    std::string event, data, id;
};
[[nodiscard]] std::vector<SseFrame> sse_frames(std::string_view body);
// A fresh uuid4().hex (32 lowercase hex digits).
[[nodiscard]] std::string uuid_hex();

}   // namespace astrala::kit
