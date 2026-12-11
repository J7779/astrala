// ByteStream over a socket fd, and TCP connect to an IP literal. Python reference: none (the Python app uses asyncio
// / uvicorn sockets). Sockets through the shared layer cpp/src/http/netsock.hpp (POSIX sockets / Winsock).
#include "astrala/ws/socket.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <climits>
#include <string>
#include <utility>

#include "netsock.hpp"

namespace astrala::ws {

namespace {

// No SIGPIPE on a peer that went away: SO_NOSIGPIPE on the socket where it exists (macOS), MSG_NOSIGNAL per send
// on Linux (netsock::send_some); Winsock never raises it.

netsock::sock_t raw(SocketHandle h) noexcept { return static_cast<netsock::sock_t>(h); }

// Waits for `events` on fd; timeout_ms 0 = forever. Returns "timeout" or "io". A close() from another thread ends the
// wait (ready: the caller sees `closed`). Windows: the wait is sliced (100 ms) and `closed` checked between slices
// (whether shutdown() wakes a WSAPoll in another thread is not something to rely on there).
[[nodiscard]] Status wait_for(netsock::sock_t fd, short events, std::int64_t timeout_ms, const std::atomic<bool>& closed) {
    pollfd p{fd, events, 0};
    const int t = timeout_ms <= 0 ? -1 : (std::in_range<int>(timeout_ms) ? static_cast<int>(timeout_ms) : INT32_MAX);
#if ASTRALA_WINDOWS
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(t < 0 ? 0 : t);
    while (true) {
        if (closed.load()) return {};
        int slice = 100;
        if (t >= 0) {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
            if (left <= 0) return fail("timeout", "socket timed out");
            slice = static_cast<int>(std::min<long long>(left, 100));
        }
        p.revents = 0;
        const int r = netsock::poll(&p, 1, slice);
        if (r > 0) return {};
        if (r == 0) continue;
#else
    (void)closed;
    while (true) {
        const int r = netsock::poll(&p, 1, t);
        if (r > 0) return {};
        if (r == 0) return fail("timeout", "socket timed out");
#endif
        if (netsock::err() != EINTR) return fail("io", "poll failed");
    }
}

}   // namespace

SocketStream::SocketStream(SocketHandle fd) noexcept : fd_(fd) {
    netsock::set_nosigpipe(raw(fd_));
    (void)netsock::set_nonblocking(raw(fd_), true);   // non-blocking: every wait goes through poll() with the timeout
}

SocketStream::~SocketStream() {
    if (raw(fd_) != netsock::kNoSock) (void)netsock::close_socket(raw(fd_));
}

Result<std::size_t> SocketStream::read(std::span<std::byte> into) {
    if (into.empty()) return std::size_t{0};
    while (true) {
        if (closed_.load()) return std::size_t{0};
        if (auto w = wait_for(raw(fd_), POLLIN, read_ms_.load(), closed_); !w) return std::unexpected(w.error());
        const auto n = netsock::recv_some(raw(fd_), into.data(), into.size());
        if (n >= 0) return static_cast<std::size_t>(n);
        const int e = netsock::err();
        if (e == EINTR || netsock::would_block(e)) continue;
        return fail("io", "recv failed");
    }
}

Status SocketStream::write(std::span<const std::byte> data) {
    while (!data.empty()) {
        if (closed_.load()) return fail("io", "stream closed");
        if (auto w = wait_for(raw(fd_), POLLOUT, write_ms_.load(), closed_); !w) return w;
        const auto n = netsock::send_some(raw(fd_), data.data(), data.size());
        if (n < 0) {
            const int e = netsock::err();
            if (e == EINTR || netsock::would_block(e)) continue;
            return fail("io", "send failed");
        }
        data = data.subspan(static_cast<std::size_t>(n));
    }
    return {};
}

void SocketStream::close() noexcept {
    if (!closed_.exchange(true)) (void)netsock::shutdown(raw(fd_), netsock::shut_rdwr);
}

void SocketStream::set_timeouts(std::chrono::milliseconds read, std::chrono::milliseconds write) noexcept {
    read_ms_.store(read.count());
    write_ms_.store(write.count());
}

Result<std::unique_ptr<SocketStream>> connect_tcp(std::string_view ip_literal, std::uint16_t port,
                                                  std::chrono::milliseconds timeout) {
    if (!netsock::startup()) return fail("io", "socket failed");
    const std::string ip(ip_literal);
    sockaddr_storage storage{};
    std::size_t len = 0;
    int family = 0;
    // sockaddr casts below are the documented C socket API boundary.
    auto* v4 = reinterpret_cast<sockaddr_in*>(&storage);
    auto* v6 = reinterpret_cast<sockaddr_in6*>(&storage);
    if (::inet_pton(AF_INET, ip.c_str(), &v4->sin_addr) == 1) {
        family = AF_INET;
        v4->sin_family = AF_INET;
        v4->sin_port = htons(port);
#if ASTRALA_MACOS
        v4->sin_len = sizeof(sockaddr_in);
#endif
        len = sizeof(sockaddr_in);
    } else if (::inet_pton(AF_INET6, ip.c_str(), &v6->sin6_addr) == 1) {
        family = AF_INET6;
        v6->sin6_family = AF_INET6;
        v6->sin6_port = htons(port);
#if ASTRALA_MACOS
        v6->sin6_len = sizeof(sockaddr_in6);
#endif
        len = sizeof(sockaddr_in6);
    } else {
        return fail("invalid", "not an IP address literal");
    }
    // Not inherited by child processes (the POSIX version left this to the caller's spawn code; here it is explicit).
    netsock::Sock fd = netsock::open_socket(family, SOCK_STREAM, IPPROTO_TCP, false);
    if (!fd.valid()) return fail("io", "socket failed");
    if (!netsock::set_nonblocking(fd.get(), true)) return fail("io", "fcntl failed");
    if (netsock::connect_to(fd.get(), reinterpret_cast<const sockaddr*>(&storage), len) != 0) {
        const int e = netsock::err();
        // A non-blocking connect in progress: EINPROGRESS on POSIX, WSAEWOULDBLOCK on Windows.
#if ASTRALA_WINDOWS
        if (e != EINPROGRESS && !netsock::would_block(e)) return fail("io", "connect failed");
#else
        if (e != EINPROGRESS) return fail("io", "connect failed");
#endif
        const std::atomic<bool> never_closed{false};
        if (auto w = wait_for(fd.get(), POLLOUT, timeout.count(), never_closed); !w) return std::unexpected(w.error());
        int err = 0;
#if ASTRALA_WINDOWS
        int err_len = sizeof err;
        if (::getsockopt(fd.get(), SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err), &err_len) != 0 || err != 0)
            return fail("io", "connect failed");
#else
        socklen_t err_len = sizeof err;
        if (::getsockopt(fd.get(), SOL_SOCKET, SO_ERROR, &err, &err_len) != 0 || err != 0) return fail("io", "connect failed");
#endif
    }
    netsock::set_int_opt(fd.get(), IPPROTO_TCP, TCP_NODELAY, 1);
    return std::make_unique<SocketStream>(static_cast<SocketHandle>(fd.release()));
}

}   // namespace astrala::ws
