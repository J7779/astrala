// Parallel subagents: how the context pool is divided (subagents.hpp), and the run loop that uses it.
#include <algorithm>
#include <map>
#include <set>

#include "astrala/feat_agent/subagents.hpp"
#include "fakes.hpp"
#include "service.hpp"
#include "test.hpp"

const astrala::app::Feature& astrala_feature_agent();

using namespace astrala;
using namespace astrala::feat_agent;
using namespace astrala::agent_test;

namespace {

app::ContextPool pool_of(std::int64_t tokens, int slots = 9, std::int64_t each = 262'144) { return {tokens, slots, each, true}; }

struct Rig {
    Plumbing plumbing{false};
    testing::TestApp app;
    Rig()
        : app({.features = {&astrala_feature_agent(), &plumbing.feature}, .mode = "local", .config = Json::object(),
               .scratch = std::string(ASTRALA_APP_SCRATCH), .name = "subagents"}) {
        if (!app.ok()) std::fprintf(stderr, "TestApp: %s\n", app.error().c_str());
    }
    app::Services& svc() { return app.services(); }
    FakeModels& models() { return *plumbing.models; }
};

// The main model hands out tasks "1".."n"; each subagent answers "report <task>"; then the main model finishes.
Turn hand_out(int n) {
    Turn t;
    for (int i = 1; i <= n; ++i)
        t.events.push_back(call_ev(std::format("d{}", i), "delegate", Json::object({{"agent", "explorer"}, {"task", std::to_string(i)}})));
    t.events.push_back(done_ev());
    return t;
}
bool from_subagent(const app::ChatRequest& r) {
    return std::ranges::none_of(r.tools.items(), [](const Json& t) { return t["function"]["name"] == Json("delegate"); });
}

std::vector<Json> run(Rig& rig, Json settings = Json::object(), const std::function<void(const Json&)>& on = {}) {
    settings.set("permission_mode", "auto");
    app::Principal p;
    p.id = "owner";
    p.role = app::Role::admin;
    p.via = app::Via::local;
    auto h = start_run(rig.svc(), p, Json::object({{"messages", Json(Json::Array{Json::object({{"role", "user"}, {"content", "go"}})})},
                                                  {"session_id", "subs1"}, {"settings", settings}}), {});
    REQUIRE(h.has_value());
    std::vector<Json> out;
    for (int i = 0; i < 1200; ++i) {
        auto ev = (*h)->events().pop(std::chrono::milliseconds(50), {});
        if (!ev) continue;
        out.push_back(*ev);
        if (on) on(*ev);
        if ((*ev)["type"] == Json("done")) break;
    }
    return out;
}

void script(Rig& rig, int n) {
    rig.models().takes = 40ms;
    rig.models().reply = [n, first = true](const app::ChatRequest& r, const app::StreamOptions&) mutable {
        if (from_subagent(r)) return Turn{{text_ev("report " + r.messages[1]["content"].str()), done_ev()}};
        if (std::exchange(first, false)) return hand_out(n);
        return Turn{{text_ev("final"), done_ev()}};
    };
}

}   // namespace

TEST(subagent_plan_takes_the_largest_size_that_fits_them_all) {
    const SubagentLimits automatic;
    // Memory for 400,000 tokens of context: three at 100,000 beside the main conversation, five at 64,000.
    auto p = plan_subagents(pool_of(400'000), 60'000, automatic, 3);
    CHECK_EQ(p.count, 3);
    CHECK_EQ(p.tokens, std::int64_t{100'000});
    CHECK(p.shared);
    p = plan_subagents(pool_of(400'000), 60'000, automatic, 5);
    CHECK_EQ(p.count, 5);
    CHECK_EQ(p.tokens, std::int64_t{64'000});
    // Eight fit only at the smallest size.
    p = plan_subagents(pool_of(400'000), 60'000, automatic, 8);
    CHECK_EQ(p.count, 8);
    CHECK_EQ(p.tokens, std::int64_t{32'000});
    // More than fit: as many as there is room for, the others wait.
    p = plan_subagents(pool_of(200'000), 60'000, automatic, 8);
    CHECK_EQ(p.count, 4);
    CHECK_EQ(p.tokens, std::int64_t{32'000});
    // No room for two: one after another, with the whole context.
    p = plan_subagents(pool_of(100'000), 60'000, automatic, 3);
    CHECK_EQ(p.count, 1);
    CHECK_EQ(p.tokens, std::int64_t{0});
    CHECK(!p.shared);
    CHECK_EQ(plan_subagents(pool_of(400'000), 0, automatic, 1).count, 1);
}

TEST(subagent_plan_never_takes_more_than_the_pool) {
    for (std::int64_t tokens = 0; tokens <= 1'100'000; tokens += 13'331)
        for (std::int64_t used : {0, 9'000, 150'000, 900'000})
            for (int want = 0; want <= 20; ++want)
                for (std::int64_t each : {4'096, 20'000, 131'072}) {
                    const auto p = plan_subagents(pool_of(tokens, 17, each), used, {16, 0}, want);
                    CHECK(p.count >= 1 && p.count <= std::max(1, std::min(want, 16)));
                    if (p.shared) {
                        CHECK(p.count * p.tokens + used <= tokens);
                        CHECK(p.tokens <= each && p.tokens >= kMinSubagentContext);
                    }
                }
}

TEST(subagent_settings_are_followed) {
    const auto read = [](Json parallel, Json context) {
        return subagent_limits(Json::object({{"subagent_parallel", std::move(parallel)}, {"subagent_context", std::move(context)}}));
    };
    CHECK_EQ(read(Json(), Json()).most(), kAutoSubagents);
    CHECK_EQ(read(3, 100'000).parallel, 3);
    CHECK_EQ(read(3, 100'000).context, std::int64_t{100'000});
    CHECK_EQ(read(999, 10).parallel, kMaxParallelSubagents);
    CHECK_EQ(read(999, 10).context, kMinSubagentContext);
    CHECK_EQ(read(-4, -1).parallel, 0);
    CHECK_EQ(read("x", true).context, std::int64_t{0});
    CHECK_EQ(plan_subagents(pool_of(400'000), 0, read(2, 0), 5).count, 2);
    CHECK_EQ(plan_subagents(pool_of(400'000), 0, read(0, 100'000), 5).count, 3);   // a fixed size: fewer at once
    CHECK_EQ(plan_subagents(pool_of(400'000), 0, read(1, 0), 5).count, 1);
    // Slots the preset fixed have their own parts; one stays with the main conversation.
    const auto split = plan_subagents({200'000, 4, 50'000, false}, 0, {}, 8);
    CHECK_EQ(split.count, 3);
    CHECK_EQ(split.tokens, std::int64_t{50'000});
    CHECK(!split.shared);
    const Json fits = subagent_capacity(pool_of(400'000), 0, {});
    REQUIRE(fits.size() == 4);
    CHECK(fits[1] == Json::object({{"tokens", 100'000}, {"count", 3}}));
    CHECK(fits[2] == Json::object({{"tokens", 64'000}, {"count", 6}}));
}

TEST(subagent_ledger_gives_no_token_twice) {
    PoolLedger ledger;
    auto a = ledger.reserve("m", pool_of(400'000), 0, {}, 3);
    CHECK_EQ(a->plan().tokens, std::int64_t{128'000});
    auto b = ledger.reserve("m", pool_of(400'000), 0, {}, 3);
    CHECK_EQ(b->plan().count, 1);   // 8,000 left
    CHECK_EQ(ledger.reserve("other", pool_of(400'000), 0, {}, 3)->plan().count, 3);
    b.reset();
    a.reset();
    CHECK_EQ(ledger.reserve("m", pool_of(400'000), 0, {}, 3)->plan().count, 3);
}

TEST(subagents_of_one_reply_run_at_the_same_time) {
    Rig rig;
    REQUIRE(rig.app.ok());
    rig.models().fake().pool = pool_of(400'000);
    script(rig, 5);
    std::vector<Json> last;
    auto inner = rig.models().reply;
    std::atomic<int> shared{0};
    std::set<std::int64_t> output;
    rig.models().reply = [&](const app::ChatRequest& r, const app::StreamOptions& o) {
        if (from_subagent(r)) {
            shared += o.shared_context ? 1 : 0;
            output.insert(r.params["max_tokens"].int_or(0));
        } else {
            CHECK(!o.shared_context);
            last.assign(r.messages.items().begin(), r.messages.items().end());
        }
        return inner(r, o);
    };
    const auto evs = run(rig);
    CHECK_EQ(rig.models().most_running.load(), 5);
    CHECK_EQ(shared.load(), 5);
    CHECK(output == (std::set<std::int64_t>{8192}));   // the usual output limit: 64,000 tokens leave room for it
    // Results come in call order whatever finished first, and the model sees them in that order.
    std::vector<std::string> ids, seen;
    for (const auto& e : of_type(evs, "tool_result")) ids.push_back(e["id"].str() + "=" + e["content"].str());
    const std::vector<std::string> want{"d1=report 1", "d2=report 2", "d3=report 3", "d4=report 4", "d5=report 5"};
    CHECK(ids == want);
    for (const auto& m : last) if (m["role"] == Json("tool")) seen.push_back(m["tool_call_id"].str() + "=" + m["content"].str());
    CHECK(seen == want);
    // Every event of a subagent names its own call.
    std::map<std::string, std::string> text;
    for (const auto& e : of_type(evs, "text")) if (e["parent"].is_string()) text[e["parent"].str()] += e["text"].str();
    CHECK_EQ(text.size(), std::size_t{5});
    for (int i = 1; i <= 5; ++i) CHECK_EQ(text[std::format("d{}", i)], std::format("report {}", i));
    CHECK_EQ(of_type(evs, "subagent_end").size(), std::size_t{5});
}

TEST(subagents_wait_when_only_some_fit) {
    Rig rig;
    REQUIRE(rig.app.ok());
    rig.models().fake().pool = pool_of(110'000, 9, 100'000);   // three at 32,000
    script(rig, 7);
    const auto evs = run(rig);
    CHECK_EQ(rig.models().most_running.load(), 3);
    CHECK_EQ(of_type(evs, "tool_result").size(), std::size_t{7});
}

TEST(subagents_run_one_at_a_time_without_room_or_when_asked) {
    for (const bool asked : {false, true}) {
        Rig rig;
        REQUIRE(rig.app.ok());
        rig.models().fake().pool = pool_of(asked ? 400'000 : 32'768, 4, 32'768);
        if (asked) CHECK(rig.svc().settings().update_settings(Json::object({{"subagent_parallel", 1}})).has_value());
        script(rig, 3);
        const auto evs = run(rig);
        CHECK_EQ(rig.models().most_running.load(), 1);
        CHECK_EQ(of_type(evs, "tool_result").size(), std::size_t{3});
    }
}

TEST(subagents_of_a_remote_model_follow_its_own_limit) {
    Rig rig;
    REQUIRE(rig.app.ok());   // the fake provider allows 4 requests at once and has no pool
    script(rig, 6);
    const auto evs = run(rig);
    CHECK_EQ(rig.models().most_running.load(), 4);
    CHECK_EQ(of_type(evs, "tool_result").size(), std::size_t{6});
}

TEST(stopping_a_run_stops_every_parallel_subagent) {
    Rig rig;
    REQUIRE(rig.app.ok());
    rig.models().fake().pool = pool_of(400'000);
    rig.models().reply = [](const app::ChatRequest& r, const app::StreamOptions&) {
        return from_subagent(r) ? Turn{{text_ev("working")}, true} : hand_out(3);
    };
    int started = 0;
    const auto evs = run(rig, Json::object(), [&](const Json& e) {
        if (e["type"] == Json("text") && ++started == 3) rig.svc().runs().stop_all(std::chrono::milliseconds(0));
    });
    CHECK_EQ(started, 3);
    CHECK(of_type(evs, "tool_result").empty());
    for (int i = 0; i < 400 && rig.svc().runs().active() > 0; ++i) std::this_thread::sleep_for(5ms);
    CHECK_EQ(rig.svc().runs().active(), std::size_t{0});
    CHECK_EQ(rig.models().running.load(), 0);
}

TEST(a_parallel_subagent_reports_before_its_context_is_full) {
    Rig rig;
    REQUIRE(rig.app.ok());
    rig.models().fake().pool = pool_of(80'000, 9, 70'000);   // two at 32,000
    std::atomic<int> reports{0};
    rig.models().reply = [&, first = true](const app::ChatRequest& r, const app::StreamOptions&) mutable {
        const auto& m = r.messages;
        const std::string last(m[m.size() - 1]["content"].string_or(""));
        if (last.starts_with("Your context is almost full.")) {
            ++reports;
            CHECK(r.tools.is_null() || r.tools.size() == 0);
            CHECK(r.params["max_tokens"].int_or(0) <= 4'000);
            return Turn{{text_ev("what I found"), done_ev()}};
        }
        if (from_subagent(r)) {   // says that 29,000 of its 32,000 tokens are used, and asks for more
            auto d = done_ev("tool_calls");
            d.stats.prompt_tokens = 29'000;
            return Turn{{call_ev("", "list_directory", Json::object({{"path", "."}})), d}};
        }
        return std::exchange(first, false) ? hand_out(2) : Turn{{text_ev("final"), done_ev()}};
    };
    const auto evs = run(rig);
    CHECK_EQ(reports.load(), 2);
    int whole = 0;
    for (const auto& e : of_type(evs, "tool_result")) whole += e["content"] == Json("what I found") ? 1 : 0;
    CHECK_EQ(whole, 2);
}

TEST(subagents_route_says_how_many_fit) {
    Rig rig;
    REQUIRE(rig.app.ok());
    const auto r = rig.app.get("/api/subagents");
    CHECK_EQ(r.status, 200);
    CHECK(r.json().contains("room"));
    CHECK(r.json()["room"].is_null());   // no local model is loaded
}
