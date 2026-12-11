// Linux pieces of astrala_proc (see platform.hpp): pidfd + poll, /proc, environ.
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstring>
#include <fstream>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#include "platform.hpp"

extern char** environ;   // NOLINT: the C library's environment array (unistd.h declares it only with _GNU_SOURCE)

namespace astrala::proc::detail {
namespace {

std::optional<pid_t> to_pid(std::string_view s) noexcept {
    if (s.empty() || s.size() > 10) return std::nullopt;
    long long v = 0;
    const auto r = std::from_chars(s.data(), s.data() + s.size(), v);
    if (r.ec != std::errc() || r.ptr != s.data() + s.size() || v <= 1 || !std::in_range<pid_t>(v)) return std::nullopt;
    return static_cast<pid_t>(v);
}

// The parent pid from /proc/<pid>/stat: "pid (comm) state ppid ..."; comm may contain spaces and parentheses, so
// the fields start after the LAST ')'.
std::optional<pid_t> parent_of(std::string_view pid_dir) {
    std::ifstream in("/proc/" + std::string(pid_dir) + "/stat");
    std::string line;
    if (!in || !std::getline(in, line)) return std::nullopt;
    const auto close = line.rfind(')');
    if (close == std::string::npos || close + 4 > line.size()) return std::nullopt;
    std::string_view rest(line);
    rest.remove_prefix(close + 2);                // "<state> <ppid> ..."
    const auto sp = rest.find(' ');
    if (sp == std::string_view::npos) return std::nullopt;
    rest.remove_prefix(sp + 1);
    const auto end = rest.find(' ');
    const auto field = rest.substr(0, end);
    long long v = 0;
    const auto r = std::from_chars(field.data(), field.data() + field.size(), v);
    if (r.ec != std::errc() || !std::in_range<pid_t>(v)) return std::nullopt;
    return static_cast<pid_t>(v);
}

int pidfd_open(pid_t pid) noexcept {
#ifdef SYS_pidfd_open
    return static_cast<int>(::syscall(SYS_pidfd_open, pid, 0));
#else
    (void)pid;
    errno = ENOSYS;
    return -1;
#endif
}

}   // namespace

char** environment_array() noexcept { return environ; }

std::vector<pid_t> children_of(pid_t parent) {
    std::vector<pid_t> out;
    if (parent <= 0) return out;
    // Fast path: /proc/<pid>/task/<tid>/children (CONFIG_PROC_CHILDREN) lists the children of each thread.
    const std::string task_dir = "/proc/" + std::to_string(parent) + "/task";
    bool have_children_files = false;
    if (DIR* d = ::opendir(task_dir.c_str())) {
        while (const dirent* e = ::readdir(d)) {
            const std::string_view name(e->d_name);
            if (name == "." || name == "..") continue;
            std::ifstream in(task_dir + "/" + std::string(name) + "/children");
            if (!in) continue;
            have_children_files = true;
            std::string tok;
            while (in >> tok) {
                if (auto p = to_pid(tok); p && std::ranges::find(out, *p) == out.end()) out.push_back(*p);
            }
        }
        ::closedir(d);
    }
    if (have_children_files) return out;
    // Fallback: scan every process for its parent pid.
    out.clear();
    if (DIR* d = ::opendir("/proc")) {
        while (const dirent* e = ::readdir(d)) {
            const auto p = to_pid(e->d_name);
            if (!p) continue;
            if (parent_of(e->d_name) == parent) out.push_back(*p);
        }
        ::closedir(d);
    }
    return out;
}

Result<std::filesystem::path> executable_path() {
    std::error_code ec;
    auto p = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (ec || p.empty() || !p.is_absolute()) return fail("io", "cannot find the running executable");
    return p;
}

std::uint64_t maxrss_bytes(const struct rusage& ru) noexcept {
    return ru.ru_maxrss > 0 ? static_cast<std::uint64_t>(ru.ru_maxrss) * 1024u : 0;   // kilobytes on Linux
}

void no_sigpipe(int) noexcept {
    // Linux has no per-descriptor switch for pipes: ignore SIGPIPE in this process once (writes then fail with EPIPE,
    // which every writer of ours handles). Left alone if the program installed its own handler.
    static std::once_flag once;
    std::call_once(once, [] {
        struct sigaction old {};
        if (::sigaction(SIGPIPE, nullptr, &old) == 0 && old.sa_handler == SIG_DFL) {
            struct sigaction ign {};
            ign.sa_handler = SIG_IGN;
            sigemptyset(&ign.sa_mask);
            (void)::sigaction(SIGPIPE, &ign, nullptr);
        }
    });
}

ExitWatch::ExitWatch() noexcept = default;

bool ExitWatch::add(pid_t pid) noexcept {
    const int fd = pidfd_open(pid);
    if (fd < 0) return false;
    (void)::fcntl(fd, F_SETFD, FD_CLOEXEC);
    pidfds_.emplace_back(pid, UniqueFd(fd));
    return true;
}

bool ExitWatch::valid() const noexcept { return !pidfds_.empty(); }

std::optional<pid_t> ExitWatch::wait(std::chrono::milliseconds timeout) noexcept {
    if (pidfds_.empty()) return std::nullopt;
    std::vector<pollfd> fds;
    fds.reserve(pidfds_.size());
    for (const auto& [pid, fd] : pidfds_) fds.push_back(pollfd{fd.get(), POLLIN, 0});
    const auto ms = std::clamp<std::chrono::milliseconds::rep>(timeout.count(), 0, 60'000);
    const int n = ::poll(fds.data(), static_cast<nfds_t>(fds.size()), static_cast<int>(ms));
    if (n <= 0) return std::nullopt;
    for (std::size_t i = 0; i < fds.size(); ++i) {
        if ((fds[i].revents & (POLLIN | POLLHUP | POLLERR)) != 0) return pidfds_[i].first;
    }
    return std::nullopt;
}

}   // namespace astrala::proc::detail

namespace astrala::proc::detail {

int on_lasting_thread(const std::function<int()>& fn) {
    struct Spawner {
        std::mutex mu;
        std::condition_variable cv;
        const std::function<int()>* job = nullptr;
        std::uint64_t asked = 0, done = 0;
        int result = 0;
    };
    // Never destroyed and never joined: the thread must outlive every sandbox it starts, i.e. the process.
    static Spawner* const s = [] {
        auto* sp = new Spawner;
        std::thread([sp] {
            std::unique_lock lock(sp->mu);
            for (;;) {
                sp->cv.wait(lock, [sp] { return sp->asked != sp->done; });
                sp->result = (*sp->job)();
                ++sp->done;
                sp->cv.notify_all();
            }
        }).detach();
        return sp;
    }();
    static std::mutex one_at_a_time;
    std::lock_guard serial(one_at_a_time);
    std::unique_lock lock(s->mu);
    s->job = &fn;
    const std::uint64_t ticket = ++s->asked;
    s->cv.notify_all();
    s->cv.wait(lock, [&] { return s->done == ticket; });
    s->job = nullptr;
    return s->result;
}

}   // namespace astrala::proc::detail
