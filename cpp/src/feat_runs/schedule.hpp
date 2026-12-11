// The schedule language of background runs ("every 30m", "daily 09:00", "weekdays 08:30", "mon,fri 18:00",
// cron-lite "m h dom mon dow") and the next-fire computation in a time zone, daylight-saving transitions included.
// Python matched: astrala/runs.py (parse_schedule, _cron_field, _cron_num, _hhmm, _localize, next_run, min_gap,
// describe, decide, local_tz_name, zone).
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/base/result.hpp"

namespace astrala::feat_runs {

inline constexpr std::size_t kMaxScheduleChars = 200;      // runs.parse_schedule: len(text) > 200 is refused
inline constexpr std::size_t kMaxIntervalDigits = 13;      // C++ only: "every N" with more digits is refused
inline constexpr int kNextRunDays = 370;                   // days searched by next_run (range(0, 370))
inline constexpr int kMinGapSamples = 50;
inline constexpr std::size_t kMaxWallTimes = 24;

struct Schedule {
    enum class Kind : std::uint8_t { interval, wall, cron } kind = Kind::interval;
    std::int64_t seconds = 0;                               // interval
    std::vector<int> days;                                  // wall: 0 = Monday
    std::vector<std::pair<int, int>> times;                 // wall: sorted (hour, minute)
    std::vector<int> minute, hour, dom, month, dow;         // cron (dow: 0 = Sunday)
    bool dom_any = false, dow_any = false;
};

// parse_schedule: the parsed schedule, or an Error with code "invalid" and Python's exact message.
[[nodiscard]] Result<Schedule> parse_schedule(std::string_view text);

// runs.zone(name) check: "Unknown time zone: <name>" when zoneinfo would refuse the name.
[[nodiscard]] Status check_zone(std::string_view name);

// next_run: the first run time strictly after `after` (UTC seconds); nullopt when none in the next 370 days.
// Errors: unknown zone, or `after` outside the years datetime can hold.
[[nodiscard]] Result<std::optional<double>> next_run(const Schedule& s, double after, std::string_view tz,
                                                     std::optional<double> anchor = std::nullopt);

// min_gap: smallest distance between consecutive runs over the next 50 occurrences (infinity when fewer than two).
[[nodiscard]] Result<double> min_gap(const Schedule& s, std::string_view tz, double now);

// describe: "Every 15 minutes", "Weekdays at 08:00", "Daily at 07:00, 19:00", "Mon, Fri at 18:00", "Cron".
[[nodiscard]] std::string describe(const Schedule& s);

struct TickDecision {
    bool fire = false;
    int missed = 0;
    std::optional<double> next_run;
};
// decide: fire once when due within `grace`, otherwise count one missed run and move to the next time after now.
[[nodiscard]] Result<TickDecision> decide(std::optional<double> due, double created, std::string_view tz,
                                          const Schedule& s, double now, double grace);

// local_tz_name: $TZ when it names a zone, else the zone /etc/localtime points into, else "UTC".
[[nodiscard]] std::string local_tz_name();

}   // namespace astrala::feat_runs
