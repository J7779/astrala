// Port of tests/unit/test_runs_schedule.py, property tests against Python's next_run on generated schedules
// (fixtures/schedules.json from gen_fixtures.py), and hostile-input tests + a fixed-seed mutation loop for the
// schedule parser, the TZif reader and the POSIX TZ parser.
#include <cmath>
#include <cstdint>
#include <fstream>
#include <random>
#include <sstream>
#include <string>

#include "astrala/base/json.hpp"
#include "schedule.hpp"
#include "test.hpp"
#include "tz.hpp"

using namespace astrala;
using namespace astrala::feat_runs;

namespace {

constexpr std::string_view NY = "America/New_York";

// datetime.fromisoformat(s).replace(tzinfo=ZoneInfo(tz)).timestamp() for "YYYY-MM-DDTHH:MM".
double ts(std::string_view s, std::string_view tz = NY) {
    const int y = std::stoi(std::string(s.substr(0, 4))), mo = std::stoi(std::string(s.substr(5, 2))),
              d = std::stoi(std::string(s.substr(8, 2))), h = std::stoi(std::string(s.substr(11, 2))),
              mi = std::stoi(std::string(s.substr(14, 2)));
    auto z = load_zone(tz);
    const std::int64_t local = days_from_civil(y, static_cast<unsigned>(mo), static_cast<unsigned>(d)) * 86400 + h * 3600 + mi * 60;
    return static_cast<double>(local - (*z)->offset_for_local_fold0(local));
}

// strftime("%Y-%m-%d %H:%M %Z") with the zone abbreviation replaced by the UTC offset in hours ("-5" for EST).
std::string local(double t, std::string_view tz = NY) {
    auto z = load_zone(tz);
    const auto u = static_cast<std::int64_t>(t);
    const std::int64_t off = (*z)->offset_at_utc(u);
    const std::int64_t l = u + off;
    const auto c = civil_from_days(floor_div(l, 86400));
    const std::int64_t sod = l - floor_div(l, 86400) * 86400;
    return std::format("{:04d}-{:02d}-{:02d} {:02d}:{:02d} {}", c.y, c.m, c.d, sod / 3600, sod % 3600 / 60, off / 3600);
}

Schedule P(std::string_view text) {
    auto s = parse_schedule(text);
    if (!s) {
        std::fprintf(stderr, "parse failed: %s\n", s.error().message.c_str());
        std::abort();
    }
    return *s;
}

double N(const Schedule& s, double after, std::string_view tz = "UTC", std::optional<double> anchor = std::nullopt) {
    auto r = next_run(s, after, tz, anchor);
    return r && *r ? **r : -1.0;
}

// Morocco gave up summer time in September 2026 (the fixtures were made with those rules): a system whose time zone
// data is older gives other answers for it, and those cases say nothing about this code.
bool zone_data_too_old(std::string_view tz) {
    if (tz != "Africa/Casablanca" && tz != "Africa/El_Aaiun") return false;
    auto z = load_zone(tz);
    static const bool old = [&] {
        const bool is = z && (*z)->offset_at_utc(1'798'761'600) != 0;   // 2027-01-01
        if (is) std::fprintf(stderr, "  this system's time zone data is from before September 2026: Morocco is not compared\n");
        return is;
    }();
    return old;
}

Json load_fixtures() {
    std::ifstream in(std::string(ASTRALA_RUNS_FIXTURES) + "/schedules.json", std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    auto j = Json::parse(ss.str());
    return j ? *j : Json();
}

Json ints(const std::vector<int>& v) {
    Json a = Json::array();
    for (int x : v) a.push_back(x);
    return a;
}

}   // namespace

// ------------------------------------------------------------------------------------------------ test_runs_schedule.py
TEST(parse_ok_kinds) {
    const std::pair<std::string_view, Schedule::Kind> cases[] = {
        {"every 15m", Schedule::Kind::interval}, {"every 2 hours", Schedule::Kind::interval}, {"Every 1 day", Schedule::Kind::interval},
        {"daily 09:30", Schedule::Kind::wall}, {"daily at 9:05", Schedule::Kind::wall}, {"weekdays 08:00", Schedule::Kind::wall},
        {"weekends 10:00, 18:00", Schedule::Kind::wall}, {"mon,wed,fri 18:00", Schedule::Kind::wall},
        {"*/15 * * * *", Schedule::Kind::cron}, {"0 9 * * 1-5", Schedule::Kind::cron}, {"30 6 1 jan,jul *", Schedule::Kind::cron}};
    for (const auto& [text, kind] : cases) {
        auto s = parse_schedule(text);
        REQUIRE(s.has_value());
        CHECK(s->kind == kind);
    }
}

TEST(parse_bad) {
    for (std::string_view t : {"", "sometimes", "every 0m", "every 5 fortnights", "daily 25:00", "daily 9", "funday 10:00",
                               "61 * * * *", "* * 32 * *", "*/0 * * * *"}) {
        CHECK(!parse_schedule(t).has_value());
    }
    CHECK(!parse_schedule(std::string(300, 'x')).has_value());
    CHECK_EQ(parse_schedule("sometimes").error().message,
             std::string("Could not read that schedule. Examples: 'every 30m', 'daily 09:00', 'weekdays 08:30', 'mon,fri 18:00', '*/15 * * * *'."));
    CHECK_EQ(parse_schedule("").error().message,
             std::string("Enter a schedule, e.g. 'every 30m', 'daily 09:00', 'weekdays 08:30' or '*/15 * * * *'."));
}

TEST(interval_is_anchored_and_never_in_the_past) {
    auto s = P("every 15m");
    CHECK_EQ(s.seconds, 900);
    CHECK_EQ(N(s, 1000.0), 1900.0);
    CHECK_EQ(N(s, 1000.0, "UTC", 100.0), 1900.0);
    CHECK_EQ(N(s, 1900.0, "UTC", 100.0), 2800.0);
}

TEST(daily_and_weekdays) {
    auto s = P("daily 09:30");
    CHECK_EQ(local(N(s, ts("2026-03-02T09:29"), NY)), std::string("2026-03-02 09:30 -5"));
    CHECK_EQ(local(N(s, ts("2026-03-02T09:30"), NY)), std::string("2026-03-03 09:30 -5"));
    auto w = P("weekdays 08:00");
    CHECK_EQ(local(N(w, ts("2026-03-06T08:01"), NY)), std::string("2026-03-09 08:00 -4"));
    auto m = P("mon,fri 18:00");
    CHECK_EQ(local(N(m, ts("2026-03-03T00:00"), NY)), std::string("2026-03-06 18:00 -5"));
}

TEST(dst_spring_forward_gap_runs_once_at_shifted_time) {
    auto s = P("daily 02:30");
    CHECK_EQ(local(N(s, ts("2026-03-07T12:00"), NY)), std::string("2026-03-08 03:30 -4"));
    const double t = N(s, ts("2026-03-08T00:00"), NY);
    CHECK_EQ(local(t), std::string("2026-03-08 03:30 -4"));
    const double t2 = N(s, t, NY);
    CHECK_EQ(local(t2), std::string("2026-03-09 02:30 -4"));
    CHECK_EQ(t2 - t, 23.0 * 3600);
}

TEST(dst_fall_back_repeated_hour_runs_once) {
    auto s = P("daily 01:30");
    const double t = N(s, ts("2026-11-01T00:00"), NY);
    CHECK_EQ(local(t), std::string("2026-11-01 01:30 -4"));
    const double t2 = N(s, t, NY);
    CHECK_EQ(local(t2), std::string("2026-11-02 01:30 -5"));
    CHECK_EQ(t2 - t, 25.0 * 3600);
    auto c = P("*/30 1 * * *");
    double x = N(c, ts("2026-11-01T00:59"), NY);
    std::vector<std::string> seen;
    for (int i = 0; i < 3; ++i) {
        seen.push_back(local(x));
        x = N(c, x, NY);
    }
    CHECK(seen == (std::vector<std::string>{"2026-11-01 01:00 -4", "2026-11-01 01:30 -4", "2026-11-02 01:00 -5"}));
}

TEST(cron_fields) {
    CHECK_EQ(local(N(P("0 9 * * 1-5"), ts("2026-03-06T09:00"), NY)), std::string("2026-03-09 09:00 -4"));
    CHECK_EQ(local(N(P("*/15 * * * *"), ts("2026-03-02T10:07"), NY)), std::string("2026-03-02 10:15 -5"));
    CHECK_EQ(local(N(P("0 0 1 * *"), ts("2026-03-02T10:07"), NY)), std::string("2026-04-01 00:00 -4"));
    CHECK_EQ(local(N(P("0 12 * * 0"), ts("2026-03-02T10:07"), NY)), std::string("2026-03-08 12:00 -4"));
    CHECK_EQ(local(N(P("0 12 * * 7"), ts("2026-03-02T10:07"), NY)), std::string("2026-03-08 12:00 -4"));
}

TEST(min_gap_values) {
    CHECK_EQ(*min_gap(P("every 10m"), "UTC", 0), 600.0);
    CHECK_EQ(*min_gap(P("*/5 * * * *"), "UTC", 0), 300.0);
    CHECK_EQ(*min_gap(P("daily 09:00,09:02"), "UTC", 0), 120.0);
}

TEST(missed_runs_are_skipped_not_stampeded) {
    auto s = P("every 1h");
    auto d = decide(3600.0, 0.0, "UTC", s, 3600.0 + 10, 120);
    CHECK(d->fire);
    CHECK_EQ(*d->next_run, 7200.0);
    d = decide(3600.0, 0.0, "UTC", s, 3600.0 + 5 * 3600 + 7, 120);
    CHECK(!d->fire);
    CHECK_EQ(d->missed, 1);
    CHECK_EQ(*d->next_run, 6.0 * 3600 + 3600);
    CHECK(!decide(9e9, 0.0, "UTC", s, 100, 120)->fire);
}

TEST(describe_texts) {
    CHECK_EQ(describe(P("every 90m")), std::string("Every 90 minutes"));
    CHECK_EQ(describe(P("weekdays 08:00")), std::string("Weekdays at 08:00"));
    CHECK_EQ(describe(P("daily 07:00, 19:00")), std::string("Daily at 07:00, 19:00"));
}

TEST(unknown_zone_and_key_rules) {
    CHECK(check_zone("Europe/Berlin").has_value());
    const std::string_view bads[] = {"", "Mars/Olympus", "../etc/passwd", "/etc/localtime", "America//New_York", "./UTC", "UTC/",
                                 "America/../UTC", "zone.tab", "America", std::string_view("UT\0C", 4)};
    for (std::string_view bad : bads) {
        auto st = check_zone(bad);
        CHECK(!st.has_value());
        if (!st) CHECK_EQ(st.error().message, "Unknown time zone: " + std::string(bad));
    }
}

// ------------------------------------------------------------------------------------------------ property tests
TEST(parse_matches_python_on_generated_texts) {
    const Json fx = load_fixtures();
    REQUIRE(fx["parse"].size() > 1000);
    std::size_t n = 0;
    for (const auto& c : fx["parse"].items()) {
        auto s = parse_schedule(c["text"].str());
        if (c.contains("error")) {
            CHECK(!s.has_value());
            if (!s) CHECK_EQ(s.error().message, c["error"].str());
            if (s) std::fprintf(stderr, "  text: %s\n", c["text"].str().c_str());
            continue;
        }
        REQUIRE(s.has_value());
        CHECK_EQ(describe(*s), c["describe"].str());
        const Json& p = c["parsed"];
        if (s->kind == Schedule::Kind::interval) CHECK_EQ(s->seconds, p["seconds"].int_or(-1));
        if (s->kind == Schedule::Kind::wall) {
            CHECK(ints(s->days) == p["days"]);
            Json t = Json::array();
            for (auto [h, m] : s->times) {
                Json pair = Json::array();
                pair.push_back(h);
                pair.push_back(m);
                t.push_back(std::move(pair));
            }
            CHECK(t == p["times"]);
        }
        if (s->kind == Schedule::Kind::cron) {
            CHECK(ints(s->minute) == p["minute"]);
            CHECK(ints(s->hour) == p["hour"]);
            CHECK(ints(s->dom) == p["dom"]);
            CHECK(ints(s->month) == p["month"]);
            CHECK(ints(s->dow) == p["dow"]);
            CHECK_EQ(s->dom_any, p["dom_any"].bool_or(false));
            CHECK_EQ(s->dow_any, p["dow_any"].bool_or(false));
        }
        ++n;
    }
    CHECK(n > 1500);
}

TEST(next_run_matches_python_in_many_zones_and_dst_edges) {
    const Json fx = load_fixtures();
    REQUIRE(fx["next"].size() >= 5000);
    std::size_t mismatches = 0;
    for (const auto& c : fx["next"].items()) {
        if (zone_data_too_old(c["tz"].str())) continue;
        auto s = parse_schedule(c["text"].str());
        REQUIRE(s.has_value());
        auto r = next_run(*s, c["after"].double_or(0), c["tz"].str());
        REQUIRE(r.has_value());
        const bool ok = c["next"].is_null() ? !r->has_value() : (r->has_value() && **r == c["next"].double_or(-1));
        if (!ok && ++mismatches < 10)
            std::fprintf(stderr, "  next_run(%s, %.3f, %s): python %s, c++ %.1f\n", c["text"].str().c_str(), c["after"].double_or(0),
                         c["tz"].str().c_str(), c["next"].dump().c_str(), r->value_or(-1));
        if (const Json* g = c.find("min_gap")) {
            auto mg = min_gap(*s, c["tz"].str(), c["after"].double_or(0));
            REQUIRE(mg.has_value());
            if (g->is_string()) CHECK(std::isinf(*mg));
            else CHECK_EQ(*mg, g->double_or(-1));
        }
    }
    CHECK_EQ(mismatches, std::size_t{0});
}

TEST(interval_and_decide_match_python) {
    const Json fx = load_fixtures();
    for (const auto& c : fx["interval"].items()) {
        auto s = parse_schedule(c["text"].str());
        REQUIRE(s.has_value());
        CHECK_EQ(N(*s, c["after"].double_or(0), "UTC", c["anchor"].double_or(0)), c["next"].double_or(-2));
        CHECK_EQ(N(*s, c["after"].double_or(0)), c["next_free"].double_or(-2));
    }
    for (const auto& c : fx["decide"].items()) {
        if (zone_data_too_old(c["tz"].str())) continue;
        auto s = parse_schedule(c["text"].str());
        REQUIRE(s.has_value());
        std::optional<double> due;
        if (!c["due"].is_null()) due = c["due"].double_or(0);
        auto d = decide(due, c["created"].double_or(0), c["tz"].str(), *s, c["now"].double_or(0), 120.0);
        REQUIRE(d.has_value());
        CHECK_EQ(d->fire, c["fire"].bool_or(false));
        CHECK_EQ(d->missed, static_cast<int>(c["missed"].int_or(-1)));
        if (c["next"].is_null()) CHECK(!d->next_run.has_value());
        else CHECK_EQ(d->next_run.value_or(-1), c["next"].double_or(-2));
    }
}

// ------------------------------------------------------------------------------------------------ hostile input
TEST(schedule_parser_hostile_inputs) {
    const std::string samples[] = {"every 15m", "daily 09:30", "weekdays at 08:00, 18:30", "mon,wed,fri 18:00",
                                   "*/15 * * * *", "30 6 1 jan,jul *", "0 9 * * 1-5", "1-59/7 0-23/5 */3 feb-nov/2 mon-sat/2"};
    for (const auto& s : samples) {
        for (std::size_t i = 0; i <= s.size(); ++i) (void)parse_schedule(s.substr(0, i));   // every truncation
    }
    (void)parse_schedule(std::string(100'000, '7'));
    (void)parse_schedule(std::string(199, '*'));
    (void)parse_schedule("every 99999999999999999999999999999999999999999999999999999999999999999999999999d");
    (void)parse_schedule("*/18446744073709551617 * * * *");
    (void)parse_schedule("99999999999999999999999 * * * *");
    (void)parse_schedule(std::string("daily \0 09:00", 13));
    (void)parse_schedule("\xff\xfe daily 09:00");
    (void)parse_schedule("daily \xc3");
    (void)parse_schedule("daily " + std::string(190, ','));
    CHECK_EQ(parse_schedule("99999999999999999999999 * * * *").error().message, std::string("99999999999999999999999 is out of range 0-59."));
    CHECK_EQ(parse_schedule("0007 * * * *")->minute.front(), 7);
    CHECK_EQ(parse_schedule("\xe2\x80\x83WEE\xe2\x84\xaa" "DAYS\xc2\xa0" "07:30")->days.size(), std::size_t{5});   // em space, KELVIN SIGN, NBSP
    CHECK_EQ(parse_schedule("mon,,fri 10:00").error().message, std::string("Unknown day ''. Use mon, tue, wed, thu, fri, sat, sun."));
    CHECK_EQ(parse_schedule("daily 9:7").error().message, std::string("Use a 24-hour time like 09:30 (got '9:7')."));
    CHECK_EQ(parse_schedule("1-2-3 * * * *").error().message, std::string("'2-3' is not a number."));
}

TEST(schedule_parser_mutation_loop) {
    std::mt19937_64 rng(0x5EED17);
    const std::string samples[] = {"every 15m", "daily 09:30", "weekdays at 08:00, 18:30", "mon,wed,fri 18:00",
                                   "*/15 * * * *", "30 6 1 jan,jul *", "0 9 * * 1-5", "every day 7:00", "0 0 29 2 *"};
    const std::string alphabet = "0123456789*/-,: aeimnoprstuvwxyzADFJMS\t\n\xc2\xa0\xff";
    std::size_t parsed = 0;
    for (int it = 0; it < 20000; ++it) {
        std::string s = samples[rng() % std::size(samples)];
        const int edits = 1 + static_cast<int>(rng() % 4);
        for (int e = 0; e < edits; ++e) {
            const auto op = rng() % 3;
            const std::size_t pos = s.empty() ? 0 : rng() % (s.size() + 1);
            const char ch = alphabet[rng() % alphabet.size()];
            if (op == 0 && !s.empty() && pos < s.size()) s[pos] = ch;
            else if (op == 1) s.insert(s.begin() + static_cast<std::ptrdiff_t>(std::min(pos, s.size())), ch);
            else if (!s.empty() && pos < s.size()) s.erase(pos, 1);
        }
        auto r = parse_schedule(s);
        if (r) {
            ++parsed;
            (void)describe(*r);
            auto n = next_run(*r, 1.8e9 + static_cast<double>(rng() % 100'000'000), "Europe/Berlin");
            CHECK(n.has_value());
        }
    }
    CHECK(parsed > 100);
}

TEST(tzif_reader_hostile_and_mutation) {
#if ASTRALA_WINDOWS
    std::ifstream in(std::filesystem::path(ASTRALA_BUILD_DIR) / "resources/zoneinfo/America/New_York", std::ios::binary);
#else
    std::ifstream in("/usr/share/zoneinfo/America/New_York", std::ios::binary);
#endif
    std::stringstream ss;
    ss << in.rdbuf();
    const std::string good = ss.str();
    REQUIRE(Zone::from_tzif(good).has_value());
    for (std::size_t i = 0; i < good.size(); ++i) (void)Zone::from_tzif(std::string_view(good).substr(0, i));   // every truncation
    CHECK(!Zone::from_tzif(std::string(kMaxTzifBytes + 1, 'T')).has_value());
    std::string huge = good;
    huge[32] = '\x7f';   // v1 timecnt high byte: an enormous count
    CHECK(!Zone::from_tzif(huge).has_value());
    std::mt19937_64 rng(0x7217);
    for (int it = 0; it < 4000; ++it) {
        std::string m = good;
        for (int e = 0; e < 1 + static_cast<int>(rng() % 8); ++e) m[rng() % m.size()] = static_cast<char>(rng() & 0xff);
        auto z = Zone::from_tzif(m);
        if (z) {
            (void)z->offset_at_utc(static_cast<std::int64_t>(rng() % 4'000'000'000));
            (void)z->offset_for_local_fold0(static_cast<std::int64_t>(rng() % 4'000'000'000));
        }
    }
}

TEST(posix_tz_hostile) {
    CHECK(parse_posix_tz("EST5EDT,M3.2.0,M11.1.0").has_value());
    CHECK(parse_posix_tz("<+03>-3").has_value());
    CHECK(parse_posix_tz("IST-1GMT0,M10.5.0,M3.5.0/1").has_value());
    CHECK(parse_posix_tz("<-03>3<-02>,M3.5.0/-2,M10.5.0/-1").has_value());
    for (std::string_view bad : {"", "EST", "5EST", "EST25", "EST5EDT", "EST5EDT,M13.1.0,M11.1.0", "EST5EDT,M3.2.0",
                                 "EST5EDT,J0,J10", "EST5EDT,366,1", "EST5EDT,M3.2.0/168,M11.1.0", "<>5", "EST5,M3.2.0,M11.1.0",
                                 "EST5:0", "EST5EDT4:1,M3.2.0,M11.1.0"}) {
        CHECK(!parse_posix_tz(bad).has_value());
    }
    std::mt19937_64 rng(42);
    const std::string base = "<-03>3<-02>,M3.5.0/-2,M10.5.0/-1";
    for (int it = 0; it < 4000; ++it) {
        std::string m = base;
        m[rng() % m.size()] = "0123456789<>+-:,./MJESTD"[rng() % 24];
        (void)parse_posix_tz(m);
    }
}
