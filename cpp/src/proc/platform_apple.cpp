// macOS pieces of astrala_proc (see platform.hpp).
#include <crt_externs.h>
#include <fcntl.h>
#include <libproc.h>
#include <mach-o/dyld.h>
#include <sys/event.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <utility>

#include "platform.hpp"

namespace astrala::proc::detail {

char** environment_array() noexcept { return *_NSGetEnviron(); }

// C API boundary: proc_listpids fills an int array and returns the bytes used.
std::vector<pid_t> children_of(pid_t parent) {
    std::vector<pid_t> buf(256);
    for (int attempt = 0; attempt < 6; ++attempt) {
        const auto bytes_avail = buf.size() * sizeof(pid_t);
        if (!std::in_range<int>(bytes_avail)) break;
        const int used = ::proc_listpids(PROC_PPID_ONLY, static_cast<std::uint32_t>(parent), buf.data(),
                                         static_cast<int>(bytes_avail));
        if (used <= 0) return {};
        const auto n = static_cast<std::size_t>(used) / sizeof(pid_t);
        if (n < buf.size()) {
            buf.resize(n);
            std::erase_if(buf, [](pid_t p) { return p <= 1; });
            return buf;
        }
        buf.resize(buf.size() * 4);
    }
    return {};
}

Result<std::filesystem::path> executable_path() {
    std::uint32_t size = 0;
    (void)::_NSGetExecutablePath(nullptr, &size);
    if (size == 0 || size > 64 * 1024) return fail("io", "cannot find the running executable");
    std::vector<char> buf(size + 1, '\0');
    if (::_NSGetExecutablePath(buf.data(), &size) != 0) return fail("io", "cannot find the running executable");
    return std::filesystem::path(std::string(buf.data(), ::strnlen(buf.data(), buf.size())));
}

std::uint64_t maxrss_bytes(const struct rusage& ru) noexcept {
    return ru.ru_maxrss > 0 ? static_cast<std::uint64_t>(ru.ru_maxrss) : 0;   // bytes on macOS
}

void no_sigpipe(int fd) noexcept { (void)::fcntl(fd, F_SETNOSIGPIPE, 1); }

ExitWatch::ExitWatch() noexcept {
    const int kq = ::kqueue();
    if (kq >= 0) {
        queue_.reset(kq);
        (void)::fcntl(kq, F_SETFD, FD_CLOEXEC);
    }
}

bool ExitWatch::add(pid_t pid) noexcept {
    if (!queue_.valid()) return false;
    struct kevent ev {};
    EV_SET(&ev, static_cast<uintptr_t>(pid), EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, nullptr);
    return ::kevent(queue_.get(), &ev, 1, nullptr, 0, nullptr) == 0;
}

bool ExitWatch::valid() const noexcept { return queue_.valid(); }

std::optional<pid_t> ExitWatch::wait(std::chrono::milliseconds timeout) noexcept {
    if (!queue_.valid()) return std::nullopt;
    struct timespec ts {};
    ts.tv_sec = static_cast<time_t>(timeout.count() / 1000);
    ts.tv_nsec = static_cast<long>((timeout.count() % 1000) * 1'000'000);
    struct kevent got {};
    if (::kevent(queue_.get(), nullptr, 0, &got, 1, &ts) > 0 && (got.fflags & NOTE_EXIT) != 0) {
        return static_cast<pid_t>(got.ident);
    }
    return std::nullopt;
}

int on_lasting_thread(const std::function<int()>& fn) { return fn(); }

}   // namespace astrala::proc::detail
