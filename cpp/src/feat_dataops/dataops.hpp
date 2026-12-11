// Backup, restore, per-user export and delete of an Astrala data folder (port of astrala/dataops.py). No web code
// here (routes.cpp is astrala/features/dataops.py), so every step runs on a scratch folder. Errors that Python raises
// as BackupError have code "backup", status 400 and Python's message text.
#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::db {
class Database;
}
namespace astrala::app {
class Audit;
}

namespace astrala::feat_dataops {

namespace stdfs = std::filesystem;

inline constexpr std::string_view kFormat = "astrala-backup";            // FORMAT
inline constexpr std::int64_t kFormatVersion = 1;                         // FORMAT_VERSION
inline constexpr std::size_t kChunk = 1024 * 1024;                        // CHUNK
inline constexpr std::string_view kEncMagic = "ASTRALA-ENC1\n";          // ENC_MAGIC
inline constexpr std::size_t kMaxNoteChars = 200;                         // note[:200]
inline constexpr std::size_t kMaxNameChars = 1024;                        // member name length (code points)
inline constexpr std::int64_t kExportCap = 200'000;                       // EXPORT_CAP rows per table
inline constexpr std::size_t kMaxConfigBytes = 64ULL * 1024 * 1024;      // config.json read for a backup / restore
inline constexpr std::size_t kMaxKvBytes = 64ULL * 1024 * 1024;          // one kv value parsed
inline constexpr double kWorkDirAge = 3600;                               // .work-* removed after an hour
inline constexpr std::string_view kLockKey = "appx.lock";                 // LOCK_KEY
inline constexpr std::string_view kHooksKey = "ws_hooks";                 // HOOKS_KEY
inline constexpr std::string_view kStdioKey = "mcpx.stdio";               // STDIO_KEY

// dataops.Limits (zip-bomb and size caps of a restore).
struct Limits {
    std::uint64_t max_members = 200'000;
    std::uint64_t max_member_bytes = 32ULL * 1024 * 1024 * 1024;
    std::uint64_t max_total_bytes = 128ULL * 1024 * 1024 * 1024;
    double max_ratio = 200.0;
    std::uint64_t ratio_floor = 1024 * 1024;
    std::uint64_t max_manifest_bytes = 64ULL * 1024 * 1024;
};

// dataops.Options.
struct Options {
    bool knowledge = true, uploads = true, images = true, lora = true;
    bool include_secrets = false;
    std::string password;
    std::string kind = "manual";             // manual | scheduled | safety
    std::string note;
    bool confirm_plaintext_secrets = false;
    // {"knowledge": .., "uploads": .., "images": .., "lora": ..}
    [[nodiscard]] Json parts() const;
};

// dataops.Progress: totals in bytes and a stage text; cb is called on every step.
struct Progress {
    std::uint64_t total = 0, done = 0;
    std::string stage;
    std::function<void(const Progress&)> cb;
    void step(std::uint64_t n, std::string_view new_stage = {});
};

// Who and what a backup is made by / for.
struct Env {
    stdfs::path data;                      // the data folder
    std::int64_t schema_version = 3;       // len(db.MIGRATIONS)
    std::string app_version = "3.0.0";     // astrala.__version__
};

// BackupError(message) as an Error.
[[nodiscard]] Error backup_error(std::string message);

// ---- create / list / delete / rotate
[[nodiscard]] Result<stdfs::path> backups_dir(const stdfs::path& data);
// create_backup: one archive in <data>/backups; returns its listing entry. `name` overrides the generated base name.
[[nodiscard]] Result<Json> create_backup(const Options& opts, const Env& env, Progress* progress = nullptr,
                                         std::optional<std::string> name = std::nullopt);
[[nodiscard]] Result<Json> list_backups(const stdfs::path& data);
// backup_path: the file of a listed backup name; "Unknown backup." for anything else.
[[nodiscard]] Result<stdfs::path> backup_path(std::string_view name, const stdfs::path& data);
[[nodiscard]] Status delete_backup(std::string_view name, const stdfs::path& data);
[[nodiscard]] Result<std::vector<std::string>> rotate(std::string_view kind, std::int64_t keep, const stdfs::path& data);

// ---- validate / stage
// _check_member_name: Python's refusals ("Refused: ...").
[[nodiscard]] Status check_member_name(std::string_view name);
// validate_zip: the whole archive checked without extracting; returns its manifest.
[[nodiscard]] Result<Json> validate_zip(const stdfs::path& path, const Env& env, const Limits& limits = {});
// extract: every listed member into the EMPTY folder dest, SHA-256 and size verified while writing.
[[nodiscard]] Status extract(const stdfs::path& path, const stdfs::path& dest, const Json& manifest, const Limits& limits = {});

struct Staged {
    std::string token;
    stdfs::path dir;
    Json manifest;
    std::string source;
};
// stage: decrypt (if needed), validate and extract into <data>/.restore-<token>/. Nothing live changes; on failure
// nothing is left behind.
[[nodiscard]] Result<Staged> stage(const stdfs::path& path, std::string_view password, const Env& env,
                                   const Limits& limits = {});
[[nodiscard]] Result<Staged> load_staged(std::string_view token, const stdfs::path& data);
// clear_staging: removes .restore-* older than `older_than` seconds (and .work-* older than an hour); returns how many.
std::int64_t clear_staging(const stdfs::path& data, double older_than = 0) noexcept;
[[nodiscard]] bool is_encrypted_file(const stdfs::path& path) noexcept;

// ---- preview / apply
[[nodiscard]] Result<Json> preview(const Staged& st, const Env& env);
struct ApplyHooks {
    // The live database connection (the server's); nullptr: apply opens <data>/astrala.db itself. The staged database
    // is copied into it with the online-backup API, so the open connection stays valid.
    db::Database* live = nullptr;
    // Migrates / re-applies schemas afterwards. Empty: db::apply_core_schema on the live database and
    // report["migrated"] (Python: DB(...).migrated).
    std::function<Result<Json>()> after_db;
};
// apply: replaces the live data with the staged backup (see dataops.apply).
[[nodiscard]] Result<Json> apply(const Staged& st, const Env& env, const ApplyHooks& hooks,
                                 const std::vector<stdfs::path>& protect, bool automations_off);

// ---- secrets
// _scrub(value, ctx): (copy, how many values changed).
[[nodiscard]] std::pair<Json, std::int64_t> scrub(const Json& v, std::string_view ctx = {});
[[nodiscard]] Json merge_config_secrets(Json restored, const Json& current);
// _strip_db_secrets on an open database.
[[nodiscard]] Result<std::int64_t> strip_db_secrets(db::Database& con, bool include_secrets);
[[nodiscard]] Result<std::int64_t> merge_db_secrets(db::Database& restored, const stdfs::path& current_db);
[[nodiscard]] Result<std::int64_t> switch_off(db::Database& con, const std::optional<stdfs::path>& current_db, bool only_masked);

// ---- per-user export / delete
// export_user: the ZIP (bytes) of everything one account owns, and the counts.
[[nodiscard]] Result<std::pair<std::string, Json>> export_user(const stdfs::path& db_path, std::string_view user_id,
                                                               bool redact_secrets, const stdfs::path& uploads,
                                                               std::string_view app_version);
// delete_user_data: everything one account owns except what KEEP_ON_DELETE keeps; vault deletions audited.
[[nodiscard]] Result<Json> delete_user_data(db::Database& db, std::string_view user_id, const stdfs::path& data,
                                            app::Audit* audit);

// ---- shared file helpers (backup.cpp)
[[nodiscard]] bool is_symlink_path(const stdfs::path& p);
// _walk_files: regular files under dir, in os.walk order (sorted), symlinks and special files skipped.
void walk_regular_files(const stdfs::path& dir, std::vector<stdfs::path>& out);
// _never_restored(top, single)
[[nodiscard]] bool never_restored_name(std::string_view top, bool single);
// SUB_SECRET_FILE_RE.search(name)
[[nodiscard]] bool sub_secret_file_name(std::string_view name);

// ---- Python compatibility helpers (pyutil.cpp)
namespace py {
[[nodiscard]] std::string head(std::string_view s, std::size_t code_points);   // s[:n]
[[nodiscard]] std::string repr(std::string_view s);                             // repr(str)
[[nodiscard]] std::string str(const Json& v);                                   // str(value)
[[nodiscard]] std::optional<std::int64_t> to_int(const Json& v);                // int(value) or None on error
[[nodiscard]] bool is_int(const Json& v) noexcept;                              // isinstance(v, int) (bools too)
[[nodiscard]] std::string dumps(const Json& v);                                 // json.dumps(v)
[[nodiscard]] std::string dumps_sorted(const Json& v);                          // json.dumps(v, sort_keys=True)
[[nodiscard]] std::string dumps_utf8(const Json& v, int indent = -1);           // json.dumps(v, ensure_ascii=False[, indent])
[[nodiscard]] std::string fold(std::string_view name);                          // dataops._fold
[[nodiscard]] std::string safe_user(std::string_view user);                    // media._safe_user
[[nodiscard, gnu::format(strftime, 1, 0)]] std::string strftime_local(const char* fmt, double t);            // time.strftime(fmt, localtime(t))
[[nodiscard]] double now() noexcept;                                           // time.time()
[[nodiscard]] std::string cp437_decode(std::string_view bytes);                // bytes.decode("cp437")
}   // namespace py

// ---- ZIP central directory as Python's zipfile sees it (zipscan.cpp)
struct ZipInfo {
    std::string filename;
    std::uint64_t file_size = 0, compress_size = 0;
    std::uint32_t external_attr = 0;
    std::uint16_t flag_bits = 0, compress_type = 0;
    [[nodiscard]] bool is_dir() const noexcept { return filename.ends_with('/'); }
};
inline constexpr std::uint64_t kMaxCentralDirectoryBytes = 512ULL * 1024 * 1024;
// The members listed in the central directory, or an error with zipfile's message ("File is not a zip file", ...).
// At most max_members + 1 entries are returned (the caller refuses more).
[[nodiscard]] Result<std::vector<ZipInfo>> zip_infolist(const stdfs::path& path, std::uint64_t max_members);
[[nodiscard]] Result<std::vector<ZipInfo>> zip_infolist_bytes(std::string_view data, std::uint64_t max_members);

}   // namespace astrala::feat_dataops
