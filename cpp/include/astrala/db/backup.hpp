// Consistent copies and checks of a database file (what astrala/dataops.py does with sqlite3's backup API,
// VACUUM and PRAGMA integrity_check).
#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include "astrala/base/result.hpp"

namespace astrala::db {

class Database;

inline constexpr int kBackupPagesPerStep = 256;          // pages copied per sqlite3_backup_step
inline constexpr int kBackupBusyRetries = 200;           // BUSY/LOCKED retries (10 ms apart) before "busy"
inline constexpr int kIntegrityMaxErrors = 100;          // PRAGMA integrity_check(N)

// Copies the live database (including what is still in the WAL) into a NEW file `dest` (mode 0600) with the
// online backup API, as dataops._snapshot_db does with `live.backup(out)`. Fails ("invalid") if dest exists.
[[nodiscard]] Status backup_to(Database& source, const std::filesystem::path& dest);
// Restores `source` into the open database `dest` page by page (dataops.apply: `con.backup(live)`); the open
// connection stays valid.
[[nodiscard]] Status restore_from(Database& dest, const std::filesystem::path& source);
// VACUUM INTO a NEW file (compact copy, mode 0600). Fails ("invalid") if dest exists.
[[nodiscard]] Status vacuum_into(Database& source, const std::filesystem::path& dest);
// PRAGMA integrity_check: {"ok"} when healthy, else the problems (at most kIntegrityMaxErrors).
[[nodiscard]] Result<std::vector<std::string>> integrity_check(Database& db);
// PRAGMA quick_check: same shape, faster, does not check index contents.
[[nodiscard]] Result<std::vector<std::string>> quick_check(Database& db);
// Opens a file read-only and runs integrity_check; any failure (not a database, unreadable, corrupt) is an Error,
// never a crash. "ok" means a healthy SQLite database.
[[nodiscard]] Status verify_file(const std::filesystem::path& path);

}   // namespace astrala::db
