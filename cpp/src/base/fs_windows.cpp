// Files of astrala::fs on Windows. The POSIX form is fs.cpp; fs_paths.cpp (path confinement) is shared.
//
// How the POSIX guarantees map:
//   - Fd holds a C runtime descriptor (_open_osfhandle) over a Win32 handle; reads, writes and flushes go to the
//     handle (ReadFile / WriteFile / FlushFileBuffers), closing is _close.
//   - open_beneath: openat(O_RESOLVE_BENEATH | O_NOFOLLOW_ANY) becomes a walk of one component at a time with
//     NtCreateFile relative to the handle of the folder above (RootDirectory), each opened with
//     FILE_OPEN_REPARSE_POINT and refused if it is a reparse point (symlink, junction, mount point, ...). Because
//     every step is relative to an open handle, renaming or swapping a folder during the walk cannot redirect it.
//     The name each handle really has is compared with the name asked for, which refuses 8.3 short-name aliases
//     ("PROGRA~1"). Relative NT names never mean DOS devices, and fs_paths.cpp already refused device names,
//     trailing dots/spaces, ':' (streams) and the characters Windows does not allow.
//   - Modes: POSIX permission bits become an explicit, protected (not inherited) DACL: the owner bits go to the
//     current user (plus the rights an owner always has: read/change the ACL, delete), the group bits to
//     BUILTIN\Users, the other bits to Everyone, and SYSTEM keeps full access. 0600 / 0700 therefore mean "only this
//     user (and SYSTEM)". Directories pass their ACEs on to what is created inside. get_mode reads the bits back
//     from the DACL.
//   - write_file_atomic: a temp file created exclusively (CREATE_NEW semantics, DACL from `mode` set at creation),
//     written, flushed, then renamed over the target by handle with FILE_RENAME_FLAG_POSIX_SEMANTICS (replaces even
//     a target another process has open; falls back to a plain replacing rename with retries where the file system
//     does not support it). A rename replaces a symlink at the target, it does not follow it. NTFS journals the
//     rename, so there is no directory fsync.
#include <windows.h>
// windows.h first: the headers below need its types.
#include <aclapi.h>
#include <fcntl.h>
#include <io.h>
#include <winternl.h>

#include <array>
#include <cstdlib>
#include <cstring>
#include <format>
#include <vector>

#include "astrala/base/fs.hpp"
#include "astrala/base/ids.hpp"
#include "astrala/base/text.hpp"
#include "fs_internal.hpp"

#ifndef FILE_SYNCHRONOUS_IO_NONALERT
#define FILE_SYNCHRONOUS_IO_NONALERT 0x00000020
#endif
#ifndef FILE_NON_DIRECTORY_FILE
#define FILE_NON_DIRECTORY_FILE 0x00000040
#endif
#ifndef FILE_CREATE
#define FILE_CREATE 0x00000002
#endif
#ifndef FILE_OPEN
#define FILE_OPEN 0x00000001
#endif

namespace astrala::fs {

namespace {

constexpr std::size_t kReadChunk = 64 * 1024;
constexpr DWORD kMaxIo = 1U << 30;   // ReadFile / WriteFile take a DWORD; large buffers go in pieces
constexpr int kFileRenameInformation = 10;     // FILE_INFORMATION_CLASS values (ntifs.h)
constexpr int kFileRenameInformationEx = 65;

using detail::shown;

// --------------------------------------------------------------------------------------------- strings

std::wstring wide(std::string_view s) {
    if (s.empty()) return {};
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<std::size_t>(n), L'\0');
    (void)::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::string utf8(std::wstring_view s) {
    if (s.empty()) return {};
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<std::size_t>(n), '\0');
    (void)::WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::string name_of(const stdfs::path& p) { return utf8(p.filename().native()); }

// --------------------------------------------------------------------------------------------- errors

std::unexpected<Error> win_error(std::string_view what, DWORD err) {
    switch (err) {
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND:
        case ERROR_DIRECTORY:   // a file where a folder was expected (ENOTDIR)
            return fail("not_found", std::format("{}: not found", what), 404);
        case ERROR_CANT_ACCESS_FILE:
        case ERROR_STOPPED_ON_SYMLINK:
        case ERROR_CANT_RESOLVE_FILENAME:
        case ERROR_REPARSE_POINT_ENCOUNTERED:
            return fail("forbidden", std::format("{}: symbolic links are not allowed here", what), 403);
        case ERROR_ACCESS_DENIED:
        case ERROR_PRIVILEGE_NOT_HELD:
            return fail("forbidden", std::format("{}: permission denied", what), 403);
        case ERROR_FILE_EXISTS:
        case ERROR_ALREADY_EXISTS: return fail("io", std::format("{}: File exists", what));
        case ERROR_SHARING_VIOLATION:
        case ERROR_LOCK_VIOLATION: return fail("io", std::format("{}: in use by another process", what));
        case ERROR_DISK_FULL:
        case ERROR_HANDLE_DISK_FULL: return fail("io", std::format("{}: No space left on device", what));
        case ERROR_INVALID_NAME:
        case ERROR_BAD_PATHNAME: return fail("invalid", std::format("{}: invalid file name", what), 400);
        default: return fail("io", std::format("{}: Windows error {}", what, err));
    }
}

std::unexpected<Error> symlink_error(std::string_view what) {
    return fail("forbidden", std::format("{}: symbolic links are not allowed here", what), 403);
}

// --------------------------------------------------------------------------------------------- handles

struct Handle {
    HANDLE h = INVALID_HANDLE_VALUE;
    Handle() = default;
    explicit Handle(HANDLE v) : h(v == nullptr ? INVALID_HANDLE_VALUE : v) {}
    Handle(Handle&& o) noexcept : h(o.h) { o.h = INVALID_HANDLE_VALUE; }
    Handle& operator=(Handle&&) = delete;
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    ~Handle() { reset(); }
    [[nodiscard]] bool valid() const noexcept { return h != INVALID_HANDLE_VALUE; }
    HANDLE release() noexcept {
        HANDLE v = h;
        h = INVALID_HANDLE_VALUE;
        return v;
    }
    void reset() noexcept {
        if (valid()) (void)::CloseHandle(h);
        h = INVALID_HANDLE_VALUE;
    }
};

HANDLE crt_handle(int fd) noexcept {
    const intptr_t v = ::_get_osfhandle(fd);
    return v == -1 ? INVALID_HANDLE_VALUE : reinterpret_cast<HANDLE>(v);
}

// Wraps a handle in a C runtime descriptor (takes ownership; closes the handle on failure).
Result<Fd> to_fd(Handle h, int flags, std::string_view what) {
    int crt = 0;
    if ((flags & (O_WRONLY | O_RDWR)) == 0) crt |= _O_RDONLY;
    if ((flags & O_APPEND) != 0) crt |= _O_APPEND;
    const int fd = ::_open_osfhandle(reinterpret_cast<intptr_t>(h.h), crt);
    if (fd < 0) return fail("io", std::format("{}: too many open files", what));
    (void)h.release();
    return Fd(fd);
}

// --------------------------------------------------------------------------------------------- security

// SIDs as byte buffers (SECURITY_MAX_SID_SIZE), built once.
struct SidBuf {
    alignas(DWORD) std::array<std::byte, SECURITY_MAX_SID_SIZE> b{};
    [[nodiscard]] PSID sid() noexcept { return b.data(); }
};

SidBuf well_known(WELL_KNOWN_SID_TYPE t) noexcept {
    SidBuf s;
    DWORD n = static_cast<DWORD>(s.b.size());
    if (::CreateWellKnownSid(t, nullptr, s.sid(), &n) == FALSE) std::abort();
    return s;
}

// The user this process runs as (from the process token).
PSID current_user() noexcept {
    static SidBuf user = [] {
        SidBuf s;
        HANDLE tok = nullptr;
        if (::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &tok) == FALSE) std::abort();
        alignas(TOKEN_USER) std::array<std::byte, sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE> buf{};
        DWORD n = 0;
        const BOOL ok = ::GetTokenInformation(tok, TokenUser, buf.data(), static_cast<DWORD>(buf.size()), &n);
        (void)::CloseHandle(tok);
        if (ok == FALSE) std::abort();
        const auto* tu = reinterpret_cast<const TOKEN_USER*>(buf.data());
        if (::CopySid(static_cast<DWORD>(s.b.size()), s.sid(), tu->User.Sid) == FALSE) std::abort();
        return s;
    }();
    return user.sid();
}

PSID system_sid() noexcept {
    static SidBuf s = well_known(WinLocalSystemSid);
    return s.sid();
}
PSID users_sid() noexcept {
    static SidBuf s = well_known(WinBuiltinUsersSid);
    return s.sid();
}
PSID everyone_sid() noexcept {
    static SidBuf s = well_known(WinWorldSid);
    return s.sid();
}
PSID authenticated_sid() noexcept {
    static SidBuf s = well_known(WinAuthenticatedUserSid);
    return s.sid();
}

DWORD rights_of(unsigned bits, bool directory) noexcept {
    DWORD m = 0;
    if ((bits & 4U) != 0) m |= FILE_GENERIC_READ;
    if ((bits & 2U) != 0) m |= FILE_GENERIC_WRITE | (directory ? static_cast<DWORD>(FILE_DELETE_CHILD) : 0U);
    if ((bits & 1U) != 0) m |= FILE_GENERIC_EXECUTE;
    return m;
}

unsigned bits_of(ACCESS_MASK m) noexcept {
    GENERIC_MAPPING map{FILE_GENERIC_READ, FILE_GENERIC_WRITE, FILE_GENERIC_EXECUTE, FILE_ALL_ACCESS};
    ::MapGenericMask(&m, &map);
    unsigned bits = 0;
    if ((m & FILE_READ_DATA) != 0) bits |= 4U;
    if ((m & FILE_WRITE_DATA) != 0) bits |= 2U;
    if ((m & FILE_EXECUTE) != 0) bits |= 1U;
    return bits;
}

// A self-contained security descriptor for `mode`: owner = current user, protected DACL as described at the top.
class ModeSd {
public:
    ModeSd(mode_t mode, bool directory) noexcept {
        const auto m = static_cast<unsigned>(mode);
        const DWORD inherit = directory ? static_cast<DWORD>(OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE) : 0U;
        const DWORD owner_always = READ_CONTROL | WRITE_DAC | WRITE_OWNER | DELETE | FILE_READ_ATTRIBUTES |
                                   FILE_WRITE_ATTRIBUTES | SYNCHRONIZE;
        auto* acl = reinterpret_cast<PACL>(acl_.data());
        ok_ = ::InitializeAcl(acl, static_cast<DWORD>(acl_.size()), ACL_REVISION) != FALSE;
        ok_ = ok_ && ::AddAccessAllowedAceEx(acl, ACL_REVISION, inherit, rights_of((m >> 6) & 7U, directory) | owner_always,
                                             current_user()) != FALSE;
        ok_ = ok_ && ::AddAccessAllowedAceEx(acl, ACL_REVISION, inherit, FILE_ALL_ACCESS, system_sid()) != FALSE;
        if (((m >> 3) & 7U) != 0) {
            ok_ = ok_ && ::AddAccessAllowedAceEx(acl, ACL_REVISION, inherit, rights_of((m >> 3) & 7U, directory),
                                                 users_sid()) != FALSE;
        }
        if ((m & 7U) != 0) {
            ok_ = ok_ && ::AddAccessAllowedAceEx(acl, ACL_REVISION, inherit, rights_of(m & 7U, directory), everyone_sid()) != FALSE;
        }
        ok_ = ok_ && ::InitializeSecurityDescriptor(&sd_, SECURITY_DESCRIPTOR_REVISION) != FALSE;
        ok_ = ok_ && ::SetSecurityDescriptorOwner(&sd_, current_user(), FALSE) != FALSE;
        ok_ = ok_ && ::SetSecurityDescriptorDacl(&sd_, TRUE, acl, FALSE) != FALSE;
        ok_ = ok_ && ::SetSecurityDescriptorControl(&sd_, SE_DACL_PROTECTED, SE_DACL_PROTECTED) != FALSE;
        sa_.nLength = sizeof sa_;
        sa_.lpSecurityDescriptor = &sd_;
        sa_.bInheritHandle = FALSE;
    }
    ModeSd(const ModeSd&) = delete;
    ModeSd& operator=(const ModeSd&) = delete;
    [[nodiscard]] bool ok() const noexcept { return ok_; }
    [[nodiscard]] SECURITY_ATTRIBUTES* sa() noexcept { return &sa_; }
    [[nodiscard]] PSECURITY_DESCRIPTOR sd() noexcept { return &sd_; }
    [[nodiscard]] PACL dacl() noexcept { return reinterpret_cast<PACL>(acl_.data()); }

private:
    alignas(DWORD) std::array<std::byte, 1024> acl_{};
    SECURITY_DESCRIPTOR sd_{};
    SECURITY_ATTRIBUTES sa_{};
    bool ok_ = false;
};

std::unexpected<Error> sd_error() { return fail("io", "cannot build the file permissions"); }

// --------------------------------------------------------------------------------------------- NT relative opens

// NtCreateFile of one component `name` relative to the folder handle `dir`.
NTSTATUS nt_open(HANDLE dir, std::wstring_view name, ACCESS_MASK access, ULONG disposition, ULONG options,
                 PSECURITY_DESCRIPTOR sd, HANDLE* out) noexcept {
    UNICODE_STRING us{};
    us.Buffer = const_cast<PWSTR>(name.data());
    us.Length = static_cast<USHORT>(name.size() * sizeof(wchar_t));
    us.MaximumLength = us.Length;
    OBJECT_ATTRIBUTES oa{};
    oa.Length = sizeof oa;
    oa.RootDirectory = dir;
    oa.ObjectName = &us;
    oa.Attributes = OBJ_CASE_INSENSITIVE;
    oa.SecurityDescriptor = sd;
    IO_STATUS_BLOCK io{};
    return ::NtCreateFile(out, access | SYNCHRONIZE, &oa, &io, nullptr, FILE_ATTRIBUTE_NORMAL,
                          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, disposition,
                          options | FILE_OPEN_REPARSE_POINT | FILE_SYNCHRONOUS_IO_NONALERT, nullptr, 0);
}

DWORD nt_error(NTSTATUS st) noexcept {
    // STATUS_OBJECT_PATH_SYNTAX_BAD and friends map to ERROR_BAD_PATHNAME; the rest as the kernel says.
    return ::RtlNtStatusToDosError(st);
}

// True if the handle is a reparse point (symlink, junction, mount point, or any other kind).
Result<bool> is_reparse(HANDLE h, std::string_view what) {
    BY_HANDLE_FILE_INFORMATION info{};
    if (::GetFileInformationByHandle(h, &info) == FALSE) return win_error(what, ::GetLastError());
    return (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}

// The last component of the name the handle really has equals `asked` (ignoring case): no 8.3 short-name alias.
Result<bool> has_name(HANDLE h, std::wstring_view asked, std::string_view what) {
    alignas(FILE_NAME_INFO) std::array<std::byte, sizeof(FILE_NAME_INFO) + 2 * 32768> buf{};
    if (::GetFileInformationByHandleEx(h, FileNameInfo, buf.data(), static_cast<DWORD>(buf.size())) == FALSE) {
        return win_error(what, ::GetLastError());
    }
    const auto* info = reinterpret_cast<const FILE_NAME_INFO*>(buf.data());
    std::wstring_view full(info->FileName, info->FileNameLength / sizeof(wchar_t));
    while (!full.empty() && (full.back() == L'\\' || full.back() == L'/')) full.remove_suffix(1);
    const std::size_t cut = full.find_last_of(L"\\/");
    const std::wstring_view last = cut == std::wstring_view::npos ? full : full.substr(cut + 1);
    return ::CompareStringOrdinal(last.data(), static_cast<int>(last.size()), asked.data(), static_cast<int>(asked.size()),
                                  TRUE) == CSTR_EQUAL;
}

// Opens a folder by its full path, following links in it (as POSIX open(root) does).
Handle open_dir_path(const stdfs::path& p) noexcept {
    Handle h(::CreateFileW(p.c_str(), FILE_LIST_DIRECTORY | FILE_TRAVERSE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    if (!h.valid()) return h;
    BY_HANDLE_FILE_INFORMATION info{};
    if (::GetFileInformationByHandle(h.h, &info) == FALSE || (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        h.reset();
    }
    return h;
}

}   // namespace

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
    if (fd_ >= 0) (void)::_close(fd_);
    fd_ = -1;
}

Result<std::string> Fd::read_all(std::size_t max_bytes) const {
    HANDLE h = crt_handle(fd_);
    if (h == INVALID_HANDLE_VALUE) return fail("io", "read: bad file descriptor");
    std::string out;
    if (::GetFileType(h) == FILE_TYPE_DISK) {
        LARGE_INTEGER size{};
        if (::GetFileSizeEx(h, &size) != FALSE) {
            if (std::cmp_greater(size.QuadPart, max_bytes)) return fail("limit", "file too large", 413);
            if (size.QuadPart > 0) out.reserve(static_cast<std::size_t>(size.QuadPart));
        }
    }
    std::array<char, kReadChunk> buf{};
    for (;;) {
        DWORD n = 0;
        if (::ReadFile(h, buf.data(), static_cast<DWORD>(buf.size()), &n, nullptr) == FALSE) {
            const DWORD e = ::GetLastError();
            if (e == ERROR_BROKEN_PIPE || e == ERROR_HANDLE_EOF) break;   // the writing end of a pipe closed: EOF
            return win_error("read", e);
        }
        if (n == 0) break;
        if (out.size() + n > max_bytes) return fail("limit", "file too large", 413);
        out.append(buf.data(), n);
    }
    return out;
}

Status Fd::write_all(std::string_view data) const {
    HANDLE h = crt_handle(fd_);
    if (h == INVALID_HANDLE_VALUE) return fail("io", "write: bad file descriptor");
    while (!data.empty()) {
        DWORD n = 0;
        const auto want = static_cast<DWORD>(std::min<std::size_t>(data.size(), kMaxIo));
        if (::WriteFile(h, data.data(), want, &n, nullptr) == FALSE) return win_error("write", ::GetLastError());
        if (n == 0) return fail("io", "write: nothing written");
        data.remove_prefix(n);
    }
    return {};
}

Status Fd::sync() const {
    HANDLE h = crt_handle(fd_);
    if (h == INVALID_HANDLE_VALUE) return fail("io", "fsync: bad file descriptor");
    if (::FlushFileBuffers(h) == FALSE) return win_error("fsync", ::GetLastError());
    return {};
}

// ------------------------------------------------------------------------------------------------ confinement

Result<Fd> open_beneath(const stdfs::path& root, std::string_view relative, int flags, mode_t mode) {
    auto parts = detail::relative_parts(relative);
    if (!parts) return std::unexpected(parts.error());
    if (parts->empty()) return fail("invalid", "empty path", 400);
    const std::string what = shown(relative);
    Handle dir = open_dir_path(root);
    if (!dir.valid()) return fail("io", "root folder is not available");

    const bool writing = (flags & (O_WRONLY | O_RDWR)) != 0;
    const bool creating = (flags & O_CREAT) != 0;
    for (std::size_t i = 0; i < parts->size(); ++i) {
        const std::wstring comp = wide((*parts)[i]);
        if (comp.empty() || comp.size() > 255) return fail("invalid", std::format("{}: invalid file name", what), 400);
        const bool last = i + 1 == parts->size();
        HANDLE raw = nullptr;
        NTSTATUS st = 0;
        if (!last) {
            st = nt_open(dir.h, comp, FILE_TRAVERSE | FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES, FILE_OPEN, 0, nullptr, &raw);
        } else {
            ACCESS_MASK access = FILE_READ_ATTRIBUTES;
            if ((flags & O_RDWR) != 0 || !writing) access |= FILE_GENERIC_READ;
            if (writing) {
                access |= (flags & O_APPEND) != 0
                              ? static_cast<ACCESS_MASK>(FILE_APPEND_DATA | FILE_WRITE_ATTRIBUTES | FILE_WRITE_EA | READ_CONTROL)
                              : static_cast<ACCESS_MASK>(FILE_GENERIC_WRITE);
                if ((flags & O_TRUNC) != 0) access |= FILE_WRITE_DATA;
            }
            ULONG disposition = FILE_OPEN;
            if (creating) disposition = (flags & O_EXCL) != 0 ? FILE_CREATE : FILE_OPEN_IF;
            ModeSd sd(mode, false);
            if (creating && !sd.ok()) return sd_error();
            st = nt_open(dir.h, comp, access, disposition, writing ? FILE_NON_DIRECTORY_FILE : 0, creating ? sd.sd() : nullptr,
                         &raw);
        }
        if (st < 0) return win_error(what, nt_error(st));
        Handle h(raw);
        auto rp = is_reparse(h.h, what);
        if (!rp) return std::unexpected(rp.error());
        if (*rp) return symlink_error(what);
        auto nm = has_name(h.h, comp, what);
        if (!nm) return std::unexpected(nm.error());
        if (!*nm) return fail("forbidden", std::format("{}: short (8.3) names are not allowed here", what), 403);
        if (!last) {
            dir.reset();
            dir.h = h.release();
            continue;
        }
        if (writing && (flags & O_TRUNC) != 0) {
            FILE_END_OF_FILE_INFO eof{};
            if (::SetFileInformationByHandle(h.h, FileEndOfFileInfo, &eof, sizeof eof) == FALSE) {
                return win_error(what, ::GetLastError());
            }
        }
        return to_fd(std::move(h), flags, what);
    }
    return fail("invalid", "empty path", 400);
}

// ------------------------------------------------------------------------------------------------ files

Result<std::string> read_file(const stdfs::path& path, std::size_t max_bytes, bool follow_symlinks) {
    const std::string what = name_of(path);
    Handle h(::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | (follow_symlinks ? 0U : static_cast<DWORD>(FILE_FLAG_OPEN_REPARSE_POINT)),
                           nullptr));
    if (!h.valid()) return win_error(what, ::GetLastError());
    BY_HANDLE_FILE_INFORMATION info{};
    if (::GetFileInformationByHandle(h.h, &info) == FALSE) return win_error("read", ::GetLastError());
    if (!follow_symlinks && (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) return symlink_error(what);
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 || ::GetFileType(h.h) != FILE_TYPE_DISK) {
        return fail("invalid", "not a regular file", 400);
    }
    auto fd = to_fd(std::move(h), O_RDONLY, what);
    if (!fd) return std::unexpected(fd.error());
    return fd->read_all(max_bytes);
}

Status write_file_atomic(const stdfs::path& path, std::string_view data, mode_t mode) {
    const stdfs::path dir_path = path.has_parent_path() ? path.parent_path() : stdfs::path(".");
    const std::wstring wname = path.filename().native();
    const std::string name = utf8(wname);
    if (name.empty() || name == "." || name == "..") return fail("invalid", "not a file name", 400);
    if (auto parts = detail::relative_parts(name); !parts || parts->size() != 1) {
        return fail("invalid", std::format("{}: not a file name Windows can store", shown(name)), 400);
    }
    Handle dir = open_dir_path(dir_path);
    if (!dir.valid()) return win_error(name, ::GetLastError() == ERROR_SUCCESS ? ERROR_PATH_NOT_FOUND : ::GetLastError());
    ModeSd sd(mode, false);
    if (!sd.ok()) return sd_error();
    const std::wstring tmp = L"." + wname + L".tmp-" + wide(ids::token_hex(8));
    HANDLE raw = nullptr;
    const NTSTATUS st = nt_open(dir.h, tmp, FILE_GENERIC_WRITE | DELETE | FILE_READ_ATTRIBUTES, FILE_CREATE,
                                FILE_NON_DIRECTORY_FILE, sd.sd(), &raw);
    if (st < 0) return win_error(name, nt_error(st));
    Handle h(raw);
    const auto discard = [&] {
        FILE_DISPOSITION_INFO del{};
        del.DeleteFile = TRUE;
        (void)::SetFileInformationByHandle(h.h, FileDispositionInfo, &del, sizeof del);
        h.reset();
    };
    for (std::string_view rest = data; !rest.empty();) {
        DWORD n = 0;
        const auto want = static_cast<DWORD>(std::min<std::size_t>(rest.size(), kMaxIo));
        if (::WriteFile(h.h, rest.data(), want, &n, nullptr) == FALSE || n == 0) {
            const DWORD e = ::GetLastError();
            discard();
            return win_error(name, e);
        }
        rest.remove_prefix(n);
    }
    if (::FlushFileBuffers(h.h) == FALSE) {
        const DWORD e = ::GetLastError();
        discard();
        return win_error("fsync", e);
    }
    // Rename by handle, relative to the folder handle (NtSetInformationFile: the Win32 wrapper would turn the bare name
    // into a path relative to the current directory). POSIX semantics first (FileRenameInformationEx, Windows 10 1607+
    // on NTFS): replaces even a target another process has open. Elsewhere (FAT, network shares, Wine) a replacing
    // rename, which fails while another process has the target open without FILE_SHARE_DELETE: retried for a while.
    std::vector<std::byte> buf(sizeof(FILE_RENAME_INFO) + (wname.size() + 1) * sizeof(wchar_t));
    auto* ri = reinterpret_cast<FILE_RENAME_INFO*>(buf.data());
    ri->RootDirectory = dir.h;
    ri->FileNameLength = static_cast<DWORD>(wname.size() * sizeof(wchar_t));
    std::memcpy(ri->FileName, wname.c_str(), (wname.size() + 1) * sizeof(wchar_t));
    ri->Flags = FILE_RENAME_FLAG_REPLACE_IF_EXISTS | FILE_RENAME_FLAG_POSIX_SEMANTICS;
    IO_STATUS_BLOCK io{};
    NTSTATUS rs = ::NtSetInformationFile(h.h, &io, buf.data(), static_cast<ULONG>(buf.size()),
                                         static_cast<FILE_INFORMATION_CLASS>(kFileRenameInformationEx));
    if (rs >= 0) return {};
    ri->Flags = 0;
    ri->ReplaceIfExists = TRUE;
    for (int attempt = 0; attempt < 100; ++attempt) {
        rs = ::NtSetInformationFile(h.h, &io, buf.data(), static_cast<ULONG>(buf.size()),
                                    static_cast<FILE_INFORMATION_CLASS>(kFileRenameInformation));
        if (rs >= 0) return {};
        const DWORD e = nt_error(rs);
        if (e != ERROR_ACCESS_DENIED && e != ERROR_SHARING_VIOLATION) break;
        ::Sleep(10);
    }
    discard();
    return win_error(name, nt_error(rs));
}

Status create_directories(const stdfs::path& path, mode_t mode) {
    if (path.empty()) return fail("invalid", "empty path", 400);
    ModeSd sd(mode, true);
    if (!sd.ok()) return sd_error();
    stdfs::path cur = path.root_path();
    for (const auto& part : path.relative_path()) {
        cur /= part;
        if (part.empty() || part == L".") continue;
        if (::CreateDirectoryW(cur.c_str(), sd.sa()) != FALSE) continue;
        const DWORD e = ::GetLastError();
        if (e != ERROR_ALREADY_EXISTS && e != ERROR_ACCESS_DENIED) return win_error(name_of(cur), e);
        std::error_code ec;
        if (!stdfs::is_directory(cur, ec)) {
            if (e == ERROR_ACCESS_DENIED) return win_error(name_of(cur), e);
            return fail("io", std::format("{}: exists and is not a directory", name_of(cur)));
        }
    }
    return {};
}

namespace {

// Opens path itself (a reparse point is not followed) for reading or changing its security.
Handle open_for_security(const stdfs::path& path, DWORD access) noexcept {
    return Handle(::CreateFileW(path.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
}

}   // namespace

Status set_mode(const stdfs::path& path, mode_t mode) {
    Handle h = open_for_security(path, READ_CONTROL | WRITE_DAC | FILE_READ_ATTRIBUTES);
    if (!h.valid()) return win_error(name_of(path), ::GetLastError());
    BY_HANDLE_FILE_INFORMATION info{};
    if (::GetFileInformationByHandle(h.h, &info) == FALSE) return win_error(name_of(path), ::GetLastError());
    ModeSd sd(mode, (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0);
    if (!sd.ok()) return sd_error();
    // SetKernelObjectSecurity changes this object only (like chmod), without rewriting the ACLs of what is inside.
    if (::SetKernelObjectSecurity(h.h, DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, sd.sd()) == FALSE) {
        return win_error(name_of(path), ::GetLastError());
    }
    return {};
}

Result<mode_t> get_mode(const stdfs::path& path) {
    Handle h = open_for_security(path, READ_CONTROL | FILE_READ_ATTRIBUTES);
    if (!h.valid()) return win_error(name_of(path), ::GetLastError());
    PSID owner = nullptr;
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR psd = nullptr;
    const DWORD r = ::GetSecurityInfo(h.h, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &owner,
                                      nullptr, &dacl, nullptr, &psd);
    if (r != ERROR_SUCCESS) return win_error(name_of(path), r);
    if (dacl == nullptr) {   // a NULL DACL grants everything to everyone
        (void)::LocalFree(psd);
        return static_cast<mode_t>(0777);
    }
    // Allowed minus denied rights per class: owner (the file's owner or this user), group (Users), other (Everyone,
    // Authenticated Users). Inherit-only ACEs do not apply to the object itself.
    std::array<unsigned, 3> allow{};
    std::array<unsigned, 3> deny{};
    for (DWORD i = 0; i < dacl->AceCount; ++i) {
        void* ace = nullptr;
        if (::GetAce(dacl, i, &ace) == FALSE) continue;
        const auto* hdr = static_cast<const ACE_HEADER*>(ace);
        if ((hdr->AceFlags & INHERIT_ONLY_ACE) != 0) continue;
        if (hdr->AceType != ACCESS_ALLOWED_ACE_TYPE && hdr->AceType != ACCESS_DENIED_ACE_TYPE) continue;
        // ACCESS_ALLOWED_ACE and ACCESS_DENIED_ACE have the same layout.
        auto* a = static_cast<ACCESS_ALLOWED_ACE*>(ace);
        PSID sid = &a->SidStart;
        int cls = -1;
        if ((owner != nullptr && ::EqualSid(sid, owner) != FALSE) || ::EqualSid(sid, current_user()) != FALSE) {
            cls = 0;
        } else if (::EqualSid(sid, users_sid()) != FALSE) {
            cls = 1;
        } else if (::EqualSid(sid, everyone_sid()) != FALSE || ::EqualSid(sid, authenticated_sid()) != FALSE) {
            cls = 2;
        }
        if (cls < 0) continue;
        const unsigned b = bits_of(a->Mask);
        if (hdr->AceType == ACCESS_ALLOWED_ACE_TYPE) {
            allow[static_cast<std::size_t>(cls)] |= b;
        } else {
            deny[static_cast<std::size_t>(cls)] |= b;
        }
    }
    (void)::LocalFree(psd);
    const unsigned u = allow[0] & ~deny[0];
    const unsigned g = allow[1] & ~deny[1];
    const unsigned o = allow[2] & ~deny[2];
    return static_cast<mode_t>((u << 6) | (g << 3) | o);
}

Result<std::uint64_t> free_space(const stdfs::path& path) {
    if (::GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return win_error(name_of(path), ::GetLastError());
    ULARGE_INTEGER avail{};
    if (::GetDiskFreeSpaceExW(path.c_str(), &avail, nullptr, nullptr) == FALSE) {
        return win_error(name_of(path), ::GetLastError());
    }
    return static_cast<std::uint64_t>(avail.QuadPart);
}

// ------------------------------------------------------------------------------------------------ remove_tree

namespace {

// Removes p (and, for a real folder, what it holds). A reparse point is removed itself: RemoveDirectoryW for a
// directory one (junction, directory symlink, mount point), DeleteFileW for a file one; neither follows it.
Status remove_entry(const stdfs::path& p, std::uintmax_t& count) {
    const DWORD a = ::GetFileAttributesW(p.c_str());
    if (a == INVALID_FILE_ATTRIBUTES) {
        const DWORD e = ::GetLastError();
        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) return {};
        return win_error(name_of(p), e);
    }
    if ((a & FILE_ATTRIBUTE_READONLY) != 0) (void)::SetFileAttributesW(p.c_str(), a & ~static_cast<DWORD>(FILE_ATTRIBUTE_READONLY));
    if ((a & FILE_ATTRIBUTE_DIRECTORY) != 0 && (a & FILE_ATTRIBUTE_REPARSE_POINT) == 0) {
        std::vector<stdfs::path> children;
        std::error_code ec;
        for (auto it = stdfs::directory_iterator(p, ec); !ec && it != stdfs::directory_iterator(); it.increment(ec)) {
            children.push_back(it->path());
        }
        if (ec) return fail("io", std::format("{}: cannot list the folder", name_of(p)));
        for (const auto& c : children) {
            if (auto st = remove_entry(c, count); !st) return st;
        }
    }
    const BOOL ok = (a & FILE_ATTRIBUTE_DIRECTORY) != 0 ? ::RemoveDirectoryW(p.c_str()) : ::DeleteFileW(p.c_str());
    if (ok == FALSE) return win_error(name_of(p), ::GetLastError());
    ++count;
    return {};
}

}   // namespace

Result<std::uintmax_t> remove_tree(const stdfs::path& path) {
    std::uintmax_t count = 0;
    if (auto st = remove_entry(path, count); !st) return std::unexpected(st.error());
    return count;
}

// ------------------------------------------------------------------------------------------------ TempDir

TempDir::TempDir(const stdfs::path& parent, std::string_view prefix) {
    std::error_code ec;
    stdfs::path base = parent.empty() ? stdfs::temp_directory_path(ec) : parent;
    if (ec || base.empty()) return;
    ModeSd sd(0700, true);
    if (!sd.ok()) return;
    const std::wstring wprefix = wide(prefix);
    for (int attempt = 0; attempt < 100; ++attempt) {
        const stdfs::path p = base / (wprefix + wide(ids::token_hex(4)));
        if (::CreateDirectoryW(p.c_str(), sd.sa()) != FALSE) {
            path_ = p;
            return;
        }
        if (::GetLastError() != ERROR_ALREADY_EXISTS) return;
    }
}

TempDir::TempDir(TempDir&& other) noexcept : path_(std::move(other.path_)) { other.path_.clear(); }

TempDir::~TempDir() {
    if (!path_.empty()) {
        (void)remove_tree(path_);   // never descends through a junction left inside
    }
}

// ------------------------------------------------------------------------------------------------ for log.cpp

namespace detail {

int open_append_private(const stdfs::path& file, std::uint64_t* size_out) noexcept {
    ModeSd sd(0600, false);
    if (!sd.ok()) return -1;
    Handle h(::CreateFileW(file.c_str(), FILE_APPEND_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, sd.sa(), OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!h.valid()) return -1;
    BY_HANDLE_FILE_INFORMATION info{};
    if (::GetFileInformationByHandle(h.h, &info) == FALSE) return -1;
    if ((info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0) return -1;
    if (size_out != nullptr) *size_out = (static_cast<std::uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
    const int fd = ::_open_osfhandle(reinterpret_cast<intptr_t>(h.h), _O_APPEND);
    if (fd < 0) return -1;
    (void)h.release();
    return fd;
}

bool write_all_crt(int fd, std::string_view data) noexcept {
    HANDLE h = crt_handle(fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    while (!data.empty()) {
        DWORD n = 0;
        const auto want = static_cast<DWORD>(std::min<std::size_t>(data.size(), kMaxIo));
        if (::WriteFile(h, data.data(), want, &n, nullptr) == FALSE || n == 0) return false;
        data.remove_prefix(n);
    }
    return true;
}

}   // namespace detail

}   // namespace astrala::fs
