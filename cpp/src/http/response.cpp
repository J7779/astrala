// Response building, header validation, SSE formatting. Python reference: server.py sse() / _stream(),
// astrala/api_responses.py and api_anthropic.py (event: lines), astrala/publish.py and features/engines.py, runs.py
// (": ping" / ": keep-alive" comments), Starlette's Response/StreamingResponse/RedirectResponse (content types with
// "; charset=utf-8" for text/*).
#include "astrala/http/response.hpp"

#include <array>
#include <format>

#include "astrala/http/parser.hpp"

namespace astrala::http {

namespace {

constexpr std::array<std::string_view, 8> kServerOwned{"content-length", "transfer-encoding", "connection", "date",
                                                       "upgrade",        "keep-alive",        "trailer",    "te"};

void append_lines(std::string& out, std::string_view prefix, std::string_view data) {
    // One "<prefix><line>\n" per line; CRLF, CR and LF all end a line (as the SSE spec reads them).
    for (;;) {
        const auto nl = data.find_first_of("\r\n");
        out += prefix;
        out += data.substr(0, nl);
        out += '\n';
        if (nl == std::string_view::npos) break;
        const std::size_t skip = data[nl] == '\r' && nl + 1 < data.size() && data[nl + 1] == '\n' ? 2 : 1;
        data.remove_prefix(nl + skip);
        if (data.empty()) {
            out += prefix;
            out += '\n';
            break;
        }
    }
}

std::string single_line(std::string_view s) {
    std::string out;
    for (char c : s) {
        if (c != '\r' && c != '\n') out.push_back(c);
    }
    return out;
}

}   // namespace

std::string sse_data(std::string_view data) {
    std::string out;
    out.reserve(data.size() + 8);
    append_lines(out, "data: ", data);
    out += '\n';
    return out;
}

std::string sse_event(std::string_view event, std::string_view data) {
    return std::format("event: {}\n{}", single_line(event), sse_data(data));
}

std::string sse_message(std::string_view id, std::string_view event, std::string_view data) {
    std::string out = std::format("id: {}\n", single_line(id));
    if (!event.empty()) out += std::format("event: {}\n", single_line(event));
    out += sse_data(data);
    return out;
}

std::string sse_comment(std::string_view text) {
    std::string out;
    append_lines(out, ": ", text);
    out += '\n';
    return out;
}

Response Response::text(std::string body, int status, std::string_view content_type) {
    Response r(status);
    r.header("Content-Type", content_type);
    r.body_ = std::move(body);
    return r;
}

Response Response::html(std::string body, int status) {
    return text(std::move(body), status, "text/html; charset=utf-8");
}

Response Response::json_text(std::string json, int status) { return text(std::move(json), status, "application/json"); }

Response Response::detail(int status, std::string_view message) {
    return json_text(std::format("{{\"detail\":{}}}", json_quote(message)), status);
}

Response Response::redirect(std::string_view location, int status) {
    Response r(status);
    r.header("Location", location);
    return r;
}

Response Response::stream(StreamProducer producer, std::string_view content_type, int status) {
    Response r(status);
    r.kind_ = Kind::stream;
    r.producer_ = std::move(producer);
    r.header("Content-Type", content_type);
    return r;
}

Response Response::sse(StreamProducer producer) {
    Response r = stream(std::move(producer), "text/event-stream; charset=utf-8");
    r.header("Cache-Control", "no-cache");
    r.header("X-Accel-Buffering", "no");
    r.no_compress_ = true;
    return r;
}

Response Response::upgrade(std::string_view protocol, UpgradeHandler handler) {
    Response r(101);
    r.kind_ = Kind::upgrade;
    r.upgrade_ = std::move(handler);
    if (!is_token(protocol.substr(0, protocol.find('/'))) || !is_field_value(protocol) || protocol.empty()) {
        r.problem_ = "invalid upgrade protocol";
    } else {
        r.headers_.add("Upgrade", std::string(protocol));
    }
    return r;
}

Response Response::file(FileBody body, std::string_view content_type, int status) {
    Response r(status);
    r.kind_ = Kind::file;
    r.file_ = std::move(body);
    if (!content_type.empty()) r.header("Content-Type", content_type);
    return r;
}

Status Response::try_header(std::string_view name, std::string_view value, bool append) {
    if (!is_token(name)) return fail("invalid", std::format("invalid header name"), 500);
    if (!is_field_value(value)) return fail("invalid", std::format("control character in header {}", name), 500);
    for (const auto owned : kServerOwned) {
        if (iequals(name, owned)) return fail("invalid", std::format("header {} is set by the server", name), 500);
    }
    if (append) {
        headers_.add(std::string(name), std::string(value));
    } else {
        headers_.set(std::string(name), std::string(value));
    }
    return {};
}

Response& Response::header(std::string_view name, std::string_view value) {
    if (auto st = try_header(name, value, false); !st && problem_.empty()) problem_ = st.error().message;
    return *this;
}

Response& Response::add_header(std::string_view name, std::string_view value) {
    if (auto st = try_header(name, value, true); !st && problem_.empty()) problem_ = st.error().message;
    return *this;
}

Response& Response::set_cookie(const SetCookie& c) {
    auto v = format_set_cookie(c);
    if (!v) {
        if (problem_.empty()) problem_ = v.error().message;
        return *this;
    }
    return add_header("Set-Cookie", *v);
}

Response& Response::set_body(std::string body) {
    kind_ = Kind::buffer;
    body_ = std::move(body);
    return *this;
}

std::string_view reason_phrase(int status) noexcept {
    switch (status) {
        case 100: return "Continue";
        case 101: return "Switching Protocols";
        case 200: return "OK";
        case 201: return "Created";
        case 202: return "Accepted";
        case 204: return "No Content";
        case 206: return "Partial Content";
        case 301: return "Moved Permanently";
        case 302: return "Found";
        case 303: return "See Other";
        case 304: return "Not Modified";
        case 307: return "Temporary Redirect";
        case 308: return "Permanent Redirect";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 402: return "Payment Required";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 406: return "Not Acceptable";
        case 408: return "Request Timeout";
        case 409: return "Conflict";
        case 410: return "Gone";
        case 411: return "Length Required";
        case 412: return "Precondition Failed";
        case 413: return "Content Too Large";
        case 414: return "URI Too Long";
        case 415: return "Unsupported Media Type";
        case 416: return "Range Not Satisfiable";
        case 417: return "Expectation Failed";
        case 422: return "Unprocessable Content";
        case 423: return "Locked";
        case 425: return "Too Early";
        case 426: return "Upgrade Required";
        case 428: return "Precondition Required";
        case 429: return "Too Many Requests";
        case 431: return "Request Header Fields Too Large";
        case 500: return "Internal Server Error";
        case 501: return "Not Implemented";
        case 502: return "Bad Gateway";
        case 503: return "Service Unavailable";
        case 504: return "Gateway Timeout";
        case 505: return "HTTP Version Not Supported";
        case 507: return "Insufficient Storage";
        default: return "Unknown";
    }
}

}   // namespace astrala::http
