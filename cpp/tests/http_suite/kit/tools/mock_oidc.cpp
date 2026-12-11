// astrala-mock-oidc: tests/mock_oidc.py main() as a program.
//   astrala-mock-oidc [--port 8095] [--email alice@example.com] [--groups a,b]
// The client id / secret are fixed TEST values, not real credentials. Runs until SIGINT / SIGTERM.
#include "stop_wait.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>

#include "kit/mock_oidc.hpp"

using namespace astrala::kit;

int main(int argc, char** argv) {
    kit_tools::block_stop_signals();   // before any thread starts
    unsigned port = 8095;
    std::string email = "alice@example.com", groups;
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string_view a = argv[i];
        if (a == "--port") port = static_cast<unsigned>(std::strtoul(argv[i + 1], nullptr, 10));
        else if (a == "--email") email = argv[i + 1];
        else if (a == "--groups") groups = argv[i + 1];
        else {
            std::fprintf(stderr, "usage: %s [--port N] [--email E] [--groups a,b]\n", argv[0]);
            return 2;
        }
    }
    if (port == 0 || port > 65535) return 2;
    try {
        MockOIDC mock(static_cast<std::uint16_t>(port));
        mock.set_knob("email", email);
        if (!groups.empty()) {
            Json g = Json::array();
            std::size_t pos = 0;
            while (pos <= groups.size()) {
                auto c = groups.find(',', pos);
                std::string one = groups.substr(pos, c == std::string::npos ? std::string::npos : c - pos);
                if (!one.empty()) g.push_back(one);
                if (c == std::string::npos) break;
                pos = c + 1;
            }
            mock.set_knob("groups", g);
        }
        mock.start();
        std::printf("Mock OIDC provider on %s\n  issuer        = %s\n  client_id     = %s\n  client_secret = %s   (fixed test value)\nCtrl-C to stop.\n",
                    mock.issuer().c_str(), mock.issuer().c_str(), mock.client_id.c_str(), mock.client_secret.c_str());
        std::fflush(stdout);
        kit_tools::wait_for_stop();
        mock.stop();
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 1;
    }
}
