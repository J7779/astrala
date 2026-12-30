// Ports tests/unit/test_scheduler.py (23 tests) to the C++ scheduler, plus shutdown / stop-token cases.
#include <atomic>
#include <chrono>
#include <cmath>
#include <thread>

#include "fake.hpp"
#include "test.hpp"

using namespace fptest;
using astrala::Json;

namespace {

double wall() { return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count(); }

std::vector<std::string> actions(const Json& events) {
    std::vector<std::string> out;
    for (const auto& e : events.items()) out.push_back(e["action"].str());
    return out;
}

// Waits (10 s at most) for something another thread is about to do, however slow the machine is.
template <class F>
bool until(F&& f) {
    for (int i = 0; i < 2000; ++i) {
        if (f()) return true;
        sleep_for(0.005);
    }
    return false;
}

std::shared_ptr<FakeProvider> fake(std::string id = "fake", bool multi = true, double load_time = 0.02) {
    return std::make_shared<FakeProvider>(std::move(id), true, multi, load_time);
}

}   // namespace

TEST(sched_each_request_loads_its_own_model_and_evicts_the_other) {
    auto p = fake();
    auto r = make_manager({p});
    CHECK_EQ(gen(*r.m, "fake::a").text(), std::string("reply from a"));
    CHECK(p->loaded() == std::vector<std::string>{"a"});
    CHECK_EQ(gen(*r.m, "fake::b").text(), std::string("reply from b"));
    CHECK(p->loaded() == std::vector<std::string>{"b"});
    CHECK_EQ(p->max_loaded(), 1U);
    const Json ev = r.m->events();
    CHECK((actions(ev) == std::vector<std::string>{"load", "unload", "load"}));
    CHECK_EQ(ev[1]["reason"].str(), std::string("evicted"));
    CHECK(ev[1]["verified"] == Json(true));
}

TEST(sched_models_share_memory_only_inside_the_budget) {
    auto p = fake();
    auto r = make_manager({p}, {}, {{"memory_budget_gb", Json(12)}});
    (void)gen(*r.m, "fake::a");
    (void)gen(*r.m, "fake::b");
    CHECK((p->loaded() == std::vector<std::string>{"a", "b"}));
    (void)gen(*r.m, "fake::c");
    CHECK((p->loaded() == std::vector<std::string>{"b", "c"}));
    CHECK_EQ(p->max_loaded(), 2U);
}

TEST(sched_single_engine_provider_never_holds_two_models_even_with_a_budget) {
    auto p = fake("mlxlike", false);
    auto r = make_manager({p}, {}, {{"memory_budget_gb", Json(64)}});
    (void)gen(*r.m, "mlxlike::a");
    (void)gen(*r.m, "mlxlike::b");
    CHECK(p->loaded() == std::vector<std::string>{"b"});
    CHECK_EQ(p->max_loaded(), 1U);
}

TEST(sched_requests_for_different_models_take_turns_in_arrival_order) {
    auto p = fake();
    p->gen_time = 1.5;   // the first still runs when the last arrives
    auto r = make_manager({p});
    std::mutex mu;
    std::vector<std::string> order;
    {
        std::vector<std::jthread> ts;
        auto one = [&](std::string tag, std::string model) {
            (void)gen(*r.m, model);
            std::lock_guard lock(mu);
            order.push_back(tag);
        };
        ts.emplace_back(one, "a1", "fake::a");
        CHECK(until([&] { return p->count("gen_start") == 1; }));
        ts.emplace_back(one, "b1", "fake::b");
        CHECK(until([&] { return r.m->queued() == 1; }));
        ts.emplace_back(one, "a2", "fake::a");
        CHECK(until([&] { return r.m->queued() == 2; }));
        ts.emplace_back(one, "b2", "fake::b");
    }
    CHECK((order == std::vector<std::string>{"a1", "a2", "b1", "b2"}));
    CHECK_EQ(p->count("load"), 2);
    CHECK_EQ(p->max_loaded(), 1U);
    for (const auto& h : p->history())
        if (h.what == "gen_start") CHECK_EQ(h.loaded.size(), 1U);
}

TEST(sched_a_waiting_model_cannot_be_starved_by_a_busy_one) {
    auto p = fake();
    p->gen_time = 0.06;
    fp::SchedulerLimits lim;
    lim.slice_seconds = 0.1;
    auto r = make_manager({p}, lim);
    std::atomic<bool> stop{false};
    double waited = 0;
    {
        std::vector<std::jthread> chatters;
        for (int i = 0; i < 2; ++i)
            chatters.emplace_back([&] {
                while (!stop) (void)gen(*r.m, "fake::a");
            });
        sleep_for(0.05);
        const double t0 = wall();
        (void)gen(*r.m, "fake::b");
        waited = wall() - t0;
        stop = true;
    }
    CHECK(waited < 5.0);   // starved, it would wait for as long as the others go on: for good
    CHECK_EQ(p->max_loaded(), 1U);
}

TEST(sched_queue_events_report_position_and_loading) {
    auto p = fake();
    p->gen_time = 1.0;
    auto r = make_manager({p});
    std::vector<Json> told;
    {
        std::jthread first([&] { (void)gen(*r.m, "fake::a"); });
        CHECK(until([&] { return p->count("gen_start") == 1; }));
        app::StreamOptions o;
        o.on_wait = [&](const Json& j) { told.push_back(j); };
        (void)gen(*r.m, "fake::b", o);
    }
    REQUIRE(!told.empty());
    bool queued = false;
    std::string last;
    for (const auto& t : told) {
        if (t["type"].str() == "queued") queued = true;
        if (t["type"].str() != "ready") last = t["type"].str();
    }
    CHECK(queued);
    CHECK_EQ(last, std::string("loading"));
    CHECK(told[0]["position"] == Json(1));
}

TEST(sched_concurrency_limit_per_model_and_parallel_slots) {
    auto p = fake();
    p->gen_time = 0.2;
    p->parallel["a"] = 2;
    auto r = make_manager({p});
    std::atomic<int> peak{0};
    {
        std::vector<std::jthread> ts;
        for (int i = 0; i < 5; ++i)
            ts.emplace_back([&] {
                r.m->stream("fake::a", app::ChatRequest{Json::array(), Json(), Json::object()}, {},
                            [&](const app::ProviderEvent&) {
                                const int a = static_cast<int>(loaded_row(*r.m, "fake::a")["generating"].int_or(0));
                                int cur = peak.load();
                                while (a > cur && !peak.compare_exchange_weak(cur, a)) {}
                                return true;
                            },
                            {});
            });
    }
    CHECK_EQ(peak.load(), 2);
    CHECK_EQ(r.m->generating(), 0);
    CHECK(loaded_row(*r.m, "fake::a")["generating"] == Json(0));
}

TEST(sched_per_user_cap_lets_other_users_through) {
    auto p = fake();
    p->gen_time = 1.0;
    p->parallel["a"] = 4;
    fp::SchedulerLimits lim;
    lim.per_user_concurrent = 1;
    auto r = make_manager({p}, lim);
    std::mutex mu;
    std::vector<std::string> done;
    {
        std::vector<std::jthread> ts;
        auto one = [&](std::string user, std::string tag) {
            app::StreamOptions o;
            o.user = user;
            (void)gen(*r.m, "fake::a", o);
            std::lock_guard lock(mu);
            done.push_back(tag);
        };
        ts.emplace_back(one, "u1", "u1-1");
        CHECK(until([&] { return p->count("gen_start") == 1; }));
        ts.emplace_back(one, "u1", "u1-2");
        CHECK(until([&] { return r.m->queued() == 1; }));
        ts.emplace_back(one, "u2", "u2-1");
    }
    const auto pos = [&](std::string_view t) { return std::ranges::find(done, t) - done.begin(); };
    CHECK(pos("u2-1") < pos("u1-2"));
}

TEST(sched_queue_full_is_refused_not_buffered_forever) {
    auto p = fake();
    p->gen_time = 1.0;
    fp::SchedulerLimits lim;
    lim.queue_max = 2;
    auto r = make_manager({p}, lim);
    Gen out;
    {
        std::vector<std::jthread> ts;
        ts.emplace_back([&] { (void)gen(*r.m, "fake::a"); });
        CHECK(until([&] { return p->count("gen_start") == 1; }));   // while the model loads, the first is queued too
        for (int i = 0; i < 2; ++i) ts.emplace_back([&] { (void)gen(*r.m, "fake::a"); });
        CHECK(until([&] { return r.m->queued() == 2; }));
        out = gen(*r.m, "fake::a");
    }
    REQUIRE(!out.events.empty());
    CHECK(out.events[0].kind == app::ProviderEvent::Kind::error);
    CHECK(out.events[0].text.find("busy") != std::string::npos);
}

TEST(sched_unloads_right_after_the_reply_by_default_policy) {
    auto p = fake();
    auto r = make_manager({p}, {}, {{"idle_unload_seconds", Json(1.0)}});
    (void)gen(*r.m, "fake::a");
    CHECK(p->loaded() == std::vector<std::string>{"a"});
    CHECK(r.m->reap().empty());
    sleep_for(1.1);
    CHECK(r.m->reap() == std::vector<std::string>{"fake::a"});
    CHECK(p->loaded().empty());
    CHECK(loaded_row(*r.m, "fake::a").is_null());
    const Json st = r.m->status("fake::a");
    CHECK_EQ(st["state"].str(), std::string("idle"));
    CHECK(st["sleeping"] == Json(true));
    CHECK_EQ(st["loaded"].size(), 0U);
    const Json ev = r.m->events();
    const Json& last = ev[ev.size() - 1];
    CHECK_EQ(last["action"].str(), std::string("unload"));
    CHECK_EQ(last["reason"].str(), std::string("idle"));
    CHECK(last["verified"] == Json(true));
    CHECK_EQ(gen(*r.m, "fake::a").text(), std::string("reply from a"));
}

TEST(sched_never_policy_and_per_model_override) {
    auto p = fake();
    auto r = make_manager({p}, {}, {{"idle_unload_seconds", Json(0)}, {"memory_budget_gb", Json(64)}});
    (void)gen(*r.m, "fake::a");
    CHECK(r.m->reap(wall() + 86400).empty());
    r.store->set("idle_unload_seconds", Json(0.01));
    REQUIRE(r.m->presets()->update("fake:a", {{"astrala-idle-unload", "never"}}));
    REQUIRE(r.m->presets()->update("fake:b", {{"astrala-idle-unload", "3600"}}));
    (void)gen(*r.m, "fake::b");
    (void)gen(*r.m, "fake::c");
    sleep_for(0.05);
    CHECK(r.m->reap() == std::vector<std::string>{"fake::c"});
    CHECK(r.m->reap(wall() + 3700) == std::vector<std::string>{"fake::b"});
}

TEST(sched_a_running_agent_turn_keeps_its_model_between_steps_but_not_forever) {
    auto p = fake();
    auto r = make_manager({p}, {}, {{"idle_unload_seconds", Json(0.05)}});
    auto hold = r.m->hold("fake::a");
    (void)gen(*r.m, "fake::a");
    sleep_for(0.1);
    CHECK(r.m->reap().empty());
    CHECK(p->loaded() == std::vector<std::string>{"a"});
    r.m->pause_hold(hold, true);
    CHECK(r.m->reap().empty());
    r.m->set_hold_pause_grace(0.05);
    sleep_for(0.1);
    CHECK(r.m->reap() == std::vector<std::string>{"fake::a"});
    r.m->unhold(hold);
}

TEST(sched_hold_yields_to_a_waiting_model_after_its_time_slice) {
    auto p = fake();
    fp::SchedulerLimits lim;
    lim.slice_seconds = 0.15;
    auto r = make_manager({p}, lim);
    auto hold = r.m->hold("fake::a");
    (void)gen(*r.m, "fake::a");
    const double t0 = wall();
    (void)gen(*r.m, "fake::b");
    const double waited = wall() - t0;
    CHECK(waited > 0.12);
    CHECK(waited < 5.0);
    r.m->unhold(hold);
}

TEST(sched_failed_load_leaves_nothing_in_memory_and_reports_the_error) {
    auto p = fake();
    p->fail.insert("b");
    auto r = make_manager({p});
    (void)gen(*r.m, "fake::a");
    const Gen out = gen(*r.m, "fake::b");
    REQUIRE(!out.events.empty());
    CHECK(out.events[0].kind == app::ProviderEvent::Kind::error);
    CHECK(out.events[0].text.find("boom") != std::string::npos);
    CHECK(p->loaded().empty());
    CHECK_EQ(r.m->loaded_public().size(), 0U);
    CHECK_EQ(r.m->status("fake::b")["state"].str(), std::string("error"));
    CHECK_EQ(r.m->generating(), 0);
    CHECK_EQ(gen(*r.m, "fake::a").text(), std::string("reply from a"));
}

TEST(sched_cancelled_generation_releases_its_slot_and_the_model_still_unloads) {
    auto p = fake();
    p->gen_time = 5;
    auto r = make_manager({p}, {}, {{"idle_unload_seconds", Json(0.05)}});
    {
        std::stop_source cancel;
        std::jthread t([&] { (void)gen(*r.m, "fake::a", {}, cancel.get_token()); });
        CHECK(until([&] { return p->count("gen_start") == 1; }));
        CHECK(loaded_row(*r.m, "fake::a")["generating"] == Json(1));
        cancel.request_stop();
    }
    CHECK(loaded_row(*r.m, "fake::a")["generating"] == Json(0));
    CHECK_EQ(r.m->generating(), 0);
    CHECK_EQ(p->closed(), 1);
    sleep_for(0.1);
    CHECK(r.m->reap() == std::vector<std::string>{"fake::a"});
    CHECK(p->loaded().empty());
}

TEST(sched_cancelled_while_queued_or_loading_does_not_leak) {
    auto p = fake("fake", true, 0.6);
    auto r = make_manager({p}, {}, {{"idle_unload_seconds", Json(0.05)}});
    Gen out;
    {
        std::stop_source cancel;
        std::jthread t([&] { out = gen(*r.m, "fake::a", {}, cancel.get_token()); });
        CHECK(until([&] { return r.m->queued() == 1; }));   // it loads
        cancel.request_stop();
    }
    CHECK_EQ(r.m->queued(), 0);
    REQUIRE(!out.events.empty());
    CHECK(out.events[0].kind == app::ProviderEvent::Kind::done);
    CHECK(out.events[0].stats.cancelled);
    CHECK(until([&] {   // the load goes on to its end
        const auto slots = static_cast<fp::SchedulerView&>(*r.m).slots();
        return slots.size() == 1 && slots[0].state == "ready";
    }));
    sleep_for(0.3);
    CHECK(loaded_row(*r.m, "fake::a")["generating"] == Json(0));
    CHECK(r.m->reap() == std::vector<std::string>{"fake::a"});
    CHECK(p->loaded().empty());
}

TEST(sched_explicit_unload_everything_and_one) {
    auto p = fake();
    auto r = make_manager({p}, {}, {{"memory_budget_gb", Json(64)}});
    (void)gen(*r.m, "fake::a");
    (void)gen(*r.m, "fake::b");
    CHECK_EQ(r.m->unload("fake::a", "manual"), 1);
    CHECK(p->loaded() == std::vector<std::string>{"b"});
    CHECK_EQ(r.m->unload("", "manual"), 1);
    CHECK(p->loaded().empty());
}

TEST(sched_sweep_frees_memory_no_slot_accounts_for) {
    auto p = fake();
    auto r = make_manager({p});
    REQUIRE(p->load("c", std::nullopt));
    sleep_for(0.05);
    CHECK(r.m->sweep() == std::vector<std::string>{"fake::c"});
    CHECK(p->loaded().empty());
    std::vector<double> calls;
    r.m->add_sweeper([&](double v) { calls.push_back(v); });
    (void)r.m->sweep(true);
    CHECK(calls == std::vector<double>{0.0});
}

TEST(sched_llamacpp_context_change_restarts_the_server_and_keeps_serving) {
    auto p = fake("llamacpp");
    auto r = make_manager({p});
    (void)gen(*r.m, "llamacpp::a");
    CHECK(!p->mem_context("a").has_value());
    app::StreamOptions o;
    o.context = 16384;
    (void)gen(*r.m, "llamacpp::a", o);
    CHECK(p->mem_context("a") == std::optional<std::int64_t>(16384));
    CHECK(r.m->status("llamacpp::a")["context_size"] == Json(16384));
    std::vector<std::string> seq;
    for (const auto& h : p->history()) {
        if (h.what == "load") seq.push_back("load:" + (h.context ? std::to_string(*h.context) : std::string("None")));
        if (h.what == "unload") seq.push_back("unload");
    }
    CHECK((seq == std::vector<std::string>{"load:None", "unload", "load:16384"}));
    (void)gen(*r.m, "llamacpp::a", o);
    CHECK_EQ(p->count("load"), 2);
}

TEST(sched_non_reloading_backends_get_the_context_per_request) {
    auto p = fake("mlxlike", false);
    auto r = make_manager({p});
    app::StreamOptions o;
    o.context = 4096;
    (void)gen(*r.m, "mlxlike::a", o);
    o.context = 2048;
    (void)gen(*r.m, "mlxlike::a", o);
    CHECK_EQ(p->count("load"), 1);
    const auto params = p->params();
    REQUIRE(params.size() == 2);
    CHECK(params[0]["context"] == Json(4096));
    CHECK(params[1]["context"] == Json(2048));
    CHECK(r.m->context_size("mlxlike::a", 2048) == std::optional<std::int64_t>(2048));
}

TEST(sched_polite_preload_never_disturbs_a_model_in_use) {
    auto p = fake();
    p->gen_time = 1.5;
    auto r = make_manager({p});
    {
        std::jthread t([&] { (void)gen(*r.m, "fake::a"); });
        CHECK(until([&] { return p->count("gen_start") == 1; }));
        REQUIRE(r.m->load("fake::b", std::nullopt, "owner", true));
        CHECK(until([&] { return r.m->queued() == 0; }));   // dropped by the scheduler's thread
        CHECK(p->loaded() == std::vector<std::string>{"a"});
        CHECK_EQ(r.m->queued(), 0);
    }
    REQUIRE(r.m->load("fake::b", std::nullopt, "owner", true));
    CHECK(until([&] { return r.m->status("fake::b")["state"].str() == "ready"; }));
    CHECK(p->loaded() == std::vector<std::string>{"b"});
    CHECK_EQ(r.m->status("fake::b")["state"].str(), std::string("ready"));
}

TEST(sched_keep_alive_follows_the_unload_policy) {
    auto p = fake();
    auto r = make_manager({p}, {}, {{"idle_unload_seconds", Json(5)}});
    (void)gen(*r.m, "fake::a");
    CHECK(p->params().back()["keep_alive"] == Json(5));
    r.store->set("idle_unload_seconds", Json(0));
    (void)gen(*r.m, "fake::a");
    CHECK(p->params().back()["keep_alive"] == Json(-1));
}

TEST(sched_status_lists_what_is_really_loaded) {
    auto p = fake();
    auto r = make_manager({p}, {}, {{"idle_unload_seconds", Json(30)}});
    (void)gen(*r.m, "fake::a");
    const Json st = r.m->status("fake::a");
    CHECK_EQ(st["state"].str(), std::string("ready"));
    CHECK(st["memory_gb"] == Json(3.73));
    const Json row = st["loaded"][0];
    CHECK_EQ(row["model"].str(), std::string("fake::a"));
    CHECK(row["generating"] == Json(0));
    CHECK(row["unload_in"].double_or(0) > 0);
    CHECK(row["unload_in"].double_or(99) <= 30);
    CHECK_EQ(r.m->status("fake::b")["state"].str(), std::string("idle"));
    auto models = r.m->list_models(true, {});
    REQUIRE(models.has_value());
    for (const auto& x : models->items()) {
        if (x["id"].str() == "fake::a") CHECK(x["loaded"] == Json(true));
        if (x["id"].str() == "fake::b") CHECK(x["loaded"] == Json(false));
    }
}

// ---- beyond the Python suite

TEST(sched_unknown_model_and_bad_provider_are_errors) {
    auto r = make_manager({fake()});
    const Gen g = gen(*r.m, "nope::a");
    REQUIRE(!g.events.empty());
    CHECK(g.events[0].kind == app::ProviderEvent::Kind::error);
    CHECK(g.events[0].text.find("Unknown model") != std::string::npos);
    auto st = r.m->load("nope::a", std::nullopt);
    REQUIRE(!st);
    CHECK_EQ(st.error().status, 400);
}

TEST(sched_shutdown_releases_waiters_and_unloads) {
    auto p = fake("fake", true, 0.3);
    auto r = make_manager({p});
    Gen out;
    {
        std::jthread t([&] { out = gen(*r.m, "fake::a"); });
        CHECK(until([&] { return r.m->queued() == 1; }));
        r.m->shutdown();
    }
    REQUIRE(!out.events.empty());
    CHECK(out.events[0].kind == app::ProviderEvent::Kind::error);
    CHECK(p->loaded().empty());
    r.m->shutdown();   // idempotent
}

TEST(sched_status_of_resolves_names) {
    auto r = make_manager({fake()});
    (void)r.m->list_models(true, {});
    CHECK_EQ(r.m->status_of("a")["model"].str(), std::string("fake::a"));
    CHECK(r.m->status_of("")["model"].is_null());
    CHECK(r.m->status_of("no-such")["model"].is_null());
}

// ---- SchedulerView (scheduler.hpp): read-only getters, event log, sweeper hook

TEST(view_slots_limits_generating_and_queue) {
    auto p = fake();
    p->gen_time = 1.5;
    fp::SchedulerLimits lim;
    lim.queue_max = 9;
    auto r = make_manager({p}, lim, {{"memory_budget_gb", Json(12)}});
    fp::SchedulerView& v = *r.m;
    CHECK(v.slots().empty());
    CHECK(v.limits().memory_budget_gb == 12.0);
    CHECK_EQ(v.limits().queue_max, 9);
    const double t0 = wall();
    {
        std::jthread a([&] { (void)gen(*r.m, "fake::a"); });
        std::jthread b([&] { (void)gen(*r.m, "fake::a"); });   // limit 1 per model: one waits
        CHECK(until([&] { return v.generating() == 1 && v.queued() == 1; }));
        CHECK_EQ(v.generating(), 1);
        CHECK_EQ(v.queued(), 1);
        const auto s = v.slots();
        REQUIRE(s.size() == 1);
        CHECK_EQ(s[0].model, std::string("fake::a"));
        CHECK_EQ(s[0].state, std::string("ready"));
        CHECK_EQ(s[0].generating, 1);
        CHECK_EQ(s[0].queued, 1);
        REQUIRE(s[0].loaded_at.has_value());
        CHECK(*s[0].loaded_at >= t0);
        CHECK(s[0].context_size == std::optional<std::int64_t>(8192));
        CHECK(s[0].est_bytes > 0);
    }
    CHECK_EQ(v.generating(), 0);
    CHECK_EQ(v.slots()[0].queued, 0);
    r.store->set("memory_budget_gb", Json(0));
    CHECK(v.limits().memory_budget_gb == 0.0);
}

TEST(view_generating_is_a_count) {
    auto p = fake();
    p->gen_time = 1.5;
    p->parallel["a"] = 3;
    auto r = make_manager({p});
    {
        std::vector<std::jthread> ts;
        for (int i = 0; i < 3; ++i) ts.emplace_back([&] { (void)gen(*r.m, "fake::a"); });
        CHECK(until([&] { return static_cast<fp::SchedulerView&>(*r.m).generating() == 3; }));
    }
}

TEST(view_events_fit_warning_and_cap) {
    auto r = make_manager({fake()});
    fp::SchedulerView& v = *r.m;
    (void)gen(*r.m, "fake::a");
    v.log_event("fit_warning", "fake::b", Json::object({{"need_bytes", 5}, {"limit_bytes", 4}}));
    Json ev = v.events();
    REQUIRE(ev.size() == 2);
    CHECK(ev[0]["action"] == Json("load"));
    CHECK(ev[0].contains("seconds"));
    CHECK(ev[0].contains("context"));
    const Json& fw = ev[1];
    CHECK(fw["action"] == Json("fit_warning"));
    CHECK(fw["model"] == Json("fake::b"));
    CHECK(fw["need_bytes"] == Json(5));
    CHECK(fw["limit_bytes"] == Json(4));
    CHECK(fw["t"].double_or(0) > 0);
    for (int i = 0; i < 300; ++i) v.log_event("fit_warning", "m", Json());
    ev = v.events();
    CHECK_EQ(ev.size(), fp::kEventLog);
    CHECK(ev[0]["action"] == Json("fit_warning"));
}

TEST(view_sweeper_hook_runs_on_sweep) {
    auto r = make_manager({fake()}, {}, {{"idle_unload_seconds", Json(30)}});
    std::vector<double> seen;
    static_cast<fp::SchedulerView&>(*r.m).add_sweeper([&](double idle) { seen.push_back(idle); });
    (void)r.m->sweep(false);
    (void)r.m->sweep(true);
    CHECK((seen == std::vector<double>{30.0, 0.0}));
}

TEST(view_rerank_unknown_or_unsupported_provider) {
    auto r = make_manager({fake()});
    fp::SchedulerView& v = *r.m;
    auto e = v.rerank("nope::m", "q", {"a"}, {});
    REQUIRE(!e);
    CHECK_EQ(e.error().message, std::string("Unknown rerank model 'nope::m'."));
    e = v.rerank("fake", "q", {"a"}, {});
    REQUIRE(!e);
    CHECK_EQ(e.error().message, std::string("Unknown rerank model 'fake'."));
    e = v.rerank("fake::a", "q", {"a"}, {});
    REQUIRE(!e);
    CHECK_EQ(e.error().message, std::string("This provider has no HTTP endpoint for reranking (add the rerank server as a custom provider)."));
}

// Parallel subagents (StreamOptions::shared_context): they hold parts of the model's context pool, so they run side by
// side on a model whose limit is one request, but never beside an ordinary request.
TEST(sched_requests_with_reserved_context_run_side_by_side) {
    auto p = fake();
    p->gen_time = 1.5;
    auto r = make_manager({p});
    app::StreamOptions shared;
    shared.shared_context = true;
    {
        std::vector<std::jthread> ts;
        for (int i = 0; i < 3; ++i) ts.emplace_back([&] { (void)gen(*r.m, "fake::a", shared); });
        CHECK(until([&] { return r.m->generating() == 3; }));
    }
    CHECK_EQ(r.m->generating(), 0);
    CHECK_EQ(p->count("load"), 1);
}

TEST(sched_an_ordinary_request_waits_for_the_shared_ones_and_is_not_starved) {
    auto p = fake();
    p->gen_time = 0.08;
    auto r = make_manager({p});
    (void)gen(*r.m, "fake::a");
    app::StreamOptions shared;
    shared.shared_context = true;
    std::atomic<bool> stop{false};
    std::atomic<int> beside{0};
    double waited = 0;
    {
        std::vector<std::jthread> ts;
        for (int i = 0; i < 3; ++i)
            ts.emplace_back([&] {
                while (!stop) {   // steps of a subagent: the next request follows at once
                    auto o = shared;
                    (void)gen(*r.m, "fake::a", o);
                }
            });
        sleep_for(0.1);
        const double t0 = wall();
        Json messages = Json::array();
        messages.push_back(Json::object({{"role", "user"}, {"content", "hi"}}));
        r.m->stream("fake::a", app::ChatRequest{messages, Json(), Json::object()}, {},
                    [&](const app::ProviderEvent&) {
                        beside = std::max(beside.load(), r.m->generating());
                        return true;
                    }, {});
        waited = wall() - t0;
        stop = true;
    }
    CHECK_EQ(beside.load(), 1);   // it had the model to itself
    CHECK(waited < 5.0);
    CHECK_EQ(r.m->generating(), 0);
}
