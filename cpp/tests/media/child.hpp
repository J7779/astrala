// Test-only stand-in for posix_spawn on Windows (probe_args_test.cpp, mutation_test.cpp). Kept out of fixtures.hpp:
// windows.h defines macros (far, near, ...) that clash with ordinary names in the other tests.
#pragma once

#if ASTRALA_WINDOWS
#include <windows.h>

#include <filesystem>
#include <string>
#include <vector>

namespace media_test {
// Test-only stand-in for posix_spawn on Windows: runs `exe args...` with stdin from in_path, stdout to out_path and
// stderr discarded; returns the exit status (-1 if it could not start). Arguments are quoted by the
// CommandLineToArgvW rules.
inline std::wstring quote_arg(const std::wstring& a) {
    if (!a.empty() && a.find_first_of(L" \t\n\v\"") == std::wstring::npos) return a;
    std::wstring out = L"\"";
    std::size_t slashes = 0;
    for (const wchar_t c : a) {
        if (c == L'\\') {
            ++slashes;
            continue;
        }
        if (c == L'"') out.append(slashes * 2 + 1, L'\\');
        else out.append(slashes, L'\\');
        slashes = 0;
        out.push_back(c);
    }
    out.append(slashes * 2, L'\\');
    out.push_back(L'"');
    return out;
}

inline int run_child(const std::filesystem::path& exe, const std::vector<std::string>& args,
                     const std::filesystem::path& in_path, const std::filesystem::path& out_path) {
    SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    HANDLE in = ::CreateFileW(in_path.c_str(), GENERIC_READ, FILE_SHARE_READ, &sa, OPEN_EXISTING, 0, nullptr);
    HANDLE out = ::CreateFileW(out_path.c_str(), GENERIC_WRITE, 0, &sa, CREATE_ALWAYS, 0, nullptr);
    HANDLE err = ::CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    std::wstring cmd = quote_arg(exe.native());
    for (const auto& a : args) cmd += L" " + quote_arg(std::filesystem::path(a).native());
    STARTUPINFOW si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = in;
    si.hStdOutput = out;
    si.hStdError = err;
    PROCESS_INFORMATION pi{};
    int status = -1;
    if (::CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi) != FALSE) {
        (void)::WaitForSingleObject(pi.hProcess, INFINITE);
        DWORD code = 0;
        if (::GetExitCodeProcess(pi.hProcess, &code) != FALSE) status = static_cast<int>(code);
        (void)::CloseHandle(pi.hThread);
        (void)::CloseHandle(pi.hProcess);
    }
    for (HANDLE h : {in, out, err})
        if (h != INVALID_HANDLE_VALUE) (void)::CloseHandle(h);
    return status;
}
}   // namespace media_test
#endif
