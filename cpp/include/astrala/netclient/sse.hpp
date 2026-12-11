// Line and Server-Sent-Events parsing for streamed responses (chat completions from llama-server / Ollama / custom
// OpenAI-compatible endpoints, MCP over HTTP). Feed chunks as they arrive; chunk boundaries can fall anywhere,
// including between '\r' and '\n'.
#pragma once

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

#include "astrala/base/result.hpp"

namespace astrala::netclient {

inline constexpr std::size_t kMaxLineBytes = 4 * 1024 * 1024;    // one line (an SSE data line can carry a big JSON)
inline constexpr std::size_t kMaxEventBytes = 16 * 1024 * 1024;  // one SSE event (all its data lines)

// Splits a byte stream into lines at "\n", "\r\n" and "\r" (the terminator is not part of the line). Lines longer
// than the limit are an error "limit".
class LineSplitter {
public:
    explicit LineSplitter(std::size_t max_line = kMaxLineBytes) : max_line_(max_line) {}
    // Calls on_line for every complete line in the stream so far; stops early (returning false) when on_line does.
    [[nodiscard]] Result<bool> feed(std::string_view chunk, const std::function<bool(std::string_view)>& on_line);
    // End of stream: a last line without a terminator is delivered (like httpx's aiter_lines).
    [[nodiscard]] Result<bool> finish(const std::function<bool(std::string_view)>& on_line);

private:
    std::string partial_;
    bool after_cr_ = false;   // the previous chunk ended in '\r': a leading '\n' belongs to it
    std::size_t max_line_;
};

struct SseEvent {
    std::string event = "message";
    std::string data;    // data lines joined with '\n'
    std::string id;      // last event id seen so far in the stream
    std::optional<long> retry;
};

// WHATWG "event stream" interpretation: fields data/event/id/retry, ':' comments ignored, a leading BOM dropped,
// one optional space after the colon removed, an event dispatched at a blank line when it has data; an
// unterminated event at the end of the stream is discarded.
class SseParser {
public:
    // Dispatches complete events; stops early (returning false) when on_event does. Errors: "limit".
    [[nodiscard]] Result<bool> feed(std::string_view chunk, const std::function<bool(const SseEvent&)>& on_event);
    [[nodiscard]] Result<bool> finish(const std::function<bool(const SseEvent&)>& on_event);

private:
    Result<bool> line(std::string_view l, const std::function<bool(const SseEvent&)>& on_event);
    LineSplitter lines_;
    SseEvent current_;
    bool has_data_ = false;
    bool bom_checked_ = false;
    std::string last_id_;
};

// How astrala/providers/openai_compat.py reads a stream: every line that starts with "data:" is one payload
// (line[5:].strip()); other lines (comments, "event:", blank) are skipped; "[DONE]" ends the stream.
class SseDataLines {
public:
    // Calls on_data per payload (not for "[DONE]"); returns false once the stream is done or on_data said stop.
    [[nodiscard]] Result<bool> feed(std::string_view chunk, const std::function<bool(std::string_view)>& on_data);
    [[nodiscard]] Result<bool> finish(const std::function<bool(std::string_view)>& on_data);
    [[nodiscard]] bool done() const noexcept { return done_; }

private:
    Result<bool> line(std::string_view l, const std::function<bool(std::string_view)>& on_data);
    LineSplitter lines_;
    bool done_ = false;
};

}   // namespace astrala::netclient
