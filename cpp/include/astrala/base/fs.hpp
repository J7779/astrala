// Files and paths of the Astrala core: confinement to a root folder, atomic writes, capped reads, private
// directories, file modes, scoped temp directories, free disk space.
//
// Error codes: "invalid" (a malformed name), "forbidden" (would leave the root, or a symlink where none is allowed;
// status 403), "not_found" (404), "limit" (over a size cap; 413), "io" (anything else from the OS). Messages name
// the relative path given by the caller, never the absolute root.
#pragma once

#include <sys/types.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

#include "astrala/base/result.hpp"

namespace astrala::fs {

namespace stdfs = std::filesystem;

// Default cap of read_file().
inline constexpr std::size_t kDefaultReadLimit = 64 * 1024 * 1024;
// Longest relative path safe_join() / open_beneath() accept.
inline constexpr std::size_t kMaxRelativePath = 4096;

// An owned file descriptor (closed on destruction). Move-only.
class Fd {
public:
    Fd() noexcept = default;
    explicit Fd(int fd) noexcept : fd_(fd) {}
    Fd(Fd&& other) noexcept : fd_(other.release()) {}
    Fd& operator=(Fd&& other) noexcept;
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    ~Fd();
    [[nodiscard]] int get() const noexcept { return fd_; }
    [[nodiscard]] bool valid() const noexcept { return fd_ >= 0; }
    // Gives up ownership.
    [[nodiscard]] int release() noexcept;
    // Closes now (idempotent).
    void reset() noexcept;
    // Reads the rest of the file; Error{"limit"} if it holds more than max_bytes.
    [[nodiscard]] Result<std::string> read_all(std::size_t max_bytes = kDefaultReadLimit) const;
    // Writes all of data (retrying short writes and EINTR).
    [[nodiscard]] Status write_all(std::string_view data) const;
    // fsync(2) (F_FULLFSYNC is not used: it is slow and only matters for power loss on some drives).
    [[nodiscard]] Status sync() const;

private:
    int fd_ = -1;
};

// Python engines._safe_member semantics: `relative` must not be empty, absolute ('/' or '\\' first), a drive path
// ("C:"), contain NUL, or have a ".." component (separators '/' and '\\'; "" and "." components are dropped).
// Returns root / parts. Additionally the result, with every symlink that exists resolved
// (std::filesystem::weakly_canonical), must be root itself or below it (component-wise, not a string prefix).
// The check is on paper: between it and a later open a symlink could be swapped in; open with open_beneath()
// when the folder is writable by others.
[[nodiscard]] Result<stdfs::path> safe_join(const stdfs::path& root, std::string_view relative);

// True if `path` (resolved as safe_join resolves) is `root` or inside it. False on errors.
[[nodiscard]] bool is_within(const stdfs::path& root, const stdfs::path& path) noexcept;

// Python media._safe_user / id rules: 1..max_len bytes of [A-Za-z0-9_.-], not "." or "..".
[[nodiscard]] bool is_safe_name(std::string_view name, std::size_t max_len = 80) noexcept;

// True if `name` is one path component that Windows stores and opens as written: not empty, "." or "..", no
// control characters, no : (drive or alternate data stream) and none of < > " | ? * / or backslash, no trailing dot or space, and
// not a DOS device name (CON, PRN, AUX, NUL, COM1, LPT1, ... also with an extension). The same answer on every system:
// archive code uses it to refuse member names that would mean something else when extracted on Windows.
[[nodiscard]] bool is_windows_file_name(std::string_view name) noexcept;

// Opens `relative` (checked as safe_join checks it) beneath root with openat(O_NOFOLLOW_ANY | O_RESOLVE_BENEATH |
// O_CLOEXEC | flags): no symlink anywhere in the relative path is followed, so the file found is inside root at the
// moment of opening. `flags` are open(2) flags (O_RDONLY, O_WRONLY | O_CREAT | O_TRUNC, ...); `mode` for O_CREAT.
[[nodiscard]] Result<Fd> open_beneath(const stdfs::path& root, std::string_view relative, int flags, mode_t mode = 0600);

// Reads a whole file (following symlinks only if follow_symlinks); Error{"limit"} if it is larger than max_bytes.
[[nodiscard]] Result<std::string> read_file(const stdfs::path& path, std::size_t max_bytes = kDefaultReadLimit,
                                            bool follow_symlinks = true);

// Replaces `path` atomically with `data`: a temp file in the same directory (O_EXCL, mode `mode`), write, fsync,
// rename over the target, fsync of the directory. Readers see the old or the new content, never a mix. A symlink
// at `path` is replaced by the file (not followed).
[[nodiscard]] Status write_file_atomic(const stdfs::path& path, std::string_view data, mode_t mode = 0600);

// mkdir -p with `mode` for every directory it creates (existing ones are left as they are). Fails ("io") if a
// component exists and is not a directory.
[[nodiscard]] Status create_directories(const stdfs::path& path, mode_t mode = 0700);

// chmod(2) of path itself (symlinks are not followed: lchmod).
[[nodiscard]] Status set_mode(const stdfs::path& path, mode_t mode);
// The permission bits (st_mode & 07777) of path itself (lstat).
[[nodiscard]] Result<mode_t> get_mode(const stdfs::path& path);

// Bytes available to an unprivileged user on the file system holding path (statvfs f_bavail * f_frsize).
[[nodiscard]] Result<std::uint64_t> free_space(const stdfs::path& path);

// Removes `path` and everything below it, never following a link: a symlink (on Windows any reparse point, junctions
// and mount points included) is removed itself, not what it points to. std::filesystem::remove_all on Windows only
// treats true symlinks as links and may descend through a junction; use this where the tree could hold one.
// Returns the number of entries removed (0 if path did not exist).
[[nodiscard]] Result<std::uintmax_t> remove_tree(const stdfs::path& path);

// A fresh private directory (mode 0700, mkdtemp) removed with everything in it when the object dies.
// parent defaults to $TMPDIR (or /tmp). Move-only.
class TempDir {
public:
    // Creates the directory; check ok() (tests may simply REQUIRE it).
    explicit TempDir(const stdfs::path& parent = {}, std::string_view prefix = "astrala-");
    TempDir(TempDir&& other) noexcept;
    TempDir& operator=(TempDir&&) = delete;
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    ~TempDir();
    [[nodiscard]] bool ok() const noexcept { return !path_.empty(); }
    [[nodiscard]] const stdfs::path& path() const noexcept { return path_; }

private:
    stdfs::path path_;
};

}   // namespace astrala::fs
