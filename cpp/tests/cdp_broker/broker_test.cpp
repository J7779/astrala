// End to end with the REAL core side: the C++ `browser` helper started by proc::Helper, every page request answered
// by feat_devtools::browser::FetchBroker (the code the server uses), with this "app's own listener" registered in an
// OwnListeners registry. Proves the protocol fields match and that the broker's refusals hold for iframe, fetch,
// redirect, WebSocket and worker requests: the own port never sees a connection.
#include <format>
#include <thread>

#include "../cdp/common.hpp"
#include "../cdp/testserver.hpp"
#include "astrala/feat_devtools/browser.hpp"
#include "astrala/netclient/guard.hpp"
#include "astrala/proc/helper.hpp"
#include "test.hpp"

using namespace astrala;
using namespace cdptest;
namespace br = astrala::feat_devtools::browser;

namespace {
proc::HelperConfig config(const std::string& name) {
    proc::HelperConfig c;
    c.name = "browser";
    c.argv = {CDP_HELPER_BIN};
    c.env = proc::Environment::from_parent({"HOME", "PATH", "ASTRALA_BROWSER"});
    c.temp_root = scratch("broker-" + name);
    c.log_path = scratch("broker-" + name) / "helper.log";
    return c;
}
}   // namespace

TEST(broker_local_mode_refuses_own_listener_for_every_kind_of_request) {
    NEED_BROWSER();
    TestServer pages(kPortBroker);
    TestServer own(kPortBrokerOwn);
    REQUIRE(pages.ok());
    REQUIRE(own.ok());
    const std::uint16_t o = kPortBrokerOwn;
    pages.page("/evil", std::format(R"(<title>Evil</title><p>evil body</p>
<link rel=preconnect href="http://127.0.0.1:{0}">
<iframe src="http://127.0.0.1:{0}/frame"></iframe><iframe src="http://localhost:{0}/frame2"></iframe>
<iframe src="/to-own"></iframe><img src="http://[::1]:{0}/img">
<script>fetch('http://127.0.0.1:{0}/fetch').catch(() => {{}});
try {{ new WebSocket('ws://127.0.0.1:{0}/ws'); }} catch (e) {{}}
new Worker('/w.js');</script>)", o));
    pages.route("/w.js", [o](const Request&) {
        Response r;
        r.content_type = "text/javascript";
        r.body = std::format("fetch('http://127.0.0.1:{}/worker').catch(()=>{{}})", o);
        return r;
    });
    for (const char* p : {"/to-own", "/redir"}) {
        pages.route(p, [o](const Request&) {
            Response r;
            r.status = 302;
            r.headers.emplace_back("Location", std::format("http://127.0.0.1:{}/landed", o));
            return r;
        });
    }
    netclient::OwnListeners listeners;
    listeners.add("127.0.0.1", o);
    proc::Helper h(config("local"));
    REQUIRE(h.start().has_value());
    auto render = [&](const std::string& url, bool guarded) {
        br::BrokerOptions bo;
        bo.guarded = guarded;
        bo.temp_dir = h.temp_dir();
        bo.timeout = 10;
        bo.listeners = &listeners;
        br::FetchBroker broker(bo);
        proc::CallOptions co;
        co.on_ask = [&](std::string_view q, const Json& d) { return broker.answer(q, d); };
        return h.call("render", Json::object({{"url", url}, {"timeout", 10}, {"screenshot", false}}), co);
    };
    auto r = render(pages.base() + "/evil", false);
    REQUIRE(r.has_value());
    CHECK((*r)["error"].is_null());
    CHECK((*r)["text"].str().find("evil body") != std::string::npos);
    CHECK((*r)["requests"].int_or(0) >= 5);
    auto red = render(pages.base() + "/redir", false);
    REQUIRE(red.has_value());
    CHECK(!(*red)["error"].is_null());
    std::this_thread::sleep_for(1s);
    CHECK_EQ(own.connections(), 0u);
    CHECK(pages.hits("/w.js") == 1u);   // the worker script itself was fetched by the broker
    // Server mode (guarded): loopback is a private address, so even the page itself is refused.
    const auto before = pages.connections();
    auto g = render(pages.base() + "/evil", true);
    REQUIRE(g.has_value());
    CHECK(!(*g)["error"].is_null());
    CHECK_EQ(pages.connections(), before);
    CHECK_EQ(own.connections(), 0u);
}
