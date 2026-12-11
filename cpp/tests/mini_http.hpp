// A tiny threaded HTTP/1.1 server on raw loopback sockets for the fake programs of these tests (fake_llama.cpp,
// fake_hub.cpp), standing in for Python's ThreadingHTTPServer + BaseHTTPRequestHandler. A handler writes the answer
// itself through Conn, so a fake can stream, stop half way or close early, as the Python fakes did.
#pragma once

#include "http/tsock.hpp"   // POSIX sockets on macOS / Linux, Winsock on Windows

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <format>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace mini_http {

// No SIGPIPE when the peer has gone: MSG_NOSIGNAL per send on Linux, SO_NOSIGPIPE per socket on macOS.
inline constexpr int kMiniHttpSendFlags = tsock::kNoSignal;

struct Request {
    std::string method, target;               // target: path with query, as sent
    std::map<std::string, std::string> headers;   // names lower-cased
    std::string body;
    [[nodiscard]] std::string header(const std::string& lower_name) const {
        auto it = headers.find(lower_name);
        return it == headers.end() ? std::string() : it->second;
    }
    [[nodiscard]] bool has_header(const std::string& lower_name) const { return headers.contains(lower_name); }
};

class Conn {
public:
    explicit Conn(int fd) : fd_(fd) {}
    // Writes all bytes; false once the peer is gone.
    bool write(std::string_view data) {
        while (!data.empty()) {
            const auto n = tsock::send(fd_, data.data(), data.size(), kMiniHttpSendFlags);
            if (n <= 0) return false;
            data.remove_prefix(static_cast<std::size_t>(n));
        }
        return true;
    }
    // Status line and headers (Content-Length is added only when given).
    bool head(int code, const std::vector<std::pair<std::string, std::string>>& headers, std::optional<std::size_t> length) {
        std::string out = std::format("HTTP/1.1 {} {}\r\n", code, reason(code));
        for (const auto& [k, v] : headers) out += k + ": " + v + "\r\n";
        if (length) out += std::format("Content-Length: {}\r\n", *length);
        out += "\r\n";
        return write(out);
    }
    // A whole answer with Content-Length; the body is left out when head_only.
    bool send(int code, std::string_view body, const std::vector<std::pair<std::string, std::string>>& headers = {}, bool head_only = false) {
        if (!head(code, headers, body.size())) return false;
        return head_only || write(body);
    }
    void close_after() { close_ = true; }
    [[nodiscard]] bool closing() const { return close_; }

    static std::string_view reason(int code) {
        switch (code) {
            case 200: return "OK";
            case 206: return "Partial Content";
            case 302: return "Found";
            case 400: return "Bad Request";
            case 401: return "Unauthorized";
            case 403: return "Forbidden";
            case 404: return "Not Found";
            case 503: return "Service Unavailable";
            default: return "Status";
        }
    }

private:
    int fd_;
    bool close_ = false;
};

using Handler = std::function<void(const Request&, Conn&)>;

namespace detail {

inline bool read_request(int fd, std::string& buf, Request& out) {
    std::size_t end;
    while ((end = buf.find("\r\n\r\n")) == std::string::npos) {
        if (buf.size() > (1u << 20)) return false;
        char tmp[8192];
        const auto n = tsock::recv(fd, tmp, sizeof tmp, 0);
        if (n <= 0) return false;
        buf.append(tmp, static_cast<std::size_t>(n));
    }
    const std::string head = buf.substr(0, end);
    buf.erase(0, end + 4);
    std::size_t pos = head.find("\r\n");
    const std::string line = head.substr(0, pos);
    const auto sp1 = line.find(' ');
    const auto sp2 = line.find(' ', sp1 + 1);
    if (sp1 == std::string::npos || sp2 == std::string::npos) return false;
    out = Request{};
    out.method = line.substr(0, sp1);
    out.target = line.substr(sp1 + 1, sp2 - sp1 - 1);
    while (pos != std::string::npos && pos < head.size()) {
        const std::size_t next = head.find("\r\n", pos + 2);
        const std::string h = head.substr(pos + 2, next == std::string::npos ? std::string::npos : next - pos - 2);
        pos = next;
        const auto colon = h.find(':');
        if (colon == std::string::npos) continue;
        std::string name = h.substr(0, colon);
        std::ranges::transform(name, name.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        std::string value = h.substr(colon + 1);
        while (!value.empty() && value.front() == ' ') value.erase(0, 1);
        while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) value.pop_back();
        out.headers[name] = value;
    }
    std::size_t length = 0;
    if (auto cl = out.header("content-length"); !cl.empty()) length = static_cast<std::size_t>(std::stoull(cl));
    while (buf.size() < length) {
        char tmp[65536];
        const auto n = tsock::recv(fd, tmp, sizeof tmp, 0);
        if (n <= 0) return false;
        buf.append(tmp, static_cast<std::size_t>(n));
    }
    out.body = buf.substr(0, length);
    buf.erase(0, length);
    return true;
}

}   // namespace detail

// Listens on 127.0.0.1:port (0 = a free port) and serves every connection on its own detached thread until the
// process ends (the fakes run until they are stopped, like serve_forever()).
class Server {
public:
    Server(std::uint16_t port, Handler handler) : handler_(std::move(handler)) {
        fd_ = tsock::socket(AF_INET, SOCK_STREAM, 0);
        int one = 1;
#if ASTRALA_WINDOWS
        tsock::setsockopt(fd_, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, &one, sizeof one);   // SO_REUSEADDR would allow port theft
#else
        ::setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
#endif
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(port);
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (tsock::bind(fd_, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || tsock::listen(fd_, 64) != 0) {
            tsock::close(fd_);
            fd_ = -1;
            return;
        }
        tsock::socklen_type len = sizeof a;
        tsock::getsockname(fd_, reinterpret_cast<sockaddr*>(&a), &len);
        port_ = ntohs(a.sin_port);
    }
    [[nodiscard]] bool ok() const { return fd_ >= 0; }
    [[nodiscard]] std::uint16_t port() const { return port_; }
    // Accepts forever on a detached thread.
    void start() {
        std::thread([this] {
            for (;;) {
                const int c = tsock::accept(fd_, nullptr, nullptr);
                if (c < 0) continue;
                std::thread([this, c] { serve(c); }).detach();
            }
        }).detach();
    }

private:
    void serve(int c) {
        int one = 1;
        tsock::setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
#ifdef SO_NOSIGPIPE
        ::setsockopt(c, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
        std::string buf;
        Request q;
        while (detail::read_request(c, buf, q)) {
            Conn conn(c);
            handler_(q, conn);
            std::string connection = q.header("connection");
            std::ranges::transform(connection, connection.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
            if (conn.closing() || connection == "close") break;
        }
        tsock::shutdown(c, tsock::shut_rdwr);
        tsock::close(c);
    }

    Handler handler_;
    int fd_ = -1;
    std::uint16_t port_ = 0;
};

}   // namespace mini_http
