// osfile.hpp on Windows. Opens go through fs (CreateFileW / NtCreateFile with the reparse-point rules of
// astrala_base); the facts of a file come from GetFileInformationByHandle on a handle opened for attributes only
// (FILE_FLAG_OPEN_REPARSE_POINT for lstat), which no share mode of another process can block.
#include <windows.h>
// windows.h first.
#include <fcntl.h>
#include <io.h>

#include <algorithm>
#include <cerrno>

#include "osfile.hpp"

namespace astrala::feat_dataops::osf {

namespace {

constexpr std::uint64_t kEpochAsFiletime = 116444736000000000ULL;   // 1970-01-01 in 100 ns units since 1601

void set_errno_from(DWORD e) noexcept {
    switch (e) {
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND: errno = ENOENT; break;
        case ERROR_ACCESS_DENIED:
        case ERROR_SHARING_VIOLATION: errno = EACCES; break;
        case ERROR_FILE_EXISTS:
        case ERROR_ALREADY_EXISTS: errno = EEXIST; break;
        case ERROR_CANT_ACCESS_FILE:
        case ERROR_STOPPED_ON_SYMLINK: errno = ELOOP; break;
        default: errno = EIO; break;
    }
}

std::optional<Stat> stat_of(const stdfs::path& p, bool follow) noexcept {
    HANDLE h = ::CreateFileW(p.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                             OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | (follow ? 0U : static_cast<DWORD>(FILE_FLAG_OPEN_REPARSE_POINT)),
                             nullptr);
    if (h == INVALID_HANDLE_VALUE) return std::nullopt;
    BY_HANDLE_FILE_INFORMATION info{};
    const bool ok = ::GetFileInformationByHandle(h, &info) != FALSE;
    const DWORD type = ::GetFileType(h);
    (void)::CloseHandle(h);
    if (!ok) return std::nullopt;
    Stat s;
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) s.kind = Kind::link;
    else if ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) s.kind = Kind::dir;
    else if (type == FILE_TYPE_DISK) s.kind = Kind::file;
    else s.kind = Kind::other;
    s.dev = info.dwVolumeSerialNumber;
    s.ino = (static_cast<std::uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
    s.size = (static_cast<std::uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
    const std::uint64_t ft = (static_cast<std::uint64_t>(info.ftLastWriteTime.dwHighDateTime) << 32) | info.ftLastWriteTime.dwLowDateTime;
    s.mtime = ft >= kEpochAsFiletime ? static_cast<double>(ft - kEpochAsFiletime) / 1e7 : 0.0;
    return s;
}

HANDLE os_handle(int fd) noexcept { return reinterpret_cast<HANDLE>(::_get_osfhandle(fd)); }

// The folder and file name of p for fs::open_beneath (the name as UTF-8).
std::pair<stdfs::path, std::string> split(const stdfs::path& p) {
    const std::u8string name = p.filename().u8string();
    return {p.has_parent_path() ? p.parent_path() : stdfs::path("."), std::string(name.begin(), name.end())};
}

void set_errno_from(const Error& e) noexcept {
    errno = e.code == "not_found" ? ENOENT : e.code == "forbidden" ? EACCES : e.message.ends_with("File exists") ? EEXIST : EIO;
}

}   // namespace

std::optional<Stat> lstat(const stdfs::path& p) noexcept { return stat_of(p, false); }
std::optional<Stat> stat(const stdfs::path& p) noexcept { return stat_of(p, true); }

std::tm local_tm(std::time_t t) noexcept {
    std::tm tm{};
    if (localtime_s(&tm, &t) != 0) {   // before 1970 or after 3000: UTC rather than garbage
        (void)gmtime_s(&tm, &t);
    }
    return tm;
}

fs::Fd open_read(const stdfs::path& p, bool nofollow) noexcept {
    try {
        if (nofollow) {
            const auto [dir, name] = split(p);
            auto r = fs::open_beneath(dir, name, O_RDONLY);
            if (!r) {
                set_errno_from(r.error());
                return fs::Fd();
            }
            return std::move(*r);
        }
        HANDLE h = ::CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                 OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            set_errno_from(::GetLastError());
            return fs::Fd();
        }
        const int fd = ::_open_osfhandle(reinterpret_cast<intptr_t>(h), _O_RDONLY);
        if (fd < 0) {
            (void)::CloseHandle(h);
            errno = EMFILE;
            return fs::Fd();
        }
        return fs::Fd(fd);
    } catch (...) {
        errno = ENOMEM;
        return fs::Fd();
    }
}

fs::Fd create_private(const stdfs::path& p) noexcept {
    try {
        const auto [dir, name] = split(p);
        auto r = fs::open_beneath(dir, name, O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (!r) {
            set_errno_from(r.error());
            return fs::Fd();
        }
        return std::move(*r);
    } catch (...) {
        errno = ENOMEM;
        return fs::Fd();
    }
}

long read(int fd, void* buf, std::size_t n) noexcept {
    DWORD got = 0;
    if (::ReadFile(os_handle(fd), buf, static_cast<DWORD>(std::min<std::size_t>(n, 1U << 30)), &got, nullptr) == FALSE) {
        const DWORD e = ::GetLastError();
        if (e == ERROR_BROKEN_PIPE || e == ERROR_HANDLE_EOF) return 0;
        set_errno_from(e);
        return -1;
    }
    return static_cast<long>(got);
}

long pread(int fd, void* buf, std::size_t n, std::uint64_t off) noexcept {
    OVERLAPPED ov{};
    ov.Offset = static_cast<DWORD>(off & 0xFFFFFFFFU);
    ov.OffsetHigh = static_cast<DWORD>(off >> 32);
    DWORD got = 0;
    if (::ReadFile(os_handle(fd), buf, static_cast<DWORD>(std::min<std::size_t>(n, 1U << 30)), &got, &ov) == FALSE) {
        const DWORD e = ::GetLastError();
        if (e == ERROR_HANDLE_EOF) return 0;
        set_errno_from(e);
        return -1;
    }
    return static_cast<long>(got);
}

long write(int fd, const void* buf, std::size_t n) noexcept {
    DWORD put = 0;
    if (::WriteFile(os_handle(fd), buf, static_cast<DWORD>(std::min<std::size_t>(n, 1U << 30)), &put, nullptr) == FALSE) {
        set_errno_from(::GetLastError());
        return -1;
    }
    return static_cast<long>(put);
}

std::optional<std::uint64_t> regular_size(int fd) noexcept {
    HANDLE h = os_handle(fd);
    BY_HANDLE_FILE_INFORMATION info{};
    if (h == INVALID_HANDLE_VALUE || ::GetFileInformationByHandle(h, &info) == FALSE) return std::nullopt;
    if ((info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0 || ::GetFileType(h) != FILE_TYPE_DISK) {
        return std::nullopt;
    }
    return (static_cast<std::uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
}

bool make_private_dir(const stdfs::path& p) noexcept {
    // CreateDirectoryW fails if anything is there (as mkdir); the owner-only DACL replaces the inherited one at once (the
    // folder is made inside the private data folder, so the inherited one is already this user's).
    if (::CreateDirectoryW(p.c_str(), nullptr) == FALSE) {
        set_errno_from(::GetLastError());
        return false;
    }
    if (!fs::set_mode(p, 0700)) {
        (void)::RemoveDirectoryW(p.c_str());
        errno = EACCES;
        return false;
    }
    return true;
}

void set_mode(const stdfs::path& p, unsigned mode) noexcept { (void)fs::set_mode(p, static_cast<mode_t>(mode)); }

bool rename(const stdfs::path& from, const stdfs::path& to) noexcept {
    // Another program (a virus scanner, a reader) may have either file open for a moment.
    for (int attempt = 0;; ++attempt) {
        if (::MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0) return true;
        const DWORD e = ::GetLastError();
        if ((e != ERROR_ACCESS_DENIED && e != ERROR_SHARING_VIOLATION) || attempt == 100) return false;
        ::Sleep(10);
    }
}

}   // namespace astrala::feat_dataops::osf
