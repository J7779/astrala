// Private (Windows only): how astrala_proc reports a process it ended (process_windows.cpp, guardian_windows.cpp,
// sandbox_windows.cpp).
#pragma once

#if !ASTRALA_WINDOWS
#error "process_windows.hpp is for Windows builds only"
#endif

#include <windows.h>

#include "astrala/proc/process.hpp"

namespace astrala::proc::detail {

// Windows has no signals. A process that astrala_proc ends "with signal N" is terminated with exit code
// kEndedBase | N, and that code is reported back as ExitStatus{.signal = N}. The base has the NTSTATUS "customer"
// and error bits set, so no ordinary program exit code looks like it.
inline constexpr DWORD kEndedBase = 0xE0A50000u;
[[nodiscard]] DWORD ended_exit_code(int sig) noexcept;
[[nodiscard]] ExitStatus decode_exit_code(DWORD code) noexcept;
// SIGTERM, SIGKILL, SIGINT, SIGBREAK: the signals that end a process (all of them end it at once on Windows).
[[nodiscard]] bool is_ending_signal(int sig) noexcept;

}   // namespace astrala::proc::detail
