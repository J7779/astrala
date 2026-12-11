// WP-14: suite logic (astrala/studiotest.py) and the X3 rate gate. Ports the core of tests/unit/test_studiotest.py,
// plus byte-for-byte comparisons of what is written to the database with Python's json.dumps (fixtures/compat.json,
// written by gen_compat_fixtures.py).
#include <fstream>
#include <sstream>
#include <vector>

#include "astrala/feat_studiotest/api.hpp"
#include "astrala/feat_studiotest/studiotest.hpp"
#include "test.hpp"

using astrala::Json;
namespace ST = astrala::feat_studiotest::st;
namespace FS = astrala::feat_studiotest;

namespace {
Json arr(std::initializer_list<Json> v) {
    Json a = Json::array();
    for (const auto& x : v) a.push_back(x);
    return a;
}
Json obj(std::initializer_list<Json::Member> m) { return Json::object(m); }

struct FakeGate {
    Json quotas = Json::object();
    std::int64_t used = 0;
    bool server = true;
    std::vector<std::pair<bool, double>> answers;   // limiter answers, the last one repeats
    std::vector<double> slept;
    int hits = 0;
    FS::Gate make() {
        FS::GateDeps d;
        d.server = server;
        d.quotas = [this] { return quotas; };
        d.tokens_used = [this] { return astrala::Result<std::int64_t>(used); };
        d.hit = [this](std::int64_t) {
            const auto a = answers.empty() ? std::pair<bool, double>{true, 0} : answers[std::min(static_cast<std::size_t>(hits), answers.size() - 1)];
            ++hits;
            return a;
        };
        d.sleep = [this](double s, std::stop_token) {
            slept.push_back(s);
            return true;
        };
        return FS::make_gate(std::move(d));
    }
};
}   // namespace

TEST(gate_waits_for_the_window_then_stops) {
    FakeGate f;
    f.quotas = obj({{"requests_min", 5}});
    f.answers = {{false, 61.0}};
    auto gate = f.make();
    auto st = gate({});
    REQUIRE(!st.has_value());
    CHECK_EQ(st.error().code, std::string(ST::kQuotaStop));
    CHECK_EQ(st.error().message, std::string(FS::kQuotaRequests));
    CHECK_EQ(f.slept.size(), std::size_t{9});          // 9 x 61 s = 549 s; one more would pass RUN_MAX_WAIT (600)
    for (double s : f.slept) CHECK_EQ(s, 61.0);
}

TEST(gate_waits_and_passes_then_counts_the_total_wait) {
    FakeGate f;
    f.quotas = obj({{"requests_min", 5}});
    f.answers = {{false, 0.0}, {false, 200.0}, {true, 0.0}};
    auto gate = f.make();
    CHECK(gate({}).has_value());
    CHECK(f.slept == (std::vector<double>{0.05, 61.0}));   // min(max(retry, 0.05), 61)
    // the wait is counted over the whole run: 10 more full windows cannot fit
    f.answers = {{false, 61.0}};
    f.hits = 0;
    auto st = gate({});
    CHECK(!st.has_value());
    CHECK_EQ(f.slept.size(), std::size_t{2 + 8});         // 61.05 + 8 x 61 = 549.05; a 9th would pass 600
}

TEST(gate_token_quota_stops_and_local_mode_skips) {
    FakeGate f;
    f.quotas = obj({{"tokens_day", 100}, {"requests_min", 5}});
    f.used = 100;
    auto st = f.make()({});
    REQUIRE(!st.has_value());
    CHECK_EQ(st.error().code, std::string(ST::kQuotaStop));
    CHECK_EQ(st.error().message, std::string(FS::kQuotaTokens));
    CHECK_EQ(f.hits, 0);
    f.used = 99;
    CHECK(f.make()({}).has_value());
    FakeGate local;
    local.server = false;
    local.quotas = obj({{"tokens_day", 1}});
    local.used = 5;
    CHECK(local.make()({}).has_value());
}

TEST(gate_stop_while_waiting_is_a_cancel) {
    FS::GateDeps d;
    d.server = true;
    d.quotas = [] { return obj({{"requests_min", 1}}); };
    d.tokens_used = [] { return astrala::Result<std::int64_t>(0); };
    d.hit = [](std::int64_t) { return std::pair<bool, double>{false, 61.0}; };
    d.sleep = FS::stoppable_sleep;
    std::stop_source src;
    src.request_stop();
    auto st = FS::make_gate(std::move(d))(src.get_token());
    REQUIRE(!st.has_value());
    CHECK_EQ(st.error().code, std::string(ST::kCancelled));
}

TEST(run_case_quota_stop_ends_the_run_other_errors_end_the_case) {
    Json c = *ST::normalize_case(obj({{"name", "c"}, {"turns", arr({obj({{"user", "a"}}), obj({{"user", "b"}})})}}));
    int calls = 0;
    auto quota = [&](const Json&, const Json&) -> astrala::Result<ST::TurnOutcome> {
        ++calls;
        return astrala::fail(std::string(ST::kQuotaStop), "stop");
    };
    auto r = ST::run_case(c, quota, {});
    REQUIRE(!r.has_value());
    CHECK_EQ(r.error().code, std::string(ST::kQuotaStop));
    CHECK_EQ(calls, 1);
    auto boom = [&](const Json&, const Json&) -> astrala::Result<ST::TurnOutcome> { return astrala::fail("x", "boom"); };
    auto e = ST::run_case(c, boom, {});
    REQUIRE(e.has_value());
    CHECK((*e)["ok"] == Json(false));
    CHECK_EQ(std::string((*e)["error"].string_or("")), std::string("RuntimeError: boom"));
}

TEST(run_case_checks_and_judge) {
    Json c = *ST::normalize_case(obj({{"name", "c"}, {"turns", arr({obj({{"user", "hi"}, {"expect", arr({obj({{"kind", "contains"}, {"value", "HELLO"}}),
                                                                                                         obj({{"kind", "tool"}, {"value", "grep"}}),
                                                                                                         obj({{"kind", "judge"}, {"value", "kind"}})})}})})}}));
    auto turn = [](const Json& messages, const Json&) -> astrala::Result<ST::TurnOutcome> {
        ST::Trace t("hi", [] { return 0.0; });
        t.feed(obj({{"type", "tool_call"}, {"id", "1"}, {"name", "grep"}, {"arguments", obj({{"pattern", "x"}})}}));
        t.feed(obj({{"type", "tool_result"}, {"id", "1"}, {"content", "a.txt:3: x"}}));
        t.feed(obj({{"type", "text"}, {"text", "hello there"}}));
        Json m = messages;
        m.push_back(obj({{"role", "assistant"}, {"content", "hello there"}}));
        return ST::TurnOutcome{t.result(), m, Json()};
    };
    auto judge = [](std::string_view, std::string_view, std::string_view) -> astrala::Result<std::pair<std::optional<bool>, std::string>> {
        return std::pair<std::optional<bool>, std::string>(true, "fine");
    };
    auto r = ST::run_case(c, turn, judge, [] { return 1.0; });
    REQUIRE(r.has_value());
    CHECK((*r)["ok"] == Json(true));
    const Json& checks = (*r)["turns"][0]["checks"];
    CHECK_EQ(std::string(checks[2]["detail"].string_or("")), std::string("model says PASS: fine"));
    CHECK_EQ(std::string((*r)["turns"][0]["trace"]["tools"][0].string_or("")), std::string("grep"));
    auto nojudge = ST::run_case(c, turn, {});
    CHECK((*nojudge)["ok"] == Json(false));
    CHECK_EQ(std::string((*nojudge)["turns"][0]["checks"][2]["detail"].string_or("")), std::string("no model available to judge"));
}

TEST(expectations_are_validated) {
    CHECK(!ST::normalize_expect(obj({{"kind", "regex"}, {"value", "(a+)+$"}})).has_value());
    CHECK(!ST::normalize_expect(obj({{"kind", "regex"}, {"value", "(?=x)"}})).has_value());
    CHECK(!ST::normalize_expect(obj({{"kind", "nope"}})).has_value());
    CHECK_EQ(ST::normalize_expect(obj({{"kind", "contains"}, {"value", "  "}})).error().message,
             std::string("A 'contains' expectation needs a value."));
    CHECK(!ST::normalize_expect(obj({{"kind", "tool"}, {"value", "grep"}, {"arguments", "[1]"}})).has_value());
    CHECK(ST::normalize_expect(obj({{"kind", "json_schema"}, {"schema", "{\"type\": \"object\"}"}})).has_value());
    CHECK(!ST::normalize_case(obj({{"turns", Json::array()}})).has_value());
    Json many = Json::array();
    for (int i = 0; i < 21; ++i) many.push_back(obj({{"user", "x"}}));
    CHECK(!ST::normalize_case(obj({{"turns", many}})).has_value());
    // duplicate case ids are renumbered
    Json c = *ST::normalize_case(obj({{"turns", arr({obj({{"user", "x"}})})}}));
    auto s = ST::normalize_suite(obj({{"cases", arr({c, c})}}));
    REQUIRE(s.has_value());
    CHECK(!((*s)["cases"][0]["id"] == (*s)["cases"][1]["id"]));
}

TEST(env_vars_refuse_secrets_and_substitute) {
    CHECK(!ST::clean_env_vars(obj({{"prod", Json::object()}})).has_value());
    CHECK(!ST::clean_env_vars(obj({{"dev", obj({{"lower", "x"}})}})).has_value());
    CHECK(!ST::clean_env_vars(obj({{"dev", obj({{"KEY", "sk-abcdefghijklmnopqrstu"}})}})).has_value());
    CHECK(ST::clean_env_vars(obj({{"dev", obj({{"KEY", "{{secret:API}}"}})}})).has_value());
    CHECK_EQ(ST::substitute_env("Use {{ env.URL }} and {{env.NOPE}}", obj({{"URL", "https://x"}})),
             std::string("Use https://x and {{env.NOPE}}"));
}

TEST(studiotest_matches_python_fixtures) {
    // fixtures/compat.json (gen_compat_fixtures.py): what Python writes to st_suites.data, st_runs.results / diff
    // and st_guardrails.config for given inputs; C++ must write the same bytes, and read Python's rows back.
    std::ifstream in(std::string(ASTRALA_REPO_ROOT) + "/cpp/tests/feat_studiotest/fixtures/compat.json", std::ios::binary);
    REQUIRE(in.good());
    std::ostringstream ss;
    ss << in.rdbuf();
    auto fx = Json::parse(ss.str());
    REQUIRE(fx.has_value());
    std::size_t n = 0;
    for (const auto& c : (*fx)["suites"].items()) {
        auto s = ST::normalize_suite(c["input"]);
        REQUIRE(s.has_value());
        CHECK_EQ(astrala::python_json_dumps(*s), c["written"].str());
        auto back = Json::parse(c["written"].str());   // a Python row read by C++ normalizes to itself
        CHECK(*ST::normalize_suite(*back) == *back);
        ++n;
    }
    for (const auto& c : (*fx)["diffs"].items()) {
        CHECK_EQ(astrala::python_json_dumps(ST::diff_runs(c["previous"], c["current"])), c["written"].str());
        ++n;
    }
    for (const auto& c : (*fx)["evaluate"].items()) {
        CHECK_EQ(astrala::python_json_dumps(ST::evaluate(c["expect"], c["reply"].str(), c["trace"])), c["written"].str());
        ++n;
    }
    for (const auto& c : (*fx)["solutions"].items()) {
        Json mine = ST::mask(c["input"]);
        CHECK_EQ(astrala::python_json_dumps(mine), c["written"].str());
        ++n;
    }
    CHECK(n > 20);
}
