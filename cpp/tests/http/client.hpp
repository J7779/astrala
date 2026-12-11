// A small raw-socket HTTP/1.1 test client for the http library's tests (127.0.0.1 only).
#pragma once

#include "tsock.hpp"   // POSIX sockets on macOS / Linux, Winsock on Windows

#include <array>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

#include "astrala/http/fd.hpp"
#include "astrala/http/headers.hpp"
#include "astrala/http/router.hpp"
#include "astrala/http/server.hpp"

namespace testclient {

// Flags for ::send on test sockets: MSG_NOSIGNAL where SO_NOSIGPIPE does not exist (Linux).
inline constexpr int kSendFlags = tsock::kNoSignal;

using astrala::http::Fd;
using namespace std::chrono_literals;

inline constexpr std::uint16_t kPortFirst = 18100;
inline constexpr std::uint16_t kPortLast = 18149;

// Next test port in the range given to this library (cycled; SO_REUSEADDR makes reuse safe).
inline std::uint16_t next_port() {
    static std::uint16_t p = kPortFirst;
    const std::uint16_t out = p;
    p = p == kPortLast ? kPortFirst : static_cast<std::uint16_t>(p + 1);
    return out;
}

inline Fd connect_to(std::uint16_t port) {
    Fd fd(tsock::socket(AF_INET, SOCK_STREAM, 0));
    if (!fd.valid()) return fd;
    int one = 1;
#if ASTRALA_MACOS
    tsock::setsockopt(fd.get(), SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
    tsock::setsockopt(fd.get(), IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (tsock::connect(fd.get(), reinterpret_cast<const sockaddr*>(&a), sizeof a) != 0) return Fd();
    return fd;
}

inline bool send_all(const Fd& fd, std::string_view s) {
    while (!s.empty()) {
        const auto n = tsock::send(fd.get(), s.data(), s.size(), kSendFlags);
        if (n <= 0) return false;
        s.remove_prefix(static_cast<std::size_t>(n));
    }
    return true;
}

// Reads whatever arrives within `timeout` (returns early at EOF). `eof` tells whether the peer closed.
inline std::string read_some(const Fd& fd, std::chrono::milliseconds timeout, bool* eof = nullptr) {
    std::string out;
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    if (eof) *eof = false;
    for (;;) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        if (left.count() <= 0) return out;
        tsock::PollFd p{fd.get(), POLLIN, 0};
        if (tsock::poll(&p, 1, static_cast<int>(left.count())) <= 0) return out;
        std::array<char, 16384> buf{};
        const auto n = tsock::recv(fd.get(), buf.data(), buf.size(), 0);
        if (n <= 0) {
            if (eof) *eof = true;
            return out;
        }
        out.append(buf.data(), static_cast<std::size_t>(n));
    }
}

// Reads until the peer closes (or timeout).
inline std::string read_to_close(const Fd& fd, std::chrono::milliseconds timeout = 5s) {
    bool eof = false;
    return read_some(fd, timeout, &eof);
}

// Sends raw bytes on a new connection and returns everything until the server closes.
inline std::string raw(std::uint16_t port, std::string_view bytes, std::chrono::milliseconds timeout = 5s) {
    Fd fd = connect_to(port);
    if (!fd.valid()) return {};
    send_all(fd, bytes);
    return read_to_close(fd, timeout);
}

inline int status_of(std::string_view resp) {
    if (resp.size() < 12 || !resp.starts_with("HTTP/1.")) return -1;
    int s = 0;
    std::from_chars(resp.data() + 9, resp.data() + 12, s);
    return s;
}

struct Reply {
    int status = 0;
    astrala::http::Headers headers;
    std::string body;
    std::string head;
};

// Parses one response from `buf` (consuming it), reading more from `fd` as needed. Content-Length, chunked, or
// until close. `head_request`: no body expected.
inline std::optional<Reply> read_response(const Fd& fd, std::string& buf, bool head_request = false,
                                             std::chrono::milliseconds timeout = 5s) {
    auto fill = [&]() -> bool {
        bool eof = false;
        std::string more = read_some(fd, 50ms, &eof);
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (more.empty() && !eof && std::chrono::steady_clock::now() < deadline) more = read_some(fd, 50ms, &eof);
        buf += more;
        return !more.empty();
    };
    std::size_t end;
    while ((end = buf.find("\r\n\r\n")) == std::string::npos) {
        if (!fill()) return std::nullopt;
    }
    Reply r;
    r.head = buf.substr(0, end + 4);
    r.status = status_of(r.head);
    std::string_view rest = std::string_view(r.head).substr(r.head.find("\r\n") + 2);
    while (rest.size() > 2) {
        const auto e = rest.find("\r\n");
        const auto line = rest.substr(0, e);
        const auto colon = line.find(':');
        auto v = line.substr(colon + 1);
        while (!v.empty() && v.front() == ' ') v.remove_prefix(1);
        r.headers.add(std::string(line.substr(0, colon)), std::string(v));
        rest.remove_prefix(e + 2);
    }
    buf.erase(0, end + 4);
    if (head_request || r.status == 304 || r.status == 204 || r.status / 100 == 1) return r;
    if (auto cl = r.headers.get("content-length")) {
        std::size_t n = 0;
        std::from_chars(cl->data(), cl->data() + cl->size(), n);
        while (buf.size() < n) {
            if (!fill()) return std::nullopt;
        }
        r.body = buf.substr(0, n);
        buf.erase(0, n);
    } else if (r.headers.has_token("transfer-encoding", "chunked")) {
        for (;;) {
            std::size_t le;
            while ((le = buf.find("\r\n")) == std::string::npos) {
                if (!fill()) return std::nullopt;
            }
            std::size_t n = 0;
            std::from_chars(buf.data(), buf.data() + le, n, 16);
            while (buf.size() < le + 2 + n + 2) {
                if (!fill()) return std::nullopt;
            }
            r.body += buf.substr(le + 2, n);
            buf.erase(0, le + 2 + n + 2);
            if (n == 0) break;
        }
    } else {
        while (fill()) {
        }
        r.body = buf;
        buf.clear();
    }
    return r;
}

// One request on a fresh connection.
inline std::optional<Reply> request(std::uint16_t port, std::string_view bytes, bool head_request = false) {
    Fd fd = connect_to(port);
    if (!fd.valid()) return std::nullopt;
    send_all(fd, bytes);
    std::string buf;
    return read_response(fd, buf, head_request);
}

inline std::string get(std::string_view path, std::string_view extra = "") {
    return std::string("GET ") + std::string(path) + " HTTP/1.1\r\nHost: 127.0.0.1\r\n" + std::string(extra) + "\r\n";
}

// A started server on a test port with the given router.
struct Live {
    std::shared_ptr<astrala::http::Router> router;
    std::unique_ptr<astrala::http::Server> server;
    std::uint16_t port = 0;
    explicit Live(std::shared_ptr<astrala::http::Router> r, astrala::http::ServerOptions o = {}) : router(std::move(r)) {
        for (int attempt = 0; attempt < 50; ++attempt) {
            o.host = "127.0.0.1";
            o.port = next_port();
            server = std::make_unique<astrala::http::Server>(router, o);
            if (server->start()) {
                port = o.port;
                return;
            }
        }
    }
    ~Live() {
        if (server) server->stop(2s);
    }
};

}   // namespace testclient
