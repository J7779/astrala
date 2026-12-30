// Bounded line reading from child pipes; run_capture().
// Matches: astrala/audiogen.py (_run_worker: readline, limit 2**20), astrala/imagegen.py (_read_progress: \r and \n),
// astrala/tools.py (run_command: head 20000 / tail 10000 bytes, timeout kills the group), astrala/customtools.py.
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <thread>
#include <utility>
#include <vector>

#include "astrala/proc/line_reader.hpp"
#include "pipe_io.hpp"
#if ASTRALA_WINDOWS
#include "win_util.hpp"
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace astrala::proc {
namespace {

using clock = std::chrono::steady_clock;

clock::time_point deadline_after(std::chrono::milliseconds timeout) {
    const auto now = clock::now();
    if (timeout == kForever || timeout > std::chrono::hours(24 * 365)) return clock::time_point::max();
    return now + timeout;
}

int poll_ms(clock::time_point deadline) {
    if (deadline == clock::time_point::max()) return static_cast<int>(kPollSlice.count());
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - clock::now());
    if (left.count() <= 0) return 0;
    return static_cast<int>(std::min(left, kPollSlice).count());
}

// Polls for `events` until ready (true), the deadline (false), a stop request ("cancelled") or an error ("io").
Result<bool> wait_for_events(int fd, short events, clock::time_point deadline, const std::stop_token& stop) {
    while (true) {
        if (stop.stop_requested()) return fail("cancelled", "stopped");
        const int ms = poll_ms(deadline);
        const int rc = detail::pipe_poll(fd, events, ms);
        if (rc < 0) {
            if (errno == EINTR) continue;
            return fail("io", std::string("poll failed: ") + std::strerror(errno));
        }
        if (rc > 0) return true;
        if (clock::now() >= deadline) return false;
    }
}

}   // namespace

Result<bool> wait_readable(int fd, std::chrono::milliseconds timeout, std::stop_token stop) {
    return wait_for_events(fd, detail::kPollIn, deadline_after(timeout), stop);
}

Status write_all(int fd, std::string_view data, std::chrono::milliseconds timeout, std::stop_token stop) {
    const auto deadline = deadline_after(timeout);
#if ASTRALA_WINDOWS
    return detail::write_all_handle(fd, data, deadline, stop);
#else
    while (!data.empty()) {
        const auto n = ::write(fd, data.data(), std::min<std::size_t>(data.size(), kReadChunk));
        if (n >= 0) {
            data.remove_prefix(static_cast<std::size_t>(n));
            continue;
        }
        if (errno == EINTR) continue;
        if (errno != EAGAIN) return fail("io", std::string("write failed: ") + std::strerror(errno));
        auto ready = wait_for_events(fd, POLLOUT, deadline, stop);
        if (!ready) return std::unexpected(ready.error());
        if (!*ready) return fail("timeout", "write timed out");
    }
    return {};
#endif
}

Result<std::optional<std::size_t>> read_some(int fd, std::span<char> buffer) {
    if (fd < 0) return fail("io", "invalid descriptor");
    if (buffer.empty()) return std::optional<std::size_t>();
    while (true) {
        const auto n = detail::pipe_read(fd, buffer.data(), buffer.size());
        if (n >= 0) return std::optional<std::size_t>(static_cast<std::size_t>(n));
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return std::optional<std::size_t>();
        return fail("io", std::string("read failed: ") + std::strerror(errno));
    }
}

Result<std::optional<std::size_t>> wait_any_readable(std::span<const int> fds, std::chrono::milliseconds timeout,
                                                     std::stop_token stop) {
    const auto deadline = deadline_after(timeout);
#if ASTRALA_WINDOWS
    // Pipes have no readiness notification that leaves the data in place: peek each one, then sleep a little
    // (1 ms growing to 10 ms) until one is ready.
    auto nap = std::chrono::milliseconds(1);
    while (true) {
        if (stop.stop_requested()) return fail("cancelled", "stopped");
        for (std::size_t i = 0; i < fds.size(); ++i) {
            if (fds[i] < 0) continue;
            const int rc = detail::pipe_poll(fds[i], detail::kPollIn, 0);
            if (rc < 0) return fail("io", std::string("poll failed: ") + std::strerror(errno));
            if (rc > 0) return std::optional<std::size_t>(i);
        }
        if (clock::now() >= deadline) return std::optional<std::size_t>();
        std::this_thread::sleep_for(nap);
        nap = std::min(nap * 2, std::chrono::milliseconds(10));
    }
#else
    std::vector<struct pollfd> p;
    p.reserve(fds.size());
    for (const int fd : fds) p.push_back({fd, POLLIN, 0});   // negative fds are ignored by poll()
    while (true) {
        if (stop.stop_requested()) return fail("cancelled", "stopped");
        const int rc = ::poll(p.data(), static_cast<nfds_t>(p.size()), poll_ms(deadline));
        if (rc < 0) {
            if (errno == EINTR) continue;
            return fail("io", std::string("poll failed: ") + std::strerror(errno));
        }
        if (rc > 0) {
            for (std::size_t i = 0; i < p.size(); ++i) {
                if (p[i].fd >= 0 && p[i].revents != 0) return std::optional<std::size_t>(i);
            }
        }
        if (clock::now() >= deadline) return std::optional<std::size_t>();
    }
#endif
}

LineReader::LineReader(UniqueFd fd, LineLimits limits) noexcept : fd_(std::move(fd)), limits_(limits) {
    if (limits_.max_line == 0) limits_.max_line = 1;
    if (fd_.valid()) detail::make_nonblocking(fd_.get());
}

std::optional<Line> LineReader::take_line() {
    while (true) {
        std::size_t end = std::string::npos;
        const std::size_t from = std::exchange(scanned_, 0);   // 0 again: every way out but the last takes bytes away
        for (std::size_t i = from; i < buffer_.size(); ++i) {
            const char c = buffer_[i];
            if (c == '\n' || (limits_.split_on_cr && c == '\r')) {
                end = i;
                break;
            }
        }
        if (discarding_) {
            if (end == std::string::npos) {
                buffer_.clear();
                return std::nullopt;
            }
            buffer_.erase(0, end + 1);
            discarding_ = false;
            continue;
        }
        if (end != std::string::npos && end <= limits_.max_line) {
            Line line{buffer_.substr(0, end), false};
            buffer_.erase(0, end + 1);
            return line;
        }
        if (buffer_.size() > limits_.max_line || (end != std::string::npos && end > limits_.max_line)) {
            Line line{buffer_.substr(0, limits_.max_line), true};
            if (end != std::string::npos) {
                buffer_.erase(0, end + 1);
            } else {
                buffer_.clear();
                discarding_ = true;
            }
            return line;
        }
        if (eof_ && !buffer_.empty()) {
            Line line{std::move(buffer_), false};
            buffer_.clear();
            return line;
        }
        scanned_ = buffer_.size();
        return std::nullopt;
    }
}

Result<std::optional<Line>> LineReader::next(std::chrono::milliseconds timeout, std::stop_token stop) {
    if (failed_) return std::unexpected(*failed_);
    const auto deadline = deadline_after(timeout);
    std::array<char, kReadChunk> chunk{};
    while (true) {
        if (auto line = take_line()) return std::optional<Line>(std::move(*line));
        if (eof_ || !fd_.valid()) return std::optional<Line>();
        const auto n = detail::pipe_read(fd_.get(), chunk.data(), chunk.size());
        if (n > 0) {
            const auto got = static_cast<std::size_t>(n);
            if (__builtin_add_overflow(total_, got, &total_)) total_ = SIZE_MAX;
            if (limits_.max_total != 0 && total_ > limits_.max_total) {
                failed_ = Error{"limit", "the output is larger than allowed", 0};
                buffer_.clear();
                return std::unexpected(*failed_);
            }
            buffer_.append(chunk.data(), got);
            continue;
        }
        if (n == 0) {
            eof_ = true;
            continue;
        }
        if (errno == EINTR) continue;
        if (errno != EAGAIN) {
            failed_ = Error{"io", std::string("read failed: ") + std::strerror(errno), 0};
            return std::unexpected(*failed_);
        }
        auto ready = wait_for_events(fd_.get(), detail::kPollIn, deadline, stop);
        if (!ready) {
            if (ready.error().code != "timeout") failed_ = ready.error();
            return std::unexpected(ready.error());
        }
        if (!*ready) return fail("timeout", "no complete line in time");
    }
}

// ------------------------------------------------------------------------------------------------- run_capture

Result<CaptureResult> run_capture(SpawnOptions options, const CaptureLimits& limits, std::stop_token stop) {
    options.out = Stdio::pipe();
    options.err = Stdio::to_stdout();
    options.in = limits.stdin_data.empty() ? Stdio::null() : Stdio::pipe();
    if (options.group == Group::inherit) options.group = Group::new_session;   // must be stoppable as a group
    options.kill_group_on_exit = true;
    auto proc = Process::spawn(options);
    if (!proc) return std::unexpected(proc.error());
    const auto deadline = deadline_after(limits.timeout);

    CaptureResult res;
    if (!limits.stdin_data.empty()) {
        UniqueFd in = proc->take_stdin();
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - clock::now());
        auto st = write_all(in.get(), limits.stdin_data, std::max(left, std::chrono::milliseconds(1)), stop);
        if (!st && st.error().code == "cancelled") res.cancelled = true;
        if (!st && st.error().code == "timeout") res.timed_out = true;
        // other write errors (the child closed stdin) are not failures of the run
    }
    UniqueFd out = proc->take_stdout();
    std::array<char, kReadChunk> chunk{};
    bool eof = false;
    while (!eof && !res.timed_out && !res.cancelled) {
        const auto n = detail::pipe_read(out.get(), chunk.data(), chunk.size());
        if (n > 0) {
            std::string_view data(chunk.data(), static_cast<std::size_t>(n));
            res.total_bytes += data.size();
            if (res.head.size() < limits.head_bytes) {
                const auto take = std::min(limits.head_bytes - res.head.size(), data.size());
                res.head.append(data.substr(0, take));
                data.remove_prefix(take);
            }
            if (!data.empty() && limits.tail_bytes > 0) {
                res.tail.append(data);
                if (res.tail.size() > limits.tail_bytes) res.tail.erase(0, res.tail.size() - limits.tail_bytes);
            }
            continue;
        }
        if (n == 0) {
            eof = true;
            break;
        }
        if (errno == EINTR) continue;
        if (errno != EAGAIN) break;
        // The leader may have exited while a straggler keeps the pipe open: reaping kills its group (EOF follows).
        (void)proc->try_wait();
        auto ready = wait_for_events(out.get(), detail::kPollIn, deadline, stop);
        if (!ready) {
            if (ready.error().code == "cancelled") res.cancelled = true;
            else break;
        } else if (!*ready) {
            res.timed_out = true;
        }
    }
    if (res.timed_out || res.cancelled) {
        proc->kill_tree();
        res.status = proc->wait();
    } else {
        auto st = proc->wait_for(std::max(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - clock::now()),
                                          std::chrono::milliseconds(0)));
        if (st) {
            res.status = *st;
        } else {   // closed its output but did not exit in time
            res.timed_out = true;
            proc->kill_tree();
            res.status = proc->wait();
        }
    }
    res.omitted_bytes = res.total_bytes - res.head.size() - res.tail.size();
    return res;
}

UniqueFd open_append_private(const std::filesystem::path& path) {
#if ASTRALA_WINDOWS
    auto h = win::open_file(path, FILE_APPEND_DATA | SYNCHRONIZE | FILE_READ_ATTRIBUTES, OPEN_ALWAYS, true);
    if (!h) return UniqueFd();
    return UniqueFd(win::to_fd(h->release()));
#else
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0600);
    if (fd < 0) return UniqueFd();
    UniqueFd out(fd);
    struct stat st {};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) return UniqueFd();
    const int flags = ::fcntl(fd, F_GETFL);
    if (flags < 0 || ::fcntl(fd, F_SETFL, flags & ~O_NONBLOCK) != 0) return UniqueFd();
    return out;
#endif
}

Status append(int fd, std::string_view data) {
#if ASTRALA_WINDOWS
    return detail::write_all_handle(fd, data, clock::time_point::max(), {});
#else
    while (!data.empty()) {
        const ssize_t n = ::write(fd, data.data(), data.size());
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return fail("io", std::string("write failed: ") + std::strerror(errno));
        data.remove_prefix(static_cast<std::size_t>(n));
    }
    return {};
#endif
}

}   // namespace astrala::proc
