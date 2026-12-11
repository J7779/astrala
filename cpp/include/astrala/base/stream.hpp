// A connected, bidirectional byte stream (a TCP connection, a TLS session, a pipe pair). CONTRACT header: the HTTP
// server hands one of these to an upgraded connection (WebSocket), the WebSocket library and its tests are written
// against it, and tests implement it in memory.
#pragma once

#include <chrono>
#include <cstddef>
#include <span>

#include "astrala/base/result.hpp"

namespace astrala {

class ByteStream {
public:
    ByteStream() = default;
    ByteStream(const ByteStream&) = delete;
    ByteStream& operator=(const ByteStream&) = delete;
    virtual ~ByteStream() = default;

    // Reads at most into.size() bytes. Returns the number read; 0 means the peer closed the stream in an orderly
    // way. Errors: code "timeout" when the read timeout passed, "io" otherwise.
    [[nodiscard]] virtual Result<std::size_t> read(std::span<std::byte> into) = 0;

    // Writes all of data or fails ("timeout" / "io"). Safe to call from one thread while another thread reads.
    [[nodiscard]] virtual Status write(std::span<const std::byte> data) = 0;

    // Closes both directions; wakes a blocked read/write on another thread. Idempotent.
    virtual void close() noexcept = 0;

    // Zero means no timeout.
    virtual void set_timeouts(std::chrono::milliseconds read, std::chrono::milliseconds write) noexcept = 0;
};

}   // namespace astrala
