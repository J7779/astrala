// astrala-gpu-lock for Windows: the same program as main.cpp (same lock file, same contents, same exit codes) with
// Windows locking and process creation.
//
//     astrala-gpu-lock -- <command> [args...]
//
// The lock is an exclusive LockFileEx lock on <repo>/.test-data/gpu.lock (ASTRALA_GPU_LOCK_FILE overrides it; tests
// only), held through a handle that is not inherited, so the command does not hold it. Windows releases it when this
// process ends, however it ends. The command runs in a job object that kills it (and everything it started) when
// this process ends or is interrupted (Ctrl+C / Ctrl+Break / closing the console), as the POSIX version kills its child
// on SIGINT/SIGTERM/SIGHUP. The command line is quoted with the CommandLineToArgvW rules; no shell is involved.
#include <windows.h>
#include <shellapi.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

namespace {

constexpr std::size_t kCommandEcho = 200;   // Python: ' '.join(args)[:200]
constexpr int kPollSeconds = 1;
constexpr int kWaitNoticeEvery = 60;

constexpr std::string_view kUsage =
    "Run one command while holding the machine-wide \"one heavy GPU job\" lock.\n\n"
    "    astrala-gpu-lock -- <command> [args...]\n\n"
    "Development helper: several workers (or test runs) that each start a real generation at the same time saturate\n"
    "the GPU and can make the whole desktop unresponsive. Everything that loads a real model or runs a real generation\n"
    "outside the app goes through this lock, so only one runs at a time. The lock is a file lock\n"
    "(<repo>/.test-data/gpu.lock, shared with tools/gpu_lock.py): it is released when the command ends, however it ends.\n";

std::atomic<HANDLE> g_job{nullptr};

BOOL WINAPI on_console_event(DWORD) {
    if (HANDLE j = g_job.load(); j != nullptr) ::TerminateJobObject(j, 1);
    return FALSE;   // let the default handler end this process too
}

std::string narrow(std::wstring_view w) {
    if (w.empty()) return {};
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<std::size_t>(n > 0 ? n : 0), '\0');
    if (n > 0) ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

// One argument quoted so that CommandLineToArgvW (and the C runtime) give it back unchanged.
void append_quoted(std::wstring& line, std::wstring_view arg) {
    if (!line.empty()) line += L' ';
    if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring_view::npos) {
        line += arg;
        return;
    }
    line += L'"';
    std::size_t backslashes = 0;
    for (const wchar_t c : arg) {
        if (c == L'\\') {
            ++backslashes;
            continue;
        }
        if (c == L'"') line.append(backslashes * 2 + 1, L'\\');
        else line.append(backslashes, L'\\');
        backslashes = 0;
        line += c;
    }
    line.append(backslashes * 2, L'\\');
    line += L'"';
}

std::filesystem::path lock_path() {
    if (const wchar_t* o = ::_wgetenv(L"ASTRALA_GPU_LOCK_FILE"); o != nullptr && std::filesystem::path(o).is_absolute())
        return o;
    return std::filesystem::path(ASTRALA_REPO_ROOT) / ".test-data" / "gpu.lock";
}

// Truncates the lock file and writes `text` at its start.
void set_contents(HANDLE h, std::string_view text) {
    LARGE_INTEGER zero{};
    (void)::SetFilePointerEx(h, zero, nullptr, FILE_BEGIN);
    (void)::SetEndOfFile(h);
    while (!text.empty()) {
        DWORD done = 0;
        if (!::WriteFile(h, text.data(), static_cast<DWORD>(text.size()), &done, nullptr) || done == 0) break;
        text.remove_prefix(done);
    }
    (void)::FlushFileBuffers(h);
}

// The program to start: an absolute or relative path as given, or a bare name searched like CreateProcess would
// (SearchPathW over PATH, ".exe" appended when the name has no extension).
std::wstring find_program(const std::wstring& name) {
    if (name.find_first_of(L"\\/:") != std::wstring::npos) return name;
    std::wstring out(MAX_PATH, L'\0');
    for (;;) {
        const DWORD n = ::SearchPathW(nullptr, name.c_str(), L".exe", static_cast<DWORD>(out.size()), out.data(), nullptr);
        if (n == 0) return name;
        if (n < out.size()) {
            out.resize(n);
            return out;
        }
        out.resize(n);
    }
}

}   // namespace

int main() {
    // The arguments as UTF-16 (the narrow argv of main is in the ANSI code page).
    int argc = 0;
    wchar_t** argv = ::CommandLineToArgvW(::GetCommandLineW(), &argc);
    std::vector<std::wstring> args;
    for (int i = 1; argv != nullptr && i < argc; ++i) args.emplace_back(argv[i]);
    if (argv != nullptr) ::LocalFree(argv);
    if (!args.empty() && args.front() == L"--") args.erase(args.begin());
    if (args.empty()) {
        std::fputs(kUsage.data(), stdout);
        return 2;
    }
    const std::filesystem::path lock = lock_path();
    std::error_code ec;
    std::filesystem::create_directories(lock.parent_path(), ec);
    // Not inherited (no bInheritHandle); a reparse point at the path is opened as itself and refused.
    HANDLE h = ::CreateFileW(lock.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                             OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    FILE_ATTRIBUTE_TAG_INFO tag{};
    if (h != INVALID_HANDLE_VALUE && (!::GetFileInformationByHandleEx(h, FileAttributeTagInfo, &tag, sizeof tag) ||
                                      (tag.FileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0)) {
        ::CloseHandle(h);
        h = INVALID_HANDLE_VALUE;
        ::SetLastError(ERROR_CANT_ACCESS_FILE);
    }
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD e = ::GetLastError();
        std::fputs(std::format("[gpu_lock] cannot open {}: {}\n", narrow(lock.wstring()),
                               std::system_category().message(static_cast<int>(e)))
                       .c_str(),
                   stderr);
        return 1;
    }
    const auto t0 = std::chrono::steady_clock::now();
    for (;;) {
        OVERLAPPED ov{};
        // The byte proc::FileLock locks too (src/proc/locks.cpp), far behind the text: a locked range cannot be read, and
        // the text names the holder.
        ov.OffsetHigh = 0x40000000u;
        if (::LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &ov)) break;
        const auto waited = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - t0).count();
        if (waited % kWaitNoticeEvery == 0) {
            std::fputs(std::format("[gpu_lock] waiting for another heavy job ({} s)\n", waited).c_str(), stderr);
            std::fflush(stderr);
        }
        std::this_thread::sleep_for(std::chrono::seconds(kPollSeconds));
    }
    std::string joined;
    for (const auto& a : args) {
        if (!joined.empty()) joined += ' ';
        joined += narrow(a);
    }
    if (joined.size() > kCommandEcho) joined.resize(kCommandEcho);   // Python slices code points; ASCII commands agree
    set_contents(h, std::format("{} {}\n", ::GetCurrentProcessId(), joined));

    HANDLE job = ::CreateJobObjectW(nullptr, nullptr);
    if (job != nullptr) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        (void)::SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof li);
        g_job.store(job);
    }
    ::SetConsoleCtrlHandler(on_console_event, TRUE);

    std::wstring line;
    for (const auto& a : args) append_quoted(line, a);
    const std::wstring program = find_program(args.front());
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    int code = 0;
    // The command shares this console and its standard handles, named explicitly: without that a program started with
    // redirected output does not pass the redirection on. (The lock handle is not inheritable.)
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = ::GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = ::GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError = ::GetStdHandle(STD_ERROR_HANDLE);
    for (HANDLE s : {si.hStdInput, si.hStdOutput, si.hStdError})
        if (s != nullptr && s != INVALID_HANDLE_VALUE) (void)::SetHandleInformation(s, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    if (!::CreateProcessW(program.c_str(), line.data(), nullptr, nullptr, TRUE, CREATE_SUSPENDED, nullptr, nullptr, &si, &pi)) {
        const DWORD e = ::GetLastError();
        // Python: FileNotFoundError escapes subprocess.call -> traceback, exit status 1.
        std::fputs(std::format("[gpu_lock] cannot run {}: {}\n", narrow(args.front()),
                               std::system_category().message(static_cast<int>(e)))
                       .c_str(),
                   stderr);
        code = 1;
    } else {
        if (job != nullptr) (void)::AssignProcessToJobObject(job, pi.hProcess);
        ::ResumeThread(pi.hThread);
        ::CloseHandle(pi.hThread);
        ::WaitForSingleObject(pi.hProcess, INFINITE);
        DWORD status = 1;
        (void)::GetExitCodeProcess(pi.hProcess, &status);
        ::CloseHandle(pi.hProcess);
        code = static_cast<int>(status);
    }
    g_job.store(nullptr);
    if (job != nullptr) ::CloseHandle(job);   // kills anything the command left running
    set_contents(h, {});
    ::CloseHandle(h);   // releases the lock
    return code;
}
