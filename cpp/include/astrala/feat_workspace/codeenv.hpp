// WP-15 feat_workspace: the Code page's environment bar (choosing a working folder). Python reference:
// astrala/features/codeenv.py (resolve_dir, browse, make_dir, project_kinds, git_info, info, recent/favourites),
// astrala/devtools.py (detect_commands) and the parts of astrala/gitops.py that git_info needs (hardened `git`).
//
// Errors are Error{code, <Python's Refused text>, status}. The deny list, root and identity checks are
// feat_agent's guards (deny_list, inside_any, is_root), as Python's codeenv uses tools.inside_any.
#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::db {
class Database;
}

namespace astrala::feat_workspace::codeenv {

inline constexpr std::size_t kMaxEntries = 500;
inline constexpr std::size_t kMaxRecent = 20;
inline constexpr std::size_t kMaxFavourites = 30;
inline constexpr std::size_t kMaxPathChars = 1024;
inline constexpr std::size_t kCrumbs = 12;
inline constexpr std::size_t kListdirScan = 2000;            // project_kinds: os.listdir(p)[:2000]
inline constexpr std::size_t kBrowseScanCap = 200'000;        // C++ only: entries read from one folder at most
inline constexpr int kGitTimeoutSeconds = 30;                 // gitops.TIMEOUT
inline constexpr std::size_t kGitMaxOutput = 8'000'000;       // gitops.MAX_OUTPUT

// resolve_dir(path, choose): an existing folder, resolved; refused when protected (403), missing (404), not a
// folder, relative, or (choose) the file-system root. "" means the home folder.
[[nodiscard]] Result<std::filesystem::path> resolve_dir(const Json& path, bool choose, const std::filesystem::path& data_dir);
// browse(path, hidden): {path, parent, home, crumbs, entries, truncated, usable, git}.
[[nodiscard]] Result<Json> browse(const Json& path, bool hidden, const std::filesystem::path& data_dir);
// make_dir(parent, name): {path}.
[[nodiscard]] Result<Json> make_dir(const Json& parent, const Json& name, const std::filesystem::path& data_dir);
// info(path): {path, name, git, project, commands}.
[[nodiscard]] Result<Json> info(const Json& path, const std::filesystem::path& data_dir);
// project_kinds(p) and devtools.detect_commands(root).
[[nodiscard]] Json project_kinds(const std::filesystem::path& p);
[[nodiscard]] Json detect_commands(const std::filesystem::path& root);
// git_info(p): {root, branch, dirty} or null. Runs git hardened against the repository (no hooks, filters, drivers,
// fsmonitor, pager; scrubbed environment; global/system config not read).
[[nodiscard]] Json git_info(const std::filesystem::path& p);

// Recent and favourite folders per account (kv "codeenv:<user>").
[[nodiscard]] Json load(db::Database& db, std::string_view user);
[[nodiscard]] Json view(db::Database& db, std::string_view user, const std::filesystem::path& data_dir);
[[nodiscard]] Result<Json> remember(db::Database& db, std::string_view user, const Json& path, std::string_view action,
                                    const std::filesystem::path& data_dir);

}   // namespace astrala::feat_workspace::codeenv
