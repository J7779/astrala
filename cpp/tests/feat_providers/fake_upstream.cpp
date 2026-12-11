// astrala-test-fake-upstream: the test kit's stand-ins for Ollama, LM Studio and a strict OpenAI-compatible server
// (kit/fake_openai, the C++ port of tests/fake_openai_server.py) on the given loopback ports, plus a fourth port that
// serves BODIES (what the fakes really received) as JSON, so stream_test.cpp can check request shapes. Replaced
// fake_upstream.py.
//
//   astrala-test-fake-upstream <ollama_port> <lmstudio_port> <custom_port> <bodies_port>
// GET /bodies -> BODIES; POST /reset -> clears BODIES (the other fake state is kept). Loopback only; prints "ready"
// and runs until killed.
#include "http_suite/kit/tools/stop_wait.hpp"   // run until SIGINT / SIGTERM (Ctrl-C on Windows)

#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

#include "kit/fake_http.hpp"
#include "kit/fake_openai.hpp"

namespace fake = astrala::kit::fake;
using astrala::Json;

int main(int argc, char** argv) {
    if (argc != 5) {
        std::fprintf(stderr, "usage: %s <ollama_port> <lmstudio_port> <custom_port> <bodies_port>\n", argv[0]);
        return 2;
    }
    kit_tools::block_stop_signals();   // before any thread starts
    auto port = [&](int i) { return static_cast<std::uint16_t>(std::strtoul(argv[i], nullptr, 10)); };
    std::vector<std::unique_ptr<astrala::kit::FakeHttpServer>> servers;
    servers.push_back(fake::start("ollama", port(1)));
    servers.push_back(fake::start("lmstudio", port(2)));
    servers.push_back(fake::start("custom", port(3)));
    servers.push_back(std::make_unique<astrala::kit::FakeHttpServer>(
        "bodies",
        [](astrala::http::Request& q) {
            if (q.method() == "POST") {
                // BODIES.clear(): fake::reset() also restores CAPS / DELAY / HAS_UNLOAD_API (never changed by this
                // program) and empties LOADED, which is put back.
                Json loaded = Json::object();
                for (const char* kind : {"ollama", "lmstudio", "custom"}) loaded.mutable_members()->emplace_back(kind, fake::loaded(kind));
                fake::reset();
                for (const auto& [kind, models] : loaded.members())
                    for (const auto& [model, state] : models.members()) fake::set_loaded(kind, model, state);
                return astrala::kit::json_reply(Json::object({{"ok", true}}));
            }
            Json out = Json::array();
            for (auto& b : fake::BODIES()) out.mutable_items()->push_back(std::move(b));
            return astrala::kit::json_reply(out);
        },
        port(4)));
    std::puts("ready");
    std::fflush(stdout);
    kit_tools::wait_for_stop();
    for (auto& s : servers) s->shutdown();
    return 0;
}
