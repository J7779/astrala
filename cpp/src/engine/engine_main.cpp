// astrala-engine: one program for the four C++ inference engines Astrala runs as sandboxed child processes.
//   astrala-engine <tool> [args...]
// runs the upstream program <tool> (same options, same output, same exit codes) with argv[0] = <tool>.
// macOS: the upstream main() functions are renamed to <tool>_main by cpp/src/engine/isolate.cmake (`ld -alias`), each
// project linked as one object whose other symbols are all local, and called directly.
// Linux: each upstream program is its own executable in astrala-engine.d/ next to this program (engine_other.cmake);
// astrala-engine replaces itself with it (execv), so the process, its sandbox, output and exit code are the same.
// Only the tool names below are accepted: the name never becomes a path by itself.
#include <array>
#include <cstdio>
#include <span>
#include <string_view>

#if ASTRALA_MACOS
extern "C" {
int llama_server_main(int argc, char** argv);
int llama_bench_main(int argc, char** argv);
int llama_fit_params_main(int argc, char** argv);
int whisper_cli_main(int argc, char** argv);
int whisper_server_main(int argc, char** argv);
int sd_cli_main(int argc, char** argv);
int sd_server_main(int argc, char** argv);
int ace_lm_main(int argc, char** argv);
int ace_synth_main(int argc, char** argv);
int ace_server_main(int argc, char** argv);
int ace_understand_main(int argc, char** argv);
}
#elif ASTRALA_WINDOWS
#include <windows.h>
#include <shellapi.h>
#include <string>
#else
#include <cerrno>
#include <cstring>
#include <string>
#include <unistd.h>
#endif

namespace {

#if ASTRALA_MACOS
struct Tool {
    std::string_view name;
    int (*entry)(int, char**);
};

constexpr std::array kTools{
    Tool{"llama-server", &llama_server_main},     Tool{"llama-bench", &llama_bench_main},
    Tool{"llama-fit-params", &llama_fit_params_main},
    Tool{"whisper-cli", &whisper_cli_main},       Tool{"whisper-server", &whisper_server_main},
    Tool{"sd-cli", &sd_cli_main},                 Tool{"sd-server", &sd_server_main},
    Tool{"ace-lm", &ace_lm_main},                 Tool{"ace-synth", &ace_synth_main},
    Tool{"ace-server", &ace_server_main},         Tool{"ace-understand", &ace_understand_main},
};
#else
struct Tool {
    std::string_view name;
};

constexpr std::array kTools{
    Tool{"llama-server"}, Tool{"llama-bench"},   Tool{"llama-fit-params"}, Tool{"whisper-cli"},
    Tool{"whisper-server"}, Tool{"sd-cli"},      Tool{"sd-server"},        Tool{"ace-lm"},
    Tool{"ace-synth"},    Tool{"ace-server"},    Tool{"ace-understand"},
};

#if ASTRALA_WINDOWS
constexpr int kExitExec = 127;

// One argument quoted so that CommandLineToArgvW (the C runtime's parser) gives it back unchanged.
std::wstring quote_arg(const std::wstring& a) {
    if (!a.empty() && a.find_first_of(L" \t\n\v\"") == std::wstring::npos) return a;
    std::wstring q = L"\"";
    for (std::size_t i = 0;; ++i) {
        std::size_t slashes = 0;
        while (i < a.size() && a[i] == L'\\') {
            ++i;
            ++slashes;
        }
        if (i == a.size()) {
            q.append(slashes * 2, L'\\');   // before the closing quote
            break;
        }
        if (a[i] == L'"') {
            q.append(slashes * 2 + 1, L'\\');
            q.push_back(L'"');
        } else {
            q.append(slashes, L'\\');
            q.push_back(a[i]);
        }
    }
    q.push_back(L'"');
    return q;
}

// Windows has no exec(): the tool runs as a child in the same job object (jobs are inherited, so the sandbox and the
// kill-the-whole-tree rule of the caller still apply), with the same standard handles; its exit code is returned.
// The arguments are taken from the UTF-16 command line, so non-ASCII paths arrive intact.
int run_tool(std::string_view tool, int, char**) {
    std::wstring self(32768, L'\0');
    const DWORD n = ::GetModuleFileNameW(nullptr, self.data(), static_cast<DWORD>(self.size()));
    if (n == 0 || n >= self.size()) {
        std::fputs("astrala-engine: cannot find its own folder\n", stderr);
        return kExitExec;
    }
    self.resize(n);
    const auto slash = self.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return kExitExec;
    const std::wstring wtool(tool.begin(), tool.end());   // tool names are ASCII (checked against kTools)
    const std::wstring path = self.substr(0, slash) + L"\\astrala-engine.d\\" + wtool + L".exe";

    int wargc = 0;
    LPWSTR* wargv = ::CommandLineToArgvW(::GetCommandLineW(), &wargc);
    if (wargv == nullptr || wargc < 2) return kExitExec;
    std::wstring cmd = quote_arg(wtool);   // argv[0] of the tool is its own name
    for (int i = 2; i < wargc; ++i) cmd += L" " + quote_arg(wargv[i]);
    ::LocalFree(wargv);

    STARTUPINFOW si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = ::GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = ::GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError = ::GetStdHandle(STD_ERROR_HANDLE);
    PROCESS_INFORMATION pi{};
    if (!::CreateProcessW(path.c_str(), cmd.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)) {
        std::fprintf(stderr, "astrala-engine: cannot run %.*s (error %lu)\n", static_cast<int>(tool.size()), tool.data(),
                     ::GetLastError());
        return kExitExec;
    }
    ::CloseHandle(pi.hThread);
    ::WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = kExitExec;
    ::GetExitCodeProcess(pi.hProcess, &code);
    ::CloseHandle(pi.hProcess);
    return static_cast<int>(code);
}
#else
constexpr int kExitExec = 127;

// The folder of this executable, from /proc/self/exe (never from argv[0] or PATH).
std::string self_dir() {
    std::array<char, 4096> buf{};
    const ssize_t n = ::readlink("/proc/self/exe", buf.data(), buf.size() - 1);
    if (n <= 0) return {};
    std::string p(buf.data(), static_cast<std::size_t>(n));
    const auto slash = p.rfind('/');
    return slash == std::string::npos ? std::string() : p.substr(0, slash);
}

int run_tool(std::string_view tool, int argc, char** argv) {
    const std::string dir = self_dir();
    if (dir.empty()) {
        std::fputs("astrala-engine: cannot find its own folder\n", stderr);
        return kExitExec;
    }
    const std::string path = dir + "/astrala-engine.d/" + std::string(tool);
    // argv[1..argc] with argv[1] (the tool name) as the program's argv[0]
    const std::span<char*> args(argv, static_cast<std::size_t>(argc) + 1);
    ::execv(path.c_str(), args.subspan(1).data());
    std::fprintf(stderr, "astrala-engine: cannot run %s: %s\n", path.c_str(), std::strerror(errno));
    return kExitExec;
}
#endif   // ASTRALA_WINDOWS
#endif   // ASTRALA_MACOS

constexpr int kExitUsage = 2;

void usage(std::FILE* out) noexcept {
    std::fputs("usage: astrala-engine <tool> [args...]\n"
               "tools: llama.cpp llama-server llama-bench llama-fit-params; whisper.cpp whisper-cli whisper-server;\n"
               "       stable-diffusion.cpp sd-cli sd-server; acestep.cpp ace-lm ace-synth ace-server ace-understand\n"
               "Each tool takes the options of the upstream program of that name (astrala-engine <tool> --help).\n",
               out);
}

}   // namespace

int main(int argc, char** argv) {
    // argv has argc + 1 entries (argv[argc] is null); the tool gets argv[1..argc] with its own name as argv[0].
    const std::span<char*> args(argv, static_cast<std::size_t>(argc) + 1);
    if (argc < 2 || args[1] == nullptr) {
        usage(stderr);
        return kExitUsage;
    }
    const std::string_view tool(args[1]);
    if (tool == "--help" || tool == "-h") {
        usage(stdout);
        return 0;
    }
    for (const auto& t : kTools) {
        if (t.name != tool) continue;
#if ASTRALA_MACOS
        return t.entry(argc - 1, args.subspan(1).data());
#else
        return run_tool(t.name, argc, argv);
#endif
    }
    std::fprintf(stderr, "astrala-engine: unknown tool '%.*s'\n", static_cast<int>(tool.size() > 64 ? 64 : tool.size()), tool.data());
    usage(stderr);
    return kExitUsage;
}
