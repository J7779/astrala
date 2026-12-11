// The Windows half of fileio.hpp (the POSIX half is inline in the header), and astrala::http::close_descriptor.
#include "fileio.hpp"

#include <winsock2.h>
#include <windows.h>

#include "astrala/http/fd.hpp"
#include <bcrypt.h>
#include <io.h>
#include <sddl.h>

#include <fcntl.h>

#include <string_view>

namespace astrala::fileio {

namespace {

std::optional<std::filesystem::path> final_path_of(HANDLE h) {
    std::wstring buf(512, L'\0');
    for (int i = 0; i < 4; ++i) {
        const DWORD n = ::GetFinalPathNameByHandleW(h, buf.data(), static_cast<DWORD>(buf.size()),
                                                    FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        if (n == 0) return std::nullopt;
        if (n < buf.size()) {
            buf.resize(n);
            return std::filesystem::path(buf);
        }
        buf.resize(static_cast<std::size_t>(n) + 1);
    }
    return std::nullopt;
}

// A security descriptor granting full access to the current user and SYSTEM only, not inheriting from the folder
// (the Windows form of mode 0600 / 0700). Freed with LocalFree.
PSECURITY_DESCRIPTOR private_descriptor() noexcept {
    HANDLE token = nullptr;
    if (::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token) == 0) return nullptr;
    DWORD need = 0;
    (void)::GetTokenInformation(token, TokenUser, nullptr, 0, &need);
    std::string buf(need, '\0');
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (need != 0 && ::GetTokenInformation(token, TokenUser, buf.data(), need, &need) != 0) {
        const auto* user = reinterpret_cast<const TOKEN_USER*>(buf.data());   // C API boundary: TOKEN_USER layout
        LPWSTR sid = nullptr;
        if (::ConvertSidToStringSidW(user->User.Sid, &sid) != 0) {
            const std::wstring sddl = std::wstring(L"D:P(A;;FA;;;") + sid + L")(A;;FA;;;SY)";
            ::LocalFree(sid);
            if (::ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd, nullptr) == 0) {
                sd = nullptr;
            }
        }
    }
    ::CloseHandle(token);
    return sd;
}

bool stat_handle(HANDLE h, FileStat& out) noexcept {
    if (h == INVALID_HANDLE_VALUE || ::GetFileType(h) != FILE_TYPE_DISK) return false;
    BY_HANDLE_FILE_INFORMATION info{};
    if (::GetFileInformationByHandle(h, &info) == 0) return false;
    out.regular = (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0;
    out.size = (static_cast<std::uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
    // FILETIME: 100 ns ticks since 1601-01-01.
    const std::uint64_t ticks = (static_cast<std::uint64_t>(info.ftLastWriteTime.dwHighDateTime) << 32) |
                                info.ftLastWriteTime.dwLowDateTime;
    constexpr std::uint64_t kEpochTicks = 116444736000000000ull;
    const std::uint64_t unix_ticks = ticks > kEpochTicks ? ticks - kEpochTicks : 0;
    out.mtime_sec = static_cast<std::int64_t>(unix_ticks / 10'000'000ull);
    out.mtime_nsec = static_cast<std::int64_t>((unix_ticks % 10'000'000ull) * 100);
    return true;
}

}   // namespace

void* os_handle(int fd) noexcept {
    // C API boundary: the CRT hands the Win32 handle out as an intptr_t.
    return reinterpret_cast<HANDLE>(::_get_osfhandle(fd));
}

ssize_type pread_at(int fd, void* into, std::size_t len, std::uint64_t offset) noexcept {
    const HANDLE h = static_cast<HANDLE>(os_handle(fd));
    if (h == INVALID_HANDLE_VALUE) {
        errno = EBADF;
        return -1;
    }
    OVERLAPPED ov{};
    ov.Offset = static_cast<DWORD>(offset & 0xFFFFFFFFu);
    ov.OffsetHigh = static_cast<DWORD>(offset >> 32);
    DWORD got = 0;
    const DWORD want = len > 0x40000000u ? 0x40000000u : static_cast<DWORD>(len);
    if (::ReadFile(h, into, want, &got, &ov) == 0) {
        if (::GetLastError() == ERROR_HANDLE_EOF) return 0;
        errno = EIO;
        return -1;
    }
    return static_cast<ssize_type>(got);
}

ssize_type write_some(int fd, const void* data, std::size_t len) noexcept {
    const unsigned n = len > 0x40000000u ? 0x40000000u : static_cast<unsigned>(len);
    return static_cast<ssize_type>(::_write(fd, data, n));
}

bool stat_fd(int fd, FileStat& out) noexcept { return stat_handle(static_cast<HANDLE>(os_handle(fd)), out); }

bool is_special_component(std::wstring_view c) noexcept {
    if (c.empty() || c == L"." || c == L"..") return false;
    if (c.find(L':') != std::wstring_view::npos) return true;
    if (c.back() == L'.' || c.back() == L' ') return true;
    auto stem = c.substr(0, c.find(L'.'));
    while (!stem.empty() && stem.back() == L' ') stem.remove_suffix(1);
    auto upper = [](wchar_t ch) { return ch >= L'a' && ch <= L'z' ? static_cast<wchar_t>(ch - 32) : ch; };
    std::wstring s;
    for (const wchar_t ch : stem) s.push_back(upper(ch));
    if (s == L"CON" || s == L"NUL" || s == L"AUX" || s == L"PRN" || s == L"CONIN$" || s == L"CONOUT$") return true;
    if (s.size() == 4 && (s.starts_with(L"COM") || s.starts_with(L"LPT"))) {
        const wchar_t d = s[3];
        // COM1-9 / LPT1-9 and the superscript digits Windows also accepts.
        if ((d >= L'1' && d <= L'9') || d == L'¹' || d == L'²' || d == L'³') return true;
    }
    return false;
}

bool has_special_component(const std::filesystem::path& p) noexcept {
    const auto native = p.native();
    if (native.starts_with(LR"(\\?\)") || native.starts_with(LR"(\\.\)")) return true;   // device / raw paths
    for (const auto& part : p.relative_path()) {
        if (is_special_component(part.native())) return true;
    }
    return false;
}

int open_read(const std::filesystem::path& path, bool nofollow) noexcept {
    // The path may be a final path (\\?\ prefix, as final_path() returns): the prefix is allowed here, the device
    // namespace (\\.\) is not, and every component below the drive or share is checked.
    const std::wstring& native = path.native();
    const bool win32_ns = native.starts_with(LR"(\\?\)");
    const std::filesystem::path plain = win32_ns ? std::filesystem::path(native.substr(4)) : path;
    if (has_special_component(plain)) {
        errno = ENOENT;
        return -1;
    }
    SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), nullptr, FALSE};
    const DWORD flags = FILE_ATTRIBUTE_NORMAL | (nofollow ? FILE_FLAG_OPEN_REPARSE_POINT : 0);
    const HANDLE h = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   &sa, OPEN_EXISTING, flags, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        errno = ENOENT;
        return -1;
    }
    FileStat st;
    BY_HANDLE_FILE_INFORMATION info{};
    if (!stat_handle(h, st) || ::GetFileInformationByHandle(h, &info) == 0 ||
        (nofollow && (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)) {
        ::CloseHandle(h);
        errno = nofollow ? ELOOP : ENOENT;
        return -1;
    }
    // C API boundary: the CRT takes the handle as an intptr_t and owns it from here.
    const int fd = ::_open_osfhandle(reinterpret_cast<intptr_t>(h), _O_RDONLY | _O_BINARY);
    if (fd < 0) ::CloseHandle(h);
    return fd;
}

std::optional<std::filesystem::path> final_path(int fd) {
    const HANDLE h = static_cast<HANDLE>(os_handle(fd));
    if (h == INVALID_HANDLE_VALUE) return std::nullopt;
    return final_path_of(h);
}

// The final path of a directory (or file), without keeping it open.
std::optional<std::filesystem::path> final_path(const std::filesystem::path& p) {
    const HANDLE h = ::CreateFileW(p.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return std::nullopt;
    auto out = final_path_of(h);
    ::CloseHandle(h);
    return out;
}

int create_temp(std::string& tmpl) noexcept {
    std::size_t xs = 0;
    while (xs < tmpl.size() && tmpl[tmpl.size() - 1 - xs] == 'X') ++xs;
    if (xs < 6) {
        errno = EINVAL;
        return -1;
    }
    PSECURITY_DESCRIPTOR sd = private_descriptor();
    if (sd == nullptr) {
        errno = EACCES;
        return -1;
    }
    SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), sd, FALSE};
    constexpr std::string_view kChars = "abcdefghijklmnopqrstuvwxyz0123456789";
    int fd = -1;
    for (int attempt = 0; attempt < 100 && fd < 0; ++attempt) {
        std::string rnd(xs, '\0');
        if (!BCRYPT_SUCCESS(::BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(rnd.data()), static_cast<ULONG>(xs),
                                              BCRYPT_USE_SYSTEM_PREFERRED_RNG))) {
            break;
        }
        for (std::size_t i = 0; i < xs; ++i) {
            tmpl[tmpl.size() - xs + i] = kChars[static_cast<unsigned char>(rnd[i]) % kChars.size()];
        }
        const std::filesystem::path p(std::u8string(reinterpret_cast<const char8_t*>(tmpl.data()), tmpl.size()));
        const HANDLE h = ::CreateFileW(p.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_NEW,
                                       FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            if (::GetLastError() == ERROR_FILE_EXISTS || ::GetLastError() == ERROR_ALREADY_EXISTS) continue;
            break;
        }
        fd = ::_open_osfhandle(reinterpret_cast<intptr_t>(h), _O_RDWR | _O_BINARY);   // C API boundary
        if (fd < 0) ::CloseHandle(h);
    }
    ::LocalFree(sd);
    if (fd < 0) errno = EIO;
    return fd;
}

}   // namespace astrala::fileio

namespace astrala::http {

void close_descriptor(int fd) noexcept {
    const auto s = static_cast<SOCKET>(static_cast<std::uintptr_t>(static_cast<unsigned>(fd)));
    if (::closesocket(s) == 0) return;
    if (::WSAGetLastError() == WSAENOTSOCK) (void)::_close(fd);
}

}   // namespace astrala::http
