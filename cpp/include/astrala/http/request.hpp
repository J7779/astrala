// One HTTP request as a handler sees it. Owned by the connection thread for the duration of one exchange; not
// shared between threads.
#pragma once

#include <any>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/result.hpp"
#include "astrala/http/cookies.hpp"
#include "astrala/http/headers.hpp"
#include "astrala/http/parser.hpp"

namespace astrala::http {

struct RouteInfo;

// Where a request body comes from (the connection, or a string for synthetic requests).
class BodySource {
public:
    BodySource() = default;
    BodySource(const BodySource&) = delete;
    BodySource& operator=(const BodySource&) = delete;
    virtual ~BodySource() = default;
    // Reads decoded body bytes; 0 = end of body. Fails with status 413 once more than `limit` bytes would be read
    // (or Content-Length exceeds it), "timeout" (408) when the client stalls, 400 on bad chunked framing.
    [[nodiscard]] virtual Result<std::size_t> read_body(std::span<char> into, std::uint64_t limit) = 0;
    // True when the whole body has been read.
    [[nodiscard]] virtual bool finished() const noexcept = 0;
    // Since 2026-12-09: minimum average rate after `grace` (0 = off); a source that cannot enforce it ignores it.
    virtual void set_min_rate(std::uint64_t bytes_per_second, std::chrono::milliseconds grace) noexcept {
        (void)bytes_per_second;
        (void)grace;
    }
};

class Request {
public:
    // Built by the server from a parsed head; `path` is the normal form (see parser.hpp).
    Request(RequestHead head, std::string path, Params query, std::string remote_address, std::uint16_t remote_port,
            std::uint64_t body_limit);
    Request(Request&&) noexcept = default;
    Request& operator=(Request&&) noexcept = default;
    Request(const Request&) = delete;
    Request& operator=(const Request&) = delete;
    ~Request() = default;

    // A request built from parts without a connection (tests, internal sub-requests). Parses `target` and validates
    // like the server does; HTTP/1.1, keep-alive; `body` is served by read_body/body().
    [[nodiscard]] static Result<Request> synthetic(std::string_view method, std::string_view target,
                                                   Headers headers = {}, std::string body = {});

    [[nodiscard]] std::string_view method() const noexcept { return head_.method; }
    // Normalised, percent-decoded path (the form the router matched).
    [[nodiscard]] std::string_view path() const noexcept { return path_; }
    // True if the raw path had an encoded separator (%2F, %5C) or a literal backslash in a segment (see
    // normalize_path_flagged). Such a request never matches a route (the router's not-found path answers, after
    // middleware) and StaticFiles refuses it.
    [[nodiscard]] bool path_has_encoded_separator() const noexcept { return encoded_separator_; }
    void set_encoded_separator(bool on) noexcept { encoded_separator_ = on; }
    [[nodiscard]] std::string_view raw_target() const noexcept { return head_.target; }
    [[nodiscard]] std::string_view raw_path() const noexcept { return head_.raw_path; }
    [[nodiscard]] std::string_view raw_query() const noexcept { return head_.raw_query; }
    [[nodiscard]] int http_minor() const noexcept { return head_.minor_version; }
    [[nodiscard]] const Headers& headers() const noexcept { return head_.headers; }
    // First value of a header (case-insensitive name).
    [[nodiscard]] std::optional<std::string_view> header(std::string_view name) const noexcept {
        return head_.headers.get(name);
    }
    [[nodiscard]] const Params& query() const noexcept { return query_; }
    // Last value of a query parameter, as Starlette's request.query_params[name].
    [[nodiscard]] std::optional<std::string_view> query_param(std::string_view name) const noexcept;
    // Every value of a query parameter in order.
    [[nodiscard]] std::vector<std::string_view> query_params(std::string_view name) const;
    [[nodiscard]] const CookieList& cookies() const noexcept { return cookies_; }
    // Value of a cookie; with duplicates the last one wins (Starlette's cookie_parser).
    [[nodiscard]] std::optional<std::string_view> cookie(std::string_view name) const noexcept;
    [[nodiscard]] std::string_view remote_address() const noexcept { return remote_address_; }
    [[nodiscard]] std::uint16_t remote_port() const noexcept { return remote_port_; }
    // The tag of the listener that accepted the connection ("main" by default; see ListenerOptions) and whether
    // that listener is TLS. The library never reads X-Forwarded-For / X-Forwarded-Proto / X-Forwarded-Host /
    // Forwarded: remote_address() is always the socket peer, the scheme is the listener's; proxies are the
    // application's decision (headers() has the raw values).
    [[nodiscard]] std::string_view listener_tag() const noexcept { return listener_tag_; }
    [[nodiscard]] bool is_tls() const noexcept { return is_tls_; }

    // Path parameters captured by the router ({name}, {name:path}, {name:int}); empty view if absent.
    [[nodiscard]] std::string_view path_param(std::string_view name) const noexcept;
    [[nodiscard]] const Params& path_params() const noexcept { return path_params_; }
    // The matched route (nullptr for 404/405 and before routing).
    [[nodiscard]] const RouteInfo* route() const noexcept { return route_; }

    // ---- body
    [[nodiscard]] bool has_body() const noexcept { return head_.framing != BodyFraming::none; }
    [[nodiscard]] bool chunked() const noexcept { return head_.framing == BodyFraming::chunked; }
    // Declared Content-Length (none for chunked or no body).
    [[nodiscard]] std::optional<std::uint64_t> content_length() const noexcept;
    [[nodiscard]] std::uint64_t body_limit() const noexcept { return body_limit_; }
    // Sets the cap for this request's body (middleware may lower or raise the route's limit before reading).
    void set_body_limit(std::uint64_t limit) noexcept { body_limit_ = limit; }
    // Reads the whole body into memory (once; later calls return the same bytes). 413 above body_limit().
    [[nodiscard]] Result<std::string_view> body();
    // Streams the body: fills `into`, returns 0 at the end. Do not mix with body() after partial reads.
    [[nodiscard]] Result<std::size_t> read_body(std::span<char> into);
    // Since 2026-12-09: set by the router from RouteOptions (streaming_body: body() is refused; min rate in bytes/s).
    void set_streaming_body(bool on) noexcept { streaming_body_ = on; }
    [[nodiscard]] bool streaming_body() const noexcept { return streaming_body_; }
    void set_min_body_rate(std::uint64_t bytes_per_second) noexcept { min_body_rate_ = bytes_per_second; }
    // True once the body has been read to its end (or there was none).
    [[nodiscard]] bool body_finished() const noexcept;

    // Per-request slot for the application (the principal, a request id, ...). Typed access: context_as<T>().
    [[nodiscard]] std::any& context() noexcept { return context_; }
    template <class T>
    [[nodiscard]] T* context_as() noexcept { return std::any_cast<T>(&context_); }

    // ---- set by the server and router
    void set_body_source(BodySource* source) noexcept { source_ = source; }   // non-owning; outlives the request
    void set_route(const RouteInfo* route, Params params) noexcept;
    void set_listener(std::string tag, bool tls) {
        listener_tag_ = std::move(tag);
        is_tls_ = tls;
    }
    [[nodiscard]] const RequestHead& head() const noexcept { return head_; }

private:
    RequestHead head_;
    std::string path_;
    Params query_;
    CookieList cookies_;
    std::string remote_address_;
    std::uint16_t remote_port_ = 0;
    std::string listener_tag_ = "main";
    bool is_tls_ = false;
    bool encoded_separator_ = false;
    bool streaming_body_ = false;
    std::uint64_t min_body_rate_ = 0;
    std::uint64_t body_limit_;
    Params path_params_;
    const RouteInfo* route_ = nullptr;   // non-owning; routes live in the Router, which outlives requests
    BodySource* source_ = nullptr;       // non-owning
    std::unique_ptr<BodySource> owned_source_;   // synthetic requests
    std::optional<std::string> body_;
    std::any context_;
};

}   // namespace astrala::http
