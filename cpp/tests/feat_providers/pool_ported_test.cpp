// Port of tests/unit/test_pool.py (several inference backends behind one model: least-busy routing and failover),
// builder port-u3, see cpp/tests/PORTED_UNIT_UI.md (ledger of port-u3). Two instances of the stream tests' upstream fake
// (fake_upstream.cpp, the C++ port of tests/fake_openai_server.py) serve the strict OpenAI-compatible "custom"
// kind on 18483 and 18489 (key "test-key"; the instances use 18481-18484 and 18487-18490); 18485 and 18491 have
// nothing listening.
#include <cstdlib>
#include <format>
#include <set>
#include <thread>

#include "astrala/feat_providers/pool.hpp"
#include "netclient/support.hpp"
#include "test.hpp"

using astrala::Json;
namespace app = astrala::app;
namespace fp = astrala::feat_providers;

namespace {

constexpr std::uint16_t kGoodA = 18483, kGoodB = 18489, kDead = 18485, kDown = 18491;

struct Fake {
    std::unique_ptr<nt::Child> child;
    bool ok = false;
    explicit Fake(std::uint16_t first) {   // ollama, lmstudio, custom, bodies on first .. first+3: custom is first+2
        const std::string program = ASTRALA_FP_FAKE_UPSTREAM;
        if (program.empty()) return;
        child = std::make_unique<nt::Child>(std::vector<std::string>{program, std::to_string(first), std::to_string(first + 1),
                                                                     std::to_string(first + 2), std::to_string(first + 3)});
        ok = nt::wait_port(first) && nt::wait_port(static_cast<std::uint16_t>(first + 2));
    }
};

struct Run {
    std::vector<app::ProviderEvent> ev;
    std::string text() const {
        std::string out;
        for (const auto& e : ev)
            if (e.kind == app::ProviderEvent::Kind::text) out += e.text;
        return out;
    }
};

Run gen(fp::PoolProvider& p, const std::string& name = "fake-native") {
    Run r;
    Json m = Json::array();
    m.push_back(Json::object({{"role", "user"}, {"content", "hi"}}));
    p.stream(name, app::ChatRequest{m, Json(), Json::object()}, [&](const app::ProviderEvent& e) { r.ev.push_back(e); return true; }, {});
    return r;
}

fp::PoolProvider::Options keyed() {
    fp::PoolProvider::Options o;
    o.env = [](std::string_view n) { return n == "POOL_TEST_KEY" ? std::string("test-key") : std::string(); };
    return o;
}

}   // namespace

TEST(pool_ported_failover_skips_a_dead_backend_and_remembers_it) {
    Fake a(kGoodA - 2);   // its custom port is kGoodA
    REQUIRE(a.ok);
    app::BackendConfig b{"fake-native", {std::format("http://127.0.0.1:{}", kDead), std::format("http://127.0.0.1:{}", kGoodA)}, "POOL_TEST_KEY"};
    fp::PoolProvider p({b}, keyed());
    Run r = gen(p);
    CHECK(r.text().find("Hello from fake-native") != std::string::npos);
    REQUIRE(!r.ev.empty());
    CHECK(r.ev.back().kind == app::ProviderEvent::Kind::done);
    if (r.ev.back().kind != app::ProviderEvent::Kind::done) std::fprintf(stderr, "  last event: %s\n", r.ev.back().text.c_str());
    CHECK_EQ(p.failovers(), 1);
    auto order = p.order("fake-native");
    REQUIRE(!order.empty());
    CHECK(order[0].ends_with(std::to_string(kGoodA)));   // the failed backend is tried last while it cools down
    (void)gen(p);
    CHECK_EQ(p.failovers(), 1);                          // a backend in cool-down is not hit again
    std::set<bool> oks;
    for (const auto& h : p.health({}).items()) oks.insert(h["ok"].truthy());
    CHECK((oks == std::set<bool>{true, false}));
}

TEST(pool_ported_all_backends_down_is_a_clear_error) {
    app::BackendConfig b{"m", {std::format("http://127.0.0.1:{}", kDown)}, ""};
    fp::PoolProvider p({b}, {});
    Run r = gen(p, "m");
    REQUIRE(!r.ev.empty());
    CHECK(r.ev.back().kind == app::ProviderEvent::Kind::error);
    CHECK(r.ev.back().text.find("Every inference backend") != std::string::npos);
    if (r.ev.back().text.find("Every inference backend") == std::string::npos) std::fprintf(stderr, "  error: %s\n", r.ev.back().text.c_str());
}

TEST(pool_ported_requests_spread_over_backends) {
    Fake a(kGoodA - 2), b(kGoodB - 2);
    REQUIRE(a.ok && b.ok);
    app::BackendConfig c{"fake-native", {std::format("http://127.0.0.1:{}", kGoodA), std::format("http://127.0.0.1:{}", kGoodB)}, "POOL_TEST_KEY"};
    fp::PoolProvider p({c}, keyed());
    {
        std::vector<std::jthread> ts;
        for (int i = 0; i < 6; ++i) ts.emplace_back([&] { (void)gen(p); });
    }
    const auto served = p.served();
    CHECK_EQ(served.size(), 2u);
    int lo = 1 << 20;
    for (const auto& [_, n] : served) lo = std::min(lo, n);
    CHECK(lo >= 2);
    if (served.size() != 2 || lo < 2)
        for (const auto& [u, n] : served) std::fprintf(stderr, "  served %s: %d\n", u.c_str(), n);
    CHECK(p.concurrency("fake-native") == std::optional<int>(16));
}
