// astrala::cdp internal: the operating-system pieces of launching and stopping the browser.
//   os_apple.cpp (libproc, F_SETNOSIGPIPE, POSIX_SPAWN_CLOEXEC_DEFAULT)   os_linux.cpp (/proc, closefrom)
#pragma once

#if ASTRALA_WINDOWS
#error "os.hpp is POSIX only (Windows: Browser::launch is unavailable)"
#endif
#include <spawn.h>
#include <sys/types.h>

#include <vector>

namespace astrala::cdp::os {

// Every process in process group `pgid` (at most `max`).
[[nodiscard]] std::vector<pid_t> group_pids(pid_t pgid, std::size_t max);
// The direct children of `parent` (at most `max`).
[[nodiscard]] std::vector<pid_t> child_pids(pid_t parent, std::size_t max);
// The write end of the command pipe never raises SIGPIPE (Linux: SIGPIPE ignored process-wide once, if default).
void no_sigpipe(int fd) noexcept;
// Spawn flags and the last file action so that no descriptor above `last_kept` reaches the browser.
[[nodiscard]] short spawn_flags(short flags) noexcept;
[[nodiscard]] int close_above(posix_spawn_file_actions_t* fa, int last_kept) noexcept;

}   // namespace astrala::cdp::os
