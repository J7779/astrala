// Test kit (NP-08): the base of every fake HTTP server in the kit — a loopback astrala::http server whose single
// handler sees every request (like Python's BaseHTTPRequestHandler do_GET/do_POST). Threaded, as
// ThreadingHTTPServer. Registered with the runner's leftover check until stopped.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

#include "astrala/http/http.hpp"
#include "kit/json.hpp"

namespace astrala::kit {

using FakeHandler = std::function<http::Response(http::Request&)>;

class FakeHttpServer {
public:
    // Listens on 127.0.0.1:`port` (0 = any free port). Throws if the port cannot be bound.
    FakeHttpServer(std::string name, FakeHandler handler, std::uint16_t port = 0);
    FakeHttpServer(const FakeHttpServer&) = delete;
    FakeHttpServer& operator=(const FakeHttpServer&) = delete;
    virtual ~FakeHttpServer();

    [[nodiscard]] std::uint16_t port() const noexcept { return port_; }
    [[nodiscard]] std::string base() const { return "http://127.0.0.1:" + std::to_string(port_); }
    // Stops accepting and closes every connection (srv.shutdown()). Idempotent.
    void shutdown();

private:
    std::unique_ptr<http::Server> server_;
    std::uint16_t port_ = 0;
    std::uint64_t live_id_ = 0;
};

// A JSON answer written as Python's json.dumps (", " / ": " separators), Content-Type application/json.
[[nodiscard]] http::Response json_reply(const Json& body, int status = 200);
// Raw bytes with a content type.
[[nodiscard]] http::Response raw_reply(std::string body, std::string_view content_type, int status = 200);
// The request body (empty on error), at most `limit` bytes.
[[nodiscard]] std::string body_of(http::Request& q);
// The request path without the query (self.path.split("?")[0]).
[[nodiscard]] std::string path_of(const http::Request& q);
// Python str(value): strings as they are, other values as Python's repr of the parsed JSON (True, None, 'x', ...).
[[nodiscard]] std::string py_str(const Json& value);
// The first `n` code points of UTF-8 text (Python s[:n]).
[[nodiscard]] std::string py_prefix(std::string_view s, std::size_t n);
// Python len(s) for UTF-8 text (code points).
[[nodiscard]] std::size_t py_len(std::string_view s);

}   // namespace astrala::kit
