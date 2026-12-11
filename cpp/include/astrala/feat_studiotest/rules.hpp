// WP-14 feat_studiotest: the permission-rule engine and its storage (astrala/rules.py, the command-form analysis of
// astrala/tools.py command_forms / command_blocked) and the PermissionRules service the agent loop asks before every
// tool call (feat_agent::PermissionRules: evaluate, suggestions, add_rule, run_command deny verdicts; the agent writes
// the audit_log rows itself through svc.audit()).
//
// A rule is {"effect": "allow"|"deny", "tool": name, "pattern": text, "user_id": account | "*"}. A deny always beats
// an allow; an allow for run_command never covers command/process substitution, redirection to a file, wrappers the
// pattern does not spell out, or parenthesised forms (EXEC-3); write_file / edit_file patterns are folders compared
// after symlinks and ".." are resolved; every other tool takes the pattern "*" only. All matching is linear in the
// length of the command (fnmatch and the shell scanner run on textlib's linear engine or by hand).
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"
#include "astrala/feat_agent/agent.hpp"

namespace astrala::app {
class Services;
}
namespace astrala::db {
class Database;
}

namespace astrala::feat_studiotest::rules {

inline constexpr std::string_view kCommandTool = "run_command";               // rules.COMMAND_TOOL
inline constexpr std::size_t kMaxPatternChars = 500;                         // rules.validate
inline constexpr std::size_t kMaxSuggestCommandChars = 500;                  // rules.suggestions
inline constexpr std::size_t kMaxSuggestions = 3;
inline constexpr std::size_t kSummaryChars = 2000;                           // rules.summarize_args limit
inline constexpr int kRedactDepth = 6;                                       // rules.redact depth
inline constexpr int kShellDepth = 3;                                        // tools.command_forms sh -c nesting
inline constexpr std::size_t kMaxBraceWords = 64;                            // tools._shell_words brace expansion cap

// rules.SCHEMA verbatim (permission_rules, audit_log).
[[nodiscard]] std::string_view schema_sql() noexcept;

// rules.parse_command: (segments, unsafe) or nullopt when the quoting cannot be parsed.
struct Parsed {
    std::vector<std::string> segments;
    bool unsafe = false;
};
[[nodiscard]] std::optional<Parsed> parse_command(std::string_view cmd);
// rules.command_allowed / command_denied.
[[nodiscard]] bool command_allowed(std::string_view cmd, const std::vector<std::string>& patterns);
[[nodiscard]] bool command_denied(std::string_view cmd, const std::vector<std::string>& patterns);
// tools.command_forms: every command of the line in its resolved form, and whether a command word is not static.
struct Forms {
    std::set<std::string> forms;
    bool unresolved = false;
};
[[nodiscard]] Forms command_forms(std::string_view cmd, int depth = 0);
// tools.command_blocked: {"deny", pattern} | {"unresolved", ""} | {"", ""}.
[[nodiscard]] std::pair<std::string, std::string> command_blocked(std::string_view cmd,
                                                                  const std::vector<std::string>& deny_patterns);

// rules.evaluate: {"deny"|"allow"|"", the rule that decided (null when none)}. `rules` are rule objects.
struct Verdict {
    std::string effect;
    Json rule;
};
[[nodiscard]] Verdict evaluate(const Json& rules, std::string_view tool, const Json& args, std::string_view cwd);
// rules.suggestions: up to three narrow "always allow" rules [{label, rule: {effect, tool, pattern}}].
[[nodiscard]] Json suggestions(std::string_view tool, const Json& args, std::string_view cwd);
// rules.validate: the error text, or nullopt when the rule is well formed.
[[nodiscard]] std::optional<std::string> validate(const Json& effect, const Json& tool, const Json& pattern);
// rules.redact / summarize_args (json.dumps(ensure_ascii=False), cut at `limit` code points with "…").
[[nodiscard]] Json redact(const Json& value, int depth = 0);
[[nodiscard]] std::string summarize_args(const Json& args, std::size_t limit = kSummaryChars);

// rules.rules_for / add_rule (the schema exists: created by the feature).
[[nodiscard]] Result<Json> rules_for(db::Database& db, std::string_view user);
[[nodiscard]] Result<std::int64_t> add_rule(db::Database& db, std::string_view user, std::string_view effect,
                                            std::string_view tool, std::string_view pattern, double now);

// The engine as the agent loop sees it (svc.provide<feat_agent::PermissionRules>). Thread-safe (the Database
// serialises; no other state).
class RulesService final : public feat_agent::PermissionRules {
public:
    explicit RulesService(app::Services& svc) : svc_(&svc) {}
    [[nodiscard]] std::string evaluate(std::string_view user, std::string_view tool, const Json& args,
                                       std::string_view cwd) override;
    [[nodiscard]] Json suggestions(std::string_view tool, const Json& args, std::string_view cwd) override;
    [[nodiscard]] Status add_rule(std::string_view user, std::string_view effect, std::string_view tool,
                                  std::string_view pattern) override;
    [[nodiscard]] std::pair<std::string, std::string> command_verdict(std::string_view user,
                                                                     std::string_view command) override;

private:
    app::Services* svc_;
};

}   // namespace astrala::feat_studiotest::rules
