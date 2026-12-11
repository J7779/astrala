// astrala-license: hardens the process before anything else runs, then dispatches the command.
#include <cstdio>
#include <format>

#include "cli.hpp"
#include "system.hpp"

int main(int argc, char** argv) {
    if (auto st = astrala::licensing::harden_process(); !st) {
        std::fputs(std::format("error: {}\n", st.error().message).c_str(), stderr);
        return 4;
    }
    return astrala::licensing::run(argc, argv);
}
