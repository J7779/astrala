// The web layer of dataops (astrala/features/dataops.py): routes, the backup job, the daily schedule.
#pragma once

#include "astrala/app/feature.hpp"
#include "astrala/app/services.hpp"

namespace astrala::feat_dataops {

inline constexpr std::string_view kScheduleKey = "dataops.schedule";        // SCHEDULE_KEY
inline constexpr std::string_view kStateKey = "dataops.schedule_state";     // STATE_KEY
inline constexpr std::int64_t kMaxKeep = 60;                                // MAX_KEEP
inline constexpr std::size_t kMaxPasswordChars = 1024;
inline constexpr std::size_t kMinPasswordChars = 8;
inline constexpr std::int64_t kUsageKeepDays = 35;                          // usage.KEEP_DAYS
inline constexpr std::int64_t kUsageBucket = 3600;                          // usage.BUCKET

// Adds the 12 routes and provides the Redactor (Services::provide<Redactor>).
[[nodiscard]] Status install(app::Routes& routes, app::Services& svc);
// The daily hook: stale staging folders, the usage ledger, the scheduled backup and its rotation.
[[nodiscard]] Json maintenance(app::Services& svc);

}   // namespace astrala::feat_dataops
