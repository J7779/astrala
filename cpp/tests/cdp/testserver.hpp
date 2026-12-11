// A small loopback HTTP/1.1 server for the cdp tests: fixed routes, a count of accepted connections per port (to
// prove that a refused request never connected), slow / endless / huge responses, WebSocket handshakes.
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace cdptest {

struct Request {
    std::string method, path, headers;   // headers: the raw header block (lower-cased names not guaranteed)
};

struct Response {
    int status = 200;
    std::string content_type = "text/html; charset=utf-8";
    std::string body;
    std::vector<std::pair<std::string, std::string>> headers;
    bool hang = false;                    // send headers, then nothing until the server stops
    std::uint64_t stream_bytes = 0;       // send this many bytes of 'x' as the body (Content-Length set)
    bool websocket = false;               // answer 101 and hold the connection
};

class TestServer {
public:
    explicit TestServer(std::uint16_t port);
    ~TestServer();
    TestServer(const TestServer&) = delete;
    TestServer& operator=(const TestServer&) = delete;

    [[nodiscard]] bool ok() const noexcept { return fd_ >= 0; }
    [[nodiscard]] std::uint16_t port() const noexcept { return port_; }
    [[nodiscard]] std::string base() const;   // http://127.0.0.1:<port>
    void route(const std::string& path, std::function<Response(const Request&)> handler);
    void page(const std::string& path, std::string html);
    [[nodiscard]] std::size_t connections() const noexcept { return accepted_.load(); }
    [[nodiscard]] std::size_t hits(const std::string& path) const;
    [[nodiscard]] std::uint64_t bytes_sent() const noexcept { return sent_.load(); }
    void stop();

private:
    void accept_loop(std::stop_token st);
    void serve(int fd, std::stop_token st);
    std::uint16_t port_;
    int fd_ = -1;
    std::atomic<std::size_t> accepted_{0};
    std::atomic<std::uint64_t> sent_{0};
    mutable std::mutex m_;
    std::map<std::string, std::function<Response(const Request&)>> routes_;
    std::map<std::string, std::size_t> hits_;
    std::vector<std::jthread> conns_;
    std::jthread acceptor_;
};

}   // namespace cdptest
