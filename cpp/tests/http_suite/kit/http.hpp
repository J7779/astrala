// Test kit (NP-08): an HTTP client for tests, the C++ stand-in for httpx.Client as the Python tests use it.
//
//   Http c(srv.base());                                   // httpx.Client(base_url=srv.base)
//   auto r = c.post("/api/agents", {.json = J(R"({"name": "x"})")});
//   CHECK_EQ(r.status_code, 200); r.json()["id"]; r.text; r.header("content-type");
//   c.get("/api/audit", {.params = {{"scope", "all"}}});
//   c.post("/api/upload", {.data = {{"kind", "doc"}}, .files = {{"file", "a.txt", "hello", "text/plain"}}});
//   c.stream("POST", "/api/chat", {.json = body}, [](std::string_view chunk) { ...; return true; });
//   c.stream_lines("POST", "/api/chat", {.json = body}, [](std::string_view line) { ...; return true; });
//   c.headers().set("X-CSRF-Token", t);  c.cookies().get("astrala_session");
//
// Behaviour copied from httpx: redirects are NOT followed unless asked; cookies from every response (redirects too)
// go into the client's jar and are sent back (Secure ones only over https); the timeout is an inactivity timeout
// (no byte for `timeout` seconds), not a total; responses are decompressed (Accept-Encoding: gzip, deflate).
// Errors at the transport level (refused, timeout) throw TransportError: the test fails, as in Python.
// Request and response sizes: response bodies are capped at kMaxResponseBody (throw beyond it).
#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "kit/json.hpp"

namespace astrala::kit {

inline constexpr std::size_t kMaxResponseBody = 512u * 1024u * 1024u;
inline constexpr double kDefaultTimeout = 60.0;   // seconds (ServerMode clients use 60, Client uses 600)

struct TransportError : std::runtime_error {
    using std::runtime_error::runtime_error;
};
// raise_for_status(): an HTTP error answer where the Python helper raised.
struct HttpStatusError : std::runtime_error {
    int status = 0;
    std::string body;
    HttpStatusError(int s, std::string b);
};

struct Header {
    std::string name, value;
};

// Case-insensitive, multi-valued header list (httpx.Headers).
class Headers {
public:
    Headers() = default;
    Headers(std::initializer_list<Header> init) : list_(init) {}
    // All values of `name` joined with ", " (httpx headers.get), or nullopt.
    [[nodiscard]] std::optional<std::string> get(std::string_view name) const;
    // get() or "" (r.headers.get(x, "")).
    [[nodiscard]] std::string value(std::string_view name) const { return get(name).value_or(""); }
    [[nodiscard]] std::vector<std::string> get_all(std::string_view name) const;
    [[nodiscard]] bool contains(std::string_view name) const { return get(name).has_value(); }
    void set(std::string_view name, std::string_view value);   // replaces every value of `name`
    void add(std::string_view name, std::string_view value);
    void remove(std::string_view name);
    [[nodiscard]] const std::vector<Header>& list() const noexcept { return list_; }

private:
    std::vector<Header> list_;
};

struct Cookie {
    std::string name, value, path = "/", domain;
    bool secure = false, http_only = false;
    std::string same_site;
    std::optional<double> expires;   // wall-clock seconds; nullopt = session cookie
};

// The client's cookie jar (thread-safe). Copying a jar copies its cookies (httpx.Client(cookies=other.cookies)).
class CookieJar {
public:
    CookieJar() = default;
    CookieJar(const CookieJar& o);
    CookieJar& operator=(const CookieJar& o);
    [[nodiscard]] std::optional<std::string> get(std::string_view name) const;
    void set(std::string_view name, std::string_view value, std::string_view path = "/");
    void remove(std::string_view name);
    void clear();
    [[nodiscard]] std::vector<Cookie> all() const;
    // Stores one Set-Cookie header value (deletes on Max-Age<=0 / past Expires).
    void store(std::string_view set_cookie);
    // The Cookie header for a request to `path` (https = secure channel), or "".
    [[nodiscard]] std::string header_for(std::string_view path, bool https) const;

private:
    mutable std::mutex mu_;
    std::vector<Cookie> cookies_;   // guarded by mu_
};

struct File {
    std::string field, filename, content, content_type = "application/octet-stream";
};
using Params = std::vector<std::pair<std::string, std::string>>;

struct RequestOptions {
    std::optional<Json> json;               // body as JSON (json.dumps), Content-Type: application/json
    std::optional<std::string> content;     // raw body as is
    Params data;                            // form fields: urlencoded, or multipart when files are given
    std::vector<File> files;                // multipart/form-data
    Params params;                          // query parameters (appended to any query in the path)
    std::vector<Header> headers;            // per-request headers; they replace the client's of the same name
    std::vector<std::string> remove_headers;   // client headers NOT to send on this request
    std::optional<bool> follow_redirects;   // default: the client's (false, as httpx)
    std::optional<double> timeout;          // inactivity timeout in seconds; default: the client's
    bool no_cookies = false;                // send no Cookie header and store nothing from this response
};

struct Response {
    int status_code = 0;
    Headers headers;
    std::string text;            // the (decompressed) body; also the bytes for binary bodies
    std::string url;             // the final URL
    std::string http_version;    // "HTTP/1.1"
    std::vector<int> history;    // status codes of redirects that were followed
    double elapsed = 0;          // seconds
    // The body as JSON; throws std::runtime_error (the test fails) if it is not JSON (Response.json()).
    [[nodiscard]] Json json() const;
    [[nodiscard]] std::optional<std::string> header(std::string_view name) const { return headers.get(name); }
    [[nodiscard]] bool is_success() const noexcept { return status_code >= 200 && status_code < 300; }
    [[nodiscard]] bool is_redirect() const noexcept { return status_code >= 300 && status_code < 400; }
    // httpx raise_for_status().
    void raise_for_status() const;
    // The Location header or "".
    [[nodiscard]] std::string location() const { return headers.value("location"); }
};

struct HttpOptions {
    std::vector<Header> headers;     // default headers (httpx.Client(headers=...))
    double timeout = kDefaultTimeout;
    bool follow_redirects = false;
    bool verify = true;              // https: verify the certificate (false = verify=False)
    std::string ca_file;             // https: extra trust anchor (PEM file)
    std::string user_agent = "astrala-testkit/1";
};

// Chunk callback of a stream: return false to stop reading (the connection is closed, no error).
using ChunkFn = std::function<bool(std::string_view)>;
// Head callback of a stream: called once with status and headers before the first chunk.
using HeadFn = std::function<void(const Response&)>;

class Http {
public:
    explicit Http(std::string base_url = {}, HttpOptions options = {});
    Http(const Http& other);              // same base, headers and a copy of the cookies
    Http& operator=(const Http&) = delete;
    ~Http();

    // One request; any status is returned (no raise). `path` may be absolute ("http://...").
    [[nodiscard]] Response request(std::string_view method, std::string_view path, const RequestOptions& o = {});
    [[nodiscard]] Response get(std::string_view path, const RequestOptions& o = {}) { return request("GET", path, o); }
    [[nodiscard]] Response post(std::string_view path, const RequestOptions& o = {}) { return request("POST", path, o); }
    [[nodiscard]] Response put(std::string_view path, const RequestOptions& o = {}) { return request("PUT", path, o); }
    [[nodiscard]] Response patch(std::string_view path, const RequestOptions& o = {}) { return request("PATCH", path, o); }
    [[nodiscard]] Response del(std::string_view path, const RequestOptions& o = {}) { return request("DELETE", path, o); }
    [[nodiscard]] Response head(std::string_view path, const RequestOptions& o = {}) { return request("HEAD", path, o); }
    [[nodiscard]] Response options(std::string_view path, const RequestOptions& o = {}) { return request("OPTIONS", path, o); }

    // Streams the body to `on_chunk` as it arrives (httpx client.stream(...) + iter_bytes/iter_text). The returned
    // Response has status and headers; its text is empty unless `keep_body` (then it holds everything read).
    Response stream(std::string_view method, std::string_view path, const RequestOptions& o, const ChunkFn& on_chunk,
                    const HeadFn& on_head = {}, bool keep_body = false);
    // Streams line by line (iter_lines: lines without their "\n" / "\r\n"); return false to stop.
    Response stream_lines(std::string_view method, std::string_view path, const RequestOptions& o,
                          const std::function<bool(std::string_view)>& on_line, const HeadFn& on_head = {});

    [[nodiscard]] Headers& headers() noexcept { return headers_; }
    [[nodiscard]] const Headers& headers() const noexcept { return headers_; }
    [[nodiscard]] CookieJar& cookies() noexcept { return cookies_; }
    [[nodiscard]] const CookieJar& cookies() const noexcept { return cookies_; }
    [[nodiscard]] const std::string& base_url() const noexcept { return base_; }
    [[nodiscard]] HttpOptions& settings() noexcept { return options_; }
    // The full URL for `path` with `params` (what request() would call).
    [[nodiscard]] std::string url_for(std::string_view path, const Params& params = {}) const;

private:
    Response perform(std::string_view method, std::string_view path, const RequestOptions& o, const ChunkFn* on_chunk,
                     const HeadFn* on_head, bool keep_body);
    std::string base_;
    HttpOptions options_;
    Headers headers_;
    CookieJar cookies_;
};

// One-off requests without a client (httpx.get / httpx.post).
[[nodiscard]] Response http_get(std::string_view url, const RequestOptions& o = {});
[[nodiscard]] Response http_post(std::string_view url, const RequestOptions& o = {});
[[nodiscard]] Response http_request(std::string_view method, std::string_view url, const RequestOptions& o = {});

// Sends `bytes` as they are to 127.0.0.1:port and returns everything the server answers until it closes the
// connection or `timeout` seconds pass without data (socket.create_connection + sendall + recv in the Python
// tests). For malformed requests the client above refuses to build.
[[nodiscard]] std::string raw_request(std::uint16_t port, std::string_view bytes, double timeout = 10.0);
// Splits a raw HTTP/1.1 answer: status code (0 if none), headers, and the body (chunked bodies are decoded).
[[nodiscard]] Response parse_raw_response(std::string_view raw);

// Encodes params as application/x-www-form-urlencoded.
[[nodiscard]] std::string urlencode(const Params& params);
// Builds a multipart/form-data body; returns {content type with boundary, body}.
[[nodiscard]] std::pair<std::string, std::string> multipart_body(const Params& data, const std::vector<File>& files);

}   // namespace astrala::kit
