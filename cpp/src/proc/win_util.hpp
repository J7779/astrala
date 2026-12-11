// Private (Windows only): small Win32 helpers shared by the Windows files of astrala_proc.
//
// Handles in UniqueFd: on Windows a UniqueFd holds a kernel HANDLE value (not a C runtime descriptor). Windows
// guarantees that handle values fit in 32 bits ("64-bit versions of Windows use 32-bit handles for interoperability";
// sign extension restores them), so the int of UniqueFd carries them unchanged; -1 is INVALID_HANDLE_VALUE, as it is
// "no descriptor" on POSIX. Pseudo-handles (GetCurrentProcess) are never stored.
#pragma once

#if !ASTRALA_WINDOWS
#error "win_util.hpp is for Windows builds only"
#endif

#include <windows.h>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/base/result.hpp"

namespace astrala::proc::win {

// UTF-8 -> UTF-16; nullopt for invalid UTF-8.
[[nodiscard]] std::optional<std::wstring> widen(std::string_view s);
// UTF-16 -> UTF-8 (unpaired surrogates become U+FFFD).
[[nodiscard]] std::string narrow(std::wstring_view s);
// "text of the Windows error (code N)".
[[nodiscard]] std::string error_text(DWORD code);
[[nodiscard]] inline std::string last_error_text() { return error_text(::GetLastError()); }

[[nodiscard]] inline HANDLE to_handle(int fd) noexcept {
    return reinterpret_cast<HANDLE>(static_cast<std::intptr_t>(fd));   // sign-extends -1 to INVALID_HANDLE_VALUE
}
// The int form of a handle; -1 if the value does not fit (never happens for real kernel handles).
[[nodiscard]] inline int to_fd(HANDLE h) noexcept {
    const auto v = reinterpret_cast<std::intptr_t>(h);
    if (h == nullptr || h == INVALID_HANDLE_VALUE || v < 0 || v > 0x7FFFFFFF) return -1;
    return static_cast<int>(v);
}

// Owns one kernel handle (closed with CloseHandle). Move-only.
class Handle {
public:
    Handle() noexcept = default;
    explicit Handle(HANDLE h) noexcept : h_(h == INVALID_HANDLE_VALUE ? nullptr : h) {}
    Handle(Handle&& o) noexcept : h_(std::exchange(o.h_, nullptr)) {}
    Handle& operator=(Handle&& o) noexcept {
        if (this != &o) reset(std::exchange(o.h_, nullptr));
        return *this;
    }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    ~Handle() { reset(); }
    [[nodiscard]] HANDLE get() const noexcept { return h_; }
    [[nodiscard]] bool valid() const noexcept { return h_ != nullptr; }
    [[nodiscard]] HANDLE release() noexcept { return std::exchange(h_, nullptr); }
    void reset(HANDLE h = nullptr) noexcept {
        if (h_ != nullptr && h_ != h) ::CloseHandle(h_);
        h_ = h == INVALID_HANDLE_VALUE ? nullptr : h;
    }

private:
    HANDLE h_ = nullptr;
};

struct LocalDeleter {
    void operator()(void* p) const noexcept {
        if (p != nullptr) ::LocalFree(p);
    }
};
template <class T>
using LocalPtr = std::unique_ptr<T, LocalDeleter>;

// The SID of the user this process runs as (a copy).
[[nodiscard]] Result<std::vector<std::byte>> current_user_sid();

// A security descriptor whose DACL grants full access to this user and to SYSTEM only, protected from inheritance:
// the Windows form of the POSIX modes 0600 / 0700.
class PrivateSecurity {
public:
    [[nodiscard]] static Result<PrivateSecurity> make();
    // For CreateFileW / CreateDirectoryW / CreateNamedPipeW (bInheritHandle FALSE).
    [[nodiscard]] SECURITY_ATTRIBUTES* attributes() noexcept { return &sa_; }

    PrivateSecurity(PrivateSecurity&& o) noexcept;
    PrivateSecurity& operator=(PrivateSecurity&&) = delete;
    PrivateSecurity(const PrivateSecurity&) = delete;
    PrivateSecurity& operator=(const PrivateSecurity&) = delete;
    ~PrivateSecurity() = default;

private:
    PrivateSecurity() = default;
    std::vector<std::byte> user_;
    std::vector<std::byte> system_;
    std::vector<std::byte> acl_;
    SECURITY_DESCRIPTOR sd_{};
    SECURITY_ATTRIBUTES sa_{};
};

// True if `p` names something Windows treats specially or that could alias another file: device names (CON, NUL,
// COM1, ...), "\\?\" / "\\.\" paths, alternate data streams (a ':' after the drive), trailing dots or spaces.
[[nodiscard]] bool is_special_path(const std::filesystem::path& p);

// Opens a file the way the POSIX code does with open(): creates it with the private DACL when missing, never follows
// a reparse point at the last component when `no_follow` (O_NOFOLLOW), shares reading and writing (not deleting).
// access: GENERIC_READ / GENERIC_WRITE / FILE_APPEND_DATA ...; creation: OPEN_EXISTING / OPEN_ALWAYS / CREATE_NEW.
[[nodiscard]] Result<Handle> open_file(const std::filesystem::path& p, DWORD access, DWORD creation, bool no_follow,
                                       bool overlapped = false);

}   // namespace astrala::proc::win
