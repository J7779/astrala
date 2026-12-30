// Reading lines from a child's pipe with hard memory bounds: a child that prints a 1 GB line or floods its output
// cannot exhaust the server's memory. Non-blocking reads with a timeout and a stop token.
//
// Python reference: astrala/audiogen.py (_run_worker: readline with limit=2**20), astrala/imagegen.py
// (_read_progress: lines split at \r and \n).
#pragma once

#include <chrono>
#include <cstddef>
#include <optional>
#include <span>
#include <stop_token>
#include <string>

#include "astrala/base/result.hpp"
#include "astrala/proc/process.hpp"

namespace astrala::proc {

inline constexpr std::size_t kDefaultMaxLine = 1024 * 1024;   // asyncio's limit=2**20 in audiogen.py
inline constexpr std::size_t kReadChunk = 64 * 1024;
// A wait without a deadline.
inline constexpr std::chrono::milliseconds kForever = std::chrono::milliseconds::max();
// Longest single poll() before the stop token is checked again.
inline constexpr std::chrono::milliseconds kPollSlice{50};

struct LineLimits {
    std::size_t max_line = kDefaultMaxLine;   // longer lines are cut here and flagged `truncated`
    std::size_t max_total = 0;                // 0 = unlimited; beyond it next() fails with "limit"
    bool split_on_cr = false;                 // treat '\r' as a line end too (sd-cli progress bars)
};

struct Line {
    std::string text;           // without the terminator
    bool truncated = false;     // the line was longer than max_line; the rest of it was discarded
};

// Reads lines from one descriptor (made non-blocking). Memory use never exceeds max_line + kReadChunk.
// Not thread-safe: one reader per instance.
class LineReader {
public:
    explicit LineReader(UniqueFd fd, LineLimits limits = {}) noexcept;

    // The next line; std::nullopt at end of stream (a last line without a terminator is returned first).
    // Errors: "timeout" (nothing complete within `timeout`), "cancelled" (stop requested), "limit" (max_total
    // passed), "io". After "timeout" the reader can be used again; after the others it stays failed.
    [[nodiscard]] Result<std::optional<Line>> next(std::chrono::milliseconds timeout = kForever,
                                                   std::stop_token stop = {});

    [[nodiscard]] std::size_t total_bytes() const noexcept { return total_; }
    [[nodiscard]] bool at_eof() const noexcept { return eof_ && buffer_.empty(); }
    [[nodiscard]] int fd() const noexcept { return fd_.get(); }

private:
    [[nodiscard]] std::optional<Line> take_line();

    UniqueFd fd_;
    LineLimits limits_;
    std::string buffer_;
    std::size_t scanned_ = 0;   // bytes at the start of buffer_ that hold no line end (looked at already)
    std::size_t total_ = 0;
    bool eof_ = false;
    bool discarding_ = false;   // inside the rest of an over-long line
    std::optional<Error> failed_;
};

// Waits until `fd` is readable (or hung up). Returns false on timeout. Error "cancelled" / "io".
[[nodiscard]] Result<bool> wait_readable(int fd, std::chrono::milliseconds timeout, std::stop_token stop = {});

// Writes all of `data` to a (possibly non-blocking) descriptor within `timeout`. Errors: "timeout", "io"
// (including the reader having gone: the write end never raises SIGPIPE when made by make_pipe()).
[[nodiscard]] Status write_all(int fd, std::string_view data, std::chrono::milliseconds timeout,
                               std::stop_token stop = {});

// Portable raw reads for callers that multiplex several child streams themselves (POSIX read()/poll(); Windows: the
// pipe handles of Process and make_pipe(), and file handles).
// What is available now, at most buffer.size() bytes: the count (> 0), 0 at end of stream, std::nullopt when nothing
// is available yet (the descriptor is non-blocking or a Windows pipe). Error "io".
[[nodiscard]] Result<std::optional<std::size_t>> read_some(int fd, std::span<char> buffer);
// Waits until one of `fds` is readable or hung up (entries < 0 are ignored): its index, std::nullopt on timeout.
// Errors "cancelled", "io".
[[nodiscard]] Result<std::optional<std::size_t>> wait_any_readable(std::span<const int> fds, std::chrono::milliseconds timeout,
                                                                   std::stop_token stop = {});

// Opens `path` for appending (log files written by the core for a child): created private (POSIX 0600; Windows an
// explicit DACL of this user and SYSTEM) when missing, a symlink (Windows: any reparse point) at `path` refused, only
// a regular file accepted. The descriptor is not inherited by children. Invalid UniqueFd on failure.
[[nodiscard]] UniqueFd open_append_private(const std::filesystem::path& path);

// Writes data at the end of a descriptor from open_append_private() (or any regular file). Best effort, blocking.
[[nodiscard]] Status append(int fd, std::string_view data);

}   // namespace astrala::proc
