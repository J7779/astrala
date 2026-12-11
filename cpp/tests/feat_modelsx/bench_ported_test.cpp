// Port of tests/unit/test_bench.py (astrala/bench.py -> feat_modelsx Bench) with the C++ FakeProvider of
// tests/feat_providers/fake.hpp, builder port-u3, see cpp/tests/PORTED_UNIT_UI.md (ledger of port-u3). Not portable as written: the
// check on the prompts' lengths (p.seen): the C++ fake keeps the prompts but has no accessor for them.
#include <algorithm>
#include <chrono>
#include <set>
#include <thread>

#include "astrala/db/database.hpp"
#include "astrala/feat_modelsx/tools.hpp"
#include "feat_providers/fake.hpp"
#include "schema.sql.inc"
#include "test.hpp"

using namespace astrala;
using namespace fptest;
namespace mx = astrala::feat_modelsx;

namespace {

Json finish(mx::Bench& b) {
    for (int i = 0; i < 1000 && b.busy(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    return b.job();
}

db::Database bench_db() {
    auto d = db::Database::open(":memory:");
    if (!d) std::abort();
    if (!d->script(kModelsxSchema)) std::abort();
    return std::move(*d);
}

double now_s() { return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count(); }

}   // namespace

TEST(bench_ported_runs_cold_and_records) {
    auto p = std::make_shared<FakeProvider>();
    p->models = {{"a", 4'000'000'000}, {"b", 4'000'000'000}};
    p->chunks = {"one ", "two ", "three"};
    auto rig = make_manager({p});
    auto db = bench_db();
    mx::Bench b(mx::BenchDeps{&db, rig.m, now_s, {}});
    (void)gen(*rig.m, "fake::a");
    CHECK((p->loaded() == std::vector<std::string>{"a"}));
    REQUIRE(b.start("fake::a", "owner", std::string("Q4_K_M")).has_value());
    auto second = b.start("fake::b", "owner", std::nullopt);   // one at a time
    REQUIRE(!second.has_value());
    CHECK_EQ(second.error().status, 409);
    Json job = finish(b);
    REQUIRE(job["state"].str() == "done");
    const Json& r = job["result"];
    CHECK_EQ(r["ok"].int_or(0), std::int64_t{1});
    CHECK(r["load_s"].double_or(0) >= 0.02 * 0.5);
    CHECK(r["ttft_short"].double_or(0) > 0);
    CHECK(r["ttft_long"].double_or(0) > 0);
    CHECK(r["tg_short"].truthy());
    CHECK_EQ(r["quant"].str(), std::string("Q4_K_M"));
    CHECK_EQ(r["peak_bytes"].int_or(0), std::int64_t{4'000'000'000});
    CHECK_EQ(p->count("load"), 2);   // a loaded copy is unloaded first for a cold load time
    const auto params = p->params();
    REQUIRE(params.size() == 3u);
    CHECK_EQ(params[1]["max_tokens"].int_or(0), std::int64_t{128});
    CHECK_EQ(params[1]["temperature"].int_or(-1), std::int64_t{0});
    REQUIRE(b.start("fake::b", "owner", std::nullopt).has_value());
    (void)finish(b);
    CHECK_EQ(p->max_loaded(), 1u);   // the benchmark went through the scheduler
    auto table = b.table();
    REQUIRE(table.has_value());
    std::set<std::string> models;
    for (const auto& row : table->items()) models.insert(row["model"].str());
    CHECK((models == std::set<std::string>{"fake::a", "fake::b"}));
    CHECK_EQ(b.history(std::string("fake::a"), 50)->size(), 1u);
    CHECK_EQ(b.history(std::nullopt, 50)->size(), 2u);
    b.join();
}

TEST(bench_ported_records_failure_and_cancel) {
    auto p = std::make_shared<FakeProvider>();
    p->models = {{"bad", 1'000'000'000}, {"slow", 1'000'000'000}};
    p->fail.insert("bad");
    auto rig = make_manager({p});
    auto db = bench_db();
    mx::Bench b(mx::BenchDeps{&db, rig.m, now_s, {}});
    REQUIRE(b.start("fake::bad", "owner", std::nullopt).has_value());
    Json job = finish(b);
    CHECK_EQ(job["state"].str(), std::string("error"));
    CHECK(job["error"].str().find("fake load failed") != std::string::npos);
    auto row = db.one("SELECT ok, error FROM mx_bench");
    REQUIRE(row.has_value() && row->has_value());
    CHECK_EQ((*row)->int_or("ok", -1), std::int64_t{0});
    p->gen_time = 5;
    REQUIRE(b.start("fake::slow", "owner", std::nullopt).has_value());
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    CHECK(b.cancel());
    job = finish(b);
    CHECK_EQ(job["state"].str(), std::string("cancelled"));
    b.join();
}
