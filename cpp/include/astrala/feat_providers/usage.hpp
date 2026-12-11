// The usage ledger (WP-04): what each account has used, kept where the account cannot delete it. Ports
// astrala/usage.py: table usage_ledger(user_id, bucket, tokens, images), bucket = hour since the epoch; tokens added
// by the trigger usage_ledger_replies on every INSERT into replies; images by usage_add. Thread-safe (Database is).
#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

#include "astrala/base/result.hpp"

namespace astrala::db {
class Database;
}

namespace astrala::feat_providers {

inline constexpr double kUsageWindow = 86400.0;     // usage.WINDOW
inline constexpr std::int64_t kUsageBucket = 3600;  // usage.BUCKET
inline constexpr std::int64_t kUsageKeepDays = 35;  // usage.KEEP_DAYS

// usage.SCHEMA verbatim (table + trigger); also a schema step of the feature.
[[nodiscard]] std::string_view usage_schema_sql() noexcept;
// usage.ensure: creates table and trigger when the trigger is missing.
[[nodiscard]] Status usage_ensure(db::Database& db);
// usage.add: amounts below zero are ignored; nothing is written when both are 0.
[[nodiscard]] Status usage_add(db::Database& db, std::string_view user_id, std::int64_t tokens, std::int64_t images,
                               std::optional<double> ts = std::nullopt);
// usage.tokens_used: max(rows of replies in the window, the ledger's whole hours in the window).
[[nodiscard]] Result<std::int64_t> usage_tokens_used(db::Database& db, std::string_view user_id,
                                                     std::optional<double> now = std::nullopt, double window = kUsageWindow);
// usage.images_used: max(imagegen_images rows in the window (0 when the table is missing), the ledger).
[[nodiscard]] Result<std::int64_t> usage_images_used(db::Database& db, std::string_view user_id,
                                                     std::optional<double> now = std::nullopt, double window = kUsageWindow);
// usage.prune: drops hours older than KEEP_DAYS; returns the number of rows removed.
[[nodiscard]] Result<std::int64_t> usage_prune(db::Database& db, std::optional<double> now = std::nullopt);

}   // namespace astrala::feat_providers
