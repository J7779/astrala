// WP-16 feat_devtools: git for the coding workbench. Python reference: astrala/gitops.py (as of 2026-12-09, with the
// round-6 AG-1 fix: no unhardened git call except `rev-parse` / `config`).
//
// A repository is untrusted data. Every git invocation goes through exec(): an argument vector (never a shell), a
// scrubbed environment (PATH HOME TMPDIR USER LOGNAME only, plus the fixed GIT_* switches), config overrides passed
// as GIT_CONFIG_COUNT / GIT_CONFIG_KEY_n / GIT_CONFIG_VALUE_n (any key, also a driver name containing "="), a
// time limit, an output cap (git is stopped at the cap), stderr capped, the child's whole process group killed on
// timeout, at the cap and when the call returns. Without per-repository hardening only `rev-parse` and `config` may
// run; everything else goes through git(), which adds hardening(cwd) (a no-op for every filter / diff / merge driver
// the repository's config defines, whatever its name). User refs only through valid_ref / valid_rev, paths only
// through rel_path and only after `--`.
//
// Errors are Error{"git", <Python's GitError text>, <its status>}.
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"
#include "astrala/proc/process.hpp"

namespace astrala::feat_devtools::git {

inline constexpr std::chrono::seconds kTimeout{30};                 // gitops.TIMEOUT
inline constexpr std::size_t kMaxOutput = 8'000'000;                // gitops.MAX_OUTPUT
inline constexpr std::size_t kMaxStderr = 20'000;                   // ferr.read(20_000)
inline constexpr std::size_t kMaxErrorText = 1500;                  // git(): message cut
inline constexpr std::size_t kMaxStatusFiles = 2000;
inline constexpr std::size_t kMaxDiffFiles = 300, kMaxHunks = 500, kMaxHunkLines = 3000;
inline constexpr std::size_t kMaxBranches = 500;
inline constexpr std::size_t kMaxCommitMessage = 20'000;
inline constexpr std::size_t kMaxStashMessage = 500;
inline constexpr std::size_t kMaxPathBytes = 4096;
inline constexpr std::size_t kMaxFileActionPaths = 1000;
inline constexpr std::size_t kGitlinkScanOutput = 64'000'000;       // has_gitlinks max_output
inline constexpr std::size_t kStagedPatchLimit = 12'000;            // staged_patch(limit)
inline constexpr std::chrono::seconds kGlobalCacheFor{60};
inline constexpr std::string_view kSubmoduleFlag = "--ignore-submodules=all";

using ConfigPairs = std::vector<std::pair<std::string, std::string>>;

// SAFE_CONFIG, in Python's order.
[[nodiscard]] const ConfigPairs& safe_config();
// GLOBAL_KEEP: what is taken over from the account's own global config.
[[nodiscard]] std::span<const std::string_view> global_keep() noexcept;
// gitops.env(): the fixed environment of every git child (`literal` false drops GIT_LITERAL_PATHSPECS).
[[nodiscard]] proc::Environment env(bool literal = true);
// gitops.config_env(pairs) applied to `e` (GIT_CONFIG_COUNT, GIT_CONFIG_KEY_n, GIT_CONFIG_VALUE_n).
void add_config_env(proc::Environment& e, const ConfigPairs& pairs);
// The git program: PATH lookup of "git", else /usr/bin/git (shutil.which("git") or "/usr/bin/git").
[[nodiscard]] std::filesystem::path program();

struct ExecResult {
    int code = 0;            // returncode (0 when truncated, as Python)
    std::string out;         // stdout bytes, at most the cap
    std::string err;         // stderr, at most kMaxStderr bytes, decoded with replacement
    bool truncated = false;
};
struct ExecOptions {
    std::string stdin_data;
    std::chrono::milliseconds timeout = kTimeout;
    bool literal = true;
    std::optional<ConfigPairs> config;           // nullopt: SAFE_CONFIG only, allowed for rev-parse / config alone
    std::optional<std::size_t> max_output;       // nullopt: kMaxOutput
};
// gitops._exec. Errors: 500 "git <sub> needs the repository hardening." (unhardened call of another subcommand),
// 501 not installed, 504 timeout.
[[nodiscard]] Result<ExecResult> exec(const std::filesystem::path& cwd, std::vector<std::string> argv,
                                      const ExecOptions& options = {});
// gitops.hardening: SAFE_CONFIG + neutralised drivers of the repository's config + harmless global settings.
// 409 when the config cannot be read or a driver name is not valid UTF-8.
[[nodiscard]] Result<ConfigPairs> hardening(const std::filesystem::path& cwd);
// Clears the one-minute cache of the account's global settings (tests change HOME).
void clear_global_cache();

struct GitOptions {
    std::string stdin_data;
    bool check = true;
    std::chrono::milliseconds timeout = kTimeout;
    bool literal = true;
};
// gitops.git: `--no-pager [--literal-pathspecs] <args>` under hardening(cwd); check -> 400 with git's message.
[[nodiscard]] Result<ExecResult> git(const std::filesystem::path& cwd, std::vector<std::string> args,
                                     const GitOptions& options = {});

// ---- validation
// gitops.valid_ref: a branch name we pass to git. 400 "That is not a valid branch name."
[[nodiscard]] Result<std::string> valid_ref(const Json& name);
// gitops.valid_rev: a commit id (4..64 hex) or valid_ref.
[[nodiscard]] Result<std::string> valid_rev(const Json& rev);
// gitops.rel_path: `p` inside `root` (symlinks resolved), outside `data_dir` (file identity), not in a nested
// repository; the repository-relative POSIX path git knows.
[[nodiscard]] Result<std::string> rel_path(const std::filesystem::path& root, const Json& p,
                                           const std::filesystem::path& data_dir);

// ---- repository
[[nodiscard]] std::optional<std::filesystem::path> toplevel(const std::filesystem::path& root);
// 409 "This folder is not a Git repository." / inside another repository.
[[nodiscard]] Result<std::filesystem::path> require_repo(const std::filesystem::path& root);
[[nodiscard]] bool has_commits(const std::filesystem::path& root);
[[nodiscard]] Result<Json> status(const std::filesystem::path& root);

// ---- diffs
struct Hunk {
    std::string header;
    std::vector<std::string> lines;      // raw lines with " ", "+", "-", "\\" prefixes; may end with "\r"
    std::int64_t old_start = 0, new_start = 0;
    [[nodiscard]] std::int64_t added() const;
    [[nodiscard]] std::int64_t removed() const;
};
struct FileDiff {
    std::optional<std::string> old_path, new_path;
    std::vector<std::string> header;
    std::vector<Hunk> hunks;
    bool binary = false, rename = false, new_file = false, deleted = false;
    [[nodiscard]] std::string path() const;
    [[nodiscard]] std::string text() const;
    [[nodiscard]] std::string digest() const;                      // sha1(text)[:16]
    [[nodiscard]] Result<std::string> hunk_patch(std::int64_t index) const;
    [[nodiscard]] Json to_json() const;
};
// git's C-style quoted path to the plain name.
[[nodiscard]] std::string unquote(std::string_view name);
// gitops.parse_diff (bytes exact, lines split on "\n" only).
[[nodiscard]] std::vector<FileDiff> parse_diff(std::string_view text);
[[nodiscard]] std::span<const std::string_view> diff_flags() noexcept;

[[nodiscard]] Result<std::vector<FileDiff>> diff(const std::filesystem::path& root, bool staged,
                                                 const std::optional<std::string>& path,
                                                 const std::filesystem::path& data_dir);
// stage / unstage / discard one hunk; 409 when the file changed since `expect_hash`.
[[nodiscard]] Result<Json> hunk_action(const std::filesystem::path& root, const Json& path, std::int64_t index,
                                       const Json& action, const Json& expect_hash, const std::filesystem::path& data_dir);
[[nodiscard]] Result<Json> file_action(const std::filesystem::path& root, const Json& paths, const Json& action,
                                       const std::filesystem::path& data_dir);
[[nodiscard]] Result<Json> commit(const std::filesystem::path& root, const Json& message);
[[nodiscard]] Result<Json> branches(const std::filesystem::path& root);
[[nodiscard]] Result<Json> branch(const std::filesystem::path& root, const Json& name, const Json& action);
[[nodiscard]] Result<Json> log(const std::filesystem::path& root, std::int64_t n, const std::optional<std::string>& rev);
[[nodiscard]] Result<Json> show(const std::filesystem::path& root, const Json& rev);
[[nodiscard]] Result<Json> stash_list(const std::filesystem::path& root);
// True when the index records a gitlink (or when that cannot be told).
[[nodiscard]] bool has_gitlinks(const std::filesystem::path& root);
[[nodiscard]] Result<Json> stash(const std::filesystem::path& root, const Json& action, const Json& index,
                                 const Json& message, bool untracked);
[[nodiscard]] Result<std::string> staged_patch(const std::filesystem::path& root, std::size_t limit = kStagedPatchLimit);

}   // namespace astrala::feat_devtools::git
