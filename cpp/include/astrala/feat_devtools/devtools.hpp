// WP-16 feat_devtools: the coding workbench engine. Python reference: astrala/devtools.py (working directories, the
// path guard, file tree and viewer, the byte-exact hunk engine behind Review mode, project command detection,
// test-summary parsing, symbol outline, TODO list).
//
// Path rule: every path a request names is relative to a working directory the account registered, is resolved
// (symlinks and "..") and must stay inside it and outside Astrala's data folder (file identity, feat_agent's
// inside_any). Working directories are checked when they are saved AND every time they are used: workspace's
// validate_cwd rules plus the folder guards of the agent package (deny list, the root, the data folder).
//
// Errors: Error{"invalid", <Python's devtools.Invalid text>, <its status>}.
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::db {
class Database;
}

namespace astrala::feat_devtools {

inline constexpr std::string_view kSettingsKey = "devtools.settings";
inline constexpr std::size_t kMaxRoots = 50;
inline constexpr std::size_t kMaxRelPath = 4096;
inline constexpr std::size_t kMaxCwdLength = 1024;
inline constexpr std::size_t kTreeScan = 2000, kTreeShown = 1000;
inline constexpr std::size_t kSearchMaxQuery = 500, kSearchMaxGlob = 200, kSearchMaxHits = 200, kSearchHitChars = 300;
inline constexpr std::size_t kReviewMaxLines = 20'000;                 // REVIEW_MAX_LINES
inline constexpr std::size_t kReviewRowsPerHunk = 4000;
inline constexpr std::size_t kBinarySniff = 8192;
inline constexpr std::size_t kPackageJsonMax = 1'000'000, kPyprojectChars = 200'000, kMakefileMax = 500'000;
inline constexpr std::size_t kSummaryTail = 20'000;
inline constexpr std::size_t kOutlineMaxLine = 400, kOutlineMaxSymbols = 1000;
inline constexpr std::size_t kTodoFiles = 20'000, kTodoMax = 500, kTodoMaxFileBytes = 1'000'000;
inline constexpr std::int64_t kTodoSeconds = 15;
inline constexpr std::int64_t kTodoGitTimeout = 20, kIgnoreGitTimeout = 10;
inline constexpr std::size_t kExplainMaxDiff = 12'000;

// The SCHEMA string of devtools.py, verbatim.
[[nodiscard]] std::string_view schema_sql() noexcept;

// ---- settings (kv "devtools.settings")
[[nodiscard]] Json default_settings();
[[nodiscard]] Result<Json> clean_settings(const Json& body);
[[nodiscard]] Json load_settings(db::Database& db);
[[nodiscard]] Result<Json> save_settings(db::Database& db, const Json& body, const std::filesystem::path& data_dir);

// ---- working directories
// workspace.validate_cwd + the agent package's folder guards. "" never passes ("Choose a folder.").
[[nodiscard]] Result<std::filesystem::path> validate_dir(const Json& path, const std::filesystem::path& data_dir);
[[nodiscard]] Result<Json> list_roots(db::Database& db, std::string_view user, std::string_view default_cwd,
                                      const std::filesystem::path& data_dir);
[[nodiscard]] Result<Json> add_root(db::Database& db, std::string_view user, const Json& path,
                                    const std::filesystem::path& data_dir);
[[nodiscard]] Result<bool> remove_root(db::Database& db, std::string_view user, std::int64_t rid);
// The account's working directory by id (404 for someone else's or an unknown id), validated again now.
[[nodiscard]] Result<std::filesystem::path> get_root(db::Database& db, std::string_view user, const Json& rid,
                                                     const std::filesystem::path& data_dir);
// `rel` inside `root`, symlinks resolved; refuses anything outside it or in the data folder.
[[nodiscard]] Result<std::filesystem::path> resolve_in(const std::filesystem::path& root, const Json& rel,
                                                       const std::filesystem::path& data_dir, bool must_exist = true);

// ---- tree, viewer, search
[[nodiscard]] bool is_secret_name(std::string_view name);
[[nodiscard]] std::string lang_of(std::string_view name);
[[nodiscard]] Result<Json> list_dir(const std::filesystem::path& root, const Json& rel, bool show_ignored,
                                    const std::filesystem::path& data_dir);
[[nodiscard]] Result<Json> read_text(const std::filesystem::path& root, const Json& rel, bool reveal, std::int64_t max_kb,
                                     const std::filesystem::path& data_dir);
// Content search with the agent's grep tool, limited to the working directory; secret files left out.
[[nodiscard]] Result<Json> search(const std::filesystem::path& root, const Json& query, std::string_view glob, bool regex,
                                  bool case_sensitive, const Json& sub, const std::filesystem::path& data_dir);

// ---- byte-exact hunks (Review mode)
struct HunkOp {
    std::size_t i1 = 0, i2 = 0, j1 = 0, j2 = 0;
};
[[nodiscard]] bool too_large(const std::optional<std::string>& base, const std::optional<std::string>& cur);
[[nodiscard]] Result<std::vector<std::vector<HunkOp>>> text_hunks(std::string_view base, std::string_view cur);
[[nodiscard]] Result<std::string> apply_hunk(std::string_view base, std::string_view cur, std::int64_t index);
[[nodiscard]] Result<std::string> revert_hunk(std::string_view base, std::string_view cur, std::int64_t index);
[[nodiscard]] Result<Json> render_hunks(std::string_view base, std::string_view cur);
[[nodiscard]] std::string unified(std::string_view base, std::string_view cur, std::string_view path);
[[nodiscard]] std::string pair_hash(const std::optional<std::string>& base, const std::optional<std::string>& cur);

// ---- review of an agent run (checkpoints + devtools_review)
[[nodiscard]] Result<Json> review(db::Database& db, std::string_view user, std::string_view session_id, double since,
                                  const std::filesystem::path& data_dir);
[[nodiscard]] Result<Json> review_action(db::Database& db, std::string_view user, std::string_view session_id,
                                         const Json& path, const Json& action, const Json& hunk, const Json& expect,
                                         double since, const std::filesystem::path& data_dir);
[[nodiscard]] Result<Json> review_all(db::Database& db, std::string_view user, std::string_view session_id,
                                      std::string_view action, double since, const std::filesystem::path& data_dir);

// ---- project conveniences
[[nodiscard]] Json detect_commands(const std::filesystem::path& root);
[[nodiscard]] Json parse_summary(std::string_view output, std::optional<int> code);
[[nodiscard]] Result<Json> outline(const std::filesystem::path& root, const Json& rel, const std::filesystem::path& data_dir);
[[nodiscard]] Json todos(const std::filesystem::path& root, const std::filesystem::path& data_dir);

}   // namespace astrala::feat_devtools
