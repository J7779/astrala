// astrala-fake-openai: tests/fake_openai_server.py as a program.
//   astrala-fake-openai [--ollama 11434] [--lmstudio 1234] [--custom 18555]
// Runs until SIGINT / SIGTERM. Loopback only.
#include "stop_wait.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>

#include "kit/fake_openai.hpp"

namespace {
int wait_for_signal() {
    kit_tools::block_stop_signals();
    kit_tools::wait_for_stop();
    return 0;
}
}   // namespace

int main(int argc, char** argv) {
    kit_tools::block_stop_signals();   // before any thread starts
    unsigned ollama = 11434, lmstudio = 1234, custom = 18555;
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string_view a = argv[i];
        const auto v = static_cast<unsigned>(std::strtoul(argv[i + 1], nullptr, 10));
        if (v == 0 || v > 65535) return 2;
        if (a == "--ollama") ollama = v;
        else if (a == "--lmstudio") lmstudio = v;
        else if (a == "--custom") custom = v;
        else {
            std::fprintf(stderr, "usage: %s [--ollama N] [--lmstudio N] [--custom N]\n", argv[0]);
            return 2;
        }
    }
    try {
        auto a = astrala::kit::fake::start("ollama", static_cast<std::uint16_t>(ollama));
        auto b = astrala::kit::fake::start("lmstudio", static_cast<std::uint16_t>(lmstudio));
        auto c = astrala::kit::fake::start("custom", static_cast<std::uint16_t>(custom));
        std::printf("fake ollama :%u  lmstudio :%u  custom :%u (key: test-key)\n", ollama, lmstudio, custom);
        std::fflush(stdout);
        return wait_for_signal();
    } catch (const std::exception& e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 1;
    }
}
