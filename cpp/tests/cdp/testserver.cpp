#include "testserver.hpp"

#if !ASTRALA_WINDOWS
#include <signal.h>
#include <sys/time.h>
#endif

#include <chrono>
#include <cstring>
#include <format>

#include "http/tsock.hpp"

namespace cdptest {
namespace {

bool send_all(int fd, std::string_view data, std::atomic<std::uint64_t>& sent) {
    int stalls = 0;
    while (!data.empty()) {
        const tsock::ssize_type n = tsock::send(fd, data.data(), data.size(), 0);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && ++stalls < 50) continue;   // 200 ms each
        if (n <= 0) return false;
        stalls = 0;
        sent += static_cast<std::uint64_t>(n);
        data.remove_prefix(static_cast<std::size_t>(n));
    }
    return true;
}

const char* reason(int s) {
    switch (s) {
        case 200: return "OK";
        case 101: return "Switching Protocols";
        case 204: return "No Content";
        case 301: return "Moved Permanently";
        case 302: return "Found";
        case 404: return "Not Found";
        default: return "Status";
    }
}

}   // namespace

TestServer::TestServer(std::uint16_t port) : port_(port) {
    const int fd = tsock::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return;
    int one = 1;
#if ASTRALA_WINDOWS
    (void)tsock::setsockopt(fd, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, &one, sizeof one);
#else
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
#endif
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (tsock::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || tsock::listen(fd, 64) != 0) {
        tsock::close(fd);
        return;
    }
    fd_ = fd;
    acceptor_ = std::jthread([this](std::stop_token st) { accept_loop(st); });
}

TestServer::~TestServer() { stop(); }

std::string TestServer::base() const { return std::format("http://127.0.0.1:{}", port_); }

void TestServer::route(const std::string& path, std::function<Response(const Request&)> handler) {
    std::lock_guard lk(m_);
    routes_[path] = std::move(handler);
}

void TestServer::page(const std::string& path, std::string html) {
    route(path, [html = std::move(html)](const Request&) {
        Response r;
        r.body = html;
        return r;
    });
}

std::size_t TestServer::hits(const std::string& path) const {
    std::lock_guard lk(m_);
    const auto it = hits_.find(path);
    return it == hits_.end() ? 0 : it->second;
}

void TestServer::stop() {
    if (acceptor_.joinable()) {
        acceptor_.request_stop();
        acceptor_.join();
    }
    std::vector<std::jthread> conns;
    {
        std::lock_guard lk(m_);
        conns.swap(conns_);
    }
    for (auto& c : conns) c.request_stop();
    conns.clear();
    if (fd_ >= 0) tsock::close(fd_);
    fd_ = -1;
}

void TestServer::accept_loop(std::stop_token st) {
    while (!st.stop_requested()) {
        tsock::PollFd p{fd_, POLLIN, 0};
        if (tsock::poll(&p, 1, 100) <= 0) continue;
        const int c = tsock::accept(fd_, nullptr, nullptr);
        if (c < 0) continue;
        ++accepted_;
#if ASTRALA_WINDOWS
        const DWORD tv = 200;   // milliseconds; Winsock never raises SIGPIPE
        (void)tsock::setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
#else
        timeval tv{0, 200'000};
        ::setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        int one = 1;
#endif
#if ASTRALA_WINDOWS
#elif defined(SO_NOSIGPIPE)
        ::setsockopt(c, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#else
        (void)one;
        ::signal(SIGPIPE, SIG_IGN);   // Linux: no per-socket switch; a closed peer is an EPIPE, not a signal
#endif
        std::lock_guard lk(m_);
        conns_.emplace_back([this, c](std::stop_token cst) {
            serve(c, cst);
            tsock::close(c);
        });
    }
}

void TestServer::serve(int fd, std::stop_token st) {
    std::string in;
    char buf[8192];
    while (in.find("\r\n\r\n") == std::string::npos && in.size() < 65536 && !st.stop_requested()) {
        tsock::PollFd p{fd, POLLIN, 0};
        if (tsock::poll(&p, 1, 100) <= 0) continue;
        const tsock::ssize_type n = tsock::recv(fd, buf, sizeof buf, 0);
        if (n <= 0) return;
        in.append(buf, static_cast<std::size_t>(n));
    }
    const auto end = in.find("\r\n\r\n");
    if (end == std::string::npos) return;
    Request req;
    const auto line_end = in.find("\r\n");
    const std::string line = in.substr(0, line_end);
    const auto sp1 = line.find(' '), sp2 = line.rfind(' ');
    if (sp1 == std::string::npos || sp2 <= sp1) return;
    req.method = line.substr(0, sp1);
    req.path = line.substr(sp1 + 1, sp2 - sp1 - 1);
    req.headers = in.substr(line_end + 2, end - line_end - 2);
    std::string route_path = req.path.substr(0, req.path.find('?'));
    std::function<Response(const Request&)> h;
    {
        std::lock_guard lk(m_);
        ++hits_[route_path];
        if (auto it = routes_.find(route_path); it != routes_.end()) h = it->second;
    }
    Response r;
    if (h) r = h(req);
    else {
        r.status = 404;
        r.body = "not found";
    }
    std::string head = std::format("HTTP/1.1 {} {}\r\n", r.status, reason(r.status));
    if (r.websocket) {
        head += "Upgrade: websocket\r\nConnection: Upgrade\r\n\r\n";
        (void)send_all(fd, head, sent_);
        while (!st.stop_requested()) std::this_thread::sleep_for(std::chrono::milliseconds(50));
        return;
    }
    const std::uint64_t len = r.stream_bytes ? r.stream_bytes : r.body.size();
    head += std::format("Content-Type: {}\r\nConnection: close\r\nCache-Control: no-store\r\n", r.content_type);
    if (!r.hang) head += std::format("Content-Length: {}\r\n", len);
    for (const auto& [k, v] : r.headers) head += std::format("{}: {}\r\n", k, v);
    head += "\r\n";
    if (!send_all(fd, head, sent_)) return;
    if (r.hang) {
        (void)send_all(fd, r.body, sent_);
        while (!st.stop_requested()) std::this_thread::sleep_for(std::chrono::milliseconds(50));
        return;
    }
    if (r.stream_bytes) {
        const std::string chunk(64 * 1024, 'x');
        std::uint64_t left = r.stream_bytes;
        while (left > 0 && !st.stop_requested()) {
            const std::size_t n = static_cast<std::size_t>(std::min<std::uint64_t>(left, chunk.size()));
            if (!send_all(fd, std::string_view(chunk).substr(0, n), sent_)) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
                return;
            }
            left -= n;
        }
        return;
    }
    (void)send_all(fd, r.body, sent_);
}

}   // namespace cdptest
