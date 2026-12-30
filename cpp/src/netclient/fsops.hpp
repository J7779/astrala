// File-system calls of the download and Hugging Face cache code that differ between POSIX and Windows (private).
// Files are C runtime descriptors (int) everywhere; on Windows the Win32 handle behind one is reached with
// _get_osfhandle (see cpp/src/http/fileio.hpp).
//
//   Kind / stat_path()     what is at a path without following a final link (lstat) or following it (stat)
//   open_rw_nofollow()     O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0644. Windows: CREATE/OPEN with
//                          FILE_FLAG_OPEN_REPARSE_POINT, refusing any reparse point (errno ELOOP), not inherited,
//                          shared for read/write/delete so a second downloader can open it and wait on the lock and
//                          the finished file can be renamed while open
//   try_lock()             flock(LOCK_EX | LOCK_NB): 0, EWOULDBLOCK when another holder has it, or an errno.
//                          Windows: LockFileEx on the whole file (exclusive, fail immediately)
//   try_lock_beside_data() the same, for a file whose contents others read meanwhile. Windows locks keep every other
//                          handle from reading, so there it locks one byte far beyond any content; closing unlocks
//   unlock()               flock(LOCK_UN) / UnlockFileEx
//   truncate_zero(), seek_to(), full_sync(), sync_dir(), same_file()
//   make_dir()             mkdir(0755); Windows: CreateDirectoryW (the folder's inherited ACL)
//   rename_replace()       rename(2); Windows: MoveFileExW(MOVEFILE_REPLACE_EXISTING)
//   remove_file()          unlink(2)
//   free_bytes()           statvfs f_bavail * f_frsize; Windows: GetDiskFreeSpaceExW (bytes free to this user)
//   make_link()            symlink(2); Windows: a relative symbolic link where allowed (Developer Mode or the
//                          privilege), else a hard link to the target, else a copy (the "symlink-less cache" of
//                          huggingface_hub on Windows)
//   wipe()                 explicit_bzero / memset_s / SecureZeroMemory
#pragma once

#include <sys/stat.h>
#include <sys/types.h>

#if ASTRALA_WINDOWS
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/statvfs.h>
#include <unistd.h>
#endif

#include <cerrno>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

#include "fileio.hpp"   // cpp/src/http

namespace astrala::netclient::fsops {

struct Info {
    bool regular = false;
    bool directory = false;
    bool link = false;          // a symbolic link (Windows: any reparse point)
    std::uint64_t size = 0;
    double mtime = 0.0;         // seconds since the Unix epoch
};

#if ASTRALA_WINDOWS

inline double filetime_seconds(const FILETIME& ft) noexcept {
    const std::uint64_t ticks = (static_cast<std::uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    constexpr std::uint64_t kEpochTicks = 116444736000000000ull;
    return ticks > kEpochTicks ? static_cast<double>(ticks - kEpochTicks) / 1e7 : 0.0;
}

inline std::optional<Info> stat_path(const std::filesystem::path& p, bool follow) {
    const DWORD flags = FILE_FLAG_BACKUP_SEMANTICS | (follow ? 0 : FILE_FLAG_OPEN_REPARSE_POINT);
    const HANDLE h = ::CreateFileW(p.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   nullptr, OPEN_EXISTING, flags, nullptr);
    if (h == INVALID_HANDLE_VALUE) return std::nullopt;
    BY_HANDLE_FILE_INFORMATION bi{};
    const bool ok = ::GetFileInformationByHandle(h, &bi) != 0;
    const DWORD type = ::GetFileType(h);
    ::CloseHandle(h);
    if (!ok) return std::nullopt;
    Info info;
    info.link = (bi.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
    info.directory = !info.link && (bi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    info.regular = !info.link && !info.directory && type == FILE_TYPE_DISK;
    info.size = (static_cast<std::uint64_t>(bi.nFileSizeHigh) << 32) | bi.nFileSizeLow;
    info.mtime = filetime_seconds(bi.ftLastWriteTime);
    return info;
}

inline int open_rw_nofollow(const std::filesystem::path& p) noexcept {
    if (fileio::has_special_component(p.relative_path())) {
        errno = EINVAL;
        return -1;
    }
    SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), nullptr, FALSE};
    const HANDLE h = ::CreateFileW(p.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   &sa, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        errno = ::GetLastError() == ERROR_ACCESS_DENIED ? EACCES : EIO;
        return -1;
    }
    BY_HANDLE_FILE_INFORMATION bi{};
    if (::GetFileInformationByHandle(h, &bi) == 0 || ::GetFileType(h) != FILE_TYPE_DISK ||
        (bi.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0) {
        ::CloseHandle(h);
        errno = ELOOP;
        return -1;
    }
    const int fd = ::_open_osfhandle(reinterpret_cast<intptr_t>(h), _O_RDWR | _O_BINARY);   // C API boundary
    if (fd < 0) ::CloseHandle(h);
    return fd;
}

inline int close_fd(int fd) noexcept { return ::_close(fd); }

inline int try_lock(int fd) noexcept {
    OVERLAPPED ov{};
    if (::LockFileEx(fileio::os_handle(fd), LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, MAXDWORD, MAXDWORD, &ov) != 0)
        return 0;
    const DWORD e = ::GetLastError();
    return e == ERROR_LOCK_VIOLATION || e == ERROR_IO_PENDING ? EWOULDBLOCK : EIO;
}

inline int try_lock_beside_data(int fd) noexcept {
    OVERLAPPED ov{};
    ov.Offset = 0xFFFFFFFEu;
    ov.OffsetHigh = 0x7FFFFFFFu;
    if (::LockFileEx(fileio::os_handle(fd), LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &ov) != 0) return 0;
    const DWORD e = ::GetLastError();
    return e == ERROR_LOCK_VIOLATION || e == ERROR_IO_PENDING ? EWOULDBLOCK : EIO;
}

inline void unlock(int fd) noexcept {
    OVERLAPPED ov{};
    (void)::UnlockFileEx(fileio::os_handle(fd), 0, MAXDWORD, MAXDWORD, &ov);
}

inline bool truncate_zero(int fd) noexcept { return ::_chsize_s(fd, 0) == 0; }
inline bool seek_to(int fd, std::uint64_t off) noexcept { return ::_lseeki64(fd, static_cast<__int64>(off), SEEK_SET) >= 0; }
inline bool full_sync(int fd) noexcept { return ::FlushFileBuffers(fileio::os_handle(fd)) != 0; }
inline void sync_dir(const std::filesystem::path&) noexcept {}   // NTFS journals the rename; no directory handle to flush

inline std::optional<std::uint64_t> fd_size(int fd) noexcept {
    fileio::FileStat st;
    if (!fileio::stat_fd(fd, st)) return std::nullopt;
    return st.size;
}

// True when `fd` is the file now at `p` (no link followed) and it is empty.
inline bool same_empty_file(int fd, const std::filesystem::path& p) noexcept {
    BY_HANDLE_FILE_INFORMATION a{}, b{};
    if (::GetFileInformationByHandle(fileio::os_handle(fd), &a) == 0) return false;
    const HANDLE h = ::CreateFileW(p.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    const bool ok = ::GetFileInformationByHandle(h, &b) != 0;
    ::CloseHandle(h);
    return ok && a.dwVolumeSerialNumber == b.dwVolumeSerialNumber && a.nFileIndexHigh == b.nFileIndexHigh &&
           a.nFileIndexLow == b.nFileIndexLow && a.nFileSizeHigh == 0 && a.nFileSizeLow == 0;
}

inline bool make_dir(const std::filesystem::path& p) noexcept {
    if (::CreateDirectoryW(p.c_str(), nullptr) != 0) return true;
    errno = ::GetLastError() == ERROR_ALREADY_EXISTS ? EEXIST : EIO;
    return false;
}

inline bool rename_replace(const std::filesystem::path& from, const std::filesystem::path& to) noexcept {
    // Another program (a virus scanner, a second download of the same file) may have either file open for a moment.
    for (int attempt = 0;; ++attempt) {
        if (::MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0) return true;
        const DWORD e = ::GetLastError();
        if ((e != ERROR_ACCESS_DENIED && e != ERROR_SHARING_VIOLATION) || attempt == 100) return false;
        ::Sleep(10);
    }
}

inline void remove_file(const std::filesystem::path& p) noexcept { (void)::DeleteFileW(p.c_str()); }

inline std::optional<std::uint64_t> free_bytes(const std::filesystem::path& dir) noexcept {
    ULARGE_INTEGER avail{};
    if (::GetDiskFreeSpaceExW(dir.c_str(), &avail, nullptr, nullptr) == 0) return std::nullopt;
    return static_cast<std::uint64_t>(avail.QuadPart);
}

// `target` is relative to the link's folder, with '/' separators.
inline bool make_link(const std::string& target, const std::filesystem::path& link) {
    std::filesystem::path rel(std::u8string(target.begin(), target.end()));
    rel.make_preferred();
    if (::CreateSymbolicLinkW(link.c_str(), rel.c_str(), SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE) != 0) return true;
    if (::GetLastError() == ERROR_ALREADY_EXISTS) {
        errno = EEXIST;
        return false;
    }
    const auto resolved = (link.parent_path() / rel).lexically_normal();
    if (::CreateHardLinkW(link.c_str(), resolved.c_str(), nullptr) != 0) return true;
    if (::GetLastError() == ERROR_ALREADY_EXISTS) {
        errno = EEXIST;
        return false;
    }
    if (::CopyFileW(resolved.c_str(), link.c_str(), TRUE) != 0) return true;
    errno = ::GetLastError() == ERROR_FILE_EXISTS ? EEXIST : EIO;
    return false;
}

inline void wipe(void* p, std::size_t n) noexcept { ::SecureZeroMemory(p, n); }

#else

inline std::optional<Info> stat_path(const std::filesystem::path& p, bool follow) {
    struct stat st{};
    if ((follow ? ::stat(p.c_str(), &st) : ::lstat(p.c_str(), &st)) != 0) return std::nullopt;
    Info info;
    info.link = S_ISLNK(st.st_mode);
    info.directory = S_ISDIR(st.st_mode);
    info.regular = S_ISREG(st.st_mode);
    info.size = static_cast<std::uint64_t>(st.st_size);
#if ASTRALA_MACOS
    info.mtime = static_cast<double>(st.st_mtimespec.tv_sec) + static_cast<double>(st.st_mtimespec.tv_nsec) / 1e9;
#else
    info.mtime = static_cast<double>(st.st_mtim.tv_sec) + static_cast<double>(st.st_mtim.tv_nsec) / 1e9;
#endif
    return info;
}

inline int open_rw_nofollow(const std::filesystem::path& p) noexcept {
    return ::open(p.c_str(), O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0644);
}
inline int close_fd(int fd) noexcept { return ::close(fd); }
inline int try_lock(int fd) noexcept { return ::flock(fd, LOCK_EX | LOCK_NB) == 0 ? 0 : errno; }
inline int try_lock_beside_data(int fd) noexcept { return try_lock(fd); }
inline void unlock(int fd) noexcept { (void)::flock(fd, LOCK_UN); }
inline bool truncate_zero(int fd) noexcept { return ::ftruncate(fd, 0) == 0; }
inline bool seek_to(int fd, std::uint64_t off) noexcept { return ::lseek(fd, static_cast<off_t>(off), SEEK_SET) >= 0; }
inline bool full_sync(int fd) noexcept {
#ifdef F_FULLFSYNC
    if (::fcntl(fd, F_FULLFSYNC) == 0) return true;
#endif
    return ::fsync(fd) == 0;
}
inline void sync_dir(const std::filesystem::path& dir) noexcept {
    const int d = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (d >= 0) {
        static_cast<void>(::fsync(d));
        ::close(d);
    }
}
inline std::optional<std::uint64_t> fd_size(int fd) noexcept {
    struct stat st{};
    if (::fstat(fd, &st) != 0) return std::nullopt;
    return static_cast<std::uint64_t>(st.st_size);
}
inline bool same_empty_file(int fd, const std::filesystem::path& p) noexcept {
    struct stat a{}, b{};
    return ::fstat(fd, &a) == 0 && ::lstat(p.c_str(), &b) == 0 && a.st_ino == b.st_ino && a.st_size == 0;
}
inline bool make_dir(const std::filesystem::path& p) noexcept { return ::mkdir(p.c_str(), 0755) == 0; }
inline bool rename_replace(const std::filesystem::path& from, const std::filesystem::path& to) noexcept {
    return ::rename(from.c_str(), to.c_str()) == 0;
}
inline void remove_file(const std::filesystem::path& p) noexcept { (void)::unlink(p.c_str()); }
inline std::optional<std::uint64_t> free_bytes(const std::filesystem::path& dir) noexcept {
    struct statvfs sv{};
    if (::statvfs(dir.c_str(), &sv) != 0) return std::nullopt;
    std::uint64_t avail = 0;
    if (__builtin_mul_overflow(static_cast<std::uint64_t>(sv.f_bavail), static_cast<std::uint64_t>(sv.f_frsize), &avail))
        return std::nullopt;
    return avail;
}
inline bool make_link(const std::string& target, const std::filesystem::path& link) {
    return ::symlink(target.c_str(), link.c_str()) == 0;
}

#endif

}   // namespace astrala::netclient::fsops
