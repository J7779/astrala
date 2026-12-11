// Linux pieces of launching the browser (see os.hpp): /proc scans, closefrom spawn action.
#include <dirent.h>
#include <signal.h>

#include <charconv>
#include <utility>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>

#include "os.hpp"

namespace astrala::cdp::os {
namespace {

std::optional<pid_t> to_pid(std::string_view s) {
    if (s.empty() || s.size() > 10) return std::nullopt;
    long long v = 0;
    const auto r = std::from_chars(s.data(), s.data() + s.size(), v);
    if (r.ec != std::errc() || r.ptr != s.data() + s.size() || v <= 0 || !std::in_range<pid_t>(v)) return std::nullopt;
    return static_cast<pid_t>(v);
}

// Field `index` (1-based after the command: 1 = state, 2 = ppid, 3 = pgrp) of /proc/<pid>/stat.
std::optional<pid_t> stat_field(std::string_view pid, int index) {
    std::ifstream in("/proc/" + std::string(pid) + "/stat");
    std::string line;
    if (!in || !std::getline(in, line)) return std::nullopt;
    const auto close = line.rfind(')');
    if (close == std::string::npos) return std::nullopt;
    std::string_view rest(line);
    rest.remove_prefix(std::min(rest.size(), close + 2));
    for (int i = 1; i < index; ++i) {
        const auto sp = rest.find(' ');
        if (sp == std::string_view::npos) return std::nullopt;
        rest.remove_prefix(sp + 1);
    }
    long long v = 0;
    const auto field = rest.substr(0, rest.find(' '));
    const auto r = std::from_chars(field.data(), field.data() + field.size(), v);
    if (r.ec != std::errc() || !std::in_range<pid_t>(v)) return std::nullopt;
    return static_cast<pid_t>(v);
}

std::vector<pid_t> scan(int index, pid_t value, std::size_t max) {
    std::vector<pid_t> out;
    if (DIR* d = ::opendir("/proc")) {
        while (const dirent* e = ::readdir(d)) {
            if (out.size() >= max) break;
            const auto p = to_pid(e->d_name);
            if (p && stat_field(e->d_name, index) == value) out.push_back(*p);
        }
        ::closedir(d);
    }
    return out;
}

}   // namespace

std::vector<pid_t> group_pids(pid_t pgid, std::size_t max) { return scan(3, pgid, max); }
std::vector<pid_t> child_pids(pid_t parent, std::size_t max) { return scan(2, parent, max); }

void no_sigpipe(int) noexcept {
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

short spawn_flags(short flags) noexcept { return flags; }

int close_above(posix_spawn_file_actions_t* fa, int last_kept) noexcept {
    return ::posix_spawn_file_actions_addclosefrom_np(fa, last_kept + 1);
}

}   // namespace astrala::cdp::os
