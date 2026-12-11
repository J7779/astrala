// Windows: reading, waiting on and writing the handles of child streams (see pipe_io.hpp).
//
// The parent's ends of the pipes made by make_pipe() are overlapped named-pipe handles. Anonymous and named pipes
// have no readiness notification that leaves the data in place, so "readable" is PeekNamedPipe (bytes waiting, or the
// other end closed: ERROR_BROKEN_PIPE) polled with short sleeps, and a read takes only what PeekNamedPipe reported, so
// it never blocks. Writes are overlapped and waited for with the caller's deadline (cancelled with CancelIoEx when it
// passes). File handles (logs, Stdio::file) are read and written synchronously.
#include "pipe_io.hpp"

#include <algorithm>
#include <cerrno>
#include <optional>
#include <thread>

#include "astrala/proc/line_reader.hpp"
#include "win_util.hpp"

namespace astrala::proc::detail {
namespace {

using clock = std::chrono::steady_clock;

bool is_pipe(HANDLE h) noexcept { return ::GetFileType(h) == FILE_TYPE_PIPE; }

bool hung_up(DWORD e) noexcept { return e == ERROR_BROKEN_PIPE || e == ERROR_PIPE_NOT_CONNECTED || e == ERROR_NO_DATA; }

// Bytes waiting in a pipe; -1 when the other end is gone (end of stream); -2 on another error.
long long pipe_available(HANDLE h) noexcept {
    DWORD avail = 0;
    if (::PeekNamedPipe(h, nullptr, 0, nullptr, &avail, nullptr) == 0) return hung_up(::GetLastError()) ? -1 : -2;
    return static_cast<long long>(avail);
}

}   // namespace

long pipe_read(int fd, char* buf, std::size_t n) noexcept {
    const HANDLE h = win::to_handle(fd);
    if (fd < 0 || n == 0) {
        errno = EIO;
        return -1;
    }
    const DWORD want = static_cast<DWORD>(std::min<std::size_t>(n, 1u << 20));
    if (!is_pipe(h)) {
        DWORD got = 0;
        if (::ReadFile(h, buf, want, &got, nullptr) == 0) {
            if (hung_up(::GetLastError())) return 0;
            errno = EIO;
            return -1;
        }
        return static_cast<long>(got);
    }
    const long long avail = pipe_available(h);
    if (avail == -1) return 0;
    if (avail < 0) {
        errno = EIO;
        return -1;
    }
    if (avail == 0) {
        errno = EAGAIN;
        return -1;
    }
    const DWORD take = static_cast<DWORD>(std::min<long long>(avail, static_cast<long long>(want)));
    OVERLAPPED ov{};
    win::Handle event(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!event.valid()) {
        errno = EIO;
        return -1;
    }
    ov.hEvent = event.get();
    DWORD got = 0;
    if (::ReadFile(h, buf, take, &got, &ov) == 0) {
        const DWORD e = ::GetLastError();
        if (e == ERROR_IO_PENDING) {
            // The bytes are already in the pipe: completes at once (a non-overlapped handle never gets here).
            if (::GetOverlappedResult(h, &ov, &got, TRUE) == 0) {
                if (hung_up(::GetLastError())) return 0;
                errno = EIO;
                return -1;
            }
        } else if (e == ERROR_MORE_DATA) {
            // message-mode pipe: partial message read; fine for byte streams
        } else if (hung_up(e)) {
            return 0;
        } else {
            errno = EIO;
            return -1;
        }
    }
    if (got == 0) {
        errno = EAGAIN;
        return -1;
    }
    return static_cast<long>(got);
}

int pipe_poll(int fd, short events, int ms) noexcept {
    const HANDLE h = win::to_handle(fd);
    if (fd < 0) {
        errno = EIO;
        return -1;
    }
    if ((events & kPollIn) == 0 || !is_pipe(h)) return 1;   // writes wait in write_all_handle; files are always ready
    const auto end = clock::now() + std::chrono::milliseconds(std::max(ms, 0));
    auto nap = std::chrono::milliseconds(1);
    while (true) {
        const long long avail = pipe_available(h);
        if (avail != 0) {
            if (avail == -2) {
                errno = EIO;
                return -1;
            }
            return 1;   // data, or end of stream
        }
        const auto now = clock::now();
        if (now >= end) return 0;
        std::this_thread::sleep_for(std::min(nap, std::chrono::duration_cast<std::chrono::milliseconds>(end - now) +
                                                      std::chrono::milliseconds(1)));
        nap = std::min(nap * 2, std::chrono::milliseconds(10));
    }
}

Status write_all_handle(int fd, std::string_view data, clock::time_point deadline, const std::stop_token& stop) {
    const HANDLE h = win::to_handle(fd);
    if (fd < 0) return fail("io", "write failed: invalid handle");
    if (!is_pipe(h)) {
        while (!data.empty()) {
            DWORD put = 0;
            const DWORD n = static_cast<DWORD>(std::min<std::size_t>(data.size(), kReadChunk));
            if (::WriteFile(h, data.data(), n, &put, nullptr) == 0) return fail("io", "write failed: " + win::last_error_text());
            data.remove_prefix(put);
        }
        return {};
    }
    win::Handle event(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!event.valid()) return fail("io", "CreateEvent failed: " + win::last_error_text());
    while (!data.empty()) {
        OVERLAPPED ov{};
        ov.hEvent = event.get();
        (void)::ResetEvent(event.get());
        const DWORD n = static_cast<DWORD>(std::min<std::size_t>(data.size(), kReadChunk));
        DWORD put = 0;
        if (::WriteFile(h, data.data(), n, &put, &ov) == 0) {
            const DWORD e = ::GetLastError();
            if (e != ERROR_IO_PENDING) {
                if (hung_up(e)) return fail("io", "write failed: the reader has gone");
                return fail("io", "write failed: " + win::error_text(e));
            }
            bool done = false;
            std::optional<Error> abandon;
            while (!done) {
                DWORD slice = static_cast<DWORD>(kPollSlice.count());
                if (deadline != clock::time_point::max()) {
                    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - clock::now()).count();
                    slice = static_cast<DWORD>(std::clamp<long long>(left, 0, kPollSlice.count()));
                }
                const DWORD w = ::WaitForSingleObject(event.get(), slice);
                if (w == WAIT_OBJECT_0) {
                    done = true;
                } else if (stop.stop_requested()) {
                    abandon = Error{"cancelled", "stopped", 0};
                } else if (deadline != clock::time_point::max() && clock::now() >= deadline) {
                    abandon = Error{"timeout", "write timed out", 0};
                } else if (w != WAIT_TIMEOUT) {
                    abandon = Error{"io", "write failed: " + win::last_error_text(), 0};
                }
                if (abandon) {
                    (void)::CancelIoEx(h, &ov);
                    (void)::GetOverlappedResult(h, &ov, &put, TRUE);   // the buffer must outlive the operation
                    return std::unexpected(*abandon);
                }
            }
            if (::GetOverlappedResult(h, &ov, &put, FALSE) == 0) {
                if (hung_up(::GetLastError())) return fail("io", "write failed: the reader has gone");
                return fail("io", "write failed: " + win::last_error_text());
            }
        }
        if (put == 0) return fail("io", "write failed: nothing written");
        data.remove_prefix(put);
    }
    return {};
}

}   // namespace astrala::proc::detail
