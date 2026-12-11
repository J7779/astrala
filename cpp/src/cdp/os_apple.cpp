// macOS pieces of launching the browser (see os.hpp).
#include <fcntl.h>
#include <libproc.h>

#include <algorithm>

#include "os.hpp"

namespace astrala::cdp::os {
namespace {

std::vector<pid_t> list_pids(int type, std::uint32_t arg, std::size_t max) {
    std::vector<pid_t> pids(max);
    const int bytes = ::proc_listpids(static_cast<std::uint32_t>(type), arg, pids.data(),
                                      static_cast<int>(pids.size() * sizeof(pid_t)));
    if (bytes <= 0) return {};
    pids.resize(static_cast<std::size_t>(bytes) / sizeof(pid_t));
    std::erase(pids, 0);
    return pids;
}

}   // namespace

std::vector<pid_t> group_pids(pid_t pgid, std::size_t max) {
    return list_pids(PROC_PGRP_ONLY, static_cast<std::uint32_t>(pgid), max);
}

std::vector<pid_t> child_pids(pid_t parent, std::size_t max) {
    std::vector<pid_t> kids(max);
    const int n = ::proc_listchildpids(parent, kids.data(), static_cast<int>(kids.size() * sizeof(pid_t)));
    if (n <= 0) return {};
    // proc_listchildpids returns a count of pids (not bytes) on macOS.
    kids.resize(std::min<std::size_t>(static_cast<std::size_t>(n), kids.size()));
    return kids;
}

void no_sigpipe(int fd) noexcept { (void)::fcntl(fd, F_SETNOSIGPIPE, 1); }

short spawn_flags(short flags) noexcept { return static_cast<short>(flags | POSIX_SPAWN_CLOEXEC_DEFAULT); }

int close_above(posix_spawn_file_actions_t*, int) noexcept { return 0; }   // POSIX_SPAWN_CLOEXEC_DEFAULT does it

}   // namespace astrala::cdp::os
