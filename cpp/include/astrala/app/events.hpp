// Run events and server-sent events. CONTRACT header (lead): the queue between a run thread and the connection
// thread that streams it (server._stream in Python), the registry of running requests (agent.tasks + TASK_OWNER),
// and SSE framing (server.sse). WP-01 implements it. See cpp/docs/ARCHITECTURE.md §1.2 and §7.3.
#pragma once

#include <chrono>
#include <cstdint>
#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/app/principal.hpp"
#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::app {

class Context;

// An event is a JSON object with a "type" member (names and fields are the Python ones: start, assistant_start,
// thinking, reasoning, text, tool_call, permission, tool_running, tool_result, stats, sources, todos, topic,
// topic_state, context, loading, notice, progress, error, done, ping). Subagent events carry "parent".
using Event = Json;

// The function a run body calls to publish an event. Never blocks longer than kEmitBlockLimit; returns false when
// the run should stop (consumer gone or queue overflow). Callable from the run thread and from threads it starts.
using EmitFn = std::function<bool(Event)>;

inline constexpr std::size_t kEventQueueCapacity = 4096;
inline constexpr std::chrono::seconds kEmitBlockLimit{5};

// Bounded multi-producer / single-consumer queue of events. Consecutive "text" / "reasoning" deltas with the same
// "parent" are coalesced when the queue is full instead of blocking.
class EventQueue {
public:
    EventQueue() = default;
    EventQueue(const EventQueue&) = delete;
    EventQueue& operator=(const EventQueue&) = delete;
    virtual ~EventQueue() = default;

    // Adds an event; false when closed or when a non-coalescable event could not be queued within kEmitBlockLimit.
    [[nodiscard]] virtual bool push(Event event) = 0;
    // Next event, waiting up to `wait`; nullopt on timeout, on stop, or when closed and drained.
    [[nodiscard]] virtual std::optional<Event> pop(std::chrono::milliseconds wait, std::stop_token stop) = 0;
    // No more pushes; pop() drains what is left.
    virtual void close() noexcept = 0;
};

// What starts a run: the request id (client-chosen if valid and unused, else a fresh hex id), the owner, and the
// body executed on the run's own thread. The body publishes with `emit` and must return when `stop` is requested.
// An Error returned by the body becomes {"type":"error","message":...} then {"type":"done"}; a stopped body is
// followed by {"type":"done","cancelled":true} unless it emitted "done" itself.
struct RunSpec {
    std::string request_id;
    Principal owner;
    std::string kind;                                                   // "chat" | "compact" | "run" | "test" | "pub"
    std::function<Status(const EmitFn& emit, std::stop_token stop)> body;
};

// A started run as seen by the streaming response: pull events until "done".
class RunHandle {
public:
    RunHandle() = default;
    RunHandle(const RunHandle&) = delete;
    RunHandle& operator=(const RunHandle&) = delete;
    virtual ~RunHandle() = default;   // requests stop and detaches the consumer (the browser went away)

    [[nodiscard]] virtual const std::string& request_id() const noexcept = 0;
    [[nodiscard]] virtual EventQueue& events() noexcept = 0;
    virtual void request_stop() noexcept = 0;
};

// All running requests. Thread-safe.
class RunRegistry {
public:
    RunRegistry() = default;
    RunRegistry(const RunRegistry&) = delete;
    RunRegistry& operator=(const RunRegistry&) = delete;
    virtual ~RunRegistry() = default;

    // A usable request id: `wanted` if it is a valid id and not running, else a new uuid4 hex (server._request_id).
    [[nodiscard]] virtual std::string request_id(std::string_view wanted) const = 0;
    // Starts the body on its own thread; the first event queued is {"type":"start","request_id":...}.
    // Errors: "limit" (429) when too many runs are active (global / per account).
    [[nodiscard]] virtual Result<std::unique_ptr<RunHandle>> start(RunSpec spec) = 0;
    // POST /api/stop: stops the run when `caller` owns it (or it has no owner). True if a run was stopped.
    virtual bool stop(std::string_view request_id, const Principal& caller) = 0;
    // Stops every run (shutdown) and waits up to `wait` for their threads.
    virtual void stop_all(std::chrono::milliseconds wait) noexcept = 0;
    // Number of active runs (status page).
    [[nodiscard]] virtual std::size_t active() const noexcept = 0;
};

// One SSE frame exactly as server.sse(): "data: " + json.dumps(event, ensure_ascii=False) + "\n\n"
// (separators ", " and ": ").
[[nodiscard]] std::string sse_frame(const Event& event);
// The comment frame publish.py sends while idle: ": ping\n\n".
[[nodiscard]] std::string_view sse_ping() noexcept;

// ---- added 2026-12-09 (additive): raw SSE for OpenAI-compatible streams (/v1 ... data: [DONE], named events)
// A StreamReply with `raw = true` writes ONLY the events made by these two helpers (the run's own "start", "done",
// "error", ... are not written; "done" still ends the stream). Back-pressure, disconnect detection and stop are those
// of every stream. Line safety: CR, LF and CRLF inside `data` / `text` start a new "data: " / ": " line of the same
// frame, so caller text can never end the frame or forge another event; an event name keeps only the characters
// up to the first CR or LF.
[[nodiscard]] Event sse_raw_event(std::string_view data, std::string_view event_name = {},
                                  std::string_view id = {});                                  // "data: <data>"
[[nodiscard]] Event sse_comment_event(std::string_view text);                                 // ": <text>"
// The frames those events become (also used by the stream writer): "event: <name>\n" (if any), one "data: " line
// per line of `data`, then "\n"; one ": " line per line of `text`, then "\n".
[[nodiscard]] std::string sse_raw_frame(std::string_view data, std::string_view event_name = {},
                                       std::string_view id = {});
[[nodiscard]] std::string sse_comment_frame(std::string_view text);

// ---- added 2026-12-09 (item 30, additive) ---------------------------------------------------------------------
// Event ids. `id` (sse_raw_event / sse_raw_frame) writes "id: <id>\n" first in the frame when not empty, as Python's
// runs stream ("id: {seq}\ndata: ...\n\n"). Like the event name it keeps only the characters before the first CR, LF
// or NUL (a browser ignores an id holding NUL), so caller text in an id can never end the frame or add a field.
//
// Resuming. last_event_id() is the request's Last-Event-ID when it is non-empty ASCII digits (Python's
// `hdr.isdigit()`; a value past int64 is held at the int64 maximum), otherwise nothing. resume_after() is the
// runs stream's start: Last-Event-ID when it is digits, else max(after, 0) from the ?after= query.
[[nodiscard]] std::optional<std::int64_t> last_event_id(const Context& ctx) noexcept;
[[nodiscard]] std::int64_t resume_after(const Context& ctx, std::int64_t after) noexcept;

// Verbatim bytes, for line-delimited JSON (NDJSON, the Ollama-shaped routes) or any other streamed format: a
// StreamReply with `raw = true` writes `bytes` exactly as given (no prefix, no frame end). The caller owns the
// framing. With StreamReply::content_type "application/x-ndjson..." every chunk must be one whole line: every build
// but Release (the default RelWithDebInfo included) checks ndjson_line_ok(chunk) (ends with exactly one LF, no
// other LF anywhere) and aborts with a message otherwise, so a caller cannot emit a split or merged line by
// accident. Release builds write the bytes unchecked.
[[nodiscard]] Event stream_bytes_event(std::string_view bytes);
[[nodiscard]] bool ndjson_line_ok(std::string_view chunk) noexcept;

}   // namespace astrala::app
