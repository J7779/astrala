// Core item 35 (2026-12-09): the LAN listener is declared to the guarded clients' own-listener registry while it
// runs and removed when it is switched off (Python netguard reads LanServer.bound).
#include <algorithm>
#include <format>

#include "astrala/app/pipeline.hpp"
#include "astrala/feat_publish/lanserve.hpp"
#include "fakes.hpp"
#include "test.hpp"

using namespace astrala;
using namespace pubtest;
using namespace astrala::feat_publish;

namespace {
constexpr std::uint16_t kRegistryLanPort = 18330;   // WP-01's port range (18300-18349)

bool declared(std::uint16_t port) {
    const auto list = app::own_listener_list();
    return std::ranges::any_of(list, [&](const auto& l) { return l.second == port; });
}
bool listening(std::uint16_t port) {
    const auto ports = app::listening_ports_of_this_process();
    return std::ranges::find(ports, port) != ports.end();
}
}   // namespace

TEST(lan_listener_is_an_own_listener_while_it_runs) {
    World w("lan-registry", "local");
    REQUIRE(w.app->ok());
    auto api = w.app->services().find<PublishApi>();
    REQUIRE(api != nullptr);
    lan::LanServer server(api);
    server.set_address_source([] { return std::pair<Json, std::optional<std::string>>(Json::array(), std::string("mac.local")); });
    CHECK(!declared(kRegistryLanPort));
    REQUIRE(server.start("127.0.0.1", kRegistryLanPort, {}, w.app->services()).has_value());
    CHECK(listening(kRegistryLanPort));
    CHECK(declared(kRegistryLanPort));
    server.stop();
    CHECK(!listening(kRegistryLanPort));
    CHECK(!declared(kRegistryLanPort));

    // Port 0: the port the system picked is the one declared, and removed again.
    REQUIRE(server.start("127.0.0.1", 0, {}, w.app->services()).has_value());
    const auto bound = server.bound();
    REQUIRE(bound.has_value());
    CHECK(bound->second != 0);
    CHECK(listening(bound->second));
    CHECK(declared(bound->second));
    server.stop();
    CHECK(!declared(bound->second));

    // A start that fails (the port is taken: here by the main listener) leaves nothing declared for it.
    const auto main_port = static_cast<std::uint16_t>(w.app->port());
    const std::size_t before = app::own_listener_list().size();
    CHECK(!server.start("127.0.0.1", main_port, {}, w.app->services()).has_value());
    CHECK_EQ(app::own_listener_list().size(), before);
    CHECK(declared(main_port));   // the main listener's own entry is untouched
}

// Through the settings route, as the owner switches it on and off.
TEST(lanserve_switch_declares_and_removes) {
    World w("lan-registry-switch", "local");
    REQUIRE(w.app->ok());
    auto on = w.app->put("/api/lanserve", std::format(R"({{"enabled":true,"port":{},"interface":"127.0.0.1"}})", kRegistryLanPort + 1));
    CHECK_EQ(on.status, 200);
    CHECK(declared(kRegistryLanPort + 1));
    auto off = w.app->put("/api/lanserve", R"({"enabled":false})");
    CHECK_EQ(off.status, 200);
    CHECK(!declared(kRegistryLanPort + 1));
    CHECK(!listening(kRegistryLanPort + 1));
}
