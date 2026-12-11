// A WebSocket connection on top of an astrala::ByteStream: blocking receive of whole messages, thread-safe sends
// (one writer lock; one thread may send while another receives), automatic pong, idle keep-alive pings, the close
// handshake with a timeout, and a stop token. No queues: received data is returned to the one receiving thread as it
// is decoded; at most one frame and one message are buffered, both bounded by Limits.
#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>

#include "astrala/base/result.hpp"
#include "astrala/base/stream.hpp"
#include "astrala/ws/frame.hpp"
#include "astrala/ws/handshake.hpp"

namespace astrala::ws {

inline constexpr std::chrono::milliseconds kDefaultPollInterval{200};
inline constexpr std::chrono::milliseconds kDefaultCloseTimeout{5'000};
inline constexpr std::chrono::milliseconds kDefaultWriteTimeout{30'000};
inline constexpr std::size_t kReadChunk = 16 * 1024;

struct Options {
    Limits limits;
    // Zero: no keep-alive. Otherwise, after this long without receiving anything a ping is sent, and if nothing
    // arrives for another idle_timeout the connection fails with "timeout".
    std::chrono::milliseconds idle_timeout{0};
    // How long to wait for the peer's close frame after ours before dropping the stream.
    std::chrono::milliseconds close_timeout = kDefaultCloseTimeout;
    std::chrono::milliseconds write_timeout = kDefaultWriteTimeout;
    // Granularity of the timers and of the stop token check (the stream read timeout used internally).
    std::chrono::milliseconds poll_interval = kDefaultPollInterval;
};

struct Message {
    enum class Kind { text, binary, close };
    Kind kind = Kind::binary;
    std::string data;              // payload, or the close reason
    std::uint16_t close_code = 0;  // for close: the peer's code, kCloseNoStatus, or kCloseAbnormal when the stream
                                   // ended (or the close timed out) without a close frame
};

class Connection {
public:
    // Wraps a stream that has completed the handshake as `role`. `stream` must outlive the Connection. `initial`
    // holds bytes already read past the handshake (they are decoded first).
    Connection(ByteStream& stream, Role role, Options options = {}, std::string_view initial = {});
    // As above, owning the stream.
    Connection(std::unique_ptr<ByteStream> stream, Role role, Options options = {}, std::string_view initial = {});
    Connection(Connection&&) noexcept;
    Connection& operator=(Connection&&) noexcept;
    ~Connection();   // closes the stream (without a close handshake if none was done)

    // Blocks until a whole text/binary message or the end of the connection. Pings are answered and pongs consumed
    // here. A Message of kind close means the connection is over (the peer's close was answered, or the stream
    // ended). Errors (the stream is closed afterwards): "protocol" / "invalid_utf8" / "limit" (a close frame with
    // 1002 / 1007 / 1009 was sent), "timeout" (keep-alive got no answer), "cancelled" (stop requested; 1001 sent),
    // "io", "busy" (another thread is receiving), "closed" (already over).
    [[nodiscard]] Result<Message> receive(std::stop_token stop = {});

    // Sends one message as a single frame. Thread-safe. Fails "closed" after a close frame was sent.
    [[nodiscard]] Status send_text(std::string_view text);     // fails "invalid" if text is not UTF-8
    [[nodiscard]] Status send_binary(std::span<const std::byte> data);
    [[nodiscard]] Status ping(std::string_view payload = {});  // <= 125 bytes
    // Sends a close frame (code must be sendable, reason <= 123 bytes UTF-8). If no thread is in receive(), waits
    // here for the peer's close (discarding data) up to close_timeout, then closes the stream; otherwise the
    // receiving thread completes the handshake. Idempotent: a second call returns success without sending.
    [[nodiscard]] Status close(std::uint16_t code = kCloseNormal, std::string_view reason = {});

    // Subprotocol agreed in the handshake ("" if none).
    [[nodiscard]] const std::string& subprotocol() const noexcept;
    void set_subprotocol(std::string protocol);
    // The code of the close frame this side sent (0 if none yet).
    [[nodiscard]] std::uint16_t sent_close_code() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Client handshake over an already-connected stream (plain TCP for ws://, a caller-supplied TLS stream for wss://):
// writes the request, reads and verifies the 101 response (head at most kMaxResponseHead bytes). The stream must
// outlive the Connection.
[[nodiscard]] Result<Connection> connect(ByteStream& stream, std::string_view url, std::span<const Header> headers = {},
                                         std::span<const std::string> subprotocols = {}, Options options = {});

// As above, owning the stream.
[[nodiscard]] Result<Connection> connect(std::unique_ptr<ByteStream> stream, std::string_view url,
                                         std::span<const Header> headers = {}, std::span<const std::string> subprotocols = {},
                                         Options options = {});

// ws:// only: opens a TCP connection to ip_literal (an address the caller has already checked; the URL's host is used
// only for the Host header) at the URL's port and performs the handshake. wss:// is refused ("invalid"): supply a TLS
// ByteStream to connect() instead.
[[nodiscard]] Result<Connection> connect_tcp(std::string_view ip_literal, std::string_view url,
                                             std::span<const Header> headers = {},
                                             std::span<const std::string> subprotocols = {}, Options options = {});

}   // namespace astrala::ws
