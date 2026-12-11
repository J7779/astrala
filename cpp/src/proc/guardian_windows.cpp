// Windows: the guardian and the server's watch on its parent (see guardian.hpp).
//
// On Windows every child already lives in a job object that is closed (and its processes killed) when the server ends
// however it ends, so the guardian is a second line only: it waits on both process handles and, when the parent went
// first, ends the child (Windows has no SIGTERM: TerminateProcess, reported as SIGTERM). The exec-limits trampoline
// does not exist on Windows: Process::spawn sets the limits through the job object.
#include <windows.h>

#include <array>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
#include <span>
#include <thread>
#include <vector>

#include "astrala/proc/guardian.hpp"
#include "process_windows.hpp"
#include "win_util.hpp"

namespace astrala::proc {
namespace {

std::optional<pid_t> parse_pid(std::string_view s) noexcept {
    if (s.empty() || s.size() > 10) return std::nullopt;
    for (const char c : s) {
        if (c < '0' || c > '9') return std::nullopt;
    }
    long long v = 0;
    const auto r = std::from_chars(s.data(), s.data() + s.size(), v);
    if (r.ec != std::errc() || v <= 1 || v > 0xFFFFFFFFLL || !std::in_range<pid_t>(v)) return std::nullopt;
    return static_cast<pid_t>(v);
}

win::Handle open_for(pid_t pid, DWORD access) {
    if (pid <= 0 || pid > 0xFFFFFFFFLL) return {};
    return win::Handle(::OpenProcess(access, FALSE, static_cast<DWORD>(pid)));
}

// guardian.py stop(): here the child is ended at once (no gentle request exists), then waited for.
void stop_child(HANDLE child) {
    if (::WaitForSingleObject(child, 0) == WAIT_OBJECT_0) return;
    (void)::TerminateProcess(child, detail::ended_exit_code(SIGTERM));
    (void)::WaitForSingleObject(child, static_cast<DWORD>(kGuardianGrace.count() + kGuardianKillWait.count()));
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
    if (mode == kExecLimitsMode) {
        std::fputs("astrala: the exec-limits mode does not exist on Windows (limits are set through the job object)\n", stderr);
        return 127;
    }
    return std::nullopt;
}

int run_guardian(pid_t parent, pid_t child) {
    if (parent <= 1 || child <= 1) return 2;
    win::Handle p = open_for(parent, SYNCHRONIZE);
    win::Handle c = open_for(child, SYNCHRONIZE | PROCESS_TERMINATE);
    if (!c.valid()) return 0;          // the child is gone (or not ours to stop)
    if (!p.valid()) {                  // the parent is gone already
        stop_child(c.get());
        return 0;
    }
    const std::array<HANDLE, 2> both = {p.get(), c.get()};
    const DWORD w = ::WaitForMultipleObjects(2, both.data(), FALSE, INFINITE);
    if (w == WAIT_OBJECT_0) stop_child(c.get());   // the parent went first
    return 0;
}

Result<std::filesystem::path> current_executable() {
    std::wstring buf(MAX_PATH, L'\0');
    while (true) {
        const DWORD n = ::GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (n == 0) return fail("io", "cannot resolve the running executable: " + win::last_error_text());
        if (n < buf.size()) {
            buf.resize(n);
            break;
        }
        if (buf.size() >= 32768) return fail("io", "cannot resolve the running executable");
        buf.resize(buf.size() * 2);
    }
    std::error_code ec;
    auto p = std::filesystem::canonical(std::filesystem::path(buf), ec);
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
    o.argv = {exe.string(), std::string(kGuardianMode), std::to_string(::GetCurrentProcessId()), std::to_string(child)};
    o.group = Group::new_session;
    return Process::spawn(o);
}

std::optional<pid_t> parent_pid_from_env() {
    const char* raw = std::getenv("ASTRALA_PARENT_PID");
    if (raw == nullptr) return std::nullopt;
    return parse_pid(std::string_view(raw, ::strnlen(raw, 32)));
}

ParentWatch::ParentWatch(pid_t pid, std::function<void()> on_gone, std::chrono::milliseconds poll)
    : thread_([pid, cb = std::move(on_gone), poll](std::stop_token stop) {
          win::Handle h = open_for(pid, SYNCHRONIZE);
          auto last_check = std::chrono::steady_clock::now() - poll;
          while (!stop.stop_requested()) {
              if (h.valid()) {
                  // Short waits so that destruction (stop request) is never delayed by more than ~100 ms.
                  if (::WaitForSingleObject(h.get(), 100) == WAIT_OBJECT_0) {
                      if (cb) cb();
                      return;
                  }
                  continue;
              }
              const auto now = std::chrono::steady_clock::now();
              if (now - last_check >= poll) {
                  last_check = now;
                  if (!pid_alive(pid)) {
                      if (cb) cb();
                      return;
                  }
              }
              std::this_thread::sleep_for(std::chrono::milliseconds(100));
          }
      }) {}

}   // namespace astrala::proc
