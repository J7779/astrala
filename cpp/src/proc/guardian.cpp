// Guardian and parent watch; the exec-limits trampoline.
// Matches: astrala/guardian.py (watch, stop, alive), astrala/providers/llamacpp.py (guardian started with
// start_new_session and no streams), server.py _watch_parent() (ASTRALA_PARENT_PID), astrala/interpreter.py
// (setrlimit CPU soft/hard+1, FSIZE, NOFILE, CORE 0).
#include <signal.h>
#include <sys/resource.h>
#include <unistd.h>

#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
#include <span>
#include <thread>
#include <vector>

#include "astrala/proc/guardian.hpp"
#include "platform.hpp"

namespace astrala::proc {
namespace {

std::optional<pid_t> parse_pid(std::string_view s) noexcept {
    if (s.empty() || s.size() > 10) return std::nullopt;
    for (const char c : s) {
        if (c < '0' || c > '9') return std::nullopt;
    }
    long long v = 0;
    const auto r = std::from_chars(s.data(), s.data() + s.size(), v);
    if (r.ec != std::errc() || v <= 1 || !std::in_range<pid_t>(v)) return std::nullopt;
    return static_cast<pid_t>(v);
}

std::optional<std::uint64_t> parse_limit(std::string_view s) noexcept {
    if (s == "-") return std::nullopt;
    std::uint64_t v = 0;
    const auto r = std::from_chars(s.data(), s.data() + s.size(), v);
    if (r.ec != std::errc() || r.ptr != s.data() + s.size()) return std::nullopt;
    return v;
}

// Sleeps until `pid` exits or `timeout` passes; true if it is gone.
bool wait_gone(pid_t pid, std::chrono::milliseconds timeout) {
    const auto end = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < end) {
        if (!pid_alive(pid)) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return !pid_alive(pid);
}

// guardian.py stop(): SIGTERM, wait, SIGKILL, wait. A child that leads its own group is stopped with its group.
void stop_child(pid_t child) {
    const bool leads_group = ::getpgid(child) == child;
    for (const auto& [sig, wait] : {std::pair{SIGTERM, kGuardianGrace}, std::pair{SIGKILL, kGuardianKillWait}}) {
        const int rc = leads_group ? ::killpg(child, sig) : ::kill(child, sig);
        if (rc != 0 && errno == ESRCH) return;
        if (wait_gone(child, wait)) {
            if (leads_group) (void)::killpg(child, SIGKILL);   // stragglers of the group
            return;
        }
    }
}

int exec_limits(std::span<char*> args) {
    // args: <cpu> <fsize> <nofile> <core> -- <path> <argv0> <args...>
    if (args.size() < 7 || std::string_view(args[4]) != "--") {
        std::fputs("astrala: invalid exec-limits arguments\n", stderr);
        return 127;
    }
    const auto set = [](int resource, std::uint64_t soft, std::uint64_t hard) {
        struct rlimit rl {};
        rl.rlim_cur = soft;
        rl.rlim_max = hard;
        return ::setrlimit(resource, &rl) == 0;
    };
    bool ok = true;
    if (auto cpu = parse_limit(args[0])) ok = ok && set(RLIMIT_CPU, *cpu, *cpu + 1);
    if (auto fs = parse_limit(args[1])) ok = ok && set(RLIMIT_FSIZE, *fs, *fs);
    if (auto nf = parse_limit(args[2])) ok = ok && set(RLIMIT_NOFILE, *nf, *nf);
    if (std::string_view(args[3]) == "0") ok = ok && set(RLIMIT_CORE, 0, 0);
    if (!ok) {
        std::fputs(std::format("astrala: setrlimit failed: {}\n", std::strerror(errno)).c_str(), stderr);
        return 127;
    }
    // C API boundary: execv takes the NULL-terminated argument array that follows <path> (argv[argc] is NULL).
    const auto exec_args = args.subspan(6);
    std::vector<char*> argv(exec_args.begin(), exec_args.end());
    argv.push_back(nullptr);
    ::execv(args[5], argv.data());
    std::fputs(std::format("astrala: cannot start {}: {}\n", args[5], std::strerror(errno)).c_str(), stderr);
    return 127;
}

}   // namespace

std::optional<int> run_builtin_mode(int argc, char** argv) {
    if (argc < 2 || argv == nullptr || argv[1] == nullptr) return std::nullopt;
    const std::span<char*> args(argv, static_cast<std::size_t>(argc));
    const std::string_view mode(args[1]);
    if (mode == kGuardianMode) {
        if (args.size() != 4) return 2;
        const auto parent = parse_pid(args[2]);
        const auto child = parse_pid(args[3]);
        if (!parent || !child) return 2;
        return run_guardian(*parent, *child);
    }
    if (mode == kExecLimitsMode) return exec_limits(args.subspan(2));
    return std::nullopt;
}

int run_guardian(pid_t parent, pid_t child) {
    if (parent <= 1 || child <= 1) return 2;
    (void)::signal(SIGINT, SIG_IGN);    // Ctrl-C in the terminal is the server's business
    (void)::signal(SIGHUP, SIG_IGN);
    bool parent_gone = false;
    detail::ExitWatch watch;
    const bool watching = watch.add(parent) && watch.add(child);
    if (watching) {
        while (!parent_gone && pid_alive(parent) && pid_alive(child)) {
            const auto who = watch.wait(std::chrono::seconds(30));
            if (who == parent) parent_gone = true;   // a zombie for a moment
            else if (who == child) return 0;
        }
    }
    while (!parent_gone && pid_alive(parent) && pid_alive(child)) {   // fallback (also covers a registration race)
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    if (pid_alive(child) && (parent_gone || !pid_alive(parent))) stop_child(child);
    return 0;
}

Result<std::filesystem::path> current_executable() {
    auto raw = detail::executable_path();
    if (!raw) return std::unexpected(raw.error());
    std::error_code ec;
    auto p = std::filesystem::canonical(*raw, ec);
    if (ec) return fail("io", "cannot resolve the running executable");
    return p;
}

Result<Process> launch_guardian(pid_t child, std::filesystem::path exe) {
    if (child <= 1) return fail("invalid", "invalid child pid");
    if (exe.empty()) {
        auto self = current_executable();
        if (!self) return std::unexpected(self.error());
        exe = *self;
    }
    SpawnOptions o;
    o.argv = {exe.string(), std::string(kGuardianMode), std::to_string(::getpid()), std::to_string(child)};
    o.group = Group::new_session;   // not in the server's group: survives a kill of the server's group
    return Process::spawn(o);
}

std::optional<pid_t> parent_pid_from_env() {
    const char* raw = std::getenv("ASTRALA_PARENT_PID");
    if (raw == nullptr) return std::nullopt;
    return parse_pid(std::string_view(raw, ::strnlen(raw, 32)));
}

ParentWatch::ParentWatch(pid_t pid, std::function<void()> on_gone, std::chrono::milliseconds poll)
    : thread_([pid, cb = std::move(on_gone), poll](std::stop_token stop) {
          detail::ExitWatch watch;
          const bool watching = watch.add(pid);
          auto last_check = std::chrono::steady_clock::now() - poll;
          while (!stop.stop_requested()) {
              const auto now = std::chrono::steady_clock::now();
              if (now - last_check >= poll) {
                  last_check = now;
                  if (!pid_alive(pid)) {
                      if (cb) cb();
                      return;
                  }
              }
              // Short sleeps so that destruction (stop request) is never delayed by more than ~100 ms.
              if (watching) {
                  if (watch.wait(std::chrono::milliseconds(100)) == pid) {
                      if (cb) cb();   // the exit event counts even while the process lingers as a zombie
                      return;
                  }
              } else {
                  std::this_thread::sleep_for(std::chrono::milliseconds(100));
              }
          }
      }) {}

}   // namespace astrala::proc
