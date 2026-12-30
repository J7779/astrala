// Socket I/O for one connection: poll-based timeouts on a non-blocking socket, a read-ahead buffer, sendfile.
// Python reference: uvicorn's h11 protocol (timeouts, keep-alive); no direct Python counterpart.
#include "connection.hpp"
#include "fileio.hpp"
#include "netsock.hpp"

#if !ASTRALA_WINDOWS
#include "sockcompat.hpp"

#include <sys/socket.h>
#include <sys/types.h>
#if !ASTRALA_MACOS
#include <sys/sendfile.h>
#endif
#include <sys/uio.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <cerrno>

namespace astrala::http::detail {

namespace {

constexpr std::size_t kReadChunk = 16 * 1024;
constexpr std::size_t kFileChunk = 64 * 1024;
// Closing with bytes unread resets the connection, and the client may then lose the answer (413, 401) it has not read
// yet: more than a refused body of the usual limit (server.max_body_mb) is read and dropped, within the time limit.
constexpr std::size_t kMaxLingerBytes = 32 * 1024 * 1024;
constexpr std::chrono::milliseconds kStreamSlice{200};   // stream backend: longest read before checking for a stop

int poll_ms(Clock::time_point deadline) noexcept {
    if (deadline == Clock::time_point::max()) return -1;
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
    if (left <= 0) return 0;
    return static_cast<int>(std::min<std::int64_t>(left, 1'000'000));
}

Clock::time_point deadline_after(std::chrono::milliseconds d) noexcept {
    if (d.count() <= 0) return Clock::time_point::max();
    return Clock::now() + d;
}

}   // namespace

Connection::Connection(netsock::Sock socket, netsock::sock_t wake_fd, const std::atomic<bool>& stopping, std::string address,
                       std::uint16_t port)
    : socket_(std::move(socket)), wake_fd_(wake_fd), stopping_(stopping), address_(std::move(address)), port_(port) {}

Connection::Connection(std::unique_ptr<ByteStream> stream, netsock::Sock raw, netsock::sock_t wake_fd, const std::atomic<bool>& stopping,
                       std::string address, std::uint16_t port)
    : socket_(std::move(raw)),
      stream_(std::move(stream)),
      wake_fd_(wake_fd),
      stopping_(stopping),
      address_(std::move(address)),
      port_(port) {}

void Connection::attach_stream(std::unique_ptr<ByteStream> stream) noexcept { stream_ = std::move(stream); }

bool Connection::sleep_on_wake(Clock::time_point deadline) const noexcept {
    pollfd w{wake_fd_, POLLIN, 0};
    while (Clock::now() < deadline) {
        const int rc = netsock::poll(&w, 1, poll_ms(deadline));
        if (rc > 0) return false;
        if (rc < 0 && netsock::err() != EINTR) break;
    }
    return !stopping();
}

Result<std::size_t> Connection::stream_read(std::span<std::byte> into, Clock::time_point deadline, bool watch_wake) {
    for (;;) {
        if (watch_wake && stopping()) return fail("stopping", "Server is stopping.");
        const auto now = Clock::now();
        if (deadline != Clock::time_point::max() && now >= deadline) return fail("timeout", "Request timed out.", 408);
        auto slice = deadline == Clock::time_point::max()
                         ? kStreamSlice
                         : std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now) + std::chrono::milliseconds(1);
        if (watch_wake) slice = std::min(slice, kStreamSlice);
        if (!watch_wake && deadline == Clock::time_point::max()) slice = std::chrono::milliseconds(0);
        stream_->set_timeouts(slice, std::chrono::milliseconds(write_timeout_ms_.load()));
        auto n = stream_->read(into);
        if (n) return n;
        if (n.error().code != "timeout") return fail("io", "Connection error.");
    }
}

Connection::Wait Connection::wait_for(short events, Clock::time_point deadline, bool watch_wake) const noexcept {
    for (;;) {
        std::array<pollfd, 2> fds{};
        fds[0] = pollfd{socket_.get(), events, 0};
        fds[1] = pollfd{wake_fd_, POLLIN, 0};
        const std::size_t n = watch_wake ? 2 : 1;
        const int timeout = poll_ms(deadline);
        const int rc = netsock::poll(fds.data(), n, timeout);
        if (rc < 0) {
            if (netsock::err() == EINTR) continue;
            return Wait::error;
        }
        if (watch_wake && (fds[1].revents & POLLIN) != 0) return Wait::woken;
        if (fds[0].revents != 0) return Wait::ready;   // readiness, HUP or ERR: the next call reports which
        if (rc == 0 && Clock::now() >= deadline) return Wait::timeout;
        if (rc == 0 && timeout == 0) return Wait::timeout;
    }
}

Result<std::size_t> Connection::fill(Clock::time_point deadline, bool watch_wake, std::size_t max_add) {
    if (pos_ > 0 && pos_ * 2 >= in_.size()) {
        in_.erase(0, pos_);
        pos_ = 0;
    }
    const std::size_t want = std::min(max_add, kReadChunk);
    if (want == 0) return fail("limit", "Buffer full.", 431);
    if (stream_) {
        const auto old = in_.size();
        in_.resize(old + want);
        auto n = stream_read(std::as_writable_bytes(std::span<char>(in_).subspan(old)), deadline, watch_wake);
        in_.resize(old + (n ? *n : 0));
        return n;
    }
    for (;;) {
        const auto old = in_.size();
        in_.resize(old + want);
        const auto n = netsock::recv_some(socket_.get(), in_.data() + old, want);
        if (n >= 0) {
            in_.resize(old + static_cast<std::size_t>(n));
            return static_cast<std::size_t>(n);
        }
        in_.resize(old);
        const int e = netsock::err();
        if (e == EINTR) continue;
        if (!netsock::would_block(e)) return fail("io", "Connection error.");
        switch (wait_for(POLLIN, deadline, watch_wake)) {
            case Wait::ready: break;
            case Wait::timeout: return fail("timeout", "Request timed out.", 408);
            case Wait::woken: return fail("stopping", "Server is stopping.");
            case Wait::error: return fail("io", "Connection error.");
        }
    }
}

void Connection::consume(std::size_t n) noexcept {
    pos_ += std::min(n, in_.size() - pos_);
    if (pos_ == in_.size()) {
        in_.clear();
        pos_ = 0;
    }
}

Status Connection::send_all(std::string_view data, std::chrono::milliseconds timeout) {
    if (stream_) {
        stream_->set_timeouts(std::chrono::milliseconds(read_timeout_ms_.load()), timeout);
        auto st = stream_->write(std::as_bytes(std::span<const char>(data)));
        if (!st) {
            if (st.error().code == "timeout") return fail("timeout", "Write timed out.");
            broken_ = true;
            return fail("closed", "Connection closed.");
        }
        return {};
    }
    while (!data.empty()) {
        const auto n = netsock::send_some(socket_.get(), data.data(), data.size());
        const int e = n < 0 ? netsock::err() : 0;
        if (n > 0) {
            data.remove_prefix(static_cast<std::size_t>(n));
            continue;
        }
        if (n < 0 && e == EINTR) continue;
        if (n < 0 && netsock::would_block(e)) {
            switch (wait_for(POLLOUT, deadline_after(timeout), false)) {
                case Wait::ready: continue;
                case Wait::timeout: return fail("timeout", "Write timed out.");
                default: return fail("closed", "Connection closed.");
            }
        }
        broken_ = true;
        return fail("closed", "Connection closed.");
    }
    return {};
}

Status Connection::send_file(int file_fd, std::uint64_t offset, std::uint64_t length, std::chrono::milliseconds timeout) {
#if ASTRALA_WINDOWS
    // No sendfile twin for a non-blocking socket with poll-based timeouts (TransmitFile blocks or needs overlapped
    // I/O): positional reads and send_all().
    bool use_sendfile = false;
#else
    bool use_sendfile = !stream_;
#endif
    std::string buf;
    while (length > 0) {
        if (use_sendfile) {
#if ASTRALA_WINDOWS
            use_sendfile = false;
            continue;
#elif !ASTRALA_MACOS
            // Linux: sendfile(out, in, &offset, count) returns the bytes sent; it takes no flags, so SIGPIPE is blocked
            // (and a raised one consumed) for the call.
            const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(length, 1ull << 30));
            auto off = static_cast<off_t>(offset);
            ssize_t rc = 0;
            int err = 0;
            {
                const detail::SigpipeBlock nopipe;
                rc = ::sendfile(socket_.get(), file_fd, &off, count);
                err = errno;
            }
            if (rc > 0) {
                const auto sent = static_cast<std::uint64_t>(rc);
                offset += sent;
                length -= std::min(length, sent);
                continue;
            }
            if (rc == 0) return fail("io", "File shorter than expected.");
            if (err == EINTR) continue;
            if (err == EAGAIN || err == EWOULDBLOCK) {
                switch (wait_for(POLLOUT, deadline_after(timeout), false)) {
                    case Wait::ready: continue;
                    case Wait::timeout: return fail("timeout", "Write timed out.");
                    default: return fail("closed", "Connection closed.");
                }
            }
            if (err == ENOTSUP || err == ENOTSOCK || err == EOPNOTSUPP || err == EINVAL || err == ENOSYS) {
                use_sendfile = false;
                continue;
            }
            return fail("closed", "Connection closed.");
#else
            off_t len = static_cast<off_t>(std::min<std::uint64_t>(length, 1ull << 30));
            const int rc = ::sendfile(file_fd, socket_.get(), static_cast<off_t>(offset), &len, nullptr, 0);
            const auto sent = static_cast<std::uint64_t>(std::max<off_t>(len, 0));
            offset += sent;
            length -= std::min(length, sent);
            if (rc == 0) {
                if (sent == 0 && length > 0) return fail("io", "File shorter than expected.");
                continue;
            }
            if (errno == EINTR) continue;
            if (errno == EAGAIN) {
                if (sent > 0) continue;
                switch (wait_for(POLLOUT, deadline_after(timeout), false)) {
                    case Wait::ready: continue;
                    case Wait::timeout: return fail("timeout", "Write timed out.");
                    default: return fail("closed", "Connection closed.");
                }
            }
            if (errno == ENOTSUP || errno == ENOTSOCK || errno == EOPNOTSUPP || errno == EINVAL) {
                use_sendfile = false;
                continue;
            }
            return fail("closed", "Connection closed.");
#endif
        }
        if (buf.empty()) buf.resize(kFileChunk);
        const auto want = static_cast<std::size_t>(std::min<std::uint64_t>(length, buf.size()));
        const auto n = fileio::pread_at(file_fd, buf.data(), want, offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return fail("io", "File read failed.");
        const auto got = static_cast<std::size_t>(n);
        if (auto st = send_all(std::string_view(buf).substr(0, got), timeout); !st) return st;
        offset += got;
        length -= got;
    }
    return {};
}

bool Connection::peer_gone() const noexcept {
    if (broken_.load()) return true;
    if (!socket_.valid()) return false;
    pollfd p{socket_.get(), POLLIN, 0};
    const int rc = netsock::poll(&p, 1, 0);
    if (rc < 0) return netsock::err() != EINTR;
    if (rc == 0) return false;
    if ((p.revents & (POLLHUP | POLLERR | POLLNVAL)) != 0) return true;
    std::array<char, 1> b{};
    const auto n = netsock::recv_some(socket_.get(), b.data(), b.size(), MSG_PEEK | netsock::kDontWait);
    if (n == 0) return true;
    if (n < 0) {
        const int e = netsock::err();
        return !netsock::would_block(e) && e != EINTR;
    }
    return false;
}

bool Connection::wait_alive(std::chrono::milliseconds d) const noexcept {
    const auto deadline = Clock::now() + d;
    if (stopping() || peer_gone()) return false;
    if (!socket_.valid()) return sleep_on_wake(deadline) && !peer_gone();
    switch (wait_for(POLLIN, deadline, true)) {
        case Wait::woken: return false;
        case Wait::error: return false;
        case Wait::timeout: return !peer_gone();
        case Wait::ready: break;
    }
    if (peer_gone()) return false;
    // Readable but alive (the client pipelined bytes): sleep the rest on the wake pipe only.
    return sleep_on_wake(deadline) && !peer_gone();
}

void Connection::hard_shutdown() noexcept {
    std::lock_guard g(fd_mu_);
    if (shut_.exchange(true)) return;
    if (stream_) stream_->close();   // the contract allows close() from another thread
    if (socket_.valid()) netsock::shutdown(socket_.get(), netsock::shut_rdwr);
}

void Connection::linger(std::chrono::milliseconds d) noexcept {
    if (stream_) return;   // a stream (TLS) is closed by its own close()
    {
        std::lock_guard g(fd_mu_);
        if (!socket_.valid() || shut_.load()) return;
        netsock::shutdown(socket_.get(), netsock::shut_wr);
    }
    const auto deadline = Clock::now() + d;
    std::array<char, 65536> sink{};
    std::size_t seen = 0;
    while (seen < kMaxLingerBytes) {
        if (wait_for(POLLIN, deadline, true) != Wait::ready) return;
        const auto n = netsock::recv_some(socket_.get(), sink.data(), sink.size());
        if (n == 0) return;
        if (n < 0) {
            const int e = netsock::err();
            if (e == EINTR || netsock::would_block(e)) continue;
            return;
        }
        seen += static_cast<std::size_t>(n);
    }
}

void Connection::close_now() noexcept {
    std::lock_guard g(fd_mu_);
    if (stream_ && !shut_.load()) stream_->close();
    if (!socket_.valid()) {
        shut_.store(true);
        return;
    }
    netsock::shutdown(socket_.get(), netsock::shut_wr);
    shut_.store(true);
    socket_.reset();
}

Result<std::size_t> Connection::read(std::span<std::byte> into) {
    if (into.empty()) return std::size_t{0};
    if (pos_ < in_.size()) {
        const auto n = std::min(into.size(), in_.size() - pos_);
        std::transform(in_.begin() + static_cast<std::ptrdiff_t>(pos_),
                       in_.begin() + static_cast<std::ptrdiff_t>(pos_ + n), into.begin(),
                       [](char c) { return static_cast<std::byte>(c); });
        consume(n);
        return n;
    }
    const auto deadline = deadline_after(std::chrono::milliseconds(read_timeout_ms_.load()));
    if (stream_) {
        auto n = stream_read(into, deadline, true);
        if (!n && n.error().code == "timeout") return fail("timeout", "Read timed out.");
        if (!n) return fail("io", n.error().message);
        return n;
    }
    for (;;) {
        const auto n = netsock::recv_some(socket_.get(), into.data(), into.size());
        if (n >= 0) return static_cast<std::size_t>(n);
        const int e = netsock::err();
        if (e == EINTR) continue;
        if (!netsock::would_block(e)) return fail("io", "Connection error.");
        switch (wait_for(POLLIN, deadline, true)) {
            case Wait::ready: break;
            case Wait::timeout: return fail("timeout", "Read timed out.");
            case Wait::woken: return fail("io", "Server is stopping.");
            case Wait::error: return fail("io", "Connection error.");
        }
    }
}

Status Connection::write(std::span<const std::byte> data) {
    const std::string_view view(reinterpret_cast<const char*>(data.data()), data.size());   // byte view of the same buffer
    auto st = send_all(view, std::chrono::milliseconds(write_timeout_ms_.load()));
    if (!st && st.error().code == "closed") return fail("io", "Connection closed.");
    return st;
}

void Connection::close() noexcept { hard_shutdown(); }

void Connection::set_timeouts(std::chrono::milliseconds read, std::chrono::milliseconds write) noexcept {
    read_timeout_ms_.store(read.count());
    write_timeout_ms_.store(write.count());
    if (stream_) stream_->set_timeouts(read, write);
}

}   // namespace astrala::http::detail
