// test_ui_suite entry point: skips (77) when no browser or server binary is present, else runs every TEST.
#include <cstdio>
#include <format>
#include <string>

#if ASTRALA_WINDOWS
// Windows: the kit (uikit.cpp) is not built (tests/ui_suite/CMakeLists.txt), so the suite only reports why.
int main() {
    std::fputs("ui_suite skipped: the UI kit starts the server and Chrome with posix_spawn and "
               "--remote-debugging-pipe on descriptors 3/4 (POSIX only, not ported to Windows)\n",
               stderr);
    return 77;
}
#else
#include <csignal>

#include "test.hpp"
#include "uikit.hpp"

int main(int argc, char** argv) {
    std::signal(SIGPIPE, SIG_IGN);   // a server that closed the connection is a failed write, not the end of the suite
    std::string why;
    if (!uikit::environment_ready(why)) {
        std::fputs(std::format("ui_suite skipped: {}\n", why).c_str(), stderr);
        return 77;
    }
    return ::astrala::test::run_all(argc, argv);
}
#endif
