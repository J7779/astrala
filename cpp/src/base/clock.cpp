// Time. Python references: time.time(), datetime.isoformat(timespec=...) / fromisoformat (astrala/*: API timestamps
// are datetime.now(timezone.utc).isoformat().replace("+00:00", "Z") and datetime.fromtimestamp(ts, timezone.utc)
// .isoformat()), email.utils.formatdate(usegmt=True) / parsedate for HTTP-dates.
#include "astrala/base/clock.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <ctime>
#include <format>

#include "astrala/base/text.hpp"

namespace astrala::clock {

namespace {

// Invariant: g_test_active is true exactly while one TestClock lives; g_test_wall / g_test_mono are then its times.
std::atomic<bool> g_test_active{false};
std::atomic<std::int64_t> g_test_wall{0};
std::atomic<std::int64_t> g_test_mono{0};

// Python datetime's range: 0001-01-01T00:00:00 .. 9999-12-31T23:59:59.999999 (UTC).
constexpr std::int64_t kMinMicros = -62135596800LL * 1'000'000;
constexpr std::int64_t kMaxMicros = 253402300799LL * 1'000'000 + 999'999;

constexpr std::array<std::string_view, 7> kDays = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
constexpr std::array<std::string_view, 7> kLongDays = {"Sunday", "Monday", "Tuesday", "Wednesday",
                                                       "Thursday", "Friday", "Saturday"};
constexpr std::array<std::string_view, 12> kMonths = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                                      "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};

std::int64_t floor_div(std::int64_t a, std::int64_t b) noexcept {
    std::int64_t q = a / b;
    if ((a % b != 0) && ((a < 0) != (b < 0))) --q;
    return q;
}

std::string fraction(int micro, Timespec ts) {
    switch (ts) {
        case Timespec::auto_: return micro == 0 ? std::string() : std::format(".{:06}", micro);
        case Timespec::seconds: return {};
        case Timespec::milliseconds: return std::format(".{:03}", micro / 1000);
        case Timespec::microseconds: return std::format(".{:06}", micro);
    }
    return {};
}

std::string format_civil(const Civil& c, Timespec ts) {
    return std::format("{:04}-{:02}-{:02}T{:02}:{:02}:{:02}{}", c.year, c.month, c.day, c.hour, c.minute, c.second,
                       fraction(c.microsecond, ts));
}

// Fixed-width decimal field; -1 if not all digits.
int digits(std::string_view s, std::size_t pos, std::size_t n) noexcept {
    if (pos + n > s.size()) return -1;
    int v = 0;
    for (std::size_t i = pos; i < pos + n; ++i) {
        if (s[i] < '0' || s[i] > '9') return -1;
        v = v * 10 + (s[i] - '0');
    }
    return v;
}

int month_index(std::string_view m) noexcept {
    for (std::size_t i = 0; i < kMonths.size(); ++i) {
        if (kMonths[i] == m) return static_cast<int>(i) + 1;
    }
    return 0;
}

template <std::size_t N>
bool one_of(const std::array<std::string_view, N>& list, std::string_view s) noexcept {
    return std::find(list.begin(), list.end(), s) != list.end();
}

}   // namespace

// ------------------------------------------------------------------------------------------------ now

std::int64_t now_micros() noexcept {
    if (g_test_active.load(std::memory_order_acquire)) return g_test_wall.load(std::memory_order_acquire);
    const auto t = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::microseconds>(t).count();
}

std::int64_t now_millis() noexcept { return floor_div(now_micros(), 1000); }
std::int64_t now_seconds() noexcept { return floor_div(now_micros(), 1'000'000); }
double now_unix() noexcept { return static_cast<double>(now_micros()) / 1e6; }

std::chrono::steady_clock::time_point monotonic() noexcept {
    if (g_test_active.load(std::memory_order_acquire)) {
        return std::chrono::steady_clock::time_point(
            std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                std::chrono::microseconds(g_test_mono.load(std::memory_order_acquire))));
    }
    return std::chrono::steady_clock::now();
}

TestClock::TestClock(std::int64_t start_micros) noexcept {
    g_test_wall.store(start_micros, std::memory_order_release);
    g_test_mono.store(std::chrono::duration_cast<std::chrono::microseconds>(
                          std::chrono::steady_clock::now().time_since_epoch()).count(),
                      std::memory_order_release);
    if (g_test_active.exchange(true, std::memory_order_acq_rel)) std::abort();   // two test clocks at once
}

TestClock::~TestClock() { g_test_active.store(false, std::memory_order_release); }

void TestClock::advance(std::chrono::microseconds d) noexcept {
    if (d.count() <= 0) return;
    g_test_wall.fetch_add(d.count(), std::memory_order_acq_rel);
    g_test_mono.fetch_add(d.count(), std::memory_order_acq_rel);
}

void TestClock::set_wall(std::int64_t unix_micros) noexcept { g_test_wall.store(unix_micros, std::memory_order_release); }

// ------------------------------------------------------------------------------------------------ civil time

Civil to_utc(std::int64_t unix_micros) noexcept {
    using namespace std::chrono;
    const std::int64_t us = std::clamp(unix_micros, kMinMicros, kMaxMicros);
    const std::int64_t day_count = floor_div(us, 86'400'000'000LL);
    const std::int64_t rem = us - day_count * 86'400'000'000LL;
    const year_month_day ymd{sys_days{days{day_count}}};
    Civil c;
    c.year = static_cast<int>(ymd.year());
    c.month = static_cast<int>(static_cast<unsigned>(ymd.month()));
    c.day = static_cast<int>(static_cast<unsigned>(ymd.day()));
    const std::int64_t secs = rem / 1'000'000;
    c.hour = static_cast<int>(secs / 3600);
    c.minute = static_cast<int>(secs / 60 % 60);
    c.second = static_cast<int>(secs % 60);
    c.microsecond = static_cast<int>(rem % 1'000'000);
    return c;
}

Civil to_local(std::int64_t unix_micros) noexcept {
    const std::int64_t us = std::clamp(unix_micros, kMinMicros + std::int64_t{86'400'000'000}, kMaxMicros - std::int64_t{86'400'000'000});
    const auto secs = static_cast<std::time_t>(floor_div(us, 1'000'000));
    std::tm tm{};
#if ASTRALA_WINDOWS
    // localtime_s (the UCRT form of localtime_r) refuses times before 1970 and after 3000: those fall back to UTC.
    if (localtime_s(&tm, &secs) != 0) return to_utc(us);
#else
    if (localtime_r(&secs, &tm) == nullptr) return to_utc(us);
#endif
    Civil c;
    c.year = tm.tm_year + 1900;
    c.month = tm.tm_mon + 1;
    c.day = tm.tm_mday;
    c.hour = tm.tm_hour;
    c.minute = tm.tm_min;
    c.second = std::min(tm.tm_sec, 59);
    c.microsecond = static_cast<int>(us - floor_div(us, 1'000'000) * 1'000'000);
#if ASTRALA_WINDOWS
    {
        // No tm_gmtoff in the UCRT: the offset is the local wall time read as UTC minus the instant.
        using namespace std::chrono;
        const year_month_day ymd{year{c.year}, month{static_cast<unsigned>(c.month)}, day{static_cast<unsigned>(c.day)}};
        const std::int64_t wall = std::int64_t{sys_days(ymd).time_since_epoch().count()} * 86'400 +
                                  std::int64_t{tm.tm_hour} * 3600 + std::int64_t{tm.tm_min} * 60 + std::int64_t{tm.tm_sec};
        c.utc_offset_seconds = static_cast<int>(wall - static_cast<std::int64_t>(secs));
    }
#else
    c.utc_offset_seconds = static_cast<int>(tm.tm_gmtoff);
#endif
    return c;
}

Result<std::int64_t> from_civil(const Civil& c) {
    using namespace std::chrono;
    if (c.year < 1 || c.year > 9999) return fail("invalid", "year out of range", 400);
    if (c.month < 1 || c.month > 12) return fail("invalid", "month out of range", 400);
    const year_month_day ymd{year{c.year}, month{static_cast<unsigned>(c.month)}, day{static_cast<unsigned>(std::max(c.day, 0))}};
    if (c.day < 1 || !ymd.ok()) return fail("invalid", "day out of range", 400);
    if (c.hour < 0 || c.hour > 23 || c.minute < 0 || c.minute > 59 || c.second < 0 || c.second > 59 ||
        c.microsecond < 0 || c.microsecond > 999'999) {
        return fail("invalid", "time of day out of range", 400);
    }
    if (c.utc_offset_seconds <= -86400 || c.utc_offset_seconds >= 86400) return fail("invalid", "UTC offset out of range", 400);
    const std::int64_t day_count = sys_days{ymd}.time_since_epoch().count();
    const std::int64_t secs = day_count * 86400 + c.hour * 3600 + c.minute * 60 + c.second - c.utc_offset_seconds;
    return secs * 1'000'000 + c.microsecond;
}

// ------------------------------------------------------------------------------------------------ ISO 8601

std::string format_iso_utc(std::int64_t unix_micros, Timespec ts, std::string_view utc_suffix) {
    return format_civil(to_utc(unix_micros), ts) + std::string(utc_suffix);
}

std::string format_iso_local(std::int64_t unix_micros, Timespec ts) { return format_civil(to_local(unix_micros), ts); }

std::string format_date_utc(std::int64_t unix_micros) {
    const Civil c = to_utc(unix_micros);
    return std::format("{:04}-{:02}-{:02}", c.year, c.month, c.day);
}

std::string format_date_local(std::int64_t unix_micros) {
    const Civil c = to_local(unix_micros);
    return std::format("{:04}-{:02}-{:02}", c.year, c.month, c.day);
}

Result<ParsedTime> parse_iso(std::string_view s) {
    const auto bad = [] { return fail("invalid", "not an ISO 8601 date/time", 400); };
    if (s.size() > 64) return bad();
    Civil c;
    c.year = digits(s, 0, 4);
    c.month = digits(s, 5, 2);
    c.day = digits(s, 8, 2);
    if (c.year < 0 || c.month < 0 || c.day < 0 || s.size() < 10 || s[4] != '-' || s[7] != '-') return bad();
    ParsedTime out;
    std::size_t pos = 10;
    if (pos < s.size()) {
        if (s[pos] != 'T' && s[pos] != 't' && s[pos] != ' ') return bad();
        ++pos;
        c.hour = digits(s, pos, 2);
        if (c.hour < 0) return bad();
        pos += 2;
        if (pos < s.size() && s[pos] == ':') {
            c.minute = digits(s, pos + 1, 2);
            if (c.minute < 0) return bad();
            pos += 3;
        }
        if (pos < s.size() && s[pos] == ':') {
            c.second = digits(s, pos + 1, 2);
            if (c.second < 0) return bad();
            pos += 3;
            if (pos < s.size() && (s[pos] == '.' || s[pos] == ',')) {
                ++pos;
                std::size_t n = 0;
                int micro = 0;
                while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') {
                    if (n < 6) micro = micro * 10 + (s[pos] - '0');
                    ++n;
                    ++pos;
                }
                if (n == 0 || n > 9) return bad();
                for (std::size_t k = n; k < 6; ++k) micro *= 10;
                c.microsecond = micro;
            }
        }
        if (pos < s.size()) {
            const char z = s[pos];
            if (z == 'Z' || z == 'z') {
                ++pos;
                out.has_offset = true;
            } else if (z == '+' || z == '-') {
                const int oh = digits(s, pos + 1, 2);
                if (oh < 0 || pos + 3 >= s.size() || s[pos + 3] != ':') return bad();
                const int om = digits(s, pos + 4, 2);
                if (om < 0 || om > 59) return bad();
                pos += 6;
                int os = 0;
                if (pos < s.size() && s[pos] == ':') {
                    os = digits(s, pos + 1, 2);
                    if (os < 0 || os > 59) return bad();
                    pos += 3;
                }
                const int off = oh * 3600 + om * 60 + os;
                if (off >= 86400) return bad();
                out.has_offset = true;
                out.utc_offset_seconds = z == '-' ? -off : off;
                c.utc_offset_seconds = out.utc_offset_seconds;
            }
        }
        if (pos != s.size()) return bad();
    }
    // Python accepts 24:00[:00[.000000]] as midnight of the next day.
    const bool end_of_day = c.hour == 24 && c.minute == 0 && c.second == 0 && c.microsecond == 0;
    if (end_of_day) c.hour = 0;
    auto us = from_civil(c);
    if (!us) return std::unexpected(us.error());
    out.unix_micros = *us + (end_of_day ? 86'400'000'000LL : 0);
    if (end_of_day && out.unix_micros - out.utc_offset_seconds * 1'000'000LL > kMaxMicros) return bad();
    return out;
}

// ------------------------------------------------------------------------------------------------ HTTP-date

std::string format_http_date(std::int64_t unix_seconds) {
    const std::int64_t us = std::clamp(unix_seconds, kMinMicros / 1'000'000, kMaxMicros / 1'000'000) * 1'000'000;
    const Civil c = to_utc(us);
    const std::int64_t day_count = floor_div(us, 86'400'000'000LL);
    const auto wd = static_cast<std::size_t>(((day_count % 7) + 7 + 4) % 7);   // 1970-01-01 was a Thursday
    return std::format("{}, {:02} {} {:04} {:02}:{:02}:{:02} GMT", kDays[wd], c.day,
                       kMonths[static_cast<std::size_t>(c.month - 1)], c.year, c.hour, c.minute, c.second);
}

Result<std::int64_t> parse_http_date(std::string_view s) {
    const auto bad = [] { return fail("invalid", "not an HTTP-date", 400); };
    if (s.size() > 64) return bad();
    Civil c;
    const auto hms = [&](std::size_t pos) {
        c.hour = digits(s, pos, 2);
        c.minute = digits(s, pos + 3, 2);
        c.second = digits(s, pos + 6, 2);
        return c.hour >= 0 && c.minute >= 0 && c.second >= 0 && s[pos + 2] == ':' && s[pos + 5] == ':';
    };
    if (s.size() == 29 && s[3] == ',') {
        // IMF-fixdate: "Sun, 06 Nov 1994 08:49:37 GMT"
        if (!one_of(kDays, s.substr(0, 3)) || s[4] != ' ' || s[7] != ' ' || s[11] != ' ' || s[16] != ' ' ||
            s.substr(25) != " GMT") {
            return bad();
        }
        c.day = digits(s, 5, 2);
        c.month = month_index(s.substr(8, 3));
        c.year = digits(s, 12, 4);
        if (!hms(17)) return bad();
    } else if (s.size() == 24 && s[3] == ' ') {
        // asctime: "Sun Nov  6 08:49:37 1994"
        if (!one_of(kDays, s.substr(0, 3)) || s[7] != ' ' || s[10] != ' ' || s[19] != ' ') return bad();
        c.month = month_index(s.substr(4, 3));
        c.day = s[8] == ' ' ? digits(s, 9, 1) : digits(s, 8, 2);
        c.year = digits(s, 20, 4);
        if (!hms(11)) return bad();
    } else {
        // RFC 850: "Sunday, 06-Nov-94 08:49:37 GMT"
        const std::size_t comma = s.find(',');
        if (comma == std::string_view::npos || !one_of(kLongDays, s.substr(0, comma))) return bad();
        const std::string_view r = s.substr(comma);
        if (r.size() != 24 || r[1] != ' ' || r[4] != '-' || r[8] != '-' || r[11] != ' ' || r.substr(20) != " GMT") {
            return bad();
        }
        c.day = digits(r, 2, 2);
        c.month = month_index(r.substr(5, 3));
        const int yy = digits(r, 9, 2);
        if (yy < 0) return bad();
        c.year = yy < 70 ? 2000 + yy : 1900 + yy;
        c.hour = digits(r, 12, 2);
        c.minute = digits(r, 15, 2);
        c.second = digits(r, 18, 2);
        if (c.hour < 0 || c.minute < 0 || c.second < 0 || r[14] != ':' || r[17] != ':') return bad();
    }
    if (c.day < 0 || c.month == 0 || c.year < 0) return bad();
    auto us = from_civil(c);
    if (!us) return bad();
    return *us / 1'000'000;
}

}   // namespace astrala::clock
