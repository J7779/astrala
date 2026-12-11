// Children never outlive the server, even when the server is killed with SIGKILL; the server never outlives the
// Mac app that started it.
//
// The server binary has two tiny built-in modes, entered before anything else in main():
//
//     int main(int argc, char** argv) {
//         if (auto code = astrala::proc::run_builtin_mode(argc, argv)) return *code;
//         ...
//     }
//
//   <server> --astrala-guardian <parent pid> <child pid>
//        sleeps in the kernel (kqueue EVFILT_PROC NOTE_EXIT) until either process exits; if the parent went first it
//        stops the child (SIGTERM, 6 s, SIGKILL; the child's whole group if it leads one). astrala/guardian.py.
//   <server> --astrala-exec-limits <cpu|-> <fsize|-> <nofile|-> <0|-> -- <path> <argv0> <args...>
//        applies setrlimit and execs <path> (posix_spawn cannot set resource limits). Used by Process::spawn.
//
// Python reference: astrala/guardian.py, astrala/providers/llamacpp.py (guardian launch), server.py _watch_parent().
#pragma once

#include <sys/types.h>

#include <chrono>
#include <filesystem>
#include <functional>
#include <optional>
#include <string_view>
#include <thread>

#include "astrala/base/result.hpp"
#include "astrala/proc/process.hpp"

namespace astrala::proc {

inline constexpr std::string_view kGuardianMode = "--astrala-guardian";
inline constexpr std::string_view kExecLimitsMode = "--astrala-exec-limits";
// guardian.py stop(): SIGTERM, wait up to 6 s, SIGKILL, wait up to 2 s.
inline constexpr std::chrono::milliseconds kGuardianGrace{6000};
inline constexpr std::chrono::milliseconds kGuardianKillWait{2000};
// server.py _watch_parent() checks every 2 s (here the kernel event wakes us at once; this is the fallback poll).
inline constexpr std::chrono::milliseconds kParentPollInterval{2000};

// If argv names a built-in mode, runs it and returns the process exit code; std::nullopt otherwise.
[[nodiscard]] std::optional<int> run_builtin_mode(int argc, char** argv);

// Watches `parent` and `child`; when the parent exits first, stops the child (its group if it leads one).
// Returns when either is gone. Exit code 0; 2 for invalid pids.
int run_guardian(pid_t parent, pid_t child);

// Starts `<exe> --astrala-guardian <this pid> <child>` in its own session with no streams and an empty environment.
// `exe` defaults to current_executable(). The returned Process may be dropped at any time (it is then killed).
[[nodiscard]] Result<Process> launch_guardian(pid_t child, std::filesystem::path exe = {});

// Absolute path of the running executable.
[[nodiscard]] Result<std::filesystem::path> current_executable();

// ASTRALA_PARENT_PID of this process if it is all digits and > 1 (server.py _watch_parent()).
[[nodiscard]] std::optional<pid_t> parent_pid_from_env();

// Calls `on_gone` once (on the watcher's own thread) when process `pid` no longer exists. Stops watching when
// destroyed. Use with parent_pid_from_env(): the server stops when the app that started it is gone.
class ParentWatch {
public:
    ParentWatch(pid_t pid, std::function<void()> on_gone, std::chrono::milliseconds poll = kParentPollInterval);
    ParentWatch(const ParentWatch&) = delete;
    ParentWatch& operator=(const ParentWatch&) = delete;
    ~ParentWatch() = default;   // the jthread requests stop and joins

private:
    std::jthread thread_;
};

}   // namespace astrala::proc
