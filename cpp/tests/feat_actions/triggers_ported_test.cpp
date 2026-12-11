// Port of tests/unit/test_actions_triggers.py (astrala/triggers.py -> src/feat_actions/triggers.cpp), builder
// port-u3, see cpp/tests/PORTED_UNIT_UI.md (ledger of port-u3). Python datetimes are naive local times; here they are local-time
// seconds made with mktime, as next_fire takes them.
#include <ctime>
#include <filesystem>
#include <fstream>
#include <string>

#include "engine.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::feat_actions;
namespace fs = std::filesystem;

namespace {

Json arr1(const char* s) {
    Json a = Json::array();
    a.push_back(Json(s));
    return a;
}

double local(int y, int mo, int d, int h, int mi) {
    std::tm tm{};
    tm.tm_year = y - 1900;
    tm.tm_mon = mo - 1;
    tm.tm_mday = d;
    tm.tm_hour = h;
    tm.tm_min = mi;
    tm.tm_isdst = -1;
    return static_cast<double>(std::mktime(&tm));
}

}   // namespace

TEST(triggers_ported_valid_schedules) {
    for (auto spec : {"*/5 * * * *", "0 9 * * 1-5", "30 8 1 * *", "every 10 minutes", "every 2 hours", "@daily", "0,30 * * * *",
                      "15 */6 * * *"}) {
        const bool ok = parse_schedule(spec).has_value();
        CHECK(ok);
        if (!ok) std::fprintf(stderr, "  refused: %s\n", spec);
    }
}

TEST(triggers_ported_bad_or_too_frequent_schedules) {
    for (auto spec : {"* * * * *", "*/2 * * * *", "0,1 * * * *", "every 1 minutes", "every 4 min", "60 * * * *", "* * *", "0 25 * * *",
                      "0 0 31 2 *", "a b c d e", "", "0 0 * * 9"}) {
        const bool refused = !parse_schedule(spec).has_value();
        CHECK(refused);
        if (!refused) std::fprintf(stderr, "  accepted: '%s'\n", spec);
    }
}

TEST(triggers_ported_next_fire) {
    auto s = parse_schedule("0 9 * * 1-5");
    REQUIRE(s.has_value());
    CHECK(next_fire(*s, local(2026, 12, 4, 10, 0)) == std::optional<double>(local(2026, 12, 7, 9, 0)));   // Friday -> Monday
    s = parse_schedule("*/15 * * * *");
    REQUIRE(s.has_value());
    CHECK(next_fire(*s, local(2026, 1, 1, 10, 7)) == std::optional<double>(local(2026, 1, 1, 10, 15)));
    CHECK(next_fire(*s, local(2026, 1, 1, 23, 59)) == std::optional<double>(local(2026, 1, 2, 0, 0)));
    auto e = parse_schedule("every 10 minutes");
    REQUIRE(e.has_value());
    CHECK(next_fire(*e, local(2026, 1, 1, 10, 0)) == std::optional<double>(local(2026, 1, 1, 10, 10)));
    auto h = next_run_ts("@hourly", 0);
    REQUIRE(h.has_value());
    CHECK(*h > 0);
}

TEST(triggers_ported_signature_verification) {
    const std::string body = "{\"event\": \"push\"}";
    const double now = 1'800'000'000;
    const std::string ts = "1800000000";
    const std::string sig = sign_body("s3cret", body, ts);
    CHECK(sig.starts_with("sha256="));
    CHECK(!verify_signature("s3cret", body, sig, ts, now).has_value());
    CHECK(!verify_signature("s3cret", body, sig.substr(sig.find('=') + 1), ts, now).has_value());   // bare hex accepted
    CHECK(verify_signature("s3cret", body + " ", sig, ts, now).has_value());
    CHECK(verify_signature("other", body, sig, ts, now).has_value());
    CHECK(verify_signature("s3cret", body, std::nullopt, ts, now).has_value());
    CHECK(verify_signature("s3cret", body, std::string("sha256="), ts, now).has_value());
    CHECK(verify_signature("s3cret", body, sign_body("s3cret", body, std::nullopt), std::nullopt, now).has_value());   // body-only
    CHECK(verify_signature("s3cret", body, sig, std::string("1800000001"), now).has_value());                         // ts is signed
    CHECK(verify_signature("s3cret", body, sig, ts, now + static_cast<double>(kSignatureWindow) + 1).has_value());    // too old
    CHECK(token_hash("a") != token_hash("b"));
    CHECK(new_token().size() >= 40u);
}

TEST(triggers_ported_rate_limiter) {
    RateLimiter rl(3);
    CHECK(rl.allow("k", 100.0));
    CHECK(rl.allow("k", 100.0));
    CHECK(rl.allow("k", 100.0));
    CHECK(!rl.allow("k", 100.0));
    CHECK(rl.allow("other", 100.0));
    CHECK(rl.allow("k", 161.0));
}

TEST(triggers_ported_payload_text) {
    CHECK_EQ(payload_text("{\"a\":1}", "application/json"), std::string("{\n \"a\": 1\n}"));
    CHECK(payload_text("plain \xff", "text/plain").starts_with("plain"));
}

TEST(triggers_ported_folder_snapshot_and_validation) {
    const fs::path dir = fs::path(ASTRALA_APP_SCRATCH) / "triggers-ported" / "watch";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    std::ofstream(dir / "a.txt") << "1";
    std::ofstream(dir / ".hidden") << "x";
    auto s1 = folder_snapshot(dir.string());
    REQUIRE(s1.has_value());
    REQUIRE(s1->size() == 1u);
    CHECK(s1->contains("a.txt"));
    std::ofstream(dir / "b.txt") << "22";
    auto s2 = folder_snapshot(dir.string());
    REQUIRE(s2.has_value());
    const Json changed = folder_changes(*s1, *s2);
    REQUIRE(changed.size() == 1u);
    CHECK_EQ(changed[0].str(), std::string("b.txt"));
    auto clean = clean_folder(Json(dir.string()));
    REQUIRE(clean.has_value());
    CHECK_EQ(*clean, fs::weakly_canonical(dir).string());
    for (const std::string& bad : {std::string("/"), std::string("~"), std::string("/etc"), (dir / "missing").string(), std::string()})
        CHECK(!clean_folder(Json(bad)).has_value());
}

TEST(triggers_ported_clean_trigger) {
    auto t = clean_trigger(Json::object({{"kind", "schedule"}, {"prompt", "Summarize"}, {"schedule", "every 1 hours"},
                                         {"preapproved", arr1("get_x")}}),
                           std::nullopt);
    REQUIRE(t.has_value());
    CHECK_EQ((*t)["schedule"].str(), std::string("every 1 hours"));
    REQUIRE((*t)["preapproved"].size() == 1u);
    CHECK_EQ((*t)["preapproved"][0].str(), std::string("get_x"));
    for (const Json& bad : {Json::object({{"kind", "nope"}, {"prompt", "x"}}), Json::object({{"kind", "webhook"}, {"prompt", ""}}),
                            Json::object({{"kind", "webhook"}, {"prompt", "x"}, {"preapproved", arr1("Bad Name")}}),
                            Json::object({{"kind", "schedule"}, {"prompt", "x"}, {"schedule", "* * * * *"}})})
        CHECK(!clean_trigger(bad, std::nullopt).has_value());
}
