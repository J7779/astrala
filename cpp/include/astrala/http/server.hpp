// The HTTP/1.1 server: one listener (IPv4 or IPv6 literal address), one std::jthread per connection up to a cap
// (above it the accept loop answers 503 and closes), per-connection timeouts, keep-alive with sequential pipelining,
// graceful shutdown. Descriptors are close-on-exec; SIGPIPE is never raised (SO_NOSIGPIPE on macOS,
// MSG_NOSIGNAL on every send and a blocked SIGPIPE around sendfile elsewhere).
#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/stream.hpp"

#include "astrala/base/result.hpp"
#include "astrala/http/limits.hpp"
#include "astrala/http/router.hpp"

namespace astrala::http {

// A socket handle as the public API carries it: a file descriptor on POSIX, a Winsock SOCKET (an integer the size of
// a pointer) on Windows.
#if ASTRALA_WINDOWS
using SocketHandle = std::uintptr_t;
#else
using SocketHandle = int;
#endif

// Wraps an accepted socket in a stream (TLS) before the HTTP parser sees a byte. Runs on the connection's own
// thread (a slow handshake does not block accepting). `socket_fd` stays owned by the server (non-blocking,
// not inherited, SO_NOSIGPIPE on macOS: on Linux the stream must send with MSG_NOSIGNAL); the stream must honour ByteStream::set_timeouts, which the server uses for every
// read and write.
using StreamFactory = std::function<Result<std::unique_ptr<ByteStream>>(SocketHandle socket_fd)>;

struct ListenerOptions {
    std::string host = "127.0.0.1";   // numeric IPv4 or IPv6 address ("::1", "0.0.0.0", "::"); no name lookups
    std::uint16_t port = 0;           // 0 = let the system pick; see Server::port(i)
    std::string tag = "main";         // Request::listener_tag() of requests accepted here ("main", "lan", "redirect")
    bool is_tls = false;              // Request::is_tls()
    StreamFactory stream_factory;     // optional (TLS)
};

struct ServerOptions {
    std::string host = "127.0.0.1";   // the single listener used when `listeners` is empty (tag "main")
    std::uint16_t port = 0;           // 0 = let the system pick; see Server::port()
    std::vector<ListenerOptions> listeners;   // several listeners sharing one router, cap and shutdown
    // Since 2026-12-09: bind no socket at all (host, port and listeners are ignored); the server only serves streams
    // handed to serve_stream(). port() is 0.
    bool streams_only = false;
    int backlog = 512;
    std::size_t max_connections = kDefaultMaxConnections;
    Limits limits;
    Timeouts timeouts;
    std::chrono::milliseconds shutdown_grace{5'000};   // stop(): how long active requests may still finish
    bool gzip = false;                                 // gzip buffered responses >= 1 KiB when the client accepts it
    // Called (from any connection thread) with a short description of an internal failure: an exception escaping a
    // handler, a refused response header, a failed thread start. Never contains request bodies.
    std::function<void(std::string_view)> on_internal_error;
};

class Server {
public:
    // `router` must not be changed while the server runs.
    Server(std::shared_ptr<const Router> router, ServerOptions options);
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;
    // Stops (graceful, options.shutdown_grace) if still running.
    ~Server();

    // Binds, listens and starts the accept thread. Fails ("io") if the address is invalid or in use.
    [[nodiscard]] Status start();
    // The bound port of listener `i` (after start(); in the order of ServerOptions::listeners).
    [[nodiscard]] std::uint16_t port(std::size_t i = 0) const noexcept;
    // Serves an already-accepted stream (e.g. a TLS session made elsewhere) exactly like an accepted socket: same
    // parser, limits, keep-alive, SSE, upgrades; counted against max_connections; shut down by stop(). Fails
    // ("busy", 503) above the cap or when not running.
    [[nodiscard]] Status serve_stream(std::unique_ptr<ByteStream> stream, std::string peer_address,
                                      std::uint16_t peer_port, std::string listener_tag, bool is_tls);
    // Stops accepting, wakes idle keep-alive connections (they close), lets active requests and streams run up to
    // `grace` (streams see StreamWriter::stop_requested()), then shuts the remaining sockets down and joins every
    // thread. Idempotent.
    void stop(std::chrono::milliseconds grace);
    void stop();
    // Connection threads currently alive.
    [[nodiscard]] std::size_t active_connections() const;

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

}   // namespace astrala::http
