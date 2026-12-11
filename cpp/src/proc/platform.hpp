// Private: the operating-system specific pieces of astrala_proc behind one small interface.
//   platform_apple.cpp   macOS (kqueue EVFILT_PROC, libproc, _NSGetExecutablePath, _NSGetEnviron)
//   platform_linux.cpp   Linux (pidfd + poll, /proc, environ)
// A Windows port adds its own file.
#pragma once

#include <sys/resource.h>
#include <sys/types.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <vector>

#include "astrala/base/result.hpp"
#include "astrala/proc/process.hpp"

namespace astrala::proc::detail {

// The NULL-terminated NAME=value array of this process.
[[nodiscard]] char** environment_array() noexcept;

// The direct children of `parent` (pids > 1).
[[nodiscard]] std::vector<pid_t> children_of(pid_t parent);

// Absolute (not yet canonical) path of the running executable.
[[nodiscard]] Result<std::filesystem::path> executable_path();

// ru_maxrss of wait4() in bytes (macOS reports bytes, Linux kilobytes).
[[nodiscard]] std::uint64_t maxrss_bytes(const struct rusage& ru) noexcept;

// Makes the write end of a pipe never raise SIGPIPE (macOS: F_SETNOSIGPIPE on the descriptor; Linux: SIGPIPE is
// ignored process-wide once, if it still has its default action; children get default dispositions from spawn).
void no_sigpipe(int fd) noexcept;

// Runs `fn` (a posix_spawn call) on a thread that lives as long as the process, and returns its result. Linux: the
// death signal bubblewrap sets with --die-with-parent (PR_SET_PDEATHSIG) fires when the *thread* that started it
// ends, so a sandbox started from a short-lived worker thread would be killed with that thread. macOS: calls fn.
[[nodiscard]] int on_lasting_thread(const std::function<int()>& fn);

// Kernel notification of process exits (macOS kqueue NOTE_EXIT, Linux pidfd). An exit counts as soon as the process
// is a zombie. Works for any process this user may see, not only children.
class ExitWatch {
public:
    ExitWatch() noexcept;
    ExitWatch(const ExitWatch&) = delete;
    ExitWatch& operator=(const ExitWatch&) = delete;
    ExitWatch(ExitWatch&&) noexcept = default;
    ExitWatch& operator=(ExitWatch&&) noexcept = default;
    ~ExitWatch() = default;

    // Starts watching `pid`; false if the kernel refused (the caller then polls).
    bool add(pid_t pid) noexcept;
    // False when no notification mechanism could be set up at all.
    [[nodiscard]] bool valid() const noexcept;
    // Sleeps up to `timeout` for an exit; the pid that exited, or nullopt on timeout. On Linux an exited pid keeps
    // being reported (level-triggered); on macOS each exit is reported once.
    [[nodiscard]] std::optional<pid_t> wait(std::chrono::milliseconds timeout) noexcept;

private:
    UniqueFd queue_;                                   // macOS: the kqueue
    std::vector<std::pair<pid_t, UniqueFd>> pidfds_;   // Linux: one pidfd per pid
};

}   // namespace astrala::proc::detail

namespace astrala::proc::detail {

// Creates `path` exclusively (mode 0600, no symlink followed) and writes `bytes` to it. Error "io".
[[nodiscard]] Status write_new_private_file(const std::filesystem::path& path, std::string_view bytes);

}   // namespace astrala::proc::detail
