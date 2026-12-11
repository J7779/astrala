// Test-side socket portability (cpp/tests/http/tsock.hpp, included as "http/tsock.hpp" or "tsock.hpp"). The tests
// talk to the servers under test over raw loopback sockets with the POSIX calls; tsock:: names the same calls so they
// also work with Winsock.
//
// macOS / Linux: every tsock:: function is the POSIX function itself (a using-declaration), so nothing changes there.
// Windows: descriptors stay `int` in the tests (a SOCKET value fits: Windows handles are 32-bit significant), every
// call goes to Winsock with errno set from WSAGetLastError (EAGAIN, ECONNRESET, ... as the tests expect), WSAStartup
// runs once on the first socket(), and close / read / write also accept a C runtime file descriptor (they try the
// socket call first and fall back on WSAENOTSOCK), so a test can pass either kind as it does on POSIX.
// tsock::socketpair() is an AF_UNIX/SOCK_STREAM pair on POSIX and a connected loopback TCP pair on Windows.
#pragma once

#if ASTRALA_WINDOWS
#include <winsock2.h>
#include <ws2tcpip.h>
#include <io.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <fcntl.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace tsock {

#if ASTRALA_WINDOWS

using ssize_type = std::ptrdiff_t;
using socklen_type = int;
inline constexpr int kNoSignal = 0;   // Winsock never raises SIGPIPE
inline constexpr int shut_rd = SD_RECEIVE;
inline constexpr int shut_wr = SD_SEND;
inline constexpr int shut_rdwr = SD_BOTH;

inline void startup() noexcept {
    static const bool ok = [] {
        WSADATA data{};
        return ::WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }();
    (void)ok;
}

inline int map_error(int e) noexcept {
    switch (e) {
        case WSAEWOULDBLOCK: return EAGAIN;
        case WSAEINPROGRESS: return EINPROGRESS;
        case WSAEALREADY: return EALREADY;
        case WSAENOTSOCK: return ENOTSOCK;
        case WSAEADDRINUSE: return EADDRINUSE;
        case WSAEADDRNOTAVAIL: return EADDRNOTAVAIL;
        case WSAENETDOWN: return ENETDOWN;
        case WSAENETUNREACH: return ENETUNREACH;
        case WSAECONNABORTED: return ECONNABORTED;
        case WSAECONNRESET: return ECONNRESET;
        case WSAENOTCONN: return ENOTCONN;
        case WSAESHUTDOWN: return EPIPE;
        case WSAETIMEDOUT: return ETIMEDOUT;
        case WSAECONNREFUSED: return ECONNREFUSED;
        case WSAEHOSTUNREACH: return EHOSTUNREACH;
        case WSAEINTR: return EINTR;
        case WSAEINVAL: return EINVAL;
        case WSAEMFILE: return EMFILE;
        case WSAEAFNOSUPPORT: return EAFNOSUPPORT;
        case WSAEACCES: return EACCES;
        default: return EIO;
    }
}
inline int fail() noexcept {
    errno = map_error(::WSAGetLastError());
    return -1;
}
inline SOCKET s_of(int fd) noexcept { return static_cast<SOCKET>(static_cast<std::uintptr_t>(static_cast<unsigned>(fd))); }

inline int socket(int family, int type, int protocol) noexcept {
    startup();
    const SOCKET s = ::WSASocketW(family, type, protocol, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    if (s == INVALID_SOCKET) return fail();
    return static_cast<int>(s);
}
inline int bind(int fd, const sockaddr* a, std::size_t len) noexcept {
    return ::bind(s_of(fd), a, static_cast<int>(len)) == 0 ? 0 : fail();
}
inline int listen(int fd, int backlog) noexcept { return ::listen(s_of(fd), backlog) == 0 ? 0 : fail(); }
inline int connect(int fd, const sockaddr* a, std::size_t len) noexcept {
    return ::connect(s_of(fd), a, static_cast<int>(len)) == 0 ? 0 : fail();
}
inline int accept(int fd, sockaddr* a, socklen_type* len) noexcept {
    const SOCKET s = ::accept(s_of(fd), a, len);
    if (s == INVALID_SOCKET) return fail();
    (void)::SetHandleInformation(reinterpret_cast<HANDLE>(s), HANDLE_FLAG_INHERIT, 0);   // C API boundary
    return static_cast<int>(s);
}
inline int getsockname(int fd, sockaddr* a, socklen_type* len) noexcept {
    return ::getsockname(s_of(fd), a, len) == 0 ? 0 : fail();
}
inline int getpeername(int fd, sockaddr* a, socklen_type* len) noexcept {
    return ::getpeername(s_of(fd), a, len) == 0 ? 0 : fail();
}
inline int setsockopt(int fd, int level, int name, const void* value, std::size_t len) noexcept {
    return ::setsockopt(s_of(fd), level, name, static_cast<const char*>(value), static_cast<int>(len)) == 0 ? 0 : fail();
}
inline int getsockopt(int fd, int level, int name, void* value, socklen_type* len) noexcept {
    return ::getsockopt(s_of(fd), level, name, static_cast<char*>(value), len) == 0 ? 0 : fail();
}
inline int shutdown(int fd, int how) noexcept { return ::shutdown(s_of(fd), how) == 0 ? 0 : fail(); }
inline ssize_type send(int fd, const void* data, std::size_t len, int flags) noexcept {
    const int n = ::send(s_of(fd), static_cast<const char*>(data), static_cast<int>(len > 0x40000000u ? 0x40000000u : len), flags);
    return n == SOCKET_ERROR ? fail() : n;
}
inline ssize_type recv(int fd, void* into, std::size_t len, int flags) noexcept {
    const int n = ::recv(s_of(fd), static_cast<char*>(into), static_cast<int>(len > 0x40000000u ? 0x40000000u : len), flags);
    return n == SOCKET_ERROR ? fail() : n;
}
// close / read / write: a socket, else a C runtime descriptor.
inline int close(int fd) noexcept {
    if (::closesocket(s_of(fd)) == 0) return 0;
    if (::WSAGetLastError() == WSAENOTSOCK) return ::_close(fd);
    return fail();
}
inline ssize_type read(int fd, void* into, std::size_t len) noexcept {
    const int n = ::recv(s_of(fd), static_cast<char*>(into), static_cast<int>(len > 0x40000000u ? 0x40000000u : len), 0);
    if (n != SOCKET_ERROR) return n;
    if (::WSAGetLastError() == WSAENOTSOCK) return ::_read(fd, into, static_cast<unsigned>(len > 0x40000000u ? 0x40000000u : len));
    return fail();
}
inline ssize_type write(int fd, const void* data, std::size_t len) noexcept {
    const int n = ::send(s_of(fd), static_cast<const char*>(data), static_cast<int>(len > 0x40000000u ? 0x40000000u : len), 0);
    if (n != SOCKET_ERROR) return n;
    if (::WSAGetLastError() == WSAENOTSOCK) return ::_write(fd, data, static_cast<unsigned>(len > 0x40000000u ? 0x40000000u : len));
    return fail();
}
struct PollFd {   // struct pollfd with an int descriptor
    int fd;
    short events;
    short revents;
};
inline int poll(PollFd* fds, std::size_t n, int timeout_ms) noexcept {
    WSAPOLLFD w[16] = {};
    if (n > 16) {
        errno = EINVAL;
        return -1;
    }
    for (std::size_t i = 0; i < n; ++i) {
        w[i].fd = s_of(fds[i].fd);
        w[i].events = fds[i].events;
    }
    const int rc = ::WSAPoll(w, static_cast<ULONG>(n), timeout_ms);
    if (rc < 0) return fail();
    for (std::size_t i = 0; i < n; ++i) fds[i].revents = w[i].revents;
    return rc;
}
inline int set_nonblocking(int fd, bool on = true) noexcept {
    u_long v = on ? 1 : 0;
    return ::ioctlsocket(s_of(fd), static_cast<long>(FIONBIO), &v) == 0 ? 0 : fail();
}
// A connected stream pair (AF_UNIX on POSIX; loopback TCP here, the accepted end checked against the connecting one).
inline int socketpair(int /*family*/, int /*type*/, int /*protocol*/, int out[2]) noexcept {
    const int l = socket(AF_INET, SOCK_STREAM, 0);
    if (l < 0) return -1;
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int one = 1;
    (void)setsockopt(l, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, &one, sizeof one);
    socklen_type len = sizeof a;
    if (bind(l, reinterpret_cast<const sockaddr*>(&a), sizeof a) != 0 || listen(l, 1) != 0 ||   // C API boundary
        getsockname(l, reinterpret_cast<sockaddr*>(&a), &len) != 0) {
        close(l);
        return -1;
    }
    const int c = socket(AF_INET, SOCK_STREAM, 0);
    if (c < 0 || connect(c, reinterpret_cast<const sockaddr*>(&a), sizeof a) != 0) {
        if (c >= 0) close(c);
        close(l);
        return -1;
    }
    sockaddr_in mine{}, peer{};
    socklen_type ml = sizeof mine;
    (void)getsockname(c, reinterpret_cast<sockaddr*>(&mine), &ml);
    for (int tries = 0; tries < 8; ++tries) {
        socklen_type pl = sizeof peer;
        const int s = accept(l, reinterpret_cast<sockaddr*>(&peer), &pl);
        if (s < 0) break;
        if (peer.sin_port == mine.sin_port && peer.sin_addr.s_addr == mine.sin_addr.s_addr) {
            close(l);
            (void)setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
            (void)setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
            out[0] = s;
            out[1] = c;
            return 0;
        }
        close(s);
    }
    close(c);
    close(l);
    errno = EIO;
    return -1;
}

#else

using ssize_type = ssize_t;
using socklen_type = socklen_t;
#ifdef MSG_NOSIGNAL
inline constexpr int kNoSignal = MSG_NOSIGNAL;
#else
inline constexpr int kNoSignal = 0;
#endif
inline constexpr int shut_rd = SHUT_RD;
inline constexpr int shut_wr = SHUT_WR;
inline constexpr int shut_rdwr = SHUT_RDWR;
inline void startup() noexcept {}
using ::accept;
using ::bind;
using ::close;
using ::connect;
using ::getpeername;
using ::getsockname;
using ::getsockopt;
using ::listen;
using ::poll;
using ::read;
using ::recv;
using ::send;
using ::setsockopt;
using ::shutdown;
using ::socket;
using ::socketpair;
using ::write;
using PollFd = ::pollfd;
inline int set_nonblocking(int fd, bool on = true) noexcept {
    const int fl = ::fcntl(fd, F_GETFL);
    if (fl < 0) return -1;
    return ::fcntl(fd, F_SETFL, on ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK));
}

#endif

}   // namespace tsock
