// A ByteStream over a connected socket file descriptor (TCP or a socketpair), and a plain TCP connect to an explicit
// IP address. No name resolution here: the caller's SSRF policy decides which address may be dialled.
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string_view>

#include "astrala/base/result.hpp"
#include "astrala/base/stream.hpp"

namespace astrala::ws {

inline constexpr std::chrono::milliseconds kDefaultConnectTimeout{10'000};

// A socket as this API carries it: a file descriptor on POSIX, a Winsock SOCKET (pointer-sized) on Windows.
#if ASTRALA_WINDOWS
using SocketHandle = std::uintptr_t;
#else
using SocketHandle = int;
#endif

class SocketStream final : public ByteStream {
public:
    // Adopts a connected socket (closed by the destructor). Sets SO_NOSIGPIPE (macOS) and non-blocking.
    explicit SocketStream(SocketHandle fd) noexcept;
    ~SocketStream() override;
    SocketStream(const SocketStream&) = delete;
    SocketStream& operator=(const SocketStream&) = delete;

    // Reads up to into.size() bytes, waiting at most the read timeout; 0 = orderly close.
    [[nodiscard]] Result<std::size_t> read(std::span<std::byte> into) override;
    // Writes everything or fails; waits at most the write timeout for the socket to accept more.
    [[nodiscard]] Status write(std::span<const std::byte> data) override;
    // shutdown(SHUT_RDWR) once: wakes blocked reads and writes on other threads. The fd is closed by the destructor.
    void close() noexcept override;
    // Zero means wait forever.
    void set_timeouts(std::chrono::milliseconds read, std::chrono::milliseconds write) noexcept override;

private:
    SocketHandle fd_;
    std::atomic<bool> closed_{false};
    std::atomic<std::int64_t> read_ms_{0};
    std::atomic<std::int64_t> write_ms_{0};
};

// Connects to an IPv4 or IPv6 literal (e.g. "127.0.0.1", "::1") and port. Names are refused ("invalid"): resolve and
// check them with the application's SSRF policy first.
[[nodiscard]] Result<std::unique_ptr<SocketStream>> connect_tcp(std::string_view ip_literal, std::uint16_t port,
                                                                std::chrono::milliseconds timeout = kDefaultConnectTimeout);

}   // namespace astrala::ws
