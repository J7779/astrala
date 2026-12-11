// WP-06 feat_agent: path guards, the built-in tools and checkpoints. Python reference: astrala/tools.py
// (inside_any, in_data_folder, the BUILTIN tools, _checkpoint / undo_checkpoint, make_diff, _clip, web_fetch,
// run_command), astrala/features/codeenv.py (deny_list, refusal, is_root).
// Other packages (devtools, gitops, knowledge AG-5, codeenv) use the guards from here.
#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/app/tool.hpp"
#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::db {
class Database;
}
namespace astrala::netclient {
class Resolver;
struct TestSeam;
}

namespace astrala::feat_agent {

inline constexpr std::size_t kMaxCheckpointBytes = 5'000'000;     // tools.MAX_CHECKPOINT_BYTES
inline constexpr std::size_t kMaxReadFileBytes = 64u << 20;       // read_file: larger files refused (C++ only)
inline constexpr std::size_t kMaxListEntries = 500;               // list_directory
inline constexpr std::size_t kGlobMaxFound = 2000, kGlobShown = 200;
inline constexpr std::chrono::seconds kGlobDeadline{15};
inline constexpr std::size_t kGrepMaxHits = 200, kGrepMaxFileBytes = 2'000'000, kGrepLineChars = 300;
inline constexpr std::chrono::seconds kGrepDeadline{20};
inline constexpr std::size_t kDiffMaxLines = 400;
inline constexpr std::int64_t kCommandDefaultTimeout = 120, kCommandMaxTimeout = 1800;
inline constexpr std::size_t kCommandHead = 20'000, kCommandTail = 10'000;
inline constexpr std::size_t kFetchMaxGuarded = 3'000'000, kFetchMaxOpen = 20'000'000;
inline constexpr std::chrono::seconds kFetchTimeout{30};
inline constexpr int kFetchMaxRedirects = 10;
inline constexpr std::int64_t kFetchDefaultChars = 20'000, kFetchMinChars = 500, kFetchMaxChars = 100'000;
inline constexpr std::int64_t kSearchDefaultResults = 8, kSearchMaxResults = 20;
inline constexpr std::size_t kMaxPathBytes = 4096;

// tools.inside_any: `p` is one of `folders` or inside one, judged by (device, inode) of every ancestor after
// resolving links, plus a case-folded spelling pass. Fails closed (unresolvable path or unstattable ancestor = inside).
[[nodiscard]] bool inside_any(const std::filesystem::path& p, const std::vector<std::filesystem::path>& folders);
// codeenv.deny_list: system folders, the home folder's key stores, and the data folder.
[[nodiscard]] std::vector<std::filesystem::path> deny_list(const std::filesystem::path& data_dir);
// codeenv.is_root: the file-system root by identity; true when it cannot be judged.
[[nodiscard]] bool is_root(const std::filesystem::path& p);
// codeenv.refusal: why `path` cannot be a working folder, or nullopt. Same texts. Fails closed.
[[nodiscard]] std::optional<std::string> folder_refusal(std::string_view path, const std::filesystem::path& data_dir);
// os.path.expanduser for "~" and "~/..." (HOME); other forms unchanged.
[[nodiscard]] std::string expand_user(std::string_view path);
// tools._resolve: expanduser, relative to cwd, symlinks resolved (non-strict, as Path.resolve()).
[[nodiscard]] std::filesystem::path resolve_path(std::string_view path, std::string_view cwd);

// tools._clip(text, limit): head 70 % + tail 30 % with the omitted count, in code points.
[[nodiscard]] std::string clip(std::string_view text, std::size_t limit = 30'000);
// tools.make_diff: unified diff a/<name> b/<name>, 3 lines of context, cut at `limit` lines.
[[nodiscard]] std::string make_diff(std::string_view before, std::string_view after, std::string_view name,
                                    std::size_t limit = kDiffMaxLines);

// What the built-in tools need besides their arguments (the ctx dict of tools.run_builtin).
struct ToolEnv {
    std::string cwd;
    std::filesystem::path data_dir;                 // protected from every file tool
    db::Database* db = nullptr;                     // checkpoints (nullptr = none recorded)
    std::string session_id;
    std::string user = "owner";
    bool ssrf_guard = false;                        // web_fetch through netguard.safe_fetch rules
    std::stop_token stop;
    // run_command deny rules (PermissionRules::command_verdict); empty = no rules.
    std::function<std::pair<std::string, std::string>(std::string_view command)> command_verdict;
    bool shell_sandbox = true;                      // run_command under a Seatbelt profile protecting data_dir
    std::filesystem::path sandbox_dir;              // where profiles are written (0700, owned by the server)
    // Network seams for tests (production leaves them empty): resolver and loopback redirection.
    std::shared_ptr<netclient::Resolver> resolver;
    std::shared_ptr<netclient::TestSeam> net_test;
    // web_search (feat_agent/websearch.hpp). Production leaves both empty: every engine at its own address. Tests:
    // search_endpoints names the engines to ask and where; search_url alone means DuckDuckGo at that address.
    std::string search_url;
    std::map<std::string, std::string, std::less<>> search_endpoints;
};

// One built-in tool (tools.BUILTIN entry): schema, label, needs_approval, read_only, implementation.
struct BuiltinTool {
    Json schema;
    std::string label;
    bool needs_approval = false;
    bool read_only = true;
    std::function<Result<app::ToolResult>(const Json& args, const ToolEnv& env)> run;
};
// tools.BUILTIN in its order: read_file, write_file, edit_file, list_directory, glob, grep, run_command, web_search,
// web_fetch.
[[nodiscard]] const std::vector<std::pair<std::string, BuiltinTool>>& builtin_tools();
[[nodiscard]] const BuiltinTool* builtin(std::string_view name);
// tools.TODO_SCHEMA.
[[nodiscard]] const Json& todo_schema();
// tools._fn(name, description, properties, required).
[[nodiscard]] Json function_schema(std::string_view name, std::string_view description, Json properties,
                                   std::vector<std::string> required);

// tools.run_builtin: checks the arguments against the schema (required keys -> Python's message; wrong types,
// oversized values -> "invalid"), runs the tool, clips the text. Errors are the "<Type>: <message>" texts the
// model sees (is_error).
[[nodiscard]] Result<app::ToolResult> run_builtin(std::string_view name, const Json& args, const ToolEnv& env);

// Validates tool arguments against an OpenAI function `parameters` schema (object, properties of type string /
// integer / number / boolean / array / object, required, enum). Integers accept what Python's int() accepts from
// JSON (int, integral float, decimal string); booleans use Python truthiness. Returns the coerced arguments or
// Error{"invalid", text for the model}.
[[nodiscard]] Result<Json> check_arguments(const Json& parameters, const Json& args);

// tools.undo_checkpoint (POST /api/checkpoints/{id}/undo). "not_found" -> 404 "That checkpoint no longer exists.".
// `user`: when set, only that account's checkpoints (server mode); the data folder is never written.
[[nodiscard]] Result<Json> undo_checkpoint(db::Database& db, std::int64_t checkpoint_id, bool force,
                                           const std::optional<std::string>& user,
                                           const std::filesystem::path& data_dir);

// web_search result parsing (DuckDuckGo HTML page): [{title, href, body}] (at most `limit`).
[[nodiscard]] Json parse_search_results(std::string_view html, std::size_t limit);
// web_fetch's HTML to text (_TextExtractor + whitespace rules): {title, text}.
[[nodiscard]] std::pair<std::string, std::string> html_to_text(std::string_view html);

}   // namespace astrala::feat_agent
