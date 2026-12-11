// manager.Hold during a run, against feat_providers' real scheduler (compiled only when feat_providers is in the build):
// the idle unloader and another model's load cannot take the run's model between its steps; the hold goes at the end.
#include <atomic>
#include <thread>

#include "astrala/feat_agent/agent.hpp"
#include "test.hpp"
#include "support.hpp"

#if defined(ASTRALA_HAVE_PROVIDERS)
#include "../feat_providers/fake.hpp"

const astrala::app::Feature& astrala_feature_agent();

using namespace astrala;
using namespace astrala::feat_agent;

namespace {

struct HoldRig {
    fptest::Rig sched;
    std::shared_ptr<fptest::FakeProvider> provider = std::make_shared<fptest::FakeProvider>();
    app::Feature models_feature;
    std::unique_ptr<testing::TestApp> app;
    explicit HoldRig(std::string name) {
        sched = fptest::make_manager({provider}, {}, {{"idle_unload_seconds", Json(0.05)}});
        models_feature.name = "agent_test_scheduler";
        models_feature.order = -2;
        auto m = sched.m;
        models_feature.install = [m](app::Routes&, app::Services& svc) -> Status {
            if (auto s = svc.set_models(m); !s) return s;
            return svc.provide<feat_providers::ProviderManager>(m);
        };
        app = std::make_unique<testing::TestApp>(testing::TestAppOptions{
            .features = {&astrala_feature_agent(), &models_feature}, .mode = "local", .config = Json::object(),
            .scratch = std::string(ASTRALA_APP_SCRATCH), .name = std::move(name)});
        if (!app->ok()) std::fprintf(stderr, "TestApp: %s\n", app->error().c_str());
    }
    ~HoldRig() { sched.m->shutdown(); }
};

app::Principal owner() {
    app::Principal p;
    p.id = "owner";
    p.role = app::Role::admin;
    p.via = app::Via::local;
    return p;
}

Json ask(std::string model) {
    return Json::object({{"model", std::move(model)},
                         {"messages", Json(Json::Array{Json::object({{"role", "user"}, {"content", "hi"}})})}});
}

std::vector<Json> drain(app::RunHandle& h) {
    std::vector<Json> out;
    for (int i = 0; i < 1200; ++i) {
        auto ev = h.events().pop(std::chrono::milliseconds(50), {});
        if (!ev) continue;
        out.push_back(*ev);
        if ((*ev)["type"] == Json("done")) break;
    }
    return out;
}

}   // namespace

TEST(run_holds_its_model_against_the_idle_unloader_until_it_ends) {
    HoldRig rig("hold1");
    REQUIRE(rig.app->ok());
    std::vector<std::string> reaped_mid;
    bool loaded_mid = false;
    RunOptions o;
    // After the generation, before the run ends (the moment between two steps): the unloader may not take it.
    o.observer = [&](const app::Event& ev) {
        if (ev["type"] != Json("stats")) return;
        fptest::sleep_for(0.12);   // well past idle_unload_seconds
        reaped_mid = rig.sched.m->reap();
        loaded_mid = rig.provider->loaded() == std::vector<std::string>{"a"};
        // Another account asking politely for another model gives up rather than disturb the held one.
        (void)rig.sched.m->load("fake::b", std::nullopt, "bob", true);
    };
    auto h = start_run(rig.app->services(), owner(), ask("fake::a"), std::move(o));
    REQUIRE(h.has_value());
    auto evs = drain(**h);
    REQUIRE(!evs.empty());
    CHECK(evs.back()["type"] == Json("done"));
    CHECK(reaped_mid.empty());
    CHECK(loaded_mid);
    fptest::sleep_for(0.1);
    CHECK(rig.provider->loaded() == std::vector<std::string>{"a"});   // the polite load did not evict it
    // The hold went with the run: now the idle unloader takes the model.
    fptest::sleep_for(0.12);
    CHECK(rig.sched.m->reap() == std::vector<std::string>{"fake::a"});
}

TEST(a_second_run_for_another_model_waits_for_the_held_one) {
    HoldRig rig("hold2");
    REQUIRE(rig.app->ok());
    std::atomic<bool> a_done{false}, b_text_before_a_done{false};
    std::unique_ptr<app::RunHandle> hb;
    std::thread tb;
    RunOptions oa;
    oa.observer = [&](const app::Event& ev) {
        if (ev["type"] != Json("stats") || tb.joinable()) return;
        // Run B wants fake::b while A still holds fake::a (one model at a time: memory budget 0).
        tb = std::thread([&] {
            RunOptions ob;
            ob.observer = [&](const app::Event& e) {
                if (e["type"] == Json("text") && !a_done.load()) b_text_before_a_done = true;
            };
            auto r = start_run(rig.app->services(), owner(), ask("fake::b"), std::move(ob));
            if (r) hb = std::move(*r);
        });
        fptest::sleep_for(0.3);   // B is queued behind the hold, not generating
    };
    auto ha = start_run(rig.app->services(), owner(), ask("fake::a"), std::move(oa));
    REQUIRE(ha.has_value());
    auto ea = drain(**ha);
    a_done = true;
    if (tb.joinable()) tb.join();
    REQUIRE(hb != nullptr);
    auto eb = drain(*hb);
    CHECK(!b_text_before_a_done.load());
    bool b_replied = false;
    for (const auto& e : eb) b_replied = b_replied || (e["type"] == Json("text") && e["text"].string_or("").find("reply from b") != std::string_view::npos);
    CHECK(b_replied);
    CHECK(rig.provider->loaded() == std::vector<std::string>{"b"});
}
#endif
