// Time zones as Python's zoneinfo sees them (TZif files under the system zone folders, plus the POSIX TZ footer
// for times after the last transition). Used by the schedule language (runs.next_run). Thread-safe.
// Python matched: zoneinfo/_zoneinfo.py (ZoneInfo._load_file, _ts_to_local, _find_trans, fromutc, _TZStr,
// _parse_tz_str, _DayOffset, _CalendarOffset), zoneinfo/_common.py (load_data), zoneinfo/_tzpath.py (key checks).
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/result.hpp"

namespace astrala::feat_runs {

inline constexpr std::size_t kMaxTzifBytes = 1 << 20;        // larger zone files are refused
inline constexpr std::size_t kMaxTzTransitions = 100'000;    // per file (the system files have < 2'000)
inline constexpr std::size_t kMaxTzTypes = 256;              // TZif allows at most 256 local time types
inline constexpr std::size_t kMaxTzNameBytes = 255;          // longer zone keys are refused
inline constexpr std::size_t kZoneCacheEntries = 64;

// One local time type (utcoff in seconds, east positive).
struct TzType {
    std::int64_t utcoff = 0;
    bool isdst = false;
};

// A POSIX TZ rule date: Mm.w.d (calendar), Jn (julian, 1..365, no Feb 29) or n (0..365).
struct TzRuleDate {
    enum class Kind : std::uint8_t { calendar, julian, day } kind = Kind::calendar;
    int m = 0, w = 0, d = 0;                   // calendar
    int day = 0;                               // julian / day
    std::int64_t seconds = 7200;               // transition time of day (may be negative or > 24 h)
};

// The footer rule (_TZStr), or a fixed type (_ttinfo) when it has no DST part.
struct TzRule {
    std::int64_t std_off = 0;
    std::optional<std::int64_t> dst_off;       // nullopt: fixed offset std_off
    TzRuleDate start, end;
};

class Zone {
public:
    // Parses TZif bytes (version 1, 2, 3 or 4) exactly as zoneinfo does: never crashes on hostile bytes.
    [[nodiscard]] static Result<Zone> from_tzif(std::string_view bytes);
    // UTC offset (seconds) at a UTC instant (ZoneInfo.fromutc).
    [[nodiscard]] std::int64_t offset_at_utc(std::int64_t utc_seconds) const noexcept;
    // UTC offset of a local wall-clock time with fold=0 (ZoneInfo.utcoffset via _find_trans): a time skipped by a
    // spring-forward gets the offset before the transition, a repeated time the first (earlier) offset.
    [[nodiscard]] std::int64_t offset_for_local_fold0(std::int64_t local_seconds) const noexcept;

private:
    std::vector<std::int64_t> trans_utc_;
    std::vector<std::int64_t> trans_local0_;   // _trans_local[0]
    std::vector<TzType> ttinfos_;              // type in force from each transition
    std::optional<TzType> before_;             // _tti_before
    bool after_is_rule_ = false;
    TzRule after_rule_;
    TzType after_fixed_;
    [[nodiscard]] std::int64_t rule_offset_local(std::int64_t local_seconds) const noexcept;
    [[nodiscard]] std::int64_t rule_offset_utc(std::int64_t utc_seconds) const noexcept;
};

// Parses a POSIX TZ string as zoneinfo's _parse_tz_str (exposed for the hostile-input tests).
[[nodiscard]] Result<TzRule> parse_posix_tz(std::string_view text);

// zoneinfo key rules (_validate_tzfile_path): non-empty relative path whose components are not "", "." or "..".
[[nodiscard]] bool valid_zone_key(std::string_view key) noexcept;

// ZoneInfo(name): the zone loaded from the first system zone folder that has the file ("invalid" otherwise).
// Folders default to Python's TZPATH; tests may pass their own.
[[nodiscard]] Result<std::shared_ptr<const Zone>> load_zone(std::string_view name);
[[nodiscard]] Result<std::shared_ptr<const Zone>> load_zone_from(std::string_view name, const std::vector<std::string>& folders);

// Calendar helpers (proleptic Gregorian, days since 1970-01-01).
[[nodiscard]] std::int64_t days_from_civil(std::int64_t y, unsigned m, unsigned d) noexcept;
struct Civil {
    std::int64_t y;
    unsigned m, d;
};
[[nodiscard]] Civil civil_from_days(std::int64_t z) noexcept;
[[nodiscard]] int weekday_mon0(std::int64_t days) noexcept;   // 0 = Monday
[[nodiscard]] bool is_leap(std::int64_t y) noexcept;
[[nodiscard]] std::int64_t floor_div(std::int64_t a, std::int64_t b) noexcept;

}   // namespace astrala::feat_runs
