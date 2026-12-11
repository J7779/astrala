// Shared helpers of the proc tests.
#pragma once

#include <unistd.h>

#include <chrono>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include "astrala/proc/line_reader.hpp"
#include "astrala/proc/process.hpp"
#include "test.hpp"

namespace proctest {

// A build path. Cross-compiled Windows tests run under Wine, where the Linux build paths ("/b/...") are on drive Z:.
inline std::string native_path(std::string p) {
#if ASTRALA_WINDOWS
    if (!p.empty() && p.front() == '/') p = "Z:" + p;
#endif
    return p;
}
inline std::filesystem::path repo() { return std::filesystem::path(native_path(ASTRALA_REPO_ROOT)); }
// The child program (fixtures/child.cpp; child_windows.cpp on Windows): `astrala-test-proc-child <mode> args...`.
inline std::string child_program() { return native_path(ASTRALA_PROC_CHILD); }
inline std::filesystem::path scratch() {
    auto p = repo() / ".test-data/cpp-proc";
    std::filesystem::create_directories(p);
    return p;
}

// SpawnOptions for `astrala-test-proc-child <mode> args...` with a minimal environment.
inline astrala::proc::SpawnOptions py(std::vector<std::string> args) {
    astrala::proc::SpawnOptions o;
    o.argv = {child_program()};
    o.argv.insert(o.argv.end(), args.begin(), args.end());
    o.env = astrala::proc::Environment::engine();
    return o;
}

// All output of a pipe until EOF (bounded by the timeout).
inline std::string read_all(astrala::proc::UniqueFd fd, std::chrono::milliseconds timeout = std::chrono::seconds(30)) {
    astrala::proc::LineReader r(std::move(fd), {.max_line = 1 << 20, .max_total = 64 << 20, .split_on_cr = false});
    std::string out;
    while (true) {
        auto line = r.next(timeout);
        if (!line || !*line) break;
        out += (*line)->text;
        out += '\n';
    }
    return out;
}

// Waits until no process with this pid exists.
inline bool gone_within(pid_t pid, std::chrono::milliseconds limit) {
    const auto end = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < end) {
        if (!astrala::proc::pid_alive(pid)) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return !astrala::proc::pid_alive(pid);
}

// Children of this test process that still exist (zombies included).
inline std::size_t my_children() { return astrala::proc::child_pids(getpid()).size(); }

inline std::vector<pid_t> parse_pids(const std::string& s) {
    std::vector<pid_t> out;
    std::size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && (s[i] < '0' || s[i] > '9')) ++i;
        long v = 0;
        bool any = false;
        while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
            v = v * 10 + (s[i] - '0');
            any = true;
            ++i;
        }
        if (any) out.push_back(static_cast<pid_t>(v));
    }
    return out;
}

}   // namespace proctest
