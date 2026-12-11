// Windows child program of the proc tests (the counterpart of child.cpp, which needs POSIX): helpful and hostile
// behaviours, plus probes of what a sandbox lets the program do.
//
//     astrala-test-proc-child.exe <mode> [args...]
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

std::string narrow(std::wstring_view s) {
    if (s.empty()) return {};
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<std::size_t>(std::max(n, 0)), '\0');
    if (n > 0) ::WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring widen(std::string_view s) {
    if (s.empty()) return {};
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(static_cast<std::size_t>(std::max(n, 0)), L'\0');
    if (n > 0) ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

void put(HANDLE h, std::string_view s) {
    while (!s.empty()) {
        DWORD n = 0;
        if (::WriteFile(h, s.data(), static_cast<DWORD>(std::min<std::size_t>(s.size(), 1 << 20)), &n, nullptr) == 0 || n == 0) {
            ::ExitProcess(0);   // the reader is gone
        }
        s.remove_prefix(n);
    }
}

void say(std::string_view s) { put(::GetStdHandle(STD_OUTPUT_HANDLE), s); }

[[noreturn]] void sleep_forever(int seconds = 120) {
    ::Sleep(static_cast<DWORD>(seconds) * 1000);
    ::ExitProcess(0);
}

long arg_long(const std::vector<std::string>& args, std::size_t i, long fallback) {
    if (i >= args.size()) return fallback;
    char* end = nullptr;
    const long v = std::strtol(args[i].c_str(), &end, 10);
    return end != nullptr && *end == '\0' ? v : fallback;
}

std::wstring self_path() {
    std::wstring buf(32768, L'\0');
    const DWORD n = ::GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    buf.resize(n);
    return buf;
}

// Starts this program again with `mode` (no handles inherited); its pid, or 0.
DWORD start_self(const wchar_t* mode) {
    std::wstring cmd = L"\"" + self_path() + L"\" " + mode;
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    if (::CreateProcessW(self_path().c_str(), cmd.data(), nullptr, nullptr, FALSE, DETACHED_PROCESS, nullptr, nullptr, &si, &pi) == 0) {
        return 0;
    }
    ::CloseHandle(pi.hThread);
    ::CloseHandle(pi.hProcess);
    return pi.dwProcessId;
}

std::string error_word(DWORD e) {
    if (e == ERROR_ACCESS_DENIED) return "denied";
    if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) return "missing";
    return "error " + std::to_string(e);
}

}   // namespace

int wmain(int argc, wchar_t** wargv) {
    std::vector<std::string> all;
    for (int i = 0; i < argc; ++i) all.push_back(narrow(wargv[i]));
    if (all.size() < 2) {
        put(::GetStdHandle(STD_ERROR_HANDLE), "unknown mode\n");
        return 2;
    }
    const std::string mode = all[1];
    const std::vector<std::string> args(all.begin() + 2, all.end());
    if (mode == "env") {
        std::vector<std::string> lines;
        wchar_t* block = ::GetEnvironmentStringsW();
        for (const wchar_t* p = block; p != nullptr && *p != L'\0';) {
            const std::wstring_view w(p);
            p += w.size() + 1;
            if (!w.empty() && w.front() != L'=') lines.push_back(narrow(w));
        }
        if (block != nullptr) ::FreeEnvironmentStringsW(block);
        std::ranges::sort(lines);
        std::string out;
        for (const auto& l : lines) out += l + "\n";
        say(out);
    } else if (mode == "argv") {   // the arguments as the C runtime split them, one per line, in brackets
        std::string out;
        for (const auto& a : args) out += "[" + a + "]\n";
        say(out);
    } else if (mode == "exit") {
        ::ExitProcess(static_cast<UINT>(arg_long(args, 0, 0)));
    } else if (mode == "ignore_term" || mode == "sleep") {
        say("ready\n");
        sleep_forever();
    } else if (mode == "quiet_sleep") {   // writes nothing (its streams may be closed)
        sleep_forever();
    } else if (mode == "fork_exit" || mode == "fork_stay") {
        std::string pids;
        for (int i = 0; i < 3; ++i) pids += (i ? " " : "") + std::to_string(start_self(L"quiet_sleep"));
        say(pids + "\n");
        if (mode == "fork_exit") ::ExitProcess(0);
        sleep_forever();
    } else if (mode == "close_stdout") {
        say("bye\n");
        ::CloseHandle(::GetStdHandle(STD_OUTPUT_HANDLE));
        sleep_forever();
    } else if (mode == "flood_line") {
        const std::string chunk(65536, 'x');
        while (true) say(chunk);
    } else if (mode == "flood_lines") {
        std::string block;
        for (int i = 0; i < 600; ++i) block += std::string(100, 'y') + "\n";
        while (true) say(block);
    } else if (mode == "bytes") {
        const auto n = static_cast<std::size_t>(std::max(0L, arg_long(args, 0, 0)));
        std::string out;
        out.reserve(n);
        for (std::size_t i = 0; i < n; ++i) out.push_back(static_cast<char>('0' + i % 10));
        say(out);
    } else if (mode == "alloc") {
        const auto mib = static_cast<std::size_t>(std::max(0L, arg_long(args, 0, 0)));
        std::vector<unsigned char> block(mib * 1024 * 1024);
        for (std::size_t i = 0; i < block.size(); i += 4096) block[i] = 1;
        say("held\n");
        const double secs = args.size() > 1 ? std::strtod(args[1].c_str(), nullptr) : 2.0;
        std::this_thread::sleep_for(std::chrono::duration<double>(secs));
        volatile unsigned char keep = block.empty() ? 0 : block[0];
        (void)keep;
    } else if (mode == "stderr") {
        say("out\n");
        put(::GetStdHandle(STD_ERROR_HANDLE), "err\n");
    } else if (mode == "cr") {
        say("a\rb\nc\r\nlast");
    } else if (mode == "echo") {   // stdin to stdout until end of input
        char buf[4096];
        DWORD n = 0;
        while (::ReadFile(::GetStdHandle(STD_INPUT_HANDLE), buf, sizeof buf, &n, nullptr) != 0 && n > 0) say(std::string_view(buf, n));
    } else if (mode == "flock_hold") {   // the FileLock byte (see locks.cpp) until stdin closes
        if (args.empty()) return 2;
        HANDLE h = ::CreateFileW(widen(args[0]).c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                 OPEN_ALWAYS, 0, nullptr);
        OVERLAPPED ov{};
        ov.OffsetHigh = 0x40000000u;
        if (h == INVALID_HANDLE_VALUE || ::LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK, 0, 1, 0, &ov) == 0) return 1;
        say("locked\n");
        char buf[4096];
        DWORD n = 0;
        while (::ReadFile(::GetStdHandle(STD_INPUT_HANDLE), buf, sizeof buf, &n, nullptr) != 0 && n > 0) {
        }
    } else if (mode == "read") {   // sandbox probe: read the first bytes of a file
        HANDLE h = ::CreateFileW(widen(args.empty() ? "" : args[0]).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                 nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            say(error_word(::GetLastError()) + "\n");
            return 0;
        }
        ::CloseHandle(h);
        say("ok\n");
    } else if (mode == "write") {   // sandbox probe: create (or open) a file and write to it
        HANDLE h = ::CreateFileW(widen(args.empty() ? "" : args[0]).c_str(), GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS,
                                 FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            say(error_word(::GetLastError()) + "\n");
            return 0;
        }
        DWORD n = 0;
        const bool ok = ::WriteFile(h, "x", 1, &n, nullptr) != 0;
        ::CloseHandle(h);
        say(ok ? "ok\n" : "denied\n");
    } else if (mode == "spawn") {   // sandbox probe: start another process
        say(start_self(L"exit 0") != 0 ? "ok\n" : error_word(::GetLastError()) + "\n");
    } else if (mode == "connect") {   // sandbox probe: TCP to 127.0.0.1:<port>
        WSADATA wsa{};
        if (::WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
            say("nosocket\n");
            return 0;
        }
        const SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET) {
            say("nosocket\n");
            return 0;
        }
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = ::htons(static_cast<u_short>(arg_long(args, 0, 0)));
        a.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
        const int rc = ::connect(s, reinterpret_cast<const sockaddr*>(&a), sizeof a);
        say(rc == 0 ? "ok\n" : "error " + std::to_string(::WSAGetLastError()) + "\n");
        ::closesocket(s);
    } else if (mode == "listen") {   // bind 127.0.0.1:0, print the port, accept one connection, say "hello"
        WSADATA wsa{};
        if (::WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 1;
        const SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
        int len = sizeof a;
        if (s == INVALID_SOCKET || ::bind(s, reinterpret_cast<const sockaddr*>(&a), sizeof a) != 0 || ::listen(s, 1) != 0 ||
            ::getsockname(s, reinterpret_cast<sockaddr*>(&a), &len) != 0) {
            say("nolisten\n");
            return 1;
        }
        say(std::to_string(::ntohs(a.sin_port)) + "\n");
        const SOCKET c = ::accept(s, nullptr, nullptr);
        if (c != INVALID_SOCKET) {
            (void)::send(c, "hello", 5, 0);
            ::closesocket(c);
        }
    } else {
        put(::GetStdHandle(STD_ERROR_HANDLE), "unknown mode\n");
        ::ExitProcess(2);
    }
    return 0;
}
