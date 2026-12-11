// Time of the Astrala core: wall clock (UTC, unix epoch), monotonic clock, a settable test clock, RFC 3339 /
// ISO 8601 as Python's datetime.isoformat() writes it, and HTTP-dates (RFC 9110 section 5.6.7).
//
// All wall-clock times are microseconds since the unix epoch (std::int64_t), the resolution Python's datetime has.
#pragma once

#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>

#include "astrala/base/result.hpp"

namespace astrala::clock {

// ------------------------------------------------------------------------------------------------ now

// Wall clock, UTC, microseconds since 1970-01-01T00:00:00Z (the test clock's time while one is installed).
[[nodiscard]] std::int64_t now_micros() noexcept;
// now_micros() / 1000 (Python int(time.time() * 1000)).
[[nodiscard]] std::int64_t now_millis() noexcept;
// now_micros() / 1'000'000 (Python int(time.time())).
[[nodiscard]] std::int64_t now_seconds() noexcept;
// Python time.time(): seconds as a double.
[[nodiscard]] double now_unix() noexcept;
// Monotonic clock for timeouts and durations (advanced by the test clock while one is installed).
[[nodiscard]] std::chrono::steady_clock::time_point monotonic() noexcept;

// While an instance lives, now_*() and monotonic() return its time instead of the system's; advance() moves both
// forward. One test clock at a time (a second one while another lives aborts the test: programming error).
// Thread-safe: readers on other threads see set/advance atomically.
class TestClock {
public:
    explicit TestClock(std::int64_t start_micros = 1'700'000'000'000'000) noexcept;
    TestClock(const TestClock&) = delete;
    TestClock& operator=(const TestClock&) = delete;
    ~TestClock();
    // Moves wall and monotonic time forward by d (d must not be negative; negative values are ignored).
    void advance(std::chrono::microseconds d) noexcept;
    // Sets the wall clock (monotonic time is unaffected, as on a real system).
    void set_wall(std::int64_t unix_micros) noexcept;
};

// ------------------------------------------------------------------------------------------------ civil time

// A broken-down time. utc_offset_seconds is east of UTC (+3600 for UTC+1).
struct Civil {
    int year = 1970;
    int month = 1;          // 1..12
    int day = 1;            // 1..31
    int hour = 0;
    int minute = 0;
    int second = 0;
    int microsecond = 0;    // 0..999999
    int utc_offset_seconds = 0;
};

// The UTC calendar time of unix_micros.
[[nodiscard]] Civil to_utc(std::int64_t unix_micros) noexcept;
// The local calendar time (system time zone, localtime_r) of unix_micros, with its UTC offset.
[[nodiscard]] Civil to_local(std::int64_t unix_micros) noexcept;
// Unix microseconds of a calendar time (fields are validated: Error{"invalid"} for month 13, Feb 30, ...).
[[nodiscard]] Result<std::int64_t> from_civil(const Civil& c);

// ------------------------------------------------------------------------------------------------ ISO 8601 / RFC 3339

enum class Timespec {
    auto_,          // Python default: ".ffffff" only when the microseconds are not zero
    seconds,
    milliseconds,
    microseconds,
};

// Python datetime.fromtimestamp(t, timezone.utc).isoformat(timespec): "2026-01-02T03:04:05.120000+00:00".
// utc_suffix replaces "+00:00" ("Z" gives the .isoformat().replace("+00:00", "Z") form the API uses).
[[nodiscard]] std::string format_iso_utc(std::int64_t unix_micros, Timespec ts = Timespec::auto_,
                                         std::string_view utc_suffix = "+00:00");
// Python datetime.fromtimestamp(t).isoformat(timespec): naive local time, no offset ("2026-01-02T04:04:05").
[[nodiscard]] std::string format_iso_local(std::int64_t unix_micros, Timespec ts = Timespec::auto_);
// Python date.isoformat() of the UTC / local date: "2026-01-02".
[[nodiscard]] std::string format_date_utc(std::int64_t unix_micros);
[[nodiscard]] std::string format_date_local(std::int64_t unix_micros);

// A parsed ISO 8601 time. has_offset is false for a naive time (no Z / offset): unix_micros then treats the fields
// as UTC; use from_civil(to_local-style) semantics yourself if the naive value means local time.
struct ParsedTime {
    std::int64_t unix_micros = 0;
    bool has_offset = false;
    int utc_offset_seconds = 0;
};

// Python datetime.fromisoformat (extended format): "YYYY-MM-DD", optionally followed by 'T' or ' ' and
// "HH:MM[:SS[.f{1,9}]]" (fractions beyond microseconds truncated) and "Z" or "±HH:MM[:SS]". Error{"invalid"}.
[[nodiscard]] Result<ParsedTime> parse_iso(std::string_view text);

// ------------------------------------------------------------------------------------------------ HTTP-date

// IMF-fixdate: "Sun, 06 Nov 1994 08:49:37 GMT".
[[nodiscard]] std::string format_http_date(std::int64_t unix_seconds);
// Accepts IMF-fixdate, the obsolete RFC 850 form ("Sunday, 06-Nov-94 08:49:37 GMT", two-digit years 70-99 are
// 19xx, 00-69 are 20xx) and asctime ("Sun Nov  6 08:49:37 1994"). Unix seconds or Error{"invalid"}.
[[nodiscard]] Result<std::int64_t> parse_http_date(std::string_view text);

}   // namespace astrala::clock
