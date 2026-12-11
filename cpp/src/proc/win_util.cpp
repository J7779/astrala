// Windows helpers of astrala_proc (see win_util.hpp).
#include "win_util.hpp"

#include <aclapi.h>
#include <sddl.h>

#include <algorithm>
#include <array>
#include <cwctype>
#include <format>

namespace astrala::proc::win {

std::optional<std::wstring> widen(std::string_view s) {
    if (s.empty()) return std::wstring();
    if (s.size() > 0x7FFFFFFF) return std::nullopt;
    const int n = ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return std::nullopt;
    std::wstring out(static_cast<std::size_t>(n), L'\0');
    if (::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), out.data(), n) != n) {
        return std::nullopt;
    }
    return out;
}

std::string narrow(std::wstring_view s) {
    if (s.empty() || s.size() > 0x3FFFFFFF) return {};
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<std::size_t>(n), '\0');
    (void)::WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::string error_text(DWORD code) {
    wchar_t* buf = nullptr;
    const DWORD n = ::FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                                     nullptr, code, 0, reinterpret_cast<wchar_t*>(&buf), 0, nullptr);   // Win32 out-pointer form
    std::string text;
    if (n > 0 && buf != nullptr) text = narrow(std::wstring_view(buf, n));
    if (buf != nullptr) ::LocalFree(buf);
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' ' || text.back() == '.')) {
        text.pop_back();
    }
    if (text.empty()) text = "Windows error";
    return std::format("{} (error {})", text, code);
}

Result<std::vector<std::byte>> current_user_sid() {
    HANDLE raw = nullptr;
    if (::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &raw) == 0) {
        return fail("io", "OpenProcessToken failed: " + last_error_text());
    }
    Handle token(raw);
    DWORD size = 0;
    (void)::GetTokenInformation(token.get(), TokenUser, nullptr, 0, &size);
    if (size == 0 || size > 64 * 1024) return fail("io", "GetTokenInformation(TokenUser) failed");
    std::vector<std::byte> buf(size);
    if (::GetTokenInformation(token.get(), TokenUser, buf.data(), size, &size) == 0) {
        return fail("io", "GetTokenInformation(TokenUser) failed: " + last_error_text());
    }
    const auto* user = reinterpret_cast<const TOKEN_USER*>(buf.data());   // the buffer holds a TOKEN_USER
    const DWORD len = ::GetLengthSid(user->User.Sid);
    std::vector<std::byte> sid(len);
    if (::CopySid(len, sid.data(), user->User.Sid) == 0) return fail("io", "CopySid failed");
    return sid;
}

PrivateSecurity::PrivateSecurity(PrivateSecurity&& o) noexcept
    : user_(std::move(o.user_)), system_(std::move(o.system_)), acl_(std::move(o.acl_)), sd_(o.sd_), sa_(o.sa_) {
    // The descriptor points into the moved buffers (their storage moved with them); repoint the attributes.
    sa_.lpSecurityDescriptor = &sd_;
}

Result<PrivateSecurity> PrivateSecurity::make() {
    PrivateSecurity s;
    auto user = current_user_sid();
    if (!user) return std::unexpected(user.error());
    s.user_ = std::move(*user);
    DWORD sys_len = SECURITY_MAX_SID_SIZE;
    s.system_.resize(sys_len);
    if (::CreateWellKnownSid(WinLocalSystemSid, nullptr, s.system_.data(), &sys_len) == 0) {
        return fail("io", "CreateWellKnownSid failed: " + last_error_text());
    }
    s.system_.resize(sys_len);
    const DWORD acl_len = static_cast<DWORD>(sizeof(ACL) + 2 * (sizeof(ACCESS_ALLOWED_ACE) - sizeof(DWORD)) + s.user_.size() +
                                             s.system_.size());
    s.acl_.resize(acl_len);
    auto* acl = reinterpret_cast<ACL*>(s.acl_.data());   // ACL storage
    if (::InitializeAcl(acl, acl_len, ACL_REVISION) == 0 ||
        ::AddAccessAllowedAceEx(acl, ACL_REVISION, OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE, GENERIC_ALL, s.user_.data()) == 0 ||
        ::AddAccessAllowedAceEx(acl, ACL_REVISION, OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE, GENERIC_ALL, s.system_.data()) == 0) {
        return fail("io", "cannot build a private ACL: " + last_error_text());
    }
    if (::InitializeSecurityDescriptor(&s.sd_, SECURITY_DESCRIPTOR_REVISION) == 0 ||
        ::SetSecurityDescriptorDacl(&s.sd_, TRUE, acl, FALSE) == 0 ||
        ::SetSecurityDescriptorControl(&s.sd_, SE_DACL_PROTECTED, SE_DACL_PROTECTED) == 0) {
        return fail("io", "cannot build a private security descriptor: " + last_error_text());
    }
    s.sa_.nLength = sizeof(SECURITY_ATTRIBUTES);
    s.sa_.lpSecurityDescriptor = &s.sd_;
    s.sa_.bInheritHandle = FALSE;
    return s;
}

bool is_special_path(const std::filesystem::path& p) {
    const std::wstring& s = p.native();
    if (s.starts_with(L"\\\\?\\") || s.starts_with(L"\\\\.\\") || s.starts_with(L"//?/") || s.starts_with(L"//./")) return true;
    // ':' only as the drive separator (C:\...).
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == L':' && i != 1) return true;
    }
    for (const auto& part : p.relative_path()) {
        std::wstring name = part.native();
        if (name.empty() || name == L"." || name == L"..") continue;
        if (name.back() == L'.' || name.back() == L' ') return true;
        // Device names, also with an extension ("NUL.txt") and superscript digits (COM¹).
        std::wstring base = name.substr(0, name.find(L'.'));
        while (!base.empty() && base.back() == L' ') base.pop_back();
        std::ranges::transform(base, base.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towupper(c)); });
        static constexpr std::array<std::wstring_view, 6> kPlain = {L"CON", L"PRN", L"AUX", L"NUL", L"CONIN$", L"CONOUT$"};
        if (std::ranges::find(kPlain, std::wstring_view(base)) != kPlain.end()) return true;
        if (base.size() == 4 && (base.starts_with(L"COM") || base.starts_with(L"LPT"))) {
            const wchar_t d = base[3];
            if ((d >= L'0' && d <= L'9') || d == 0x00B9 || d == 0x00B2 || d == 0x00B3) return true;
        }
    }
    return false;
}

Result<Handle> open_file(const std::filesystem::path& p, DWORD access, DWORD creation, bool no_follow, bool overlapped) {
    if (p.empty()) return fail("invalid", "empty path");
    if (is_special_path(p)) return fail("invalid", "a path Windows treats specially cannot be used here");
    auto sec = PrivateSecurity::make();
    if (!sec) return std::unexpected(sec.error());
    DWORD flags = FILE_ATTRIBUTE_NORMAL;
    if (no_follow) flags |= FILE_FLAG_OPEN_REPARSE_POINT;
    if (overlapped) flags |= FILE_FLAG_OVERLAPPED;
    HANDLE h = ::CreateFileW(p.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE, sec->attributes(), creation, flags, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD e = ::GetLastError();
        const bool missing = e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND;
        return fail(missing ? "not_found" : "io", std::format("cannot open {}: {}", p.string(), error_text(e)));
    }
    Handle owned(h);
    BY_HANDLE_FILE_INFORMATION info{};
    if (::GetFileInformationByHandle(owned.get(), &info) == 0) return fail("io", "cannot inspect " + p.string());
    if (no_follow && (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        return fail("io", std::format("cannot open {}: it is a link (reparse point)", p.string()));
    }
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) return fail("io", p.string() + " is a folder");
    if (::GetFileType(owned.get()) != FILE_TYPE_DISK) return fail("io", p.string() + " is not a regular file");
    return owned;
}

}   // namespace astrala::proc::win
