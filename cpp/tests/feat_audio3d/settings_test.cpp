// This package's settings keys are in the core's defaults table: an administrator can set them through
// PUT /api/settings and the package reads the new values; an account is refused (server mode).
#include "a3support.hpp"

namespace {
using namespace a3t;
}   // namespace

TEST(audio3d_settings_keys_settable_by_admin_only) {
    Harness h;
    REQUIRE(h.app->ok());
    const std::vector<std::pair<std::string, Json>> keys = {
        {"audiogen_daily_seconds", Json(120)},      {"audiogen_tokens_per_second", Json(7)},
        {"media_storage_mb", Json(2048)},           {"media_stt_max_seconds", Json(1200)},
        {"generation_max_seconds_audio", Json(60)}};
    // Defaults first (Python's table).
    Json before = h.get("admin", "/api/settings").json();
    CHECK_EQ(before["audiogen_daily_seconds"].int_or(-1), 0);
    CHECK_EQ(before["audiogen_tokens_per_second"].int_or(-1), 25);
    // 3-D generation and text-to-speech were removed: their keys are not settings any more.
    for (const char* gone : {"threed_tokens_per_model", "threed_daily_models", "generation_max_seconds_3d", "media_tts_model"})
        CHECK(!before.contains(gone));
    for (const auto& [k, v] : keys) {
        Json body = Json::object({{k, v}});
        auto refused = h.app->put("/api/settings", body.dump(), Harness::as("alice"));
        CHECK_EQ(refused.status, 403);
        CHECK(refused.body.find(k) != std::string::npos);
        auto ok = h.app->put("/api/settings", body.dump(), Harness::as("admin"));
        CHECK_EQ(ok.status, 200);
    }
    Json after = h.get("admin", "/api/settings").json();
    for (const auto& [k, v] : keys) {
        if (after[k].int_or(-1) != v.int_or(-2)) std::println("not kept: {}", k);
        CHECK_EQ(after[k].int_or(-1), v.int_or(-2));
    }
    // The package reads what was stored.
    const Json s = A3::settings_of(h.svc());
    CHECK_EQ(A3::setting_number(s, "audiogen_tokens_per_second", -1), 7.0);
    CHECK_EQ(A3::setting_number(s, "audiogen_daily_seconds", -1), 120.0);
    CHECK(!s.contains("threed_daily_models"));
    CHECK_EQ(A3::job_limit(s, "audio"), 60.0);
    // An account's own settings route still works for personal keys and does not change these.
    Json mine = h.get("alice", "/api/settings").json();
    CHECK(!mine.contains("audiogen_daily_seconds") || mine["audiogen_daily_seconds"].int_or(-1) == 120);
}
