// "Run until SIGINT / SIGTERM" for the kit's fake programs: block_stop_signals() before any thread starts, then
// wait_for_stop(). POSIX: sigwait on SIGINT / SIGTERM. Windows: Ctrl-C, Ctrl-Break and console close through
// SetConsoleCtrlHandler (a test that ends a fake there terminates the process; nothing else is needed).
#pragma once

#if ASTRALA_WINDOWS
#include <windows.h>
#else
#include <pthread.h>
#include <signal.h>
#endif

namespace kit_tools {

#if ASTRALA_WINDOWS
inline HANDLE& stop_event() {
    static HANDLE e = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    return e;
}
inline BOOL WINAPI on_console_ctrl(DWORD) {
    (void)::SetEvent(stop_event());
    return TRUE;
}
inline void block_stop_signals() { (void)::SetConsoleCtrlHandler(on_console_ctrl, TRUE); }
inline void wait_for_stop() { (void)::WaitForSingleObject(stop_event(), INFINITE); }
#else
inline sigset_t stop_set() {
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGINT);
    sigaddset(&set, SIGTERM);
    return set;
}
inline void block_stop_signals() {
    const sigset_t set = stop_set();
    pthread_sigmask(SIG_BLOCK, &set, nullptr);
}
inline void wait_for_stop() {
    const sigset_t set = stop_set();
    int sig = 0;
    sigwait(&set, &sig);
}
#endif

}   // namespace kit_tools
