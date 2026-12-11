// main() of `astrala` (tools/astrala_cli.py): the environment, Ctrl-C -> the interrupt token (the run is
// cancelled on the server), SIGPIPE ignored (a closed stdout ends the program with exit 0, as Python's
// BrokenPipeError handler). Windows: Ctrl-C / Ctrl-Break through SetConsoleCtrlHandler (there is no SIGPIPE: a write
// to a closed pipe fails with an error), arguments and environment as UTF-8 (clitools::program_args).
#if ASTRALA_WINDOWS
#include <windows.h>
#endif

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstring>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

#include "astrala/clitools/cli.hpp"

#if !ASTRALA_WINDOWS
extern "C" char** environ;
#endif

namespace {

std::atomic<bool> g_interrupted{false};

#if ASTRALA_WINDOWS
BOOL WINAPI on_console_ctrl(DWORD type) {
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT) {
        g_interrupted.store(true);
        return TRUE;   // handled: the watcher cancels the run, the program ends on its own
    }
    return FALSE;
}
#else
extern "C" void on_sigint(int) { g_interrupted.store(true); }
#endif

}   // namespace

int main(int argc, char** argv) {
#if ASTRALA_WINDOWS
    astrala::clitools::prepare_stdio();
    (void)::SetConsoleCtrlHandler(on_console_ctrl, TRUE);
    std::stop_source interrupt;
#else
    std::signal(SIGPIPE, SIG_IGN);
    struct sigaction sa{};
    sa.sa_handler = on_sigint;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;   // no SA_RESTART: a blocking read of stdin returns EINTR
    sigaction(SIGINT, &sa, nullptr);

    std::stop_source interrupt;
    sigset_t block{};
    sigemptyset(&block);
    sigaddset(&block, SIGINT);
    sigset_t old{};
    pthread_sigmask(SIG_BLOCK, &block, &old);   // the watcher never takes the signal itself
#endif
    std::jthread watcher([&interrupt](std::stop_token st) {
        while (!st.stop_requested()) {
            if (g_interrupted.load()) {
                interrupt.request_stop();
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    });
#if !ASTRALA_WINDOWS
    pthread_sigmask(SIG_SETMASK, &old, nullptr);
#endif

#if ASTRALA_WINDOWS
    const std::vector<std::string> args = astrala::clitools::program_args(argc, argv);
    const auto env = astrala::clitools::program_environment(nullptr);
#else
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) args.emplace_back(argv[i], std::strlen(argv[i]));
    const auto env = astrala::clitools::Env::from_environ(environ);
#endif
    const int code = astrala::clitools::cli::run(args, env, astrala::clitools::Io{}, interrupt.get_token());
    watcher.request_stop();
    return code;
}
