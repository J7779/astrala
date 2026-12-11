// Files of astrala::fs on macOS and Linux (POSIX file descriptors, openat beneath a root, modes); fs_windows.cpp is the
// Windows form and fs_paths.cpp the path confinement shared by both.
#include "astrala/base/fs.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#if ASTRALA_LINUX
#include <linux/openat2.h>
#include <sys/syscall.h>
#endif

#include <array>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <format>
#include <vector>

#include "astrala/base/ids.hpp"
#include "astrala/base/text.hpp"
#include "fs_internal.hpp"

namespace astrala::fs {

namespace {

constexpr std::size_t kReadChunk = 64 * 1024;

std::unexpected<Error> os_error(std::string_view what, int err) {
    if (err == ENOENT || err == ENOTDIR) return fail("not_found", std::format("{}: not found", what), 404);
    if (err == ELOOP
#ifdef ENOTCAPABLE
        || err == ENOTCAPABLE
#endif
    ) {
        return fail("forbidden", std::format("{}: symbolic links are not allowed here", what), 403);
    }
    if (err == EACCES || err == EPERM) return fail("forbidden", std::format("{}: permission denied", what), 403);
    return fail("io", std::format("{}: {}", what, std::strerror(err)));
}

}   // namespace

using detail::shown;

// ------------------------------------------------------------------------------------------------ Fd

Fd& Fd::operator=(Fd&& other) noexcept {
    if (this != &other) {
        reset();
        fd_ = other.release();
    }
    return *this;
}

Fd::~Fd() { reset(); }

int Fd::release() noexcept {
    const int fd = fd_;
    fd_ = -1;
    return fd;
}

void Fd::reset() noexcept {
    if (fd_ >= 0) (void)::close(fd_);
    fd_ = -1;
}

Result<std::string> Fd::read_all(std::size_t max_bytes) const {
    struct stat st {};
    if (::fstat(fd_, &st) != 0) return os_error("read", errno);
    if (S_ISREG(st.st_mode) && std::cmp_greater(st.st_size, max_bytes)) return fail("limit", "file too large", 413);
    std::string out;
    if (S_ISREG(st.st_mode) && st.st_size > 0) out.reserve(static_cast<std::size_t>(st.st_size));
    std::array<char, kReadChunk> buf{};
    for (;;) {
        const ssize_t n = ::read(fd_, buf.data(), buf.size());
        if (n < 0) {
            if (errno == EINTR) continue;
            return os_error("read", errno);
        }
        if (n == 0) break;
        const auto got = static_cast<std::size_t>(n);
        if (out.size() + got > max_bytes) return fail("limit", "file too large", 413);
        out.append(buf.data(), got);
    }
    return out;
}

Status Fd::write_all(std::string_view data) const {
    while (!data.empty()) {
        const ssize_t n = ::write(fd_, data.data(), data.size());
        if (n < 0) {
            if (errno == EINTR) continue;
            return os_error("write", errno);
        }
        data.remove_prefix(static_cast<std::size_t>(n));
    }
    return {};
}

Status Fd::sync() const {
    if (::fsync(fd_) != 0) return os_error("fsync", errno);
    return {};
}

// ------------------------------------------------------------------------------------------------ confinement

Result<Fd> open_beneath(const stdfs::path& root, std::string_view relative, int flags, mode_t mode) {
    auto parts = detail::relative_parts(relative);
    if (!parts) return std::unexpected(parts.error());
    if (parts->empty()) return fail("invalid", "empty path", 400);
    const std::string rel = text::join(*parts, "/");
    Fd dir(::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (!dir.valid()) return fail("io", "root folder is not available");
#if ASTRALA_MACOS
    Fd fd(::openat(dir.get(), rel.c_str(), flags | O_NOFOLLOW_ANY | O_RESOLVE_BENEATH | O_CLOEXEC, mode));
    if (!fd.valid()) return os_error(shown(relative), errno);
#else
    // openat2(RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS | RESOLVE_NO_MAGICLINKS): the Linux form of O_RESOLVE_BENEATH and
    // O_NOFOLLOW_ANY. Leaving root is EXDEV there (ENOTCAPABLE on macOS): reported the same way as a symlink.
    struct open_how how {};
    how.flags = static_cast<std::uint64_t>(static_cast<unsigned>(flags | O_CLOEXEC | O_NOFOLLOW));
    how.mode = ((flags & O_CREAT) != 0 || (flags & O_TMPFILE) == O_TMPFILE) ? static_cast<std::uint64_t>(mode) : 0;
    how.resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS | RESOLVE_NO_MAGICLINKS;
    long r = -1;
    for (int attempt = 0; attempt < 8; ++attempt) {   // EAGAIN: a rename raced the lookup
        r = ::syscall(SYS_openat2, dir.get(), rel.c_str(), &how, sizeof how);
        if (r >= 0 || (errno != EINTR && errno != EAGAIN)) break;
    }
    if (r < 0) {
        const int e = errno;
        if (e == ENOSYS) return fail("io", "this kernel cannot open files safely beneath a folder (openat2 is missing)");
        return os_error(shown(relative), e == EXDEV ? ELOOP : e);
    }
    Fd fd(static_cast<int>(r));
#endif
    return fd;
}

// ------------------------------------------------------------------------------------------------ files

Result<std::string> read_file(const stdfs::path& path, std::size_t max_bytes, bool follow_symlinks) {
    Fd fd(::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK | (follow_symlinks ? 0 : O_NOFOLLOW)));
    if (!fd.valid()) return os_error(path.filename().string(), errno);
    struct stat st {};
    if (::fstat(fd.get(), &st) != 0) return os_error("read", errno);
    if (!S_ISREG(st.st_mode)) return fail("invalid", "not a regular file", 400);
    return fd.read_all(max_bytes);
}

Status write_file_atomic(const stdfs::path& path, std::string_view data, mode_t mode) {
    const stdfs::path dir = path.has_parent_path() ? path.parent_path() : stdfs::path(".");
    const std::string name = path.filename().string();
    if (name.empty() || name == "." || name == "..") return fail("invalid", "not a file name", 400);
    const stdfs::path tmp = dir / std::format(".{}.tmp-{}", name, ids::token_hex(8));
    Fd fd(::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode));
    if (!fd.valid()) return os_error(name, errno);
    const auto cleanup = [&] { (void)::unlink(tmp.c_str()); };
    if (::fchmod(fd.get(), mode) != 0) {
        const int e = errno;
        cleanup();
        return os_error(name, e);
    }
    if (auto st = fd.write_all(data); !st) {
        cleanup();
        return st;
    }
    if (auto st = fd.sync(); !st) {
        cleanup();
        return st;
    }
    fd.reset();
    if (::rename(tmp.c_str(), path.c_str()) != 0) {
        const int e = errno;
        cleanup();
        return os_error(name, e);
    }
    Fd d(::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (d.valid()) (void)::fsync(d.get());
    return {};
}

Status create_directories(const stdfs::path& path, mode_t mode) {
    if (path.empty()) return fail("invalid", "empty path", 400);
    stdfs::path cur;
    for (const auto& part : path) {
        cur /= part;
        if (part.empty() || part == "/") continue;
        if (::mkdir(cur.c_str(), mode) == 0) {
            (void)::chmod(cur.c_str(), mode);   // mkdir applies the umask; the caller asked for exactly `mode`
            continue;
        }
        const int e = errno;
        if (e != EEXIST) return os_error(cur.filename().string(), e);
        struct stat st {};
        if (::stat(cur.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
            return fail("io", std::format("{}: exists and is not a directory", cur.filename().string()));
        }
    }
    return {};
}

Status set_mode(const stdfs::path& path, mode_t mode) {
    if (::lchmod(path.c_str(), mode) != 0) return os_error(path.filename().string(), errno);
    return {};
}

Result<mode_t> get_mode(const stdfs::path& path) {
    struct stat st {};
    if (::lstat(path.c_str(), &st) != 0) return os_error(path.filename().string(), errno);
    return static_cast<mode_t>(st.st_mode & 07777);
}

Result<std::uint64_t> free_space(const stdfs::path& path) {
    struct statvfs v {};
    if (::statvfs(path.c_str(), &v) != 0) return os_error(path.filename().string(), errno);
    std::uint64_t out = 0;
    if (__builtin_mul_overflow(static_cast<std::uint64_t>(v.f_bavail), static_cast<std::uint64_t>(v.f_frsize), &out)) {
        return fail("io", "free space overflows");
    }
    return out;
}

Result<std::uintmax_t> remove_tree(const stdfs::path& path) {
    std::error_code ec;
    const std::uintmax_t n = stdfs::remove_all(path, ec);   // POSIX: symlinks are removed, never followed
    if (ec) return os_error(path.filename().string(), ec.value());
    return n;
}

// ------------------------------------------------------------------------------------------------ TempDir

TempDir::TempDir(const stdfs::path& parent, std::string_view prefix) {
    std::error_code ec;
    stdfs::path base = parent.empty() ? stdfs::temp_directory_path(ec) : parent;
    if (ec) base = "/tmp";
    std::string tmpl = (base / (std::string(prefix) + "XXXXXXXX")).string();
    if (::mkdtemp(tmpl.data()) != nullptr) {
        path_ = tmpl;
        (void)::chmod(tmpl.c_str(), 0700);
    }
}

TempDir::TempDir(TempDir&& other) noexcept : path_(std::move(other.path_)) { other.path_.clear(); }

TempDir::~TempDir() {
    if (!path_.empty()) {
        std::error_code ec;
        stdfs::remove_all(path_, ec);
    }
}

}   // namespace astrala::fs
