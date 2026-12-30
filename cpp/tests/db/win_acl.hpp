// Windows only, for tests: the Windows form of the POSIX mode checks (0600 / 0700 = a protected DACL that grants
// access to the current user and SYSTEM only). Used by the db, crypto, actions and buildtools tests.
//
//   owner_only(p)          true if p's DACL is protected and every entry allows only the user or SYSTEM; with
//                          `inherited` it may come from the folder
//   set_dacl(p, sddl)      replaces p's DACL ("{me}" in the SDDL stands for the current user's SID); the chmod step
//   current_user_sid()     the token user's SID as a string ("S-1-5-21-...")
//   under_wine()           true when running under Wine (which stores ACLs but does not enforce them)
#pragma once

#if ASTRALA_WINDOWS

#include <windows.h>
#include <aclapi.h>
#include <sddl.h>

#include <cstddef>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>

namespace astrala::test::win {

inline std::wstring current_user_sid() {
    HANDLE token = nullptr;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token)) return {};
    DWORD size = 0;
    (void)::GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    std::unique_ptr<std::byte[]> buf(new std::byte[size == 0 ? 1 : size]);
    std::wstring out;
    if (size != 0 && ::GetTokenInformation(token, TokenUser, buf.get(), size, &size)) {
        TOKEN_USER user{};
        std::memcpy(&user, buf.get(), sizeof user);
        LPWSTR s = nullptr;
        if (::ConvertSidToStringSidW(user.User.Sid, &s)) {
            out = s;
            ::LocalFree(s);
        }
    }
    ::CloseHandle(token);
    return out;
}

inline bool under_wine() {
    HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
    return ntdll != nullptr && ::GetProcAddress(ntdll, "wine_get_version") != nullptr;
}

inline bool owner_only(const std::filesystem::path& p, bool inherited = false) {
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (::GetNamedSecurityInfoW(p.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &dacl,
                                nullptr, &sd) != ERROR_SUCCESS)
        return false;
    std::unique_ptr<void, decltype(&::LocalFree)> hold(sd, &::LocalFree);
    SECURITY_DESCRIPTOR_CONTROL control = 0;
    DWORD revision = 0;
    if (dacl == nullptr || !::GetSecurityDescriptorControl(sd, &control, &revision)) return false;
    if (!inherited && (control & SE_DACL_PROTECTED) == 0) {
        // Wine stores the entries of a protected DACL but drops the protected flag (D:P(...) reads back as D:(...)),
        // so under Wine only the entries are checked; on Windows the flag is required.
        if (!under_wine()) return false;
        static const bool noted = [] {
            std::fputs("  NOTE (Wine): the protected-DACL flag is not kept by Wine; only the DACL entries are checked\n", stderr);
            return true;
        }();
        (void)noted;
    }
    const std::wstring me = current_user_sid();
    bool mine = false;
    for (DWORD i = 0; i < dacl->AceCount; ++i) {
        void* ace = nullptr;
        if (!::GetAce(dacl, i, &ace)) return false;
        ACE_HEADER header{};
        std::memcpy(&header, ace, sizeof header);
        if (header.AceType != ACCESS_ALLOWED_ACE_TYPE) continue;   // deny entries only take access away
        auto* allowed = static_cast<ACCESS_ALLOWED_ACE*>(ace);
        PSID sid = &allowed->SidStart;
        if (::IsWellKnownSid(sid, WinLocalSystemSid)) continue;
        LPWSTR s = nullptr;
        if (!::ConvertSidToStringSidW(sid, &s)) return false;
        const bool is_me = me == s;
        ::LocalFree(s);
        if (!is_me) return false;
        mine = true;
    }
    return mine;
}

inline bool set_dacl(const std::filesystem::path& p, std::wstring sddl) {
    const std::wstring me = current_user_sid();
    for (std::size_t at = sddl.find(L"{me}"); at != std::wstring::npos; at = sddl.find(L"{me}"))
        sddl.replace(at, 4, me);
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!::ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd, nullptr)) return false;
    std::unique_ptr<void, decltype(&::LocalFree)> hold(sd, &::LocalFree);
    BOOL present = FALSE;
    BOOL defaulted = FALSE;
    PACL dacl = nullptr;
    if (!::GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted)) return false;
    std::wstring name = p.wstring();
    return ::SetNamedSecurityInfoW(name.data(), SE_FILE_OBJECT,
                                   DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr, nullptr,
                                   dacl, nullptr) == ERROR_SUCCESS;
}


}   // namespace astrala::test::win

#endif   // ASTRALA_WINDOWS
