// Windows only: private files (the POSIX 0600 mode as an explicit DACL) opened without following reparse points.
// Internal to this library (an identical copy lives in each library that needs it; everything has internal linkage).
//
//   OwnerOnly                a protected DACL granting full access to the current user and SYSTEM only (no inherited
//                            entries), for CreateFileW / CreateDirectoryW
//   create_private_dir(p)    mkdir(p, 0700)
//   set_owner_only(h)        applies that DACL to an open handle (the fchmod(fd, 0600) step)
//   open_private(path, how)  CreateFileW with FILE_FLAG_OPEN_REPARSE_POINT; refuses symlinks, junctions, mount points,
//                            directories and devices (NUL, CON, COM1, ...): only a regular disk file is returned
#pragma once

#if ASTRALA_WINDOWS

#include <windows.h>
#include <aclapi.h>
#include <sddl.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace {
namespace winpriv {

struct LocalFreeDeleter {
    void operator()(void* p) const noexcept { ::LocalFree(p); }
};

// SDDL of the private DACL: P = protected (no inheritance from the parent), FA = full access, for the token's user
// and LocalSystem. A container (directory) passes its entries on to what is created in it (OICI).
[[maybe_unused]] inline std::wstring owner_only_sddl(bool container) {
    HANDLE token = nullptr;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token)) return {};
    DWORD size = 0;
    (void)::GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    std::unique_ptr<std::byte[]> buf(new std::byte[size == 0 ? 1 : size]);
    std::wstring out;
    if (size != 0 && ::GetTokenInformation(token, TokenUser, buf.get(), size, &size)) {
        TOKEN_USER user{};
        std::memcpy(&user, buf.get(), sizeof user);   // TOKEN_USER is at the start of the buffer
        LPWSTR sid = nullptr;
        if (::ConvertSidToStringSidW(user.User.Sid, &sid)) {
            const std::wstring flags = container ? L"OICI" : L"";
            out = L"D:P(A;" + flags + L";FA;;;" + std::wstring(sid) + L")(A;" + flags + L";FA;;;SY)";
            ::LocalFree(sid);
        }
    }
    ::CloseHandle(token);
    return out;
}

// Owns the security descriptor behind a SECURITY_ATTRIBUTES.
class OwnerOnly {
public:
    explicit OwnerOnly(bool container = false) {
        const std::wstring sddl = owner_only_sddl(container);
        PSECURITY_DESCRIPTOR sd = nullptr;
        if (!sddl.empty() &&
            ::ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd, nullptr)) {
            sd_.reset(sd);
            sa_.nLength = sizeof sa_;
            sa_.lpSecurityDescriptor = sd;
            sa_.bInheritHandle = FALSE;
        }
    }
    [[nodiscard]] bool ok() const noexcept { return sd_ != nullptr; }
    [[nodiscard]] SECURITY_ATTRIBUTES* attributes() noexcept { return ok() ? &sa_ : nullptr; }
    // The DACL inside the descriptor (for SetSecurityInfo).
    [[nodiscard]] PACL dacl() const noexcept {
        if (!ok()) return nullptr;
        BOOL present = FALSE;
        BOOL defaulted = FALSE;
        PACL acl = nullptr;
        if (!::GetSecurityDescriptorDacl(sd_.get(), &present, &acl, &defaulted) || !present) return nullptr;
        return acl;
    }

private:
    std::unique_ptr<void, LocalFreeDeleter> sd_;
    SECURITY_ATTRIBUTES sa_{};
};

// fchmod(fd, 0600): replaces the DACL of an open file and turns inheritance off. A folder (container = true) passes
// the entries on to what is created in it (chmod 0700).
[[maybe_unused]] inline bool set_owner_only(HANDLE h, bool container = false) {
    OwnerOnly oo(container);
    PACL acl = oo.dacl();
    if (acl == nullptr) return false;
    return ::SetSecurityInfo(h, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
                             nullptr, nullptr, acl, nullptr) == ERROR_SUCCESS;
}

// True if the open handle is a regular file on disk (not a reparse point, directory, device or pipe).
[[maybe_unused]] inline bool is_plain_disk_file(HANDLE h) {
    if (::GetFileType(h) != FILE_TYPE_DISK) return false;
    FILE_ATTRIBUTE_TAG_INFO tag{};
    if (!::GetFileInformationByHandleEx(h, FileAttributeTagInfo, &tag, sizeof tag)) return false;
    return (tag.FileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) == 0;
}

enum class Open {
    kRead,            // existing file, read only (O_RDONLY |// existing file, read and write, DACL replaceable (O_RDWR | O_NOFOLLOW + fchmod), its DACL replaceable (fchmod)
    kReadFollow,      // existing file, read only, a symlink at the path followed (O_RDONLY)
    kCreateNew,       // fails if anything exists at the path (O_CREAT | O_EXCL)
    kCreateOrTrunc,   // creates or truncates, then makes the file private (O_CREAT | O_TRUNC + fchmod 0600)
    kReadWrite,       // existing file, read and write, DACL replaceable (O_RDWR | O_NOFOLLOW + fchmod)
    kCreateOrTruncInherit,   // creates or truncates; a new file takes the folder's inherited DACL (a 0644 file)
};

// Opens `p` without following a reparse point at its last component (except kReadFollow); on refusal or error returns
// INVALID_HANDLE_VALUE with the reason in GetLastError() (ERROR_CANT_ACCESS_FILE for a refused reparse point / device).
// Share modes let others read a file opened for reading, and nobody write, rename or delete it while it is open.
[[maybe_unused]] inline HANDLE open_private(const std::filesystem::path& p, Open how) {
    DWORD access = GENERIC_READ;
    DWORD share = FILE_SHARE_READ;
    DWORD disposition = OPEN_EXISTING;
    OwnerOnly oo;
    SECURITY_ATTRIBUTES* sa = nullptr;
    switch (how) {
        case Open::kRead: break;
        case Open::kReadFollow: break;
        case Open::kReadWrite:
            access = GENERIC_READ | GENERIC_WRITE | READ_CONTROL | WRITE_DAC;   // WRITE_DAC: the caller may make it private
            share = 0;
            break;
        case Open::kCreateNew:
            access = GENERIC_READ | GENERIC_WRITE;
            share = 0;
            disposition = CREATE_NEW;
            if (!oo.ok()) {
                ::SetLastError(ERROR_ACCESS_DENIED);
                return INVALID_HANDLE_VALUE;
            }
            sa = oo.attributes();
            break;
        case Open::kCreateOrTruncInherit:
            access = GENERIC_READ | GENERIC_WRITE;
            share = 0;
            disposition = OPEN_ALWAYS;
            break;
        case Open::kCreateOrTrunc:
            access = GENERIC_READ | GENERIC_WRITE | WRITE_DAC;
            share = 0;
            disposition = OPEN_ALWAYS;
            if (!oo.ok()) {
                ::SetLastError(ERROR_ACCESS_DENIED);
                return INVALID_HANDLE_VALUE;
            }
            sa = oo.attributes();
            break;
    }
    HANDLE h = ::CreateFileW(p.c_str(), access, share, sa, disposition,
                             FILE_ATTRIBUTE_NORMAL | (how == Open::kReadFollow ? 0u : DWORD{FILE_FLAG_OPEN_REPARSE_POINT}), nullptr);
    const bool existed = ::GetLastError() == ERROR_ALREADY_EXISTS;   // OPEN_ALWAYS: set when the file was there
    if (h == INVALID_HANDLE_VALUE) return h;
    if (!is_plain_disk_file(h)) {
        ::CloseHandle(h);
        ::SetLastError(ERROR_CANT_ACCESS_FILE);
        return INVALID_HANDLE_VALUE;
    }
    if (how == Open::kCreateOrTrunc && existed) {
        // An existing file keeps its old DACL under OPEN_ALWAYS: replace it, then truncate. (A new file already got
        // the owner-only DACL from the security attributes it was created with.)
        FILE_END_OF_FILE_INFO eof{};
        if (!set_owner_only(h) || !::SetFileInformationByHandle(h, FileEndOfFileInfo, &eof, sizeof eof)) {
            const DWORD e = ::GetLastError();
            ::CloseHandle(h);
            ::SetLastError(e == 0 ? ERROR_ACCESS_DENIED : e);
            return INVALID_HANDLE_VALUE;
        }
    }
    if (how == Open::kCreateOrTruncInherit) {
        FILE_END_OF_FILE_INFO eof{};
        if (!::SetFileInformationByHandle(h, FileEndOfFileInfo, &eof, sizeof eof)) {
            const DWORD e = ::GetLastError();
            ::CloseHandle(h);
            ::SetLastError(e);
            return INVALID_HANDLE_VALUE;
        }
    }
    return h;
}

// mkdir(p, 0700): a new directory (fails if anything exists at p) whose protected DACL admits only the user and
// SYSTEM; files created in it inherit that DACL.
[[maybe_unused]] inline bool create_private_dir(const std::filesystem::path& p) {
    OwnerOnly oo(true);
    if (!oo.ok()) {
        ::SetLastError(ERROR_ACCESS_DENIED);
        return false;
    }
    return ::CreateDirectoryW(p.c_str(), oo.attributes()) != 0;
}

// Writes all bytes (WriteFile takes at most 4 GiB - 1 per call).
[[maybe_unused]] inline bool write_all(HANDLE h, const void* data, std::size_t size) {
    const auto* p = static_cast<const char*>(data);
    while (size > 0) {
        const DWORD chunk = size > 0x40000000u ? 0x40000000u : static_cast<DWORD>(size);
        DWORD done = 0;
        if (!::WriteFile(h, p, chunk, &done, nullptr) || done == 0) return false;
        p += done;
        size -= done;
    }
    return true;
}

// Reads up to `size` bytes; returns the count (0 at end of file), or -1 on error.
[[maybe_unused]] inline std::int64_t read_some(HANDLE h, void* data, std::size_t size) {
    const DWORD chunk = size > 0x40000000u ? 0x40000000u : static_cast<DWORD>(size);
    DWORD done = 0;
    if (!::ReadFile(h, data, chunk, &done, nullptr)) return -1;
    return static_cast<std::int64_t>(done);
}

// Owned HANDLE (closed on destruction). Move-only.
class Handle {
public:
    Handle() noexcept = default;
    explicit Handle(HANDLE h) noexcept : h_(h) {}
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    Handle(Handle&& o) noexcept : h_(std::exchange(o.h_, INVALID_HANDLE_VALUE)) {}
    Handle& operator=(Handle&& o) noexcept {
        if (this != &o) {
            reset();
            h_ = std::exchange(o.h_, INVALID_HANDLE_VALUE);
        }
        return *this;
    }
    ~Handle() { reset(); }
    [[nodiscard]] HANDLE get() const noexcept { return h_; }
    [[nodiscard]] bool valid() const noexcept { return h_ != INVALID_HANDLE_VALUE && h_ != nullptr; }
    void reset() noexcept {
        if (valid()) ::CloseHandle(h_);
        h_ = INVALID_HANDLE_VALUE;
    }

private:
    HANDLE h_ = INVALID_HANDLE_VALUE;
};

}   // namespace winpriv
}   // namespace

#endif   // ASTRALA_WINDOWS
