// WP-15 feat_workspace: the workspace engine (projects, memory, preferences, skills, custom slash commands, hooks).
// Python reference: astrala/workspace.py (and the upload helper of astrala/features/workspace.py).
//
// Everything is per account (`user`) and, where it says so, per project (`project_id`; empty = the account's
// personal scope). Bad input is Error{"invalid", <the Python message>, 400} (workspace.Invalid). Tables and kv keys
// are the Python ones byte for byte (ws_projects, ws_project_chats, ws_memory, ws_skills, ws_commands; kv
// "ws_prefs:<user>", "ws_hooks").
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::db {
class Database;
}

namespace astrala::feat_workspace {

// ------------------------------------------------------------------ limits (workspace.py, same names)
inline constexpr std::int64_t kMaxProjects = 200;
inline constexpr std::size_t kMaxInstructions = 20'000;
inline constexpr std::size_t kMaxMemoryChars = 1'000;
inline constexpr std::int64_t kMaxMemories = 500;           // per account and scope
inline constexpr std::int64_t kDigestTokens = 600;
inline constexpr std::int64_t kDigestMin = 100, kDigestMax = 4'000;
inline constexpr std::size_t kMaxSkillChars = 50'000;
inline constexpr std::int64_t kMaxSkills = 200;
inline constexpr std::size_t kMaxSkillsInPrompt = 40;
inline constexpr std::size_t kMaxCommandChars = 20'000;
inline constexpr std::int64_t kMaxCommands = 200;
inline constexpr std::size_t kMaxHooks = 30;
inline constexpr double kHookTimeoutMax = 120.0;
inline constexpr double kHookTimeoutMin = 0.1;
inline constexpr std::size_t kHookOutput = 4'000;           // code points kept of stdout / stderr
inline constexpr std::size_t kHookArgMax = 64, kHookArgChars = 4'000, kShellHookChars = 4'000;
inline constexpr std::size_t kFolderEntries = 100;          // .astrala/skills and .astrala/commands files read
inline constexpr std::size_t kImportLimitMb = 2;            // features/workspace.py IMPORT_LIMIT_MB
inline constexpr std::size_t kZipMaxFiles = 100;            // _skill_from_upload
inline constexpr std::uint64_t kZipMaxBytes = 4ull * 1024 * 1024;
// C++ only: hook stdout/stderr kept in memory while a hook runs (Python reads everything, then cuts to 4000).
inline constexpr std::size_t kHookCaptureBytes = 1u << 20;

// ------------------------------------------------------------------ text helpers (Python str semantics)
// _text(v, field, limit, required): None -> "", non-string -> "<field> must be text.", NULs removed, stripped,
// "<field> is required." / "<field> is too long (at most <limit> characters)." (limit in code points).
[[nodiscard]] Result<std::string> clean_text(const Json& v, std::string_view field, std::size_t limit, bool required = false);
// The first `n` code points of `s` (Python s[:n]); invalid UTF-8 bytes count as one each.
[[nodiscard]] std::string cut(std::string_view s, std::size_t n);
// len(s) in code points.
[[nodiscard]] std::size_t length(std::string_view s) noexcept;
// math.ceil(len(text) / 4).
[[nodiscard]] std::int64_t est_tokens(std::string_view text) noexcept;
// uuid.uuid4().hex[:12].
[[nodiscard]] std::string new_id();
// ID_RE: ^[A-Za-z0-9_-]{1,64}$ (Python re.match semantics).
[[nodiscard]] bool valid_id(std::string_view id);
// slugify(name).
[[nodiscard]] std::string slugify(std::string_view name);

// ------------------------------------------------------------------ paths
// validate_cwd: "" or an existing absolute folder (resolved), not the root, not the data folder or inside it.
// C++ also refuses the working-folder deny list (feat_agent::folder_refusal text) and judges the data folder by
// file identity (feat_agent::inside_any), see the status file.
[[nodiscard]] Result<std::string> validate_cwd(const Json& path, const std::filesystem::path& data_dir);
// _inside_data: inside (or equal to) the data folder by identity; true when it cannot be judged.
[[nodiscard]] bool inside_data(const std::filesystem::path& p, const std::filesystem::path& data_dir);

// ------------------------------------------------------------------ preferences
// get_prefs: {memory_enabled, auto_memory, digest_tokens, skills_enabled, disabled_builtin_skills}.
[[nodiscard]] Json get_prefs(db::Database& db, std::string_view user);
// set_prefs: validates and stores the patch; returns the new preferences.
[[nodiscard]] Result<Json> set_prefs(db::Database& db, std::string_view user, const Json& patch);

// ------------------------------------------------------------------ projects
// clean_project(body, partial): name, description, icon, color, instructions, default_model/agent/mode.
[[nodiscard]] Result<Json> clean_project(const Json& body, bool partial);
[[nodiscard]] Result<Json> list_projects(db::Database& db, std::string_view user);
// The caller's project or null (also for an invalid id).
[[nodiscard]] Result<Json> get_project(db::Database& db, std::string_view user, std::string_view pid);
[[nodiscard]] Result<Json> create_project(db::Database& db, std::string_view user, const Json& fields);
[[nodiscard]] Result<Json> update_project(db::Database& db, std::string_view user, std::string_view pid, const Json& fields);
// Deletes the project with its memories, skills and commands; its chats are detached. False when not the caller's.
[[nodiscard]] Result<bool> delete_project(db::Database& db, std::string_view user, std::string_view pid);
[[nodiscard]] Status attach_chat(db::Database& db, std::string_view user, std::string_view pid, std::string_view session_id);
[[nodiscard]] Status detach_chat(db::Database& db, std::string_view user, std::string_view session_id);
// project_of_chat: the project id of one of the caller's chats, or "".
[[nodiscard]] Result<std::string> project_of_chat(db::Database& db, std::string_view user, std::string_view session_id);
[[nodiscard]] Result<Json> project_chats(db::Database& db, std::string_view user, std::string_view pid, std::int64_t limit = 200);

// ------------------------------------------------------------------ memory
// looks_secret: key-like strings (SECRET_PATTERNS, then high-entropy tokens of 32+ characters).
[[nodiscard]] bool looks_secret(std::string_view text);
// clean_memory_text: required, at most 1000 characters, whitespace collapsed, no secrets.
[[nodiscard]] Result<std::string> clean_memory_text(const Json& text);
// add_memory: deduplicated per scope, at most kMaxMemories per scope (`max_memories` for tests).
[[nodiscard]] Result<Json> add_memory(db::Database& db, std::string_view user, const Json& text, std::string_view project_id = {},
                                      std::string_view source = "user", std::int64_t max_memories = kMaxMemories);
[[nodiscard]] Result<Json> get_memory(db::Database& db, std::string_view user, std::int64_t mid);
// update_memory: null when not the caller's.
[[nodiscard]] Result<Json> update_memory(db::Database& db, std::string_view user, std::int64_t mid, const Json& text);
// delete_memory: `projects` = the scopes the caller may touch ("" = personal); nullopt = any of the account's.
[[nodiscard]] Result<bool> delete_memory(db::Database& db, std::string_view user, std::int64_t mid,
                                         const std::optional<std::vector<std::string>>& projects = std::nullopt);
enum class MemoryScope { scope, both, all };
[[nodiscard]] Result<Json> list_memory(db::Database& db, std::string_view user, std::string_view project_id = {},
                                       std::string_view q = {}, MemoryScope scope = MemoryScope::scope, std::int64_t limit = 500);
[[nodiscard]] Result<std::int64_t> clear_memory(db::Database& db, std::string_view user, std::string_view project_id, bool everything);
// digest(rows_project, rows_personal, budget_tokens): the system-prompt memory section ("" when empty).
[[nodiscard]] std::string digest(const Json& rows_project, const Json& rows_personal, std::int64_t budget_tokens);

// ------------------------------------------------------------------ front matter, skills, commands
// parse_front_matter: ({key: str | bool | [..]}, body). Hostile input: never fails, bounded work.
[[nodiscard]] std::pair<Json, std::string> parse_front_matter(std::string_view text);
[[nodiscard]] const Json& builtin_skill_table();   // BUILTIN_SKILLS {name: {description, allowed_tools, body}}
[[nodiscard]] Result<Json> parse_skill(std::string_view text, std::string_view fallback_name = {});
[[nodiscard]] Result<Json> clean_skill(const Json& body);
[[nodiscard]] Result<Json> list_skills(db::Database& db, std::string_view user, std::string_view project_id, bool both = false);
[[nodiscard]] Result<Json> get_skill(db::Database& db, std::string_view user, std::string_view sid);
[[nodiscard]] Result<Json> save_skill(db::Database& db, std::string_view user, const Json& fields, std::string_view project_id = {},
                                      std::string_view sid = {}, bool enabled = true);
[[nodiscard]] Json folder_skills(std::string_view cwd, const std::filesystem::path& data_dir);
[[nodiscard]] Json builtin_skills(const Json& prefs);
[[nodiscard]] Result<Json> visible_skills(db::Database& db, std::string_view user, std::string_view project_id,
                                          std::string_view cwd, const std::filesystem::path& data_dir);
[[nodiscard]] std::string skills_prompt(const Json& skills);
[[nodiscard]] std::string skill_text(const Json& skill);
// features/workspace._skill_from_upload: one Markdown file, or a .zip of a skill folder. Archive members are
// checked (count, declared sizes, names) before anything is read; nothing is written to disk.
[[nodiscard]] Result<std::string> skill_from_upload(std::string_view data);

[[nodiscard]] Result<Json> parse_command(std::string_view text, std::string_view name = {});
[[nodiscard]] Result<Json> clean_command(const Json& body);
[[nodiscard]] std::string command_text(const Json& command);
// expand(template, raw_args, names): single-pass placeholder filling.
[[nodiscard]] std::string expand(std::string_view tpl, std::string_view raw_args, const std::vector<std::string>& names = {});
[[nodiscard]] Result<Json> list_commands(db::Database& db, std::string_view user, std::string_view project_id);
[[nodiscard]] Result<Json> get_command(db::Database& db, std::string_view user, std::string_view cid);
[[nodiscard]] Result<Json> save_command(db::Database& db, std::string_view user, const Json& command,
                                        std::string_view project_id = {}, std::string_view cid = {});
[[nodiscard]] Json folder_commands(std::string_view cwd, const std::filesystem::path& data_dir);
[[nodiscard]] Result<Json> visible_commands(db::Database& db, std::string_view user, std::string_view project_id,
                                            std::string_view cwd, const std::filesystem::path& data_dir);
[[nodiscard]] const std::vector<std::string_view>& reserved_commands();   // sorted

// ------------------------------------------------------------------ hooks
[[nodiscard]] const std::vector<std::string_view>& hook_events();   // pre_tool, post_tool, session_start, session_stop
// clean_hooks(items): validated hooks (an argument-list program must be an absolute path to an executable file).
[[nodiscard]] Result<Json> clean_hooks(const Json& items);
[[nodiscard]] Json get_hooks(db::Database& db);
[[nodiscard]] Result<Json> set_hooks(db::Database& db, const Json& items);
[[nodiscard]] Json matching_hooks(const Json& hooks, std::string_view event, std::string_view tool);

struct HookResult {
    std::optional<int> code;     // returncode (negative = signal), nullopt when it could not start
    std::string out, err;        // decoded with replacement, cut to kHookOutput code points
    bool timed_out = false;
    double duration = 0.0;       // seconds
    [[nodiscard]] Json to_json() const;   // {code, stdout, stderr, timed_out, duration}
};
// run_hook: the JSON payload on stdin, no shell unless the hook says so, a small environment (PATH HOME LANG LC_ALL
// TMPDIR USER SHELL + ASTRALA_HOOK_EVENT), its own process group killed on timeout or `stop`. `cwd` is used only
// when it is an existing folder the working-folder rules allow.
[[nodiscard]] HookResult run_hook(const Json& hook, const Json& payload, std::string_view cwd,
                                  const std::filesystem::path& data_dir, std::stop_token stop = {});
// The run a hook belongs to (the "run" dict of run_event).
struct HookRun {
    std::string user, session_id, agent_id, cwd, tool;
};
// audit_hook: one audit_log row per execution (written through `write`, which receives the row).
[[nodiscard]] Json hook_audit_row(const Json& hook, const HookResult& res, const HookRun& run, bool blocked, double now);
// run_event: runs every enabled matching hook; for pre_tool the first failing hook blocks (returns the reason).
[[nodiscard]] std::optional<std::string> run_event(const Json& hooks, std::string_view event, const HookRun& run,
                                                   const Json& extra, const std::filesystem::path& data_dir,
                                                   const std::function<void(const Json& row)>& audit,
                                                   std::stop_token stop = {});
// rules.redact / rules.summarize_args.
[[nodiscard]] Json redact(const Json& value, int depth = 0);
[[nodiscard]] std::string summarize_args(const Json& args, std::size_t limit = 2000);
// The audit_log table (astrala/rules.py SCHEMA, verbatim).
[[nodiscard]] std::string_view rules_schema() noexcept;

}   // namespace astrala::feat_workspace
