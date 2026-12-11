// Tests of astrala::clock and astrala::ids (reference: Python datetime, email.utils, secrets, uuid).
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <thread>

#include "astrala/base/clock.hpp"
#include "astrala/base/ids.hpp"
#include "astrala/base/json.hpp"
#include "astrala/base/text.hpp"
#include "test.hpp"

using namespace astrala;

namespace {
std::optional<Json> load(std::string_view name) {
    const auto p = std::filesystem::path(ASTRALA_BASE_CORPUS) / name;
    if (!std::filesystem::exists(p)) {
        ::astrala::test::report("golden corpus missing:", std::format("corpus {}", name), std::source_location::current());
        return std::nullopt;
    }
    std::ifstream f(p, std::ios::binary);
    std::ostringstream ss;
    ss << f.rdbuf();
    auto j = Json::parse(ss.str());
    if (!j) return std::nullopt;
    return *j;
}
}   // namespace

TEST(clock_now_and_test_clock) {
    const auto a = clock::now_seconds();
    CHECK(a > 1'700'000'000);
    CHECK(clock::now_millis() / 1000 >= a);
    const auto m1 = clock::monotonic();
    {
        clock::TestClock tc(1'000'000'000'000'000);
        CHECK_EQ(clock::now_seconds(), 1'000'000'000);
        const auto t0 = clock::monotonic();
        tc.advance(std::chrono::seconds(90));
        CHECK_EQ(clock::now_seconds(), 1'000'000'090);
        CHECK(clock::monotonic() - t0 == std::chrono::seconds(90));
        tc.set_wall(5'000'000);
        CHECK_EQ(clock::now_millis(), 5000);
        CHECK_EQ(clock::now_unix(), 5.0);
        tc.advance(std::chrono::microseconds(-5));
        CHECK_EQ(clock::now_micros(), 5'000'000);
        std::jthread reader([] { CHECK_EQ(clock::now_micros(), 5'000'000); });
    }
    CHECK(clock::now_seconds() >= a);
    CHECK(clock::monotonic() >= m1);
}

TEST(clock_iso_format_and_parse) {
    const std::int64_t t = 1'767'323'045'120'000;   // 2026-01-02T03:04:05.12Z
    CHECK_EQ(clock::format_iso_utc(t), "2026-01-02T03:04:05.120000+00:00");
    CHECK_EQ(clock::format_iso_utc(t, clock::Timespec::auto_, "Z"), "2026-01-02T03:04:05.120000Z");
    CHECK_EQ(clock::format_iso_utc(t - 120'000, clock::Timespec::auto_, "Z"), "2026-01-02T03:04:05Z");
    CHECK_EQ(clock::format_iso_utc(t, clock::Timespec::seconds), "2026-01-02T03:04:05+00:00");
    CHECK_EQ(clock::format_iso_utc(t, clock::Timespec::milliseconds, ""), "2026-01-02T03:04:05.120");
    CHECK_EQ(clock::format_date_utc(t), "2026-01-02");
    CHECK_EQ(clock::format_iso_utc(-1), "1969-12-31T23:59:59.999999+00:00");
    auto p = clock::parse_iso("2026-01-02T03:04:05.12Z");
    REQUIRE(p.has_value());
    CHECK_EQ(p->unix_micros, t);
    CHECK(p->has_offset);
    auto local = clock::parse_iso("2026-01-02T03:04:05");
    REQUIRE(local.has_value());
    CHECK(!local->has_offset);
    // Round trip through the local formatter.
    const auto lc = clock::to_local(t);
    auto back = clock::from_civil(lc);
    REQUIRE(back.has_value());
    CHECK_EQ(*back, t);
    CHECK(!clock::from_civil({.year = 2026, .month = 2, .day = 29}));
    CHECK(clock::from_civil({.year = 2024, .month = 2, .day = 29}).has_value());
    CHECK(!clock::from_civil({.year = 2026, .month = 1, .day = 1, .hour = 24}));
    CHECK(!clock::parse_iso(std::string(100, '1')));
}

TEST(clock_python_corpus) {
    auto c = load("time.json");
    if (!c) return;
    for (const auto& f : (*c)["format"].items()) {
        const auto us = f["us"].int_or(0);
        CHECK_EQ(clock::format_iso_utc(us), f["iso"].str());
        CHECK_EQ(clock::format_iso_utc(us, clock::Timespec::auto_, "Z"), f["iso_z"].str());
        CHECK_EQ(clock::format_iso_utc(us, clock::Timespec::seconds), f["iso_s"].str());
        CHECK_EQ(clock::format_iso_utc(us, clock::Timespec::milliseconds), f["iso_ms"].str());
        CHECK_EQ(clock::format_iso_utc(us, clock::Timespec::microseconds), f["iso_us"].str());
        CHECK_EQ(clock::format_date_utc(us), f["date"].str());
        const std::int64_t secs = us >= 0 ? us / 1'000'000 : -((-us + 999'999) / 1'000'000);
        CHECK_EQ(clock::format_http_date(secs), f["http"].str());
        auto back = clock::parse_http_date(f["http"].str());
        CHECK(back.has_value() && *back == secs);
        auto iso_back = clock::parse_iso(f["iso"].str());
        CHECK(iso_back.has_value() && iso_back->unix_micros == us);
    }
    // Intentional differences: Python's fromisoformat accepts any separator character; we accept 'T', 't', ' '.
    const std::set<std::string> differences = {"2026-01-02X03:04"};
    for (const auto& p : (*c)["parse"].items()) {
        const auto& in = p["in"].str();
        if (differences.contains(in)) {
            CHECK(!clock::parse_iso(in));
            continue;
        }
        auto r = clock::parse_iso(in);
        if (p["error"].bool_or(false)) {
            if (r) std::fputs(std::format("  iso accepted, Python refuses: {}\n", in).c_str(), stderr);
            CHECK(!r);
            continue;
        }
        if (!r) std::fputs(std::format("  iso refused, Python accepts: {}\n", in).c_str(), stderr);
        REQUIRE(r.has_value());
        CHECK_EQ(r->unix_micros, p["us"].int_or(-1));
        CHECK_EQ(r->has_offset, !p["offset"].is_null());
        if (r->has_offset) CHECK_EQ(static_cast<std::int64_t>(r->utc_offset_seconds), p["offset"].int_or(-1));
    }
}

TEST(clock_http_date) {
    // RFC 9110 section 5.6.7 examples.
    const std::int64_t t = 784111777;
    CHECK_EQ(clock::format_http_date(t), "Sun, 06 Nov 1994 08:49:37 GMT");
    CHECK_EQ(clock::parse_http_date("Sun, 06 Nov 1994 08:49:37 GMT").value_or(0), t);
    CHECK_EQ(clock::parse_http_date("Sunday, 06-Nov-94 08:49:37 GMT").value_or(0), t);
    CHECK_EQ(clock::parse_http_date("Sun Nov  6 08:49:37 1994").value_or(0), t);
    CHECK_EQ(clock::format_http_date(0), "Thu, 01 Jan 1970 00:00:00 GMT");
    for (const char* bad : {"", "Sun, 06 Nov 1994 08:49:37 UTC", "Sun, 06 Foo 1994 08:49:37 GMT", "Xyz, 06 Nov 1994 08:49:37 GMT",
                            "Sun, 31 Feb 1994 08:49:37 GMT", "Sun, 06 Nov 1994 25:49:37 GMT", "Funday, 06-Nov-94 08:49:37 GMT",
                            "Sun Nov 6 08:49:37 1994", "Sun, 6 Nov 1994 08:49:37 GMT"}) {
        CHECK(!clock::parse_http_date(bad));
    }
    // Truncation at every offset never crashes and never succeeds.
    const std::string good = "Sun, 06 Nov 1994 08:49:37 GMT";
    for (std::size_t n = 0; n < good.size(); ++n) CHECK(!clock::parse_http_date(good.substr(0, n)));
}

TEST(ids_tokens) {
    const auto t = ids::token_urlsafe();
    CHECK_EQ(t.size(), 43u);
    for (const char ch : t) CHECK((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-' || ch == '_');
    CHECK_EQ(ids::token_urlsafe(18).size(), 24u);
    CHECK_EQ(ids::token_urlsafe(12).size(), 16u);
    CHECK_EQ(ids::token_hex(16).size(), 32u);
    CHECK_EQ(ids::token_hex(0), "");
    CHECK(ids::token_urlsafe() != ids::token_urlsafe());
    std::set<std::string> seen;
    for (int i = 0; i < 1000; ++i) {
        const auto u = ids::uuid4();
        REQUIRE(u.size() == 36u);
        CHECK(u[8] == '-' && u[13] == '-' && u[18] == '-' && u[23] == '-');
        CHECK(u[14] == '4');
        CHECK(u[19] == '8' || u[19] == '9' || u[19] == 'a' || u[19] == 'b');
        seen.insert(u);
    }
    CHECK_EQ(seen.size(), 1000u);
    CHECK_EQ(ids::uuid4_hex().size(), 32u);
    CHECK_EQ(ids::random_bytes(ids::kMaxRandomBytes + 10).size(), ids::kMaxRandomBytes);
    // random_below: in range and every value reached.
    std::array<int, 7> hist{};
    for (int i = 0; i < 7000; ++i) {
        const auto v = ids::random_below(7);
        REQUIRE(v < 7);
        ++hist[v];
    }
    for (const int h : hist) CHECK(h > 700);
    CHECK_EQ(ids::random_below(0), 0u);
    CHECK_EQ(ids::random_below(1), 0u);
    CHECK(ids::constant_time_equals("abc", "abc"));
    CHECK(!ids::constant_time_equals("abc", "abd"));
    CHECK(!ids::constant_time_equals("abc", "ab"));
    CHECK(ids::constant_time_equals("", ""));
    std::string secret = "hunter2";
    ids::secure_wipe(secret);
    CHECK(secret.empty());
}
