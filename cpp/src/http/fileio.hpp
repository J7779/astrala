// File helpers shared by the http library and its neighbours (private: callers add cpp/src/http to their include
// path). A file is a C runtime descriptor (int) on every platform; on Windows the helpers reach the Win32 handle
// behind it (_get_osfhandle) where the C runtime has no equivalent.
//
//   pread_at()          pread(): one positional read
//   write_some()        write(): one write
//   stat_fd()           regular-file check, size and modification time (seconds + nanoseconds)
//   open_read()         a read-only descriptor, not inherited; `nofollow` refuses a symlink (POSIX O_NOFOLLOW) or any
//                       reparse point (Windows: symlinks, junctions, mount points); Windows also refuses devices and
//                       alternate data streams ("name:stream")
//   create_temp()       mkostemp(): a new private file (0600 / a DACL for the current user and SYSTEM only) from a
//                       template ending in X characters, which are replaced
//   final_path()        Windows: the path of an open descriptor with every link resolved (GetFinalPathNameByHandleW)
#pragma once

#if !ASTRALA_WINDOWS
#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace astrala::fileio {

#if ASTRALA_WINDOWS
using ssize_type = std::ptrdiff_t;
#else
using ssize_type = ssize_t;
#endif

struct FileStat {
    bool regular = false;
    std::uint64_t size = 0;
    std::int64_t mtime_sec = 0;
    std::int64_t mtime_nsec = 0;
};

#if ASTRALA_WINDOWS

// Implemented in fileio_windows.cpp (no windows.h here: this header is included widely).
void* os_handle(int fd) noexcept;   // the Win32 HANDLE behind a C runtime descriptor
ssize_type pread_at(int fd, void* into, std::size_t len, std::uint64_t offset) noexcept;
ssize_type write_some(int fd, const void* data, std::size_t len) noexcept;
bool stat_fd(int fd, FileStat& out) noexcept;
// True when a name component would make Windows open something other than the file it names: an alternate data
// stream ("a:b"), a reserved device name (CON, NUL, AUX, PRN, COM1-9, LPT1-9, with or without an extension) or a
// trailing dot or space (stripped by Win32 path normalisation).
bool is_special_component(std::wstring_view c) noexcept;
// Any such component in the relative part of `p`, or a device or raw path prefix ("\\.\" or "\\?\").
bool has_special_component(const std::filesystem::path& p) noexcept;
int open_read(const std::filesystem::path& path, bool nofollow) noexcept;
int create_temp(std::string& tmpl) noexcept;
std::optional<std::filesystem::path> final_path(int fd);
std::optional<std::filesystem::path> final_path(const std::filesystem::path& p);   // without keeping it open

#else

inline ssize_type pread_at(int fd, void* into, std::size_t len, std::uint64_t offset) noexcept {
    return ::pread(fd, into, len, static_cast<off_t>(offset));
}

inline ssize_type write_some(int fd, const void* data, std::size_t len) noexcept { return ::write(fd, data, len); }

inline bool stat_fd(int fd, FileStat& out) noexcept {
    struct stat st{};
    if (::fstat(fd, &st) != 0) return false;
    out.regular = S_ISREG(st.st_mode);
    out.size = static_cast<std::uint64_t>(st.st_size);
#if ASTRALA_MACOS
    out.mtime_sec = static_cast<std::int64_t>(st.st_mtimespec.tv_sec);
    out.mtime_nsec = static_cast<std::int64_t>(st.st_mtimespec.tv_nsec);
#else
    out.mtime_sec = static_cast<std::int64_t>(st.st_mtim.tv_sec);
    out.mtime_nsec = static_cast<std::int64_t>(st.st_mtim.tv_nsec);
#endif
    return true;
}

inline int open_read(const std::filesystem::path& path, bool nofollow) noexcept {
    return ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK | (nofollow ? O_NOFOLLOW : 0));
}

inline int create_temp(std::string& tmpl) noexcept { return ::mkostemp(tmpl.data(), O_CLOEXEC); }

#endif

}   // namespace astrala::fileio
