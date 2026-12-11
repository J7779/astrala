// gpu_jobs (tests/unit/test_gpu_jobs.py), the usage ledger, pool helpers and payload shapes.
#include <atomic>
#include <filesystem>
#include <thread>

#include "astrala/db/database.hpp"
#include "astrala/feat_providers/gpu_jobs.hpp"
#include "astrala/feat_providers/openai_compat.hpp"
#include "astrala/feat_providers/pool.hpp"
#include "astrala/feat_providers/usage.hpp"
#include "test.hpp"

using astrala::Json;
namespace fp = astrala::feat_providers;
using namespace std::chrono_literals;

TEST(gpu_jobs_one_at_a_time_in_arrival_order) {
    CHECK(fp::gpu_status()["busy"] == Json(false));
    auto first = fp::heavy("image", "first");
    REQUIRE(first.has_value());
    CHECK(fp::gpu_status()["busy"] == Json(true));
    CHECK_EQ(fp::gpu_status()["kind"].str(), std::string("image"));
    std::mutex mu;
    std::vector<int> order;
    {
        std::vector<std::jthread> ts;
        for (int i = 0; i < 4; ++i) {
            ts.emplace_back([&, i] {
                auto j = fp::heavy("video", std::to_string(i));
                std::lock_guard l(mu);
                order.push_back(i);
            });
            std::this_thread::sleep_for(20ms);   // arrival order
        }
        CHECK(fp::gpu_status()["waiting"] == Json(4));
        { auto done = std::move(*first); }
    }
    CHECK((order == std::vector<int>{0, 1, 2, 3}));
    CHECK(fp::gpu_status()["busy"] == Json(false));
}

TEST(gpu_jobs_waiting_is_cancellable) {
    auto held = fp::heavy("image", "held");
    REQUIRE(held.has_value());
    std::stop_source stop;
    std::optional<astrala::Error> err;
    std::jthread t([&] {
        auto j = fp::heavy("speech", "w", stop.get_token());
        if (!j) err = j.error();
    });
    std::this_thread::sleep_for(50ms);
    stop.request_stop();
    t.join();
    REQUIRE(err.has_value());
    CHECK_EQ(err->code, std::string("cancelled"));
    CHECK(fp::gpu_status()["waiting"] == Json(0));
}

TEST(usage_ledger_counts_and_prunes) {
    const std::filesystem::path dir = std::filesystem::path(ASTRALA_FP_SCRATCH) / "usage";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    auto db = astrala::db::Database::open(dir / "t.db");
    REQUIRE(db.has_value());
    REQUIRE(db->script("CREATE TABLE replies (id INTEGER PRIMARY KEY, user_id TEXT, ts REAL, prompt_tokens INTEGER, output_tokens INTEGER)"));
    REQUIRE(fp::usage_ensure(*db));
    REQUIRE(fp::usage_add(*db, "u1", 100, 2, 1000.0));
    REQUIRE(fp::usage_add(*db, "u1", 50, 0, 1000.0 + 3600));
    REQUIRE(fp::usage_add(*db, "u2", 7, 1, 1000.0));
    CHECK(fp::usage_tokens_used(*db, "u1", 1000.0 + 3600).value_or(-1) == 150);
    CHECK(fp::usage_images_used(*db, "u1", 1000.0 + 3600).value_or(-1) == 2);
    CHECK(fp::usage_tokens_used(*db, "u1", 1000.0 + 3 * 86400).value_or(-1) == 0);
    CHECK(fp::usage_prune(*db, 1000.0 + 40 * 86400).value_or(-1) >= 2);
}

TEST(pool_retryable_messages) {
    CHECK(fp::pool_retryable("Could not connect to the model server. Is it running?"));
    CHECK(fp::pool_retryable("503 from the model server: busy"));
    CHECK(!fp::pool_retryable("400 from the model server: bad request"));
}

TEST(pool_without_backends_reports) {
    fp::PoolProvider pool({}, {});
    std::vector<astrala::app::ProviderEvent> ev;
    pool.stream("m", {Json::array(), Json(), Json::object()}, [&](const auto& e) { ev.push_back(e); return true; }, {});
    REQUIRE(!ev.empty());
    CHECK_EQ(ev.back().text, std::string("No backend is configured for m."));
}

TEST(payload_shapes) {
    Json msgs = Json::array();
    msgs.push_back(Json::object({{"role", "user"}, {"content", "hi"}}));
    const Json p = fp::build_payload("custom", "m", msgs, Json(), Json::object({{"temperature", 0.5}, {"top_k", 3}}));
    CHECK(p["model"] == Json("m"));
    CHECK(p["stream"] == Json(true));
    CHECK(p["messages"].size() == 1U);
    const Json r = fp::reduced_payload(p);
    for (const auto& [k, v] : r.members())
        CHECK(k == "model" || k == "messages" || k == "stream" || k == "tools" || k == "temperature" || k == "top_p" || k == "max_tokens");
    const Json o = fp::ollama_payload("m", msgs, Json(), Json::object({{"context", 4096}, {"keep_alive", -1}}));
    CHECK(o["options"]["num_ctx"] == Json(4096));
    CHECK(o["keep_alive"] == Json(-1));
    CHECK_EQ(fp::normalize_base(" http://h:1/v1/chat/completions/ "), std::string("http://h:1"));
}
