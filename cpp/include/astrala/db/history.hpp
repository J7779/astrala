// Retention and clearing of conversation history: DB.purge() and DB.clear() of astrala/db.py, on the core tables
// (sessions, replies, tool_events, approvals, downloads, checkpoints). The uploads-folder sweep of DB.purge is a file
// operation and stays with the caller: it gets the cutoff (files with mtime < cutoff are removed) from PurgeResult.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "astrala/base/result.hpp"

namespace astrala::db {

class Database;

inline constexpr double kRetentionDays = 28;             // RETENTION_DAYS
inline constexpr std::size_t kPurgeIdChunk = 500;         // checkpoints deleted per IN (...) list

// Table -> rows deleted, in the key order Python's dict has.
using Counts = std::vector<std::pair<std::string, std::int64_t>>;

struct PurgeOptions {
    std::optional<double> days;                                // nullopt = kRetentionDays; <= 0 = keep forever
    std::optional<double> now;                                 // nullopt or 0 = unix_now() (Python: `now or time.time()`)
    std::vector<std::pair<std::string, double>> agent_days;    // per-agent windows {agent id: days, 0 = forever}
};
struct PurgeResult {
    Counts counts;                   // sessions, replies, tool_events, approvals, downloads, checkpoints
    std::optional<double> cutoff;    // global cutoff for the uploads sweep; nullopt when keeping forever
};

// Removes history older than the window, never sessions with keep=1 (their metric rows may go). Runs in one
// transaction. Same rows as DB.purge().
[[nodiscard]] Result<PurgeResult> purge(Database& db, const PurgeOptions& options = {});

// Deletes sessions and metrics for one agent, one account, both, or everything (both nullopt), as DB.clear().
// Without `user`, finishes with PRAGMA wal_checkpoint(TRUNCATE) as Python does.
[[nodiscard]] Result<Counts> clear(Database& db, const std::optional<std::string>& agent,
                                   const std::optional<std::string>& user = std::nullopt);

}   // namespace astrala::db
