// Per-request context handed to every route handler. CONTRACT header (lead). Replaces FastAPI's Request, the ME
// context variable (me()/uid()) and the body / query parameter validation FastAPI does. WP-01 implements it on top
// of the http library. See cpp/docs/ARCHITECTURE.md §4.4 and §9.
//
// Assumption about the http library (not written yet when this contract was made): it provides
// astrala::http::Request (method, target, headers, body reader). It is only forward-declared here (raw()); replies
// are described by the app-level types below and WP-01 turns them into http responses.
#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "astrala/app/events.hpp"
#include "astrala/app/principal.hpp"
#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::http {
class Request;    // assumption: defined by the http foundation library
}   // namespace astrala::http

namespace astrala::app {

class Services;

// An error with an HTTP status and a FastAPI-shaped body {"detail": detail} (detail may be any JSON value), plus
// extra headers (e.g. Retry-After). What HTTPException(status, detail, headers) is in Python.
struct HttpError {
    int status = 500;
    Json detail;
    std::vector<std::pair<std::string, std::string>> headers;
};
// Converts a library Error to an HttpError with the mapping of ARCHITECTURE §9 (Error.status wins).
[[nodiscard]] HttpError to_http_error(const Error& error);
// Shorthand: HttpError{status, Json(message)}.
[[nodiscard]] HttpError http_error(int status, std::string message);

// What a handler returns: a JSON body (200, application/json, compact), a raw reply (HTML, bytes, a file with Range
// support, a download, a redirect, any status), or a streaming run (text/event-stream drained from the run's queue).
struct JsonReply {
    Json body;
    int status = 200;
    std::vector<std::pair<std::string, std::string>> headers;
};
struct StreamReply {
    std::unique_ptr<RunHandle> run;
    std::vector<std::pair<std::string, std::string>> headers;   // added to the SSE defaults
    bool idle_ping = false;                                     // publish.py: ": ping" while idle
    bool raw = false;   // added 2026-12-09: write only sse_raw_event / sse_comment_event events (events.hpp)
    // Added 2026-12-09 (item 30): the response Content-Type; empty = "text/event-stream; charset=utf-8" as before.
    // e.g. "application/x-ndjson" for line-delimited JSON written with stream_bytes_event (raw = true).
    std::string content_type = {};
};
struct FileBody {
    std::string path;                       // absolute; the handler has already checked it is allowed
    bool allow_range = true;                // 206 / Range as Starlette FileResponse
};
struct RawReply {
    int status = 200;
    std::string content_type;               // e.g. "text/html; charset=utf-8"; empty for redirects
    std::vector<std::pair<std::string, std::string>> headers;   // Location, Content-Disposition, ...
    std::variant<std::string, FileBody> body;                    // bytes, or a file streamed from disk
};
using Reply = std::variant<JsonReply, RawReply, StreamReply>;
using HandlerResult = std::expected<Reply, HttpError>;

// A file part of a multipart/form-data body (UploadFile).
struct UploadedFile {
    std::string field;
    std::string filename;          // as sent; never used as a path without sanitising
    std::string content_type;
    std::string temp_path;         // spooled to a private temp file; removed when the request ends
    std::uint64_t size = 0;
};

class Context {
public:
    Context() = default;
    Context(const Context&) = delete;
    Context& operator=(const Context&) = delete;
    virtual ~Context() = default;

    // ---- the request
    [[nodiscard]] virtual std::string_view method() const noexcept = 0;
    [[nodiscard]] virtual std::string_view path() const noexcept = 0;              // decoded, without query
    [[nodiscard]] virtual std::string_view raw_query() const noexcept = 0;
    [[nodiscard]] virtual std::optional<std::string_view> header(std::string_view name) const noexcept = 0;   // case-insensitive
    [[nodiscard]] virtual std::optional<std::string_view> cookie(std::string_view name) const noexcept = 0;
    [[nodiscard]] virtual std::string_view client_ip() const noexcept = 0;          // after trusted-proxy handling
    [[nodiscard]] virtual bool is_https() const noexcept = 0;
    [[nodiscard]] virtual std::string_view listener() const noexcept = 0;           // "main" | "lan"
    [[nodiscard]] virtual const http::Request& raw() const noexcept = 0;

    // ---- path and query parameters, validated like FastAPI: a value that does not parse yields the 422 body of
    // ARCHITECTURE §9 (int_parsing / float_parsing / bool_parsing / missing); an int that parses but exceeds int64
    // yields 400 "A number in the request is out of range.".
    [[nodiscard]] virtual std::string_view path_param(std::string_view name) const noexcept = 0;
    [[nodiscard]] virtual std::optional<std::string_view> query(std::string_view name) const noexcept = 0;
    [[nodiscard]] virtual std::expected<std::optional<std::int64_t>, HttpError> query_int(std::string_view name) const = 0;
    [[nodiscard]] virtual std::expected<std::optional<double>, HttpError> query_float(std::string_view name) const = 0;
    [[nodiscard]] virtual std::expected<std::optional<bool>, HttpError> query_bool(std::string_view name) const = 0;
    [[nodiscard]] virtual std::expected<std::int64_t, HttpError> path_int(std::string_view name) const = 0;

    // ---- body (read once; size already capped by the body-limit layer)
    // `body: dict` in FastAPI: the JSON object, or the 422 body (json_invalid / dict_type / missing).
    [[nodiscard]] virtual std::expected<Json, HttpError> json_object() = 0;
    // Any JSON value (`body: Any`).
    [[nodiscard]] virtual std::expected<Json, HttpError> json_any() = 0;
    // Raw bytes with an explicit cap (server._read_body(request, limit_mb)): 413 when larger.
    [[nodiscard]] virtual std::expected<std::string, HttpError> bytes(std::size_t limit) = 0;
    // multipart/form-data: text fields and spooled files; 422 `missing` with loc ["body", "<field>"] when a
    // required file field is absent (callers name required fields).
    struct Form {
        std::vector<std::pair<std::string, std::string>> fields;
        std::vector<UploadedFile> files;
    };
    [[nodiscard]] virtual std::expected<Form, HttpError> form(std::span<const std::string_view> required_files,
                                                              std::size_t limit) = 0;
    // Added 2026-12-09 (additive): streams the raw body into a private temp file (0600) without holding it in
    // memory; for routes registered with RouteOptions::streaming_body. The request's cap (min of the caller's cap and
    // the route's max_body) applies while reading: 413 "Request body too large."; a stalled or cut-off body gives
    // 408 / 400. `temp_path` (field and filename empty) is removed when the request ends unless the handler renames
    // it elsewhere first. Default (contexts other than the server's): 500.
    [[nodiscard]] virtual std::expected<UploadedFile, HttpError> body_to_file() {
        return std::unexpected(HttpError{500, Json("Internal Server Error"), {}});
    }

    // ---- who is asking (me() / uid() in Python)
    // Never null inside a route whose policy is not public; may be null on public routes.
    [[nodiscard]] virtual const Principal* principal() const noexcept = 0;
    // Same, for routes whose policy guarantees a principal (aborts in debug builds if absent).
    [[nodiscard]] virtual const Principal& me() const noexcept = 0;
    // svc.uid(): the account id in server mode; empty (= every account's data) in local mode.
    [[nodiscard]] virtual std::string_view uid() const noexcept = 0;

    // ---- response hints
    [[nodiscard]] virtual std::string_view csp_nonce() const noexcept = 0;          // for rendered pages
    virtual void set_frame_ancestors(std::string value) = 0;                        // widget pages
    virtual void add_response_header(std::string name, std::string value) = 0;

    [[nodiscard]] virtual Services& services() const noexcept = 0;
};

// A route handler. Runs on the connection thread; must not block for minutes (hand long work to Background or a run).
using Handler = std::function<HandlerResult(Context& ctx)>;

}   // namespace astrala::app
