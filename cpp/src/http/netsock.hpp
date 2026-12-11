// The socket layer shared by the http, tls, ws, netclient and app libraries (private: those libraries add cpp/src/http
// to their include path; never included by a public header). POSIX sockets on macOS and Linux, Winsock2 on Windows,
// behind one small set of names so the callers read the same on every platform:
//
//   sock_t / kNoSock     the socket handle type (int / SOCKET) and its invalid value
//   Sock                 an owned socket (closed on destruction; close() / closesocket())
//   startup()            WSAStartup once per process (no-op on POSIX); every function here that creates a socket calls it
//   open_socket()        socket(), close-on-exec / not inheritable from the start, non-blocking unless asked otherwise
//   err()                the last socket error as an errno value (Winsock codes mapped to their errno twins)
//   error_text()         strerror() wording for an err() value (the same wording on Windows for the mapped codes)
//   would_block()        EAGAIN / EWOULDBLOCK (and EINPROGRESS for connect)
//   send_some / recv_some   one send()/recv() call (MSG_NOSIGNAL on Linux; Windows never raises SIGPIPE)
//   poll()               poll() / WSAPoll() over `pollfd` (Winsock defines the same struct and POLL* flags)
//   shut_rd / shut_wr / shut_rdwr   shutdown() directions
//   exclusive_bind()     what keeps a second listener off a busy port: SO_REUSEADDR on POSIX (bind still refuses a
//                        port someone listens on), SO_EXCLUSIVEADDRUSE on Windows (where SO_REUSEADDR would let
//                        another socket steal the port)
//   make_wake_pair()     a readable/writable pair a poller can wait on: pipe() on POSIX, a verified loopback TCP pair
//                        on Windows (WSAPoll only polls sockets)
#pragma once

#if ASTRALA_WINDOWS
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>

namespace astrala::netsock {

#if ASTRALA_WINDOWS
using sock_t = SOCKET;
inline constexpr sock_t kNoSock = INVALID_SOCKET;
using ssize_type = std::ptrdiff_t;
using socklen_type = int;
inline constexpr int shut_rd = SD_RECEIVE;
inline constexpr int shut_wr = SD_SEND;
inline constexpr int shut_rdwr = SD_BOTH;
inline constexpr int kSendFlags = 0;     // Winsock never raises SIGPIPE
inline constexpr int kDontWait = 0;      // every socket the callers send on with this flag is already non-blocking
#else
using sock_t = int;
inline constexpr sock_t kNoSock = -1;
using ssize_type = ssize_t;
using socklen_type = socklen_t;
inline constexpr int shut_rd = SHUT_RD;
inline constexpr int shut_wr = SHUT_WR;
inline constexpr int shut_rdwr = SHUT_RDWR;
#if ASTRALA_MACOS
inline constexpr int kSendFlags = 0;     // SO_NOSIGPIPE is set on every socket instead
#else
inline constexpr int kSendFlags = MSG_NOSIGNAL;
#endif
inline constexpr int kDontWait = MSG_DONTWAIT;
#endif

// The public headers carry a socket as an integer (astrala/http/server.hpp SocketHandle); these convert.
inline std::uintptr_t to_handle(sock_t s) noexcept { return static_cast<std::uintptr_t>(s); }

#if ASTRALA_WINDOWS
inline bool startup() noexcept {
    static const bool ok = [] {
        WSADATA data{};
        return ::WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }();
    return ok;
}

inline int map_wsa(int e) noexcept {
    switch (e) {
        case 0: return 0;
        case WSAEINTR: return EINTR;
        case WSAEBADF: return EBADF;
        case WSAEACCES: return EACCES;
        case WSAEFAULT: return EFAULT;
        case WSAEINVAL: return EINVAL;
        case WSAEMFILE: return EMFILE;
        case WSAEWOULDBLOCK: return EWOULDBLOCK;
        case WSAEINPROGRESS: return EINPROGRESS;
        case WSAEALREADY: return EALREADY;
        case WSAENOTSOCK: return ENOTSOCK;
        case WSAEDESTADDRREQ: return EDESTADDRREQ;
        case WSAEMSGSIZE: return EMSGSIZE;
        case WSAEPROTOTYPE: return EPROTOTYPE;
        case WSAENOPROTOOPT: return ENOPROTOOPT;
        case WSAEPROTONOSUPPORT: return EPROTONOSUPPORT;
        case WSAEOPNOTSUPP: return EOPNOTSUPP;
        case WSAEAFNOSUPPORT: return EAFNOSUPPORT;
        case WSAEADDRINUSE: return EADDRINUSE;
        case WSAEADDRNOTAVAIL: return EADDRNOTAVAIL;
        case WSAENETDOWN: return ENETDOWN;
        case WSAENETUNREACH: return ENETUNREACH;
        case WSAENETRESET: return ENETRESET;
        case WSAECONNABORTED: return ECONNABORTED;
        case WSAECONNRESET: return ECONNRESET;
        case WSAENOBUFS: return ENOBUFS;
        case WSAEISCONN: return EISCONN;
        case WSAENOTCONN: return ENOTCONN;
        case WSAESHUTDOWN: return EPIPE;
        case WSAETIMEDOUT: return ETIMEDOUT;
        case WSAECONNREFUSED: return ECONNREFUSED;
        case WSAELOOP: return ELOOP;
        case WSAENAMETOOLONG: return ENAMETOOLONG;
        case WSAEHOSTUNREACH: return EHOSTUNREACH;
        case WSAEHOSTDOWN: return EHOSTUNREACH;
        default: return EIO;
    }
}
inline int err() noexcept { return map_wsa(::WSAGetLastError()); }
#else
inline bool startup() noexcept { return true; }
inline int err() noexcept { return errno; }
#endif

inline bool would_block(int e) noexcept { return e == EAGAIN || e == EWOULDBLOCK; }

// strerror() wording. The UCRT knows only the classic C codes, so the socket codes carry glibc's wording on Windows.
inline std::string error_text(int e) {
#if ASTRALA_WINDOWS
    switch (e) {
        case EADDRINUSE: return "Address already in use";
        case EADDRNOTAVAIL: return "Cannot assign requested address";
        case EAFNOSUPPORT: return "Address family not supported by protocol";
        case ECONNREFUSED: return "Connection refused";
        case ECONNRESET: return "Connection reset by peer";
        case ECONNABORTED: return "Software caused connection abort";
        case ETIMEDOUT: return "Connection timed out";
        case ENETUNREACH: return "Network is unreachable";
        case EHOSTUNREACH: return "No route to host";
        case ENETDOWN: return "Network is down";
        case ENOTCONN: return "Transport endpoint is not connected";
        case ENOTSOCK: return "Socket operation on non-socket";
        case EWOULDBLOCK: return "Resource temporarily unavailable";
        case EINPROGRESS: return "Operation now in progress";
        case ENOBUFS: return "No buffer space available";
        case EOPNOTSUPP: return "Operation not supported";
        default: break;
    }
#endif
    return std::strerror(e);
}

#if ASTRALA_WINDOWS
inline int close_socket(sock_t s) noexcept { return ::closesocket(s); }
#else
inline int close_socket(sock_t s) noexcept { return ::close(s); }
#endif

class Sock {
public:
    Sock() noexcept = default;
    explicit Sock(sock_t s) noexcept : s_(s) {}
    Sock(Sock&& o) noexcept : s_(std::exchange(o.s_, kNoSock)) {}
    Sock& operator=(Sock&& o) noexcept {
        if (this != &o) {
            reset();
            s_ = std::exchange(o.s_, kNoSock);
        }
        return *this;
    }
    Sock(const Sock&) = delete;
    Sock& operator=(const Sock&) = delete;
    ~Sock() { reset(); }
    [[nodiscard]] sock_t get() const noexcept { return s_; }
    [[nodiscard]] bool valid() const noexcept { return s_ != kNoSock; }
    [[nodiscard]] sock_t release() noexcept { return std::exchange(s_, kNoSock); }
    void reset() noexcept {
        if (s_ != kNoSock) (void)close_socket(s_);
        s_ = kNoSock;
    }

private:
    sock_t s_ = kNoSock;
};

inline void set_int_opt(sock_t s, int level, int name, int value) noexcept {
#if ASTRALA_WINDOWS
    (void)::setsockopt(s, level, name, reinterpret_cast<const char*>(&value), sizeof value);   // Winsock takes char*
#else
    (void)::setsockopt(s, level, name, &value, sizeof value);
#endif
}

// SO_NOSIGPIPE where it exists (macOS); elsewhere kSendFlags covers it.
inline void set_nosigpipe([[maybe_unused]] sock_t s) noexcept {
#if ASTRALA_MACOS
    set_int_opt(s, SOL_SOCKET, SO_NOSIGPIPE, 1);
#endif
}

// Not inherited by child processes; optionally non-blocking.
inline bool set_noinherit(sock_t s) noexcept {
#if ASTRALA_WINDOWS
    // C API boundary: a SOCKET is a kernel HANDLE.
    return ::SetHandleInformation(reinterpret_cast<HANDLE>(s), HANDLE_FLAG_INHERIT, 0) != 0;
#else
    const int fdf = ::fcntl(s, F_GETFD);
    return fdf >= 0 && ::fcntl(s, F_SETFD, fdf | FD_CLOEXEC) == 0;
#endif
}

inline bool set_nonblocking(sock_t s, bool on = true) noexcept {
#if ASTRALA_WINDOWS
    u_long mode = on ? 1 : 0;
    return ::ioctlsocket(s, static_cast<long>(FIONBIO), &mode) == 0;
#else
    const int fl = ::fcntl(s, F_GETFL);
    if (fl < 0) return false;
    return ::fcntl(s, F_SETFL, on ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK)) == 0;
#endif
}

inline void set_cloexec_nonblock(sock_t s) noexcept {
    (void)set_noinherit(s);
    (void)set_nonblocking(s, true);
}

// A new socket that no child process inherits (WSA_FLAG_NO_HANDLE_INHERIT / FD_CLOEXEC), non-blocking when asked.
inline Sock open_socket(int family, int type, int protocol, bool nonblocking = true) noexcept {
    if (!startup()) return Sock();
#if ASTRALA_WINDOWS
    Sock s(::WSASocketW(family, type, protocol, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT));
    if (!s.valid()) return s;
    (void)set_noinherit(s.get());
#else
    Sock s(::socket(family, type, protocol));
    if (!s.valid()) return s;
    (void)set_noinherit(s.get());
#endif
    if (nonblocking) (void)set_nonblocking(s.get(), true);
    set_nosigpipe(s.get());
    return s;
}

// accept() without inheriting; the new socket is non-blocking.
inline Sock accept_socket(sock_t listener, sockaddr_storage& addr) noexcept {
#if ASTRALA_WINDOWS
    int len = sizeof addr;
#else
    socklen_t len = sizeof addr;
#endif
    // C API boundary: sockaddr_storage is the documented buffer type for accept().
    Sock s(::accept(listener, reinterpret_cast<sockaddr*>(&addr), &len));
    if (s.valid()) {
        set_cloexec_nonblock(s.get());
        set_nosigpipe(s.get());
    }
    return s;
}

inline void exclusive_bind(sock_t s) noexcept {
#if ASTRALA_WINDOWS
    set_int_opt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, 1);
#else
    set_int_opt(s, SOL_SOCKET, SO_REUSEADDR, 1);
#endif
}

inline int bind_to(sock_t s, const sockaddr* a, std::size_t len) noexcept {
#if ASTRALA_WINDOWS
    return ::bind(s, a, static_cast<int>(len));
#else
    return ::bind(s, a, static_cast<socklen_t>(len));
#endif
}

inline int connect_to(sock_t s, const sockaddr* a, std::size_t len) noexcept {
#if ASTRALA_WINDOWS
    return ::connect(s, a, static_cast<int>(len));
#else
    return ::connect(s, a, static_cast<socklen_t>(len));
#endif
}

// Fills `out` with the socket's own address (getsockname) or its peer's (getpeername).
inline bool local_address(sock_t s, sockaddr_storage& out) noexcept {
    out = sockaddr_storage{};
#if ASTRALA_WINDOWS
    int len = sizeof out;
#else
    socklen_t len = sizeof out;
#endif
    return ::getsockname(s, reinterpret_cast<sockaddr*>(&out), &len) == 0;   // C API boundary
}
inline bool peer_address(sock_t s, sockaddr_storage& out) noexcept {
    out = sockaddr_storage{};
#if ASTRALA_WINDOWS
    int len = sizeof out;
#else
    socklen_t len = sizeof out;
#endif
    return ::getpeername(s, reinterpret_cast<sockaddr*>(&out), &len) == 0;   // C API boundary
}

// The port of an AF_INET / AF_INET6 address (0 for anything else).
inline std::uint16_t port_of(const sockaddr_storage& a) noexcept {
    if (a.ss_family == AF_INET) return ntohs(reinterpret_cast<const sockaddr_in*>(&a)->sin_port);     // family checked
    if (a.ss_family == AF_INET6) return ntohs(reinterpret_cast<const sockaddr_in6*>(&a)->sin6_port);  // family checked
    return 0;
}

inline ssize_type send_some(sock_t s, const void* data, std::size_t len, int flags = 0) noexcept {
#if ASTRALA_WINDOWS
    const int n = len > 0x40000000u ? 0x40000000 : static_cast<int>(len);
    const int rc = ::send(s, static_cast<const char*>(data), n, flags);
    return rc == SOCKET_ERROR ? -1 : static_cast<ssize_type>(rc);
#else
    return ::send(s, data, len, flags | kSendFlags);
#endif
}

inline ssize_type recv_some(sock_t s, void* into, std::size_t len, int flags = 0) noexcept {
#if ASTRALA_WINDOWS
    const int n = len > 0x40000000u ? 0x40000000 : static_cast<int>(len);
    const int rc = ::recv(s, static_cast<char*>(into), n, flags);
    return rc == SOCKET_ERROR ? -1 : static_cast<ssize_type>(rc);
#else
    return ::recv(s, into, len, flags);
#endif
}

inline int poll(pollfd* fds, std::size_t n, int timeout_ms) noexcept {
#if ASTRALA_WINDOWS
    return ::WSAPoll(fds, static_cast<ULONG>(n), timeout_ms);
#else
    return ::poll(fds, static_cast<nfds_t>(n), timeout_ms);
#endif
}

inline int shutdown(sock_t s, int how) noexcept { return ::shutdown(s, how); }

// The wake channel of a poll loop: `r` becomes readable (and stays readable) once one byte was written to `w`
// (signal()). POSIX: a pipe (both ends close-on-exec, non-blocking). Windows: a loopback TCP pair whose accepted end
// is checked to be our own connecting socket (another local process could race to connect to the temporary
// listener), exclusive-address, not inheritable.
struct WakePair {
    Sock r;
    Sock w;
    void signal() const noexcept {
        const char byte = 'x';
#if ASTRALA_WINDOWS
        (void)::send(w.get(), &byte, 1, 0);
#else
        (void)::write(w.get(), &byte, 1);
#endif
    }
};

inline bool make_wake_pair(WakePair& out) noexcept {
#if ASTRALA_WINDOWS
    Sock lst = open_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP, false);
    if (!lst.valid()) return false;
    exclusive_bind(lst.get());
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = 0;
    if (bind_to(lst.get(), reinterpret_cast<const sockaddr*>(&a), sizeof a) != 0) return false;   // C API boundary
    if (::listen(lst.get(), 4) != 0) return false;
    sockaddr_storage bound{};
    if (!local_address(lst.get(), bound) || bound.ss_family != AF_INET) return false;
    Sock c = open_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP, false);
    if (!c.valid()) return false;
    if (connect_to(c.get(), reinterpret_cast<const sockaddr*>(&bound), sizeof(sockaddr_in)) != 0) return false;
    sockaddr_storage mine{};
    if (!local_address(c.get(), mine) || mine.ss_family != AF_INET) return false;
    const auto& m = *reinterpret_cast<const sockaddr_in*>(&mine);   // family checked
    for (int attempt = 0; attempt < 8; ++attempt) {
        sockaddr_storage from{};
        Sock acc = accept_socket(lst.get(), from);
        if (!acc.valid()) {
            if (would_block(err())) continue;
            return false;
        }
        if (from.ss_family != AF_INET) continue;
        const auto& f = *reinterpret_cast<const sockaddr_in*>(&from);   // family checked
        if (f.sin_port != m.sin_port || f.sin_addr.s_addr != m.sin_addr.s_addr) continue;   // someone else's: dropped
        set_int_opt(c.get(), IPPROTO_TCP, TCP_NODELAY, 1);
        if (!set_nonblocking(c.get(), true)) return false;
        out.r = std::move(acc);
        out.w = std::move(c);
        return true;
    }
    return false;
#else
    int p[2] = {-1, -1};
    if (::pipe(p) != 0) return false;
    out.r = Sock(p[0]);
    out.w = Sock(p[1]);
    set_cloexec_nonblock(p[0]);
    set_cloexec_nonblock(p[1]);
    return true;
#endif
}

}   // namespace astrala::netsock
