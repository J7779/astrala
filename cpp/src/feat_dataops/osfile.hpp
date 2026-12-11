// The few file-system calls of the backup / restore code that differ between POSIX and Windows. On macOS and Linux
// each is the system call the code used before (lstat, stat, open, read, pread, write, mkdir, chmod, rename); on
// Windows (osfile.cpp) the equivalent with the same rules: a reparse point (symlink, junction, mount point) is a link,
// device and inode are the volume serial number and the file index, opens that must not follow a link refuse a
// reparse point, and private modes are owner-only DACLs (fs::set_mode).
#pragma once

#include <cstddef>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <optional>

#include "astrala/base/fs.hpp"

namespace astrala::feat_dataops::osf {

namespace stdfs = std::filesystem;

enum class Kind { file, dir, link, other };

struct Stat {
    Kind kind = Kind::other;
    std::uint64_t dev = 0, ino = 0, size = 0;
    double mtime = 0;   // seconds since the epoch, with the fraction
};

// lstat(2): the entry itself (a link is not followed). nullopt if it does not exist or cannot be read.
[[nodiscard]] std::optional<Stat> lstat(const stdfs::path& p) noexcept;
// stat(2): links followed.
[[nodiscard]] std::optional<Stat> stat(const stdfs::path& p) noexcept;

// localtime_r.
[[nodiscard]] std::tm local_tm(std::time_t t) noexcept;

// open(O_RDONLY | O_CLOEXEC [| O_NOFOLLOW]); invalid on failure with errno set (ENOENT when it does not exist).
[[nodiscard]] fs::Fd open_read(const stdfs::path& p, bool nofollow) noexcept;
// open(O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600); invalid on failure with errno set.
[[nodiscard]] fs::Fd create_private(const stdfs::path& p) noexcept;
// read(2) / pread(2) / write(2): bytes moved, 0 at the end, -1 on error (errno set; EINTR is retried by callers).
[[nodiscard]] long read(int fd, void* buf, std::size_t n) noexcept;
[[nodiscard]] long pread(int fd, void* buf, std::size_t n, std::uint64_t off) noexcept;
[[nodiscard]] long write(int fd, const void* buf, std::size_t n) noexcept;
// fstat(2): the size of the open file if it is a regular file, else nullopt.
[[nodiscard]] std::optional<std::uint64_t> regular_size(int fd) noexcept;
// mkdir(2) with mode 0700 (fails if it exists).
[[nodiscard]] bool make_private_dir(const stdfs::path& p) noexcept;
// chmod(2), result ignored as before.
void set_mode(const stdfs::path& p, unsigned mode) noexcept;
// rename(2): replaces an existing file at `to`.
[[nodiscard]] bool rename(const stdfs::path& from, const stdfs::path& to) noexcept;

}   // namespace astrala::feat_dataops::osf
