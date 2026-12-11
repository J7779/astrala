// osfile.hpp on macOS and Linux: the system calls themselves.
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "osfile.hpp"

namespace astrala::feat_dataops::osf {

namespace {

// The modification time of a stat result (st_mtimespec on macOS, st_mtim on Linux).
const struct timespec& stat_mtime(const struct stat& st) noexcept {
#if ASTRALA_MACOS
    return st.st_mtimespec;
#else
    return st.st_mtim;
#endif
}

Stat from(const struct stat& st) noexcept {
    Stat s;
    s.kind = S_ISREG(st.st_mode) ? Kind::file : S_ISDIR(st.st_mode) ? Kind::dir : S_ISLNK(st.st_mode) ? Kind::link : Kind::other;
    s.dev = static_cast<std::uint64_t>(st.st_dev);
    s.ino = static_cast<std::uint64_t>(st.st_ino);
    s.size = st.st_size > 0 ? static_cast<std::uint64_t>(st.st_size) : 0;
    s.mtime = static_cast<double>(stat_mtime(st).tv_sec) + static_cast<double>(stat_mtime(st).tv_nsec) / 1e9;
    return s;
}

}   // namespace

std::optional<Stat> lstat(const stdfs::path& p) noexcept {
    struct stat st{};
    if (::lstat(p.c_str(), &st) != 0) return std::nullopt;
    return from(st);
}

std::optional<Stat> stat(const stdfs::path& p) noexcept {
    struct stat st{};
    if (::stat(p.c_str(), &st) != 0) return std::nullopt;
    return from(st);
}

std::tm local_tm(std::time_t t) noexcept {
    std::tm tm{};
    localtime_r(&t, &tm);
    return tm;
}

fs::Fd open_read(const stdfs::path& p, bool nofollow) noexcept {
    return fs::Fd(::open(p.c_str(), O_RDONLY | O_CLOEXEC | (nofollow ? O_NOFOLLOW : 0)));
}

fs::Fd create_private(const stdfs::path& p) noexcept {
    return fs::Fd(::open(p.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
}

long read(int fd, void* buf, std::size_t n) noexcept { return static_cast<long>(::read(fd, buf, n)); }

long pread(int fd, void* buf, std::size_t n, std::uint64_t off) noexcept {
    return static_cast<long>(::pread(fd, buf, n, static_cast<off_t>(off)));
}

long write(int fd, const void* buf, std::size_t n) noexcept { return static_cast<long>(::write(fd, buf, n)); }

std::optional<std::uint64_t> regular_size(int fd) noexcept {
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) return std::nullopt;
    return static_cast<std::uint64_t>(st.st_size);
}

bool make_private_dir(const stdfs::path& p) noexcept { return ::mkdir(p.c_str(), 0700) == 0; }

void set_mode(const stdfs::path& p, unsigned mode) noexcept { (void)::chmod(p.c_str(), static_cast<mode_t>(mode)); }

bool rename(const stdfs::path& from, const stdfs::path& to) noexcept { return ::rename(from.c_str(), to.c_str()) == 0; }

}   // namespace astrala::feat_dataops::osf
