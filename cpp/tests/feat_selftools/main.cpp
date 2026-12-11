#include <csignal>

#include "st_support.hpp"
#include "test.hpp"

namespace {
[[maybe_unused]] const bool kNoSigpipe = [] {
#if !ASTRALA_WINDOWS   // Winsock never raises SIGPIPE
    std::signal(SIGPIPE, SIG_IGN);
#endif
    return true;
}();

}   // namespace

namespace sttest {

AppSet make_app(bool server, std::vector<const app::Feature*> extra, std::string name, bool real_routes) {
    AppSet s;
    std::shared_ptr<FakeRouteCaller> fake;
    if (!real_routes) fake = std::make_shared<FakeRouteCaller>();
    s.auth = std::make_unique<app::Feature>();
    s.auth->name = "test_switch_auth";
    s.auth->order = -1;
    s.auth->install = [server, fake](app::Routes&, app::Services& svc) -> Status {
        if (auto r = svc.provide<app::AuthService>(std::make_shared<SwitchAuth>(server)); !r) return r;
        if (fake) return svc.provide<st::RouteCaller>(fake);
        return {};
    };
    testing::TestAppOptions o;
    o.features = {s.auth.get(), &astrala_feature_selftools()};
    for (auto* f : extra) o.features.push_back(f);
    o.mode = "local";
    if (server) o.config = Json::object({{"mode", "server"}, {"server", Json::object({{"allow_insecure_http", true}})}});
    o.name = std::move(name);
    s.app = std::make_unique<testing::TestApp>(std::move(o));
    s.caller = fake;
    return s;
}

}   // namespace sttest

ASTRALA_TEST_MAIN
