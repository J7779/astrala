// Several servers connecting, listing, being called and dying at the same time (run under ThreadSanitizer in the
// tsan build): URL servers on the fake HTTP server (port 19051) and stdio servers that crash, with the hub read
// from other threads throughout.
#include <atomic>
#include <thread>

#include "astrala/feat_mcp/mcp.hpp"
#include "mcp_support.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::feat_mcp;
using namespace mcp_test;
using namespace std::chrono_literals;

TEST(many_servers_connect_list_call_and_die_concurrently) {
    FakeHttp http(19051);
    REQUIRE(http.ok());
    auto dir = scratch("concurrent");
    auto db = open_db(dir);
    MemorySettings store;
    UrlManager urls(store, ConnectOptions{});
    StdioOptions so;
    so.data = dir / "data";
    so.logs = dir / "data" / "logs";
    so.runtime = dir / "data" / "runtime";
    so.backoff_scale = 0.02;
    so.ping_every = 150ms;
    std::error_code ec;
    stdfs::create_directories(so.logs, ec);
    StdioManager stdio(*db, so);
    Pins pins(*db);
    Hub hub(*db, urls, stdio, pins);
    for (int i = 0; i < 4; ++i) (void)urls.add(std::format("u{}", i), http.url(i % 2 ? "normal" : "sseanswer"), Json::object());
    for (int i = 0; i < 3; ++i)
        (void)stdio.add(Json::object({{"name", std::format("s{}", i)}, {"command", fake_stdio()},
                                      {"args", Json::array()}, {"enabled", true}}));
    std::atomic<bool> done{false};
    std::atomic<int> calls{0};
    std::vector<std::jthread> workers;
    for (int w = 0; w < 4; ++w) {
        workers.emplace_back([&, w] {
            while (!done.load()) {
                (void)hub.tool_schemas();
                auto [t, e] = hub.call_tool(std::format("mcp__{}__add", w % 2 ? "u1" : "s0"), Json::object({{"a", 1}, {"b", w}}), {});
                if (!e) calls.fetch_add(1);
                (void)hub.info();
                (void)urls.list_public();
                (void)stdio.list_public();
            }
        });
    }
    workers.emplace_back([&] {
        // Kill stdio servers and reconnect URL servers while the readers run.
        for (int round = 0; round < 6 && !done.load(); ++round) {
            std::this_thread::sleep_for(300ms);
            (void)hub.call_tool(std::format("mcp__s{}__crash", round % 3), Json::object(), {});
            urls.reconnect(std::format("u{}", round % 4));
            if (round == 3) stdio.restart("s1");
            if (round == 4) (void)stdio.remove("s2");
            if (round == 5) urls.remove("u3");
        }
    });
    std::this_thread::sleep_for(4s);
    done = true;
    workers.clear();
    CHECK(calls.load() > 0);
    urls.shutdown();
    stdio.shutdown();
}
