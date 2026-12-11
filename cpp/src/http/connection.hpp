// One connection (internal to the http library). Two backends:
//  * a raw non-blocking TCP socket (poll-based timeouts, sendfile, disconnect detection by peeking), or
//  * an application-supplied ByteStream (TLS): reads in short timeout slices so a server stop is noticed, file bodies
//    by pread + write, disconnect noticed on the next failed write (or by peeking the raw socket when one is known).
// Implements astrala::ByteStream so an upgraded connection (WebSocket) can be handed to its handler; bytes the HTTP
// parser read ahead past the request head are delivered first by read().
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

#include "astrala/base/stream.hpp"
#include "astrala/http/fd.hpp"
#include "netsock.hpp"

namespace astrala::http::detail {

using Clock = std::chrono::steady_clock;

class Connection final : public ByteStream {
public:
    // `wake_fd` becomes readable (and stays readable) when the server stops; `stopping` is set before that.
    Connection(netsock::Sock socket, netsock::sock_t wake_fd, const std::atomic<bool>& stopping, std::string address, std::uint16_t port);
    // Stream backend. `raw` may be invalid (a stream not built on a socket we own).
    Connection(std::unique_ptr<ByteStream> stream, netsock::Sock raw, netsock::sock_t wake_fd, const std::atomic<bool>& stopping,
               std::string address, std::uint16_t port);
    // Switches to the stream backend over this connection's raw socket (listener stream factory, e.g. TLS).
    void attach_stream(std::unique_ptr<ByteStream> stream) noexcept;
    [[nodiscard]] netsock::sock_t raw_fd() const noexcept { return socket_.get(); }

    // ---- ByteStream (after an upgrade)
    [[nodiscard]] Result<std::size_t> read(std::span<std::byte> into) override;
    [[nodiscard]] Status write(std::span<const std::byte> data) override;
    void close() noexcept override;
    void set_timeouts(std::chrono::milliseconds read, std::chrono::milliseconds write) noexcept override;

    // ---- server side
    enum class Wait { ready, timeout, woken, error };
    // Waits until the socket has `events` (POLLIN/POLLOUT), the deadline passes, or (if watch_wake) the server stops.
    [[nodiscard]] Wait wait_for(short events, Clock::time_point deadline, bool watch_wake) const noexcept;
    // Reads more bytes into the input buffer (at most `max_add`). 0 = orderly EOF. Errors: "timeout" (408),
    // "stopping", "io".
    [[nodiscard]] Result<std::size_t> fill(Clock::time_point deadline, bool watch_wake, std::size_t max_add);
    [[nodiscard]] std::string_view buffered() const noexcept { return std::string_view(in_).substr(pos_); }
    void consume(std::size_t n) noexcept;
    // Sends everything; each wait for buffer space is bounded by `timeout`. Errors: "closed", "timeout".
    [[nodiscard]] Status send_all(std::string_view data, std::chrono::milliseconds timeout);
    // Sends `length` bytes of `file_fd` from `offset` (sendfile, falling back to pread + send).
    [[nodiscard]] Status send_file(int file_fd, std::uint64_t offset, std::uint64_t length,
                                   std::chrono::milliseconds timeout);
    // Non-blocking: true if the peer closed or reset the connection.
    [[nodiscard]] bool peer_gone() const noexcept;
    // Sleeps up to `d`; false as soon as the peer is gone or the server stops.
    [[nodiscard]] bool wait_alive(std::chrono::milliseconds d) const noexcept;
    // shutdown(SHUT_RDWR): wakes any blocked operation on another thread. Idempotent; the fd is closed later.
    void hard_shutdown() noexcept;
    // Ends the connection now: FIN to the peer and the descriptor closed (the owning thread, when it is done).
    void close_now() noexcept;
    // Lingering close (RFC 9112 9.6): sends FIN, then reads and discards what the client still sends for up to `d`
    // (at most kMaxLingerBytes) so that closing does not reset the connection before the client read our response.
    void linger(std::chrono::milliseconds d) noexcept;
    [[nodiscard]] bool stopping() const noexcept { return stopping_.load(std::memory_order_acquire); }
    [[nodiscard]] const std::string& address() const noexcept { return address_; }
    [[nodiscard]] std::uint16_t port() const noexcept { return port_; }

private:
    [[nodiscard]] bool sleep_on_wake(Clock::time_point deadline) const noexcept;   // false if woken
    [[nodiscard]] Result<std::size_t> stream_read(std::span<std::byte> into, Clock::time_point deadline,
                                                  bool watch_wake);
    netsock::Sock socket_;
    std::unique_ptr<ByteStream> stream_;   // set: stream backend (socket_ may still hold the raw socket)
    netsock::sock_t wake_fd_;
    const std::atomic<bool>& stopping_;
    std::string address_;
    std::uint16_t port_;
    std::string in_;          // read-ahead buffer; bytes before pos_ are consumed (only the reading thread uses it)
    std::size_t pos_ = 0;
    std::atomic<std::int64_t> read_timeout_ms_{0};
    std::atomic<std::int64_t> write_timeout_ms_{30'000};
    std::atomic<bool> shut_{false};
    std::atomic<bool> broken_{false};   // a write failed: the peer is gone
    mutable std::mutex fd_mu_;   // orders close_now() (fd closed) against hard_shutdown() from the stopping thread
};

}   // namespace astrala::http::detail
