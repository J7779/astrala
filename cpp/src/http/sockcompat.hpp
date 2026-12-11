// Socket and file-status differences between macOS and the other POSIX systems, private to the http library.
//   kSendFlags        flags for every ::send on a client socket: MSG_NOSIGNAL where the socket option SO_NOSIGPIPE
//                     does not exist (Linux), so a peer that has gone never raises SIGPIPE.
//   set_nosigpipe     SO_NOSIGPIPE on macOS; nothing elsewhere (the per-send flag and SigpipeBlock cover it).
//   mtime_sec/nsec    st_mtimespec (macOS) / st_mtim (POSIX 2008).
//   SigpipeBlock      for calls that take no flags (Linux sendfile): SIGPIPE blocked on this thread for the call, and a
//                     SIGPIPE raised by it consumed before the old mask is restored.
#pragma once

#include <pthread.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>

#include <cerrno>
#include <cstdint>
#include <ctime>

namespace astrala::http::detail {

#if ASTRALA_MACOS
inline constexpr int kSendFlags = 0;
inline void set_nosigpipe(int fd) noexcept {
    int one = 1;
    (void)::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
}
inline std::int64_t mtime_sec(const struct stat& st) noexcept { return static_cast<std::int64_t>(st.st_mtimespec.tv_sec); }
inline std::int64_t mtime_nsec(const struct stat& st) noexcept { return static_cast<std::int64_t>(st.st_mtimespec.tv_nsec); }
#else
inline constexpr int kSendFlags = MSG_NOSIGNAL;
inline void set_nosigpipe(int /*fd*/) noexcept {}
inline std::int64_t mtime_sec(const struct stat& st) noexcept { return static_cast<std::int64_t>(st.st_mtim.tv_sec); }
inline std::int64_t mtime_nsec(const struct stat& st) noexcept { return static_cast<std::int64_t>(st.st_mtim.tv_nsec); }

class SigpipeBlock {
public:
    SigpipeBlock() noexcept {
        sigset_t pipe_set;
        sigemptyset(&pipe_set);
        sigaddset(&pipe_set, SIGPIPE);
        sigset_t pending;
        sigemptyset(&pending);
        (void)::sigpending(&pending);
        was_pending_ = sigismember(&pending, SIGPIPE) == 1;
        (void)::pthread_sigmask(SIG_BLOCK, &pipe_set, &old_);
    }
    ~SigpipeBlock() {
        if (!was_pending_) {
            sigset_t pending;
            sigemptyset(&pending);
            (void)::sigpending(&pending);
            if (sigismember(&pending, SIGPIPE) == 1) {
                sigset_t pipe_set;
                sigemptyset(&pipe_set);
                sigaddset(&pipe_set, SIGPIPE);
                const timespec zero{0, 0};
                while (::sigtimedwait(&pipe_set, nullptr, &zero) == -1 && errno == EINTR) {
                }
            }
        }
        (void)::pthread_sigmask(SIG_SETMASK, &old_, nullptr);
    }
    SigpipeBlock(const SigpipeBlock&) = delete;
    SigpipeBlock& operator=(const SigpipeBlock&) = delete;

private:
    sigset_t old_{};
    bool was_pending_ = false;
};
#endif

}   // namespace astrala::http::detail
