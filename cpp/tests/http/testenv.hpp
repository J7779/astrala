// Small POSIX calls the tests use, for Windows too (cpp/tests/http/testenv.hpp, included as "http/testenv.hpp"):
//   setenv() / unsetenv()   Windows: the POSIX names over _putenv_s() (which also updates the process environment
//                           block that GetEnvironmentVariableW and child processes see)
//   test_pid()              getpid() / _getpid()
//   test_set_mtime()        utimes(): access and modification time of a file, in Unix seconds
//   test_chmod()            chmod(): the permission bits of a file (Windows: std::filesystem::permissions, which only
//                           keeps or clears the read-only attribute)
//   test_kill0()            kill(pid, 0): whether a process exists
// On macOS / Linux the first two are the system functions themselves.
#pragma once

#include <cstdlib>
#include <filesystem>
#include <string>

#if ASTRALA_WINDOWS
#include <windows.h>
#include <process.h>
#else
#include <signal.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#endif

#if ASTRALA_WINDOWS
#include "db/win_posix.hpp"   // setenv / unsetenv (one definition for every test header)
#endif

inline int test_pid() noexcept {
#if ASTRALA_WINDOWS
    return ::_getpid();
#else
    return static_cast<int>(::getpid());
#endif
}

// True on success. `path` is UTF-8.
inline bool test_set_mtime(const std::string& path, double unix_seconds) {
#if ASTRALA_WINDOWS
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, path.data(), static_cast<int>(path.size()), nullptr, 0);
    std::wstring w(static_cast<std::size_t>(n > 0 ? n : 0), L'\0');
    if (n > 0) (void)::MultiByteToWideChar(CP_UTF8, 0, path.data(), static_cast<int>(path.size()), w.data(), n);
    const HANDLE h = ::CreateFileW(w.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    const auto ticks = static_cast<unsigned long long>(unix_seconds * 1e7) + 116444736000000000ull;
    FILETIME ft{static_cast<DWORD>(ticks & 0xFFFFFFFFu), static_cast<DWORD>(ticks >> 32)};
    const bool ok = ::SetFileTime(h, nullptr, &ft, &ft) != 0;
    ::CloseHandle(h);
    return ok;
#else
    const timeval tv[2] = {{static_cast<time_t>(unix_seconds), 0}, {static_cast<time_t>(unix_seconds), 0}};
    return ::utimes(path.c_str(), tv) == 0;
#endif
}

// chmod(path, mode): 0 on success, -1 on failure.
inline int test_chmod(const std::filesystem::path& p, unsigned mode) {
#if ASTRALA_WINDOWS
    std::error_code ec;
    std::filesystem::permissions(p, static_cast<std::filesystem::perms>(mode), std::filesystem::perm_options::replace, ec);
    return ec ? -1 : 0;
#else
    return ::chmod(p.c_str(), static_cast<mode_t>(mode));
#endif
}

// kill(pid, 0): 0 while process `pid` exists, else -1 (Windows: a process that has not exited yet).
inline int test_kill0(long long pid) noexcept {
#if ASTRALA_WINDOWS
    if (pid <= 0 || pid > 0xFFFFFFFFLL) return -1;
    const HANDLE h = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
    if (h == nullptr) return ::GetLastError() == ERROR_ACCESS_DENIED ? 0 : -1;   // EPERM: it exists
    DWORD code = 0;
    const bool running = ::GetExitCodeProcess(h, &code) != 0 && code == STILL_ACTIVE;
    ::CloseHandle(h);
    return running ? 0 : -1;
#else
    return ::kill(static_cast<pid_t>(pid), 0);
#endif
}
