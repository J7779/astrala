// Responses: buffered bodies, files (Range / conditional, see static_files.hpp), streams with backpressure,
// Server-Sent Events, and connection upgrades.
#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

#include "astrala/base/result.hpp"
#include "astrala/base/stream.hpp"
#include "astrala/http/cookies.hpp"
#include "astrala/http/fd.hpp"
#include "astrala/http/headers.hpp"

namespace astrala::http {

// The sink a streaming handler pushes to. write() blocks until the client accepted the bytes (backpressure, bounded
// by the server's write timeout) and fails with code "closed" once the client is gone or the server stops hard.
class StreamWriter {
public:
    StreamWriter() = default;
    StreamWriter(const StreamWriter&) = delete;
    StreamWriter& operator=(const StreamWriter&) = delete;
    virtual ~StreamWriter() = default;
    // Sends one piece (one chunk with chunked encoding); empty pieces are ignored.
    [[nodiscard]] virtual Status write(std::string_view data) = 0;
    // Non-blocking: false once the client closed or reset the connection.
    [[nodiscard]] virtual bool client_connected() = 0;
    // True once the server began shutting down; a long stream should finish soon.
    [[nodiscard]] virtual bool stop_requested() const noexcept = 0;
    // Sleeps up to `d`, returning early; true while the client is connected and the server not stopping.
    [[nodiscard]] virtual bool wait(std::chrono::milliseconds d) = 0;
};

using StreamProducer = std::function<Status(StreamWriter&)>;
using UpgradeHandler = std::function<void(ByteStream&)>;

// ---- Server-Sent Events, byte-for-byte as server.py / astrala/*.py yield them
// "data: <line>\n" per line of `data`, then "\n" (Python's sse(): f"data: {json}\n\n").
[[nodiscard]] std::string sse_data(std::string_view data);
// "event: <name>\n" + sse_data(data) (api_responses.py / api_anthropic.py).
[[nodiscard]] std::string sse_event(std::string_view event, std::string_view data);
// "id: <id>\n" + optional event + data.
[[nodiscard]] std::string sse_message(std::string_view id, std::string_view event, std::string_view data);
// ": <text>\n\n" (": ping\n\n", ": keep-alive\n\n").
[[nodiscard]] std::string sse_comment(std::string_view text);

// Convenience wrapper over a StreamWriter.
class Sse {
public:
    explicit Sse(StreamWriter& w) noexcept : w_(w) {}
    [[nodiscard]] Status data(std::string_view d) { return w_.write(sse_data(d)); }
    [[nodiscard]] Status event(std::string_view e, std::string_view d) { return w_.write(sse_event(e, d)); }
    [[nodiscard]] Status comment(std::string_view c) { return w_.write(sse_comment(c)); }
    [[nodiscard]] StreamWriter& writer() noexcept { return w_; }

private:
    StreamWriter& w_;
};

// An open file to send (whole or one range).
struct FileBody {
    Fd fd;
    std::uint64_t offset = 0;
    std::uint64_t length = 0;
};

class Response {
public:
    enum class Kind { buffer, file, stream, upgrade };

    Response() = default;
    explicit Response(int status) : status_(status) {}
    Response(Response&&) noexcept = default;
    Response& operator=(Response&&) noexcept = default;
    Response(const Response&) = delete;
    Response& operator=(const Response&) = delete;
    ~Response() = default;

    // Body with a Content-Type.
    [[nodiscard]] static Response text(std::string body, int status = 200,
                                       std::string_view content_type = "text/plain; charset=utf-8");
    [[nodiscard]] static Response html(std::string body, int status = 200);
    // `json` is already-serialised JSON text (application/json); see json_helpers.hpp for Json values.
    [[nodiscard]] static Response json_text(std::string json, int status = 200);
    // {"detail": message} as FastAPI's HTTPException.
    [[nodiscard]] static Response detail(int status, std::string_view message);
    // Location redirect (Starlette's RedirectResponse default: 307). Refuses (poisons) a Location with controls.
    [[nodiscard]] static Response redirect(std::string_view location, int status = 307);
    // A streamed body: `producer` runs on the connection thread after the headers are sent.
    [[nodiscard]] static Response stream(StreamProducer producer, std::string_view content_type,
                                         int status = 200);
    // text/event-stream; charset=utf-8, Cache-Control: no-cache, X-Accel-Buffering: no (server.py _stream()).
    [[nodiscard]] static Response sse(StreamProducer producer);
    // 101 Switching Protocols with "Upgrade: <protocol>"; `handler` then owns the connection until it returns.
    [[nodiscard]] static Response upgrade(std::string_view protocol, UpgradeHandler handler);
    // A file (see static_files.hpp serve_file for Range and conditional handling).
    [[nodiscard]] static Response file(FileBody body, std::string_view content_type, int status = 200);

    [[nodiscard]] int status() const noexcept { return status_; }
    Response& set_status(int status) noexcept {
        status_ = status;
        return *this;
    }
    [[nodiscard]] Kind kind() const noexcept { return kind_; }

    // Sets (replaces) a header. A name that is not a token, a value with CR/LF/NUL/controls, or a framing header the
    // server owns (Content-Length, Transfer-Encoding, Connection, Date, Upgrade, Keep-Alive, Trailer, TE) poisons the
    // response: the server then sends a 500 instead.
    Response& header(std::string_view name, std::string_view value);
    // Appends a header (same validation).
    Response& add_header(std::string_view name, std::string_view value);
    // Same as header() but reports the problem instead of poisoning.
    [[nodiscard]] Status try_header(std::string_view name, std::string_view value, bool append = false);
    Response& remove_header(std::string_view name) noexcept {
        headers_.remove(name);
        return *this;
    }
    // Appends a Set-Cookie (format_set_cookie rules; invalid poisons).
    Response& set_cookie(const SetCookie& c);
    [[nodiscard]] const Headers& headers() const noexcept { return headers_; }

    // Buffered body.
    Response& set_body(std::string body);
    [[nodiscard]] const std::string& body() const noexcept { return body_; }
    [[nodiscard]] FileBody* file_body() noexcept { return kind_ == Kind::file ? &file_ : nullptr; }
    // The stream producer (middleware may wrap it to observe or transform a stream).
    [[nodiscard]] StreamProducer& producer() noexcept { return producer_; }
    [[nodiscard]] UpgradeHandler& upgrade_handler() noexcept { return upgrade_; }

    // Ask the server to close the connection after this response.
    Response& close_connection() noexcept {
        close_ = true;
        return *this;
    }
    [[nodiscard]] bool closes_connection() const noexcept { return close_; }
    // Exclude from gzip compression.
    Response& no_compression() noexcept {
        no_compress_ = true;
        return *this;
    }
    [[nodiscard]] bool compression_allowed() const noexcept { return !no_compress_; }

    // False if a header was refused; why() says which.
    [[nodiscard]] bool valid() const noexcept { return problem_.empty(); }
    [[nodiscard]] std::string_view why() const noexcept { return problem_; }

private:
    int status_ = 200;
    Kind kind_ = Kind::buffer;
    Headers headers_;
    std::string body_;
    FileBody file_;
    StreamProducer producer_;
    UpgradeHandler upgrade_;
    bool close_ = false;
    bool no_compress_ = false;
    std::string problem_;
};

// Standard reason phrase ("Not Found"); "Unknown" for unlisted codes.
[[nodiscard]] std::string_view reason_phrase(int status) noexcept;

}   // namespace astrala::http
