// Private: the descriptor operations of line_reader.cpp behind one small interface.
//   POSIX     read(2), write(2), poll(2), fcntl(O_NONBLOCK): inline, exactly the calls the code always made.
//   Windows   pipe_io_windows.cpp: pipe handles of make_pipe() (overlapped named pipes) and file handles.
#pragma once

#include <chrono>
#include <cstddef>
#include <span>
#include <stop_token>
#include <string_view>

#include "astrala/base/result.hpp"

#if ASTRALA_WINDOWS
#include <cerrno>
#else
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#endif

namespace astrala::proc::detail {

#if ASTRALA_WINDOWS
inline constexpr short kPollIn = 0x1;
inline constexpr short kPollOut = 0x4;
// read(2) semantics: bytes read (> 0), 0 at end of stream, -1 with errno EAGAIN (nothing available yet) or EIO.
long pipe_read(int fd, char* buf, std::size_t n) noexcept;
// poll(2) for one descriptor: 1 ready (readable: data or end of stream; writable: always), 0 timeout, -1 (errno).
int pipe_poll(int fd, short events, int ms) noexcept;
inline void make_nonblocking(int) noexcept {}   // reads never block: they take only what PeekNamedPipe reports
// write_all() of line_reader.hpp for Windows handles (pipes: overlapped writes with the deadline; files: WriteFile).
Status write_all_handle(int fd, std::string_view data, std::chrono::steady_clock::time_point deadline,
                        const std::stop_token& stop);
#else
inline constexpr short kPollIn = POLLIN;
inline constexpr short kPollOut = POLLOUT;
inline long pipe_read(int fd, char* buf, std::size_t n) noexcept { return static_cast<long>(::read(fd, buf, n)); }
inline int pipe_poll(int fd, short events, int ms) noexcept {
    struct pollfd p {fd, events, 0};
    return ::poll(&p, 1, ms);
}
inline void make_nonblocking(int fd) noexcept {
    const int flags = ::fcntl(fd, F_GETFL);
    if (flags >= 0) (void)::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}
#endif

}   // namespace astrala::proc::detail
