// Heavy-job gate and file locks.
// Matches: astrala/gpu_jobs.py (heavy: FIFO, one at a time, released on failure; status: busy/kind/label/seconds/
// waiting, label cut to 120 characters), tools/gpu_lock.py (fcntl.flock LOCK_EX|LOCK_NB polled, owner text).
#if ASTRALA_WINDOWS
#include "win_util.hpp"
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <format>
#include <thread>

#include "astrala/proc/line_reader.hpp"
#include "astrala/proc/locks.hpp"

namespace astrala::proc {
namespace {

using clock = std::chrono::steady_clock;

// The first `max_points` UTF-8 code points of s (never cutting a sequence).
std::string cut_label(std::string_view s, std::size_t max_points) {
    std::size_t points = 0;
    std::size_t i = 0;
    while (i < s.size() && points < max_points) {
        const auto c = static_cast<unsigned char>(s[i]);
        std::size_t n = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
        if (i + n > s.size()) break;
        i += n;
        ++points;
    }
    return std::string(s.substr(0, i));
}

clock::time_point deadline_for(std::chrono::milliseconds timeout) {
    if (timeout > std::chrono::hours(24 * 365)) return clock::time_point::max();
    return clock::now() + timeout;
}

}   // namespace

HeavyLease::HeavyLease(HeavyLease&& other) noexcept : gate_(std::exchange(other.gate_, nullptr)) {}

HeavyLease& HeavyLease::operator=(HeavyLease&& other) noexcept {
    if (this != &other) {
        release();
        gate_ = std::exchange(other.gate_, nullptr);
    }
    return *this;
}

void HeavyLease::release() noexcept {
    if (gate_ != nullptr) std::exchange(gate_, nullptr)->release();
}

Result<HeavyLease> HeavyGate::acquire(std::string_view kind, std::string_view label, std::chrono::milliseconds timeout,
                                      std::stop_token stop) {
    const auto deadline = deadline_for(timeout);
    std::unique_lock lock(mu_);
    const std::uint64_t ticket = next_ticket_++;
    ++waiting_;
    const auto my_turn = [&] {
        // skip tickets of waiters that left the queue
        while (!busy_ && serving_ < ticket && std::ranges::find(abandoned_, serving_) != abandoned_.end()) {
            std::erase(abandoned_, serving_);
            ++serving_;
        }
        return !busy_ && serving_ == ticket;
    };
    while (!my_turn()) {
        const bool cancelled = stop.stop_requested();
        if (cancelled || clock::now() >= deadline) {
            --waiting_;
            abandoned_.push_back(ticket);
            cv_.notify_all();   // the next ticket may now be the one to serve
            if (cancelled) return fail("cancelled", "stopped while waiting for the GPU");
            return fail("timeout", "another heavy job is still running");
        }
        cv_.wait_until(lock, std::min(deadline, clock::now() + std::chrono::milliseconds(50)));
    }
    --waiting_;
    ++serving_;
    busy_ = true;
    kind_ = std::string(kind);
    label_ = cut_label(label, kHeavyLabelMax);
    since_ = clock::now();
    return HeavyLease(this);
}

std::optional<HeavyLease> HeavyGate::try_acquire(std::string_view kind, std::string_view label) {
    std::lock_guard lock(mu_);
    if (busy_ || waiting_ > 0) return std::nullopt;
    abandoned_.clear();          // nobody waits: every outstanding ticket was abandoned
    serving_ = next_ticket_;
    ++next_ticket_;
    ++serving_;
    busy_ = true;
    kind_ = std::string(kind);
    label_ = cut_label(label, kHeavyLabelMax);
    since_ = clock::now();
    return HeavyLease(this);
}

void HeavyGate::release() noexcept {
    {
        std::lock_guard lock(mu_);
        busy_ = false;
        kind_.clear();
        label_.clear();
    }
    cv_.notify_all();
}

HeavyStatus HeavyGate::status() const {
    std::lock_guard lock(mu_);
    HeavyStatus s;
    s.busy = busy_;
    s.waiting = waiting_;
    if (busy_) {
        s.kind = kind_;
        s.label = label_;
        const auto secs = std::chrono::duration<double>(clock::now() - since_).count();
        s.seconds = std::round(secs * 10.0) / 10.0;
    }
    return s;
}

HeavyGate& heavy_gate() {
    static HeavyGate gate;
    return gate;
}

// ------------------------------------------------------------------------------------------------- FileLock

Result<FileLock> FileLock::try_lock(const std::filesystem::path& path, LockMode mode) {
    if (path.empty()) return fail("invalid", "empty lock path");
#if ASTRALA_WINDOWS
    // LockFileEx on one byte far beyond any content (Windows locks are mandatory: the owner text stays readable to
    // others); locks belong to the handle, so two FileLocks of one process exclude each other too. The kernel
    // releases them when the handle closes or the process ends.
    auto h = win::open_file(path, GENERIC_READ | GENERIC_WRITE, OPEN_ALWAYS, true);
    if (!h) return fail("io", std::format("cannot open the lock file: {}", h.error().message));
    OVERLAPPED ov{};
    ov.Offset = 0;
    ov.OffsetHigh = 0x40000000u;
    const DWORD flags = (mode == LockMode::exclusive ? LOCKFILE_EXCLUSIVE_LOCK : 0u) | LOCKFILE_FAIL_IMMEDIATELY;
    if (::LockFileEx(h->get(), flags, 0, 1, 0, &ov) == 0) {
        const DWORD e = ::GetLastError();
        if (e == ERROR_LOCK_VIOLATION || e == ERROR_IO_PENDING) return fail("busy", "the lock is held by another holder");
        return fail("io", "LockFileEx failed: " + win::error_text(e));
    }
    const int fd = win::to_fd(h->get());
    if (fd < 0) return fail("io", "handle value out of range");
    (void)h->release();
    return FileLock(UniqueFd(fd));
#else
    const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return fail("io", std::format("cannot open the lock file: {}", std::strerror(errno)));
    UniqueFd owned(fd);
    const int op = (mode == LockMode::exclusive ? LOCK_EX : LOCK_SH) | LOCK_NB;
    while (::flock(owned.get(), op) != 0) {
        if (errno == EINTR) continue;
        if (errno == EWOULDBLOCK) return fail("busy", "the lock is held by another holder");
        return fail("io", std::format("flock failed: {}", std::strerror(errno)));
    }
    return FileLock(std::move(owned));
#endif
}

Result<FileLock> FileLock::lock(const std::filesystem::path& path, LockMode mode, std::chrono::milliseconds timeout,
                                std::stop_token stop) {
    const auto deadline = deadline_for(timeout);
    while (true) {
        auto l = try_lock(path, mode);
        if (l || l.error().code != "busy") return l;
        if (stop.stop_requested()) return fail("cancelled", "stopped while waiting for the lock");
        if (clock::now() >= deadline) return fail("timeout", "the lock is still held");
        std::this_thread::sleep_for(std::min(kFileLockPoll, std::chrono::duration_cast<std::chrono::milliseconds>(
                                                                 deadline - clock::now() + std::chrono::milliseconds(1))));
    }
}

Status FileLock::write_owner(std::string_view text) {
    if (!fd_.valid()) return fail("invalid", "the lock is not held");
#if ASTRALA_WINDOWS
    LARGE_INTEGER zero{};
    if (::SetFilePointerEx(win::to_handle(fd_.get()), zero, nullptr, FILE_BEGIN) == 0 ||
        ::SetEndOfFile(win::to_handle(fd_.get())) == 0) {
        return fail("io", "cannot write the lock file: " + win::last_error_text());
    }
#else
    if (::ftruncate(fd_.get(), 0) != 0 || ::lseek(fd_.get(), 0, SEEK_SET) != 0) {
        return fail("io", std::format("cannot write the lock file: {}", std::strerror(errno)));
    }
#endif
    return write_all(fd_.get(), text, std::chrono::milliseconds(1000));
}

std::filesystem::path gpu_lock_path(const std::filesystem::path& repo_root) {
    return repo_root / ".test-data" / "gpu.lock";
}

}   // namespace astrala::proc
