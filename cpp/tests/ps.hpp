// Test helper: the running processes with their parents and command lines, as `ps -axo pid=,ppid=,command=` lists them.
// Windows has no ps: the same comes from the process snapshot and each process's own record of its command line (empty
// for processes this user may not look at).
#pragma once

#include <chrono>
#include <cstdint>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/proc/process.hpp"

#if ASTRALA_WINDOWS
#include <windows.h>
// after windows.h:
#include <tlhelp32.h>
#include <winternl.h>
#endif

namespace astrala::testing {

struct PsRow {
    int pid = 0;
    int ppid = 0;
    std::string command;
};

#if ASTRALA_WINDOWS
inline std::string ps_command_line(DWORD pid) {
    using Query = NTSTATUS(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
    static const Query query = [] {
        HMODULE nt = ::GetModuleHandleW(L"ntdll.dll");
        return nt == nullptr ? nullptr : reinterpret_cast<Query>(reinterpret_cast<void*>(::GetProcAddress(nt, "NtQueryInformationProcess")));
    }();
    HANDLE h = query == nullptr ? nullptr : ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (h == nullptr) return {};
    std::vector<std::uint64_t> buf(9000);   // a UNICODE_STRING followed by its text (at most 64 KiB)
    ULONG len = 0;
    constexpr ULONG kProcessCommandLineInformation = 60;
    const NTSTATUS st = query(h, kProcessCommandLineInformation, buf.data(), static_cast<ULONG>(buf.size() * sizeof(std::uint64_t)), &len);
    ::CloseHandle(h);
    if (st < 0) return {};
    const auto* text = reinterpret_cast<const UNICODE_STRING*>(buf.data());   // what the call wrote
    const int chars = static_cast<int>(text->Length / sizeof(wchar_t));
    if (chars == 0) return {};
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, text->Buffer, chars, nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<std::size_t>(n > 0 ? n : 0), '\0');
    if (n > 0) (void)::WideCharToMultiByte(CP_UTF8, 0, text->Buffer, chars, out.data(), n, nullptr, nullptr);
    return out;
}

inline std::vector<PsRow> ps_rows() {
    std::vector<PsRow> rows;
    HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return rows;
    PROCESSENTRY32W e{};
    e.dwSize = sizeof e;
    for (BOOL ok = ::Process32FirstW(snap, &e); ok != 0; ok = ::Process32NextW(snap, &e)) {
        rows.push_back({static_cast<int>(e.th32ProcessID), static_cast<int>(e.th32ParentProcessID), ps_command_line(e.th32ProcessID)});
    }
    ::CloseHandle(snap);
    return rows;
}
#else
inline std::vector<PsRow> ps_rows() {
    proc::SpawnOptions o;
    o.argv = {"/bin/ps", "-axww", "-o", "pid=,ppid=,command="};
    o.env = proc::Environment::engine();
    proc::CaptureLimits lim;
    lim.head_bytes = 16u << 20;
    lim.timeout = std::chrono::seconds(20);
    std::vector<PsRow> rows;
    auto ps = proc::run_capture(o, lim);
    if (!ps) return rows;
    std::istringstream in(ps->head);
    std::string line;
    while (std::getline(in, line)) {
        std::istringstream ls(line);
        PsRow row;
        if (!(ls >> row.pid >> row.ppid)) continue;
        std::getline(ls >> std::ws, row.command);
        rows.push_back(std::move(row));
    }
    return rows;
}
#endif

// The command line of one process ("" when it is not running).
inline std::string ps_command(long long pid) {
    for (auto& r : ps_rows())
        if (r.pid == pid) return std::move(r.command);
    return {};
}
// True if some process's command line contains `text` ("\\" and "/" count as the same on Windows).
inline bool ps_any(std::string_view text) {
    const auto plain = [](std::string s) {
#if ASTRALA_WINDOWS
        for (char& c : s)
            if (c == '\\') c = '/';
#endif
        return s;
    };
    const std::string wanted = plain(std::string(text));
    for (const auto& r : ps_rows())
        if (plain(r.command).find(wanted) != std::string::npos) return true;
    return false;
}

}   // namespace astrala::testing
