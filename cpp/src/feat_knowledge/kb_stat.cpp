// stat_path (kb_internal.hpp): stat(2) on macOS and Linux; on Windows a handle opened for attributes only (links
// followed, as stat follows them) and GetFileInformationByHandle.
#if ASTRALA_WINDOWS
#include <windows.h>
#else
#include <sys/stat.h>
#endif

#include <cerrno>

#include "kb_internal.hpp"

namespace astrala::feat_knowledge {

#if ASTRALA_WINDOWS
std::optional<FileStat> stat_path(const std::filesystem::path& p) noexcept {
    constexpr std::uint64_t kEpochAsFiletime = 116444736000000000ULL;   // 1970-01-01 in 100 ns units since 1601
    HANDLE h = ::CreateFileW(p.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                             OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD e = ::GetLastError();
        errno = (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND || e == ERROR_INVALID_NAME) ? ENOENT
              : e == ERROR_DIRECTORY ? ENOTDIR : e == ERROR_ACCESS_DENIED ? EACCES : EIO;
        return std::nullopt;
    }
    BY_HANDLE_FILE_INFORMATION info{};
    const bool ok = ::GetFileInformationByHandle(h, &info) != FALSE;
    (void)::CloseHandle(h);
    if (!ok) {
        errno = EIO;
        return std::nullopt;
    }
    FileStat s;
    const std::uint64_t ft = (static_cast<std::uint64_t>(info.ftLastWriteTime.dwHighDateTime) << 32) | info.ftLastWriteTime.dwLowDateTime;
    const std::uint64_t since = ft >= kEpochAsFiletime ? ft - kEpochAsFiletime : 0;
    s.mtime_sec = static_cast<std::int64_t>(since / 10'000'000ULL);
    s.mtime_nsec = static_cast<std::int64_t>(since % 10'000'000ULL) * 100;
    s.size = (static_cast<std::uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
    s.dev = info.dwVolumeSerialNumber;
    s.ino = (static_cast<std::uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
    return s;
}
#else
std::optional<FileStat> stat_path(const std::filesystem::path& p) noexcept {
    struct stat st {};
    if (::stat(p.c_str(), &st) != 0) return std::nullopt;
#if ASTRALA_MACOS
    const struct timespec& m = st.st_mtimespec;
#else
    const struct timespec& m = st.st_mtim;
#endif
    FileStat s;
    s.mtime_sec = static_cast<std::int64_t>(m.tv_sec);
    s.mtime_nsec = static_cast<std::int64_t>(m.tv_nsec);
    s.size = st.st_size > 0 ? static_cast<std::uint64_t>(st.st_size) : 0;
    s.dev = static_cast<std::uint64_t>(st.st_dev);
    s.ino = static_cast<std::uint64_t>(st.st_ino);
    return s;
}
#endif

}   // namespace astrala::feat_knowledge
