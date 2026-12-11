// Port of the assertions of tests/unit/test_actions.py that engine_test.cpp does not already make (builder port-u3,
// see cpp/tests/PORTED_UNIT_UI.md (ledger of port-u3)): test_guard_refuses_private_and_mixed_dns_and_other_hosts's final check that no
// request ever reached a private address (the fake API on loopback port 19104 records every request it gets; the
// netclient test seam routes every connection there, so a request the guard let through would be recorded).
#include <filesystem>
#include <string>

#include "engine.hpp"
#include "netclient/support.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::feat_actions;

namespace {

constexpr std::uint16_t kApiPort = 19104;

}   // namespace

TEST(actions_ported_guard_never_reaches_private_addresses) {
    Net net;
    auto r = std::make_shared<nt::FakeResolver>();
    r->set("mixed.example.com", {"93.184.216.34", "10.0.0.5"});
    net.resolver = r;
    net.test.connect_override = [](const netclient::IpAddress&, std::uint16_t) {
        return std::optional<netclient::Endpoint>(netclient::Endpoint{*netclient::parse_ip("127.0.0.1"), kApiPort});
    };
    nt::Recorder rec;
    rec.respond = [](const nt::SeenRequest&) { return nt::http_response(200, {}, "local"); };
    nt::RawServer server(kApiPort, rec.handler());
    HttpOptions server_mode;
    for (auto url : {"https://mixed.example.com/x", "http://127.0.0.1/x", "http://169.254.169.254/latest/meta-data"})
        CHECK(!guarded_request(net, "GET", url, {}, std::nullopt, server_mode, {}).has_value());
    HttpOptions local;
    local.server_mode = false;
    local.allow_local = true;
    auto ok = guarded_request(net, "GET", "http://127.0.0.1:9/ok", {}, std::nullopt, local, {});
    REQUIRE(ok.has_value());
    CHECK_EQ(ok->status, 200);
    HttpOptions both = local;
    both.server_mode = true;
    CHECK(!guarded_request(net, "GET", "http://127.0.0.1:9/ok", {}, std::nullopt, both, {}).has_value());
    // Exactly one request was sent: the local-mode one to the literal address.
    const auto seen = rec.all();
    REQUIRE(seen.size() == 1u);
    CHECK_EQ(seen[0].headers.at("host"), std::string("127.0.0.1:9"));
    for (const auto& s : seen) {
        CHECK(s.headers.at("host") != "10.0.0.5");
        CHECK(s.headers.at("host") != "169.254.169.254");
        CHECK(s.headers.at("host") != "mixed.example.com");
    }
}
