// Python matched: FastAPI request handling as server.py relies on it (body: dict -> 422 json_invalid / dict_type /
// missing, typed query parameters -> int_parsing / float_parsing / bool_parsing, OverflowError -> 400
// "A number in the request is out of range."), server._read_body, server._download, server.me()/uid(),
// Starlette's ServerErrorMiddleware (500 "Internal Server Error" text/plain).
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <cmath>
#include <format>

#include "astrala/app/errors.hpp"
#include "astrala/app/limits.hpp"
#include "astrala/base/fs.hpp"
#include "astrala/base/text.hpp"
#include "astrala/http/static_files.hpp"
#include "internal.hpp"

namespace astrala::app {

// ---------------------------------------------------------------- errors.hpp

std::string response_json(const Json& value) {
    return python_json_dumps(value, PythonDumpOptions{.ensure_ascii = false, .separators = std::pair{",", ":"}});
}

HttpError to_http_error(const Error& error) {
    int status = error.status;
    if (status < 400 || status > 599) {
        const auto& c = error.code;
        status = c == "not_found" ? 404
               : (c == "invalid" || c == "parse" || c == "bad_request") ? 400
               : c == "unauthorized" ? 401
               : c == "forbidden" ? 403
               : c == "conflict" ? 409
               : c == "too_large" ? 413
               : (c == "limit" || c == "rate") ? 429
               : c == "unavailable" ? 503
               : c == "timeout" ? 504 : 500;
    }
    return HttpError{status, Json(error.message), {}};
}

HttpError http_error(int status, std::string message) { return HttpError{status, Json(std::move(message)), {}}; }

HttpError validation_error(std::string_view type, Json loc, std::string_view msg, Json input, Json ctx) {
    Json item = Json::object({{"type", type}, {"loc", std::move(loc)}, {"msg", msg}, {"input", std::move(input)}});
    if (!ctx.is_null()) item.set("ctx", std::move(ctx));
    Json list = Json::array();
    list.push_back(std::move(item));
    return HttpError{422, std::move(list), {}};
}

HttpError missing_error(Json loc) { return validation_error("missing", std::move(loc), "Field required", Json()); }

HttpError number_out_of_range() { return http_error(400, "A number in the request is out of range."); }

std::string safe_download_name(std::string_view filename) {
    std::string out;
    bool in_run = false;
    for (char c : filename) {
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
        if (ok) {
            out += c;
            in_run = false;
        } else if (!in_run) {
            out += '-';
            in_run = true;
        }
    }
    const auto t = text::trim_chars(out, "-");
    return t.empty() ? std::string("export") : std::string(t);
}

RawReply download_reply(std::string content, std::string media_type, std::string_view filename) {
    RawReply r;
    r.content_type = std::move(media_type);
    r.headers.emplace_back("Content-Disposition", std::format("attachment; filename=\"{}\"", safe_download_name(filename)));
    r.body = std::move(content);
    return r;
}

// ---------------------------------------------------------------- replies

http::Response json_response(const Json& body, int status) {
    auto r = http::Response::json_text(response_json(body), status);
    return r;
}

void apply_reply_headers(http::Response& response, std::span<const std::pair<std::string, std::string>> headers) {
    // The first occurrence of a name replaces what the response already has (e.g. the default Content-Type or
    // Cache-Control); further occurrences in the same list are added, as Starlette's raw header list (several
    // Set-Cookie, Link, Vary, WWW-Authenticate, ...).
    std::vector<std::string> seen;
    for (const auto& [k, v] : headers) {
        std::string lower = text::to_lower_ascii(k);
        if (std::ranges::find(seen, lower) != seen.end()) {
            response.add_header(k, v);
        } else {
            response.header(k, v);
            seen.push_back(std::move(lower));
        }
    }
}

http::Response http_error_response(const HttpError& error) {
    http::Response r = [&] {
        if (error.status == 413 && error.detail.is_string() && error.detail.str() == kBodyTooLargeMessage) {
            auto resp = http::Response::json_text(std::string(kBodyTooLargeJson), 413);
            resp.header("Cache-Control", "no-store").close_connection();
            return resp;
        }
        return json_response(Json::object({{"detail", error.detail}}), error.status);
    }();
    for (const auto& [k, v] : error.headers) r.add_header(k, v);
    return r;
}

namespace {

http::Response from_raw(RawReply raw, const http::Request& request) {
    if (auto* file = std::get_if<FileBody>(&raw.body)) {
        auto served = [&]() -> Result<http::Response> {
            if (file->allow_range) return http::serve_file(request, file->path, raw.content_type);
            // No Range: serve the whole file even if the client asked for a part.
            auto req = http::Request::synthetic(request.method(), request.raw_target(), {}, {});
            if (!req) return http::serve_file(request, file->path, raw.content_type);
            return http::serve_file(*req, file->path, raw.content_type);
        }();
        if (!served) return http_error_response(to_http_error(served.error()));
        served->set_status(raw.status == 200 ? served->status() : raw.status);
        for (const auto& [k, v] : raw.headers) served->header(k, v);
        return std::move(*served);
    }
    std::string body = std::move(std::get<std::string>(raw.body));
    http::Response r = http::Response::text(std::move(body), raw.status, raw.content_type.empty() ? std::string_view("text/plain; charset=utf-8") : std::string_view(raw.content_type));
    if (raw.content_type.empty()) r.remove_header("Content-Type");
    apply_reply_headers(r, raw.headers);
    return r;
}

http::Response from_stream(StreamReply stream) {
    std::shared_ptr<RunHandle> run = std::move(stream.run);
    const bool idle_ping = stream.idle_ping;
    const bool raw = stream.raw;
    // Item 30: NDJSON streams are checked line by line in debug builds (events.hpp ndjson_line_ok).
    const bool ndjson = stream.content_type.starts_with("application/x-ndjson");
    http::StreamProducer producer = [run, idle_ping, raw, ndjson](http::StreamWriter& w) -> Status {
        auto last_write = std::chrono::steady_clock::now();
        std::stop_source never;
        while (true) {
            if (w.stop_requested()) {
                run->request_stop();
            }
            auto ev = run->events().pop(std::chrono::milliseconds(200), never.get_token());
            if (!ev) {
                if (!w.client_connected()) {
                    run->request_stop();
                    return fail("closed", "client gone");
                }
                // An SSE comment is not valid NDJSON, so an NDJSON stream never pings.
                if (idle_ping && !ndjson && std::chrono::steady_clock::now() - last_write >= kSseIdlePing) {
                    if (auto st = w.write(sse_ping()); !st) {
                        run->request_stop();
                        return st;
                    }
                    last_write = std::chrono::steady_clock::now();
                }
                continue;
            }
            const bool done = (*ev)["type"].str() == "done";
            std::string frame;
            if (raw) {
                auto f = raw_stream_frame(*ev);
                if (!f) {
                    if (done) return {};
                    continue;   // the run's own events are not part of a raw stream
                }
                frame = std::move(*f);
#if ASTRALA_STREAM_CHECKS
                if (ndjson && !ndjson_line_ok(frame)) {   // a programming error in the route: stop here, loudly
                    std::fputs("astrala: an NDJSON chunk must be exactly one line ending in one LF (stream_bytes_event)\n",
                               stderr);
                    std::abort();
                }
#endif
            } else {
                frame = sse_frame(*ev);
            }
            if (auto st = w.write(frame); !st) {
                run->request_stop();
                return st;
            }
            last_write = std::chrono::steady_clock::now();
            if (done) return {};
        }
    };
    // Empty content type: the SSE default, exactly as before. Otherwise the same stream (back-pressure, disconnect,
    // stop) under the route's type, never compressed, with the same no-cache / no-buffering headers.
    auto r = stream.content_type.empty() ? http::Response::sse(std::move(producer))
                                         : http::Response::stream(std::move(producer), stream.content_type);
    if (!stream.content_type.empty()) r.no_compression();
    r.header("Cache-Control", "no-cache");
    r.header("X-Accel-Buffering", "no");
    apply_reply_headers(r, stream.headers);
    return r;
}

}   // namespace

http::Response to_http_response(HandlerResult result, ContextImpl* ctx, bool stream_allowed) {
    http::Response out = [&]() -> http::Response {
        if (!result) return http_error_response(result.error());
        Reply& reply = *result;
        if (auto* j = std::get_if<JsonReply>(&reply)) {
            auto r = json_response(j->body, j->status);
            apply_reply_headers(r, j->headers);
            return r;
        }
        if (auto* raw = std::get_if<RawReply>(&reply)) return from_raw(std::move(*raw), ctx->raw());
        auto& s = std::get<StreamReply>(reply);
        if (!stream_allowed || !s.run) return http_error_response(http_error(500, "Internal Server Error"));
        return from_stream(std::move(s));
    }();
    if (ctx != nullptr) {
        for (const auto& [k, v] : ctx->extra_headers()) out.add_header(k, v);
    }
    return out;
}

// ---------------------------------------------------------------- ContextImpl

ContextImpl::ContextImpl(http::Request& request, Services& services)
    : request_(&request), services_(services),
      client_ip_(security::client_ip(request, services.config())),
      is_https_(security::is_https(request, services.config())) {}

ContextImpl::~ContextImpl() = default;

std::string_view ContextImpl::method() const noexcept { return request_->method(); }
std::string_view ContextImpl::path() const noexcept { return request_->path(); }
std::string_view ContextImpl::raw_query() const noexcept { return request_->raw_query(); }
std::optional<std::string_view> ContextImpl::header(std::string_view name) const noexcept { return request_->header(name); }
std::optional<std::string_view> ContextImpl::cookie(std::string_view name) const noexcept { return request_->cookie(name); }
std::string_view ContextImpl::listener() const noexcept { return request_->listener_tag(); }
std::string_view ContextImpl::path_param(std::string_view name) const noexcept { return request_->path_param(name); }
std::optional<std::string_view> ContextImpl::query(std::string_view name) const noexcept { return request_->query_param(name); }

namespace {

// Python int(): optional surrounding whitespace, a sign, digits with single underscores between them.
enum class IntParse { ok, invalid, overflow };
IntParse parse_py_int(std::string_view raw, std::int64_t& out) {
    std::string_view s = text::trim(raw);
    bool neg = false;
    if (!s.empty() && (s.front() == '+' || s.front() == '-')) {
        neg = s.front() == '-';
        s.remove_prefix(1);
    }
    if (s.empty() || s.front() == '_' || s.back() == '_') return IntParse::invalid;
    std::uint64_t v = 0;
    bool overflow = false;
    char prev = 0;
    for (char c : s) {
        if (c == '_') {
            if (prev == '_') return IntParse::invalid;
            prev = c;
            continue;
        }
        if (c < '0' || c > '9') return IntParse::invalid;
        prev = c;
        if (overflow) continue;
        std::uint64_t next = 0;
        if (__builtin_mul_overflow(v, 10ULL, &next) || __builtin_add_overflow(next, static_cast<std::uint64_t>(c - '0'), &next)) {
            overflow = true;
            continue;
        }
        v = next;
    }
    const std::uint64_t limit = neg ? 9223372036854775808ULL : 9223372036854775807ULL;
    if (overflow || v > limit) return IntParse::overflow;
    out = neg ? (v == limit ? INT64_MIN : -static_cast<std::int64_t>(v)) : static_cast<std::int64_t>(v);
    return IntParse::ok;
}

HttpError int_error(std::string_view where, std::string_view name, std::string_view raw) {
    Json loc = Json::array();
    loc.push_back(where);
    loc.push_back(name);
    return validation_error("int_parsing", std::move(loc),
                            "Input should be a valid integer, unable to parse string as an integer", Json(raw));
}

}   // namespace

std::expected<std::optional<std::int64_t>, HttpError> ContextImpl::query_int(std::string_view name) const {
    const auto raw = query(name);
    if (!raw) return std::optional<std::int64_t>();
    std::int64_t v = 0;
    switch (parse_py_int(*raw, v)) {
        case IntParse::ok: return std::optional<std::int64_t>(v);
        case IntParse::overflow: return std::unexpected(number_out_of_range());
        case IntParse::invalid: break;
    }
    return std::unexpected(int_error("query", name, *raw));
}

std::expected<std::int64_t, HttpError> ContextImpl::path_int(std::string_view name) const {
    const auto raw = path_param(name);
    std::int64_t v = 0;
    switch (parse_py_int(raw, v)) {
        case IntParse::ok: return v;
        case IntParse::overflow: return std::unexpected(number_out_of_range());
        case IntParse::invalid: break;
    }
    return std::unexpected(int_error("path", name, raw));
}

std::expected<std::optional<double>, HttpError> ContextImpl::query_float(std::string_view name) const {
    const auto raw = query(name);
    if (!raw) return std::optional<double>();
    std::string t(text::trim(*raw));
    std::erase(t, '_');
    if (auto d = text::parse_double(t); d && !std::isnan(*d)) return std::optional<double>(*d);
    Json loc = Json::array();
    loc.push_back("query");
    loc.push_back(name);
    return std::unexpected(validation_error("float_parsing", std::move(loc),
                                            "Input should be a valid number, unable to parse string as a number", Json(*raw)));
}

std::expected<std::optional<bool>, HttpError> ContextImpl::query_bool(std::string_view name) const {
    const auto raw = query(name);
    if (!raw) return std::optional<bool>();
    const std::string v = text::to_lower_ascii(text::trim(*raw));
    for (const char* t : {"1", "on", "t", "true", "y", "yes"}) {
        if (v == t) return std::optional<bool>(true);
    }
    for (const char* f : {"0", "off", "f", "false", "n", "no"}) {
        if (v == f) return std::optional<bool>(false);
    }
    Json loc = Json::array();
    loc.push_back("query");
    loc.push_back(name);
    return std::unexpected(validation_error("bool_parsing", std::move(loc), "Input should be a valid boolean, unable to interpret input", Json(*raw)));
}

std::expected<std::optional<std::string_view>, HttpError> ContextImpl::body_text() {
    auto body = request_->body();
    if (!body) {
        const HttpError e = to_http_error(body.error());
        if (e.status == 413) return std::unexpected(too_large());
        return std::unexpected(e);
    }
    if (body->empty()) return std::optional<std::string_view>();
    return std::optional<std::string_view>(*body);
}

std::expected<Json, HttpError> ContextImpl::json_any() {
    auto text = body_text();
    if (!text) return std::unexpected(text.error());
    if (!*text) {
        Json loc = Json::array();
        loc.push_back("body");
        return std::unexpected(missing_error(std::move(loc)));
    }
    auto parsed = Json::parse(**text);
    if (!parsed) {
        // "invalid JSON at byte N: reason" -> loc ["body", N as a character offset], ctx.error = reason.
        const std::string& m = parsed.error().message;
        std::size_t byte = 0;
        std::string reason = m;
        if (const auto at = m.find("at byte "); at != std::string::npos) {
            const auto colon = m.find(':', at);
            byte = text::parse_int<std::size_t>(m.substr(at + 8, colon - (at + 8))).value_or(0);
            if (colon != std::string::npos) reason = std::string(text::trim(m.substr(colon + 1)));
        }
        byte = std::min(byte, (*text)->size());
        const auto chars = static_cast<std::int64_t>(text::utf8_length(text::truncate_utf8(**text, byte)));
        Json loc = Json::array();
        loc.push_back("body");
        loc.push_back(chars);
        return std::unexpected(validation_error("json_invalid", std::move(loc), "JSON decode error", Json::object(),
                                                Json::object({{"error", reason}})));
    }
    return std::move(*parsed);
}

std::expected<Json, HttpError> ContextImpl::json_object() {
    auto v = json_any();
    if (!v) return v;
    if (!v->is_object()) {
        Json loc = Json::array();
        loc.push_back("body");
        return std::unexpected(validation_error("dict_type", std::move(loc), "Input should be a valid dictionary", std::move(*v)));
    }
    return v;
}

std::expected<std::string, HttpError> ContextImpl::bytes(std::size_t limit) {
    if (const auto cl = request_->content_length(); cl && *cl > limit) return std::unexpected(http_error(413, std::string(kBodyTooLargeMessage)));
    request_->set_body_limit(std::min<std::uint64_t>(request_->body_limit(), limit));
    auto text = body_text();
    if (!text) return std::unexpected(text.error());
    return *text ? std::string(**text) : std::string();
}

std::expected<Context::Form, HttpError> ContextImpl::form(std::span<const std::string_view> required_files, std::size_t limit) {
    request_->set_body_limit(std::min<std::uint64_t>(request_->body_limit(), limit));
    const std::string tmp = services_.paths().runtime + "/uploads-tmp";
    (void)fs::create_directories(tmp, 0700);
    http::FormOptions options;
    options.temp_dir = tmp;
    auto parsed = http::read_form(*request_, options);
    if (!parsed) {
        const HttpError e = to_http_error(parsed.error());
        if (e.status == 413) return std::unexpected(too_large());
        return std::unexpected(e);
    }
    form_ = std::move(*parsed);
    Form out;
    for (const auto& [k, v] : form_->fields) out.fields.emplace_back(k, v);
    for (const auto& f : form_->files) {
        UploadedFile u;
        u.field = f.field;
        u.filename = f.filename;
        u.content_type = f.content_type;
        u.size = f.size;
        u.temp_path = f.file.path().string();
        out.files.push_back(std::move(u));
    }
    for (auto name : required_files) {
        const bool present = std::ranges::any_of(out.files, [&](const UploadedFile& f) { return f.field == name; });
        if (!present) {
            Json loc = Json::array();
            loc.push_back("body");
            loc.push_back(name);
            return std::unexpected(missing_error(std::move(loc)));
        }
    }
    return out;
}

HttpError ContextImpl::too_large() const {
    return too_large_text.empty() ? http_error(413, std::string(kBodyTooLargeMessage)) : http_error(413, too_large_text);
}

std::expected<UploadedFile, HttpError> ContextImpl::body_to_file() {
    if (saved_body_) return std::unexpected(http_error(500, "Internal Server Error"));   // the body was read already
    const std::string tmp = services_.paths().runtime + "/uploads-tmp";
    (void)fs::create_directories(tmp, 0700);
    auto saved = http::save_body_to_temp(*request_, tmp);
    if (!saved) {
        const HttpError e = to_http_error(saved.error());
        if (e.status == 413) return std::unexpected(too_large());
        return std::unexpected(e);
    }
    saved_body_ = std::move(*saved);
    UploadedFile out;
    out.temp_path = saved_body_->file.path().string();
    out.size = saved_body_->size;
    return out;
}

const Principal& ContextImpl::me() const noexcept {
    if (principal_) return *principal_;
    // Never reached inside a non-public route (the pipeline guarantees a principal). Elsewhere: nobody, a role no
    // check accepts (never the local owner).
    static const Principal nobody = [] {
        Principal p;
        p.role = Role::public_;
        return p;
    }();
    return nobody;
}

std::string_view ContextImpl::uid() const noexcept {
    if (!services_.config().is_server()) return {};
    return principal_ ? std::string_view(principal_->id) : std::string_view();
}

std::string_view ContextImpl::csp_nonce() const noexcept {
    if (nonce_.empty()) nonce_ = security::new_nonce();
    return nonce_;
}

void ContextImpl::add_response_header(std::string name, std::string value) { extra_headers_.emplace_back(std::move(name), std::move(value)); }

}   // namespace astrala::app
