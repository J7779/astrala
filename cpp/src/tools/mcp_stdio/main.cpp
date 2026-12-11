// main() of `astrala-mcp-stdio` (tools/astrala_mcp_stdio.py). SIGPIPE ignored: a client that closes stdout ends the
// bridge with exit 0. Windows: no SIGPIPE (the failed write ends it the same way); stdio in binary mode, arguments and
// environment as UTF-8 (clitools::program_args).
#include <csignal>
#include <cstring>
#include <string>
#include <vector>

#include "astrala/clitools/mcp_stdio.hpp"

#if !ASTRALA_WINDOWS
extern "C" char** environ;
#endif

int main(int argc, char** argv) {
#if ASTRALA_WINDOWS
    astrala::clitools::prepare_stdio();
    const std::vector<std::string> args = astrala::clitools::program_args(argc, argv);
    const auto env = astrala::clitools::program_environment(nullptr);
#else
    std::signal(SIGPIPE, SIG_IGN);
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) args.emplace_back(argv[i], std::strlen(argv[i]));
    const auto env = astrala::clitools::Env::from_environ(environ);
#endif
    return astrala::clitools::mcp_stdio::run(args, env, astrala::clitools::Io{});
}
