// The few socket calls of the loopback test servers and clients (feat_knowledge fake_site.hpp and url_fetch_test.cpp,
// feat_dataops streaming_test.cpp): BSD sockets on macOS and Linux (the calls the tests made before), Winsock2 on
// Windows (SO_EXCLUSIVEADDRUSE instead of SO_REUSEADDR; Windows has no SIGPIPE).
#pragma once

#if ASTRALA_WINDOWS
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace testsock {

#if ASTRALA_WINDOWS
using Sock = SOCKET;
inline const Sock kNone = INVALID_SOCKET;

inline bool started() {
    static const bool ok = [] {
        WSADATA d{};
        return ::WSAStartup(MAKEWORD(2, 2), &d) == 0;
    }();
    return ok;
}
#else
using Sock = int;
inline constexpr Sock kNone = -1;
#endif

inline void close(Sock s) {
#if ASTRALA_WINDOWS
    if (s != INVALID_SOCKET) (void)::closesocket(s);
#else
    ::close(s);
#endif
}

inline sockaddr_in loopback(std::uint16_t port) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return a;
}

// A listening TCP socket on 127.0.0.1:port; `ok` says whether bind and listen worked.
inline Sock listen_loopback(std::uint16_t port, int backlog, bool& ok) {
    ok = false;
#if ASTRALA_WINDOWS
    if (!started()) return kNone;
    const Sock s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return kNone;
    BOOL one = TRUE;
    (void)::setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&one), sizeof one);
#else
    const Sock s = ::socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    ::setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
#endif
    const sockaddr_in a = loopback(port);
    ok = ::bind(s, reinterpret_cast<const sockaddr*>(&a), sizeof a) == 0 && ::listen(s, backlog) == 0;   // BSD socket API boundary
    return s;
}

// A TCP connection to 127.0.0.1:port that never raises SIGPIPE (SO_NOSIGPIPE where it exists; send_nosignal passes
// MSG_NOSIGNAL where that exists); kNone on failure.
inline Sock connect_loopback(std::uint16_t port) {
#if ASTRALA_WINDOWS
    if (!started()) return kNone;
    const Sock s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return kNone;
#else
    const Sock s = ::socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return kNone;
#ifdef SO_NOSIGPIPE
    const int one = 1;
    (void)::setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
#endif
    const sockaddr_in a = loopback(port);
    if (::connect(s, reinterpret_cast<const sockaddr*>(&a), sizeof a) != 0) {   // BSD socket API boundary
        close(s);
        return kNone;
    }
    return s;
}

// True if a connection (or data) is waiting on s within ms milliseconds.
inline bool readable(Sock s, int ms) {
#if ASTRALA_WINDOWS
    WSAPOLLFD p{s, POLLRDNORM, 0};
    return ::WSAPoll(&p, 1, ms) > 0;
#else
    pollfd p{s, POLLIN, 0};
    return ::poll(&p, 1, ms) > 0;
#endif
}

inline Sock accept(Sock s) {
#if ASTRALA_WINDOWS
    return ::accept(s, nullptr, nullptr);
#else
    const int c = ::accept(s, nullptr, nullptr);
    return c < 0 ? kNone : c;
#endif
}

// Bytes received (0 at the end, negative on error): read(2) on POSIX.
inline long recv(Sock s, char* buf, std::size_t n) {
#if ASTRALA_WINDOWS
    return ::recv(s, buf, static_cast<int>(std::min<std::size_t>(n, 1U << 30)), 0);
#else
    return static_cast<long>(::read(s, buf, n));
#endif
}

// Bytes sent (negative on error): write(2) on POSIX.
inline long send(Sock s, const char* buf, std::size_t n) {
#if ASTRALA_WINDOWS
    return ::send(s, buf, static_cast<int>(std::min<std::size_t>(n, 1U << 30)), 0);
#else
    return static_cast<long>(::write(s, buf, n));
#endif
}

// send(2) with MSG_NOSIGNAL where it exists (Linux has no SO_NOSIGPIPE).
inline long send_nosignal(Sock s, const char* buf, std::size_t n) {
#if ASTRALA_WINDOWS
    return send(s, buf, n);
#elif defined(MSG_NOSIGNAL)
    return static_cast<long>(::send(s, buf, n, MSG_NOSIGNAL));
#else
    return static_cast<long>(::send(s, buf, n, 0));
#endif
}

}   // namespace testsock
