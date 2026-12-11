// WP-06 feat_agent: the public surface other packages build on (publishing, API compatibility, MCP, actions, flows,
// test pane, workspace, runs, rules). Python reference: astrala/agent.py (Agent, RunContext, Recorder), server.py
// (_prepare_run, policy_for, _stream, /api/chat, /api/stop, /api/permission), astrala/rules.py (the seam only).
//
// How a package uses the agent loop (details in cpp/docs/status/agent.md, "API for other packages"):
//   * add a tool: `svc.tools().add(app::ToolDef{...})` during install/startup (approval class in the ToolDef);
//   * start a run for a stored agent on behalf of a principal: `start_run(svc, principal, body, options)`;
//   * observe or record events: RunOptions::observer, or `Recorder` (recorder.hpp) over any event stream;
//   * ask for an approval from a tool handler: `run.ask_permission(call, suggestions)` (RunContext, tool.hpp).
// Seams that other packages fill with `svc.provide<T>()` (absent = the documented fallback):
//   PermissionRules (WP-14 rules), SessionSink (WP-07 chats), CustomToolRunner (WP-25 helper), AgentNormalizers
//   (WP-08 knowledge, flows), ModelPresets (WP-04/05 presets).
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <expected>
#include <mutex>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/app/context.hpp"
#include "astrala/app/events.hpp"
#include "astrala/app/policy.hpp"
#include "astrala/app/principal.hpp"
#include "astrala/app/tool.hpp"
#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::app {
class Services;
}

namespace astrala::feat_agent {

// ------------------------------------------------------------------------------------------------- limits
inline constexpr std::size_t kMaxResultChars = 30'000;            // tools.MAX_RESULT_CHARS (code points)
inline constexpr std::size_t kMaxRulesChars = 20'000;             // agent.MAX_RULES_CHARS
inline constexpr std::size_t kMaxMentionBytes = 60'000;           // agent.MAX_MENTION_BYTES
inline constexpr std::size_t kMaxMentionTotal = 200'000;          // agent.MAX_MENTION_TOTAL
inline constexpr std::size_t kMaxStops = 4, kMaxStopChars = 200, kMaxGrammarChars = 100'000;
inline constexpr std::size_t kMaxPrefillChars = 20'000;
inline constexpr std::int64_t kDefaultMaxSteps = 30;
inline constexpr std::int64_t kSubagentMaxSteps = 20;
inline constexpr std::size_t kMaxArgumentBytes = 4u << 20;        // one tool call's arguments (C++ only; refused above)
inline constexpr std::size_t kMaxCallsPerTurn = 64;               // tool calls of one model turn (C++ only; the rest refused)
inline constexpr std::size_t kMaxCallIdBytes = 128;
inline constexpr std::size_t kMaxPendingApprovals = 1024;         // process-wide (C++ only; more are denied)
inline constexpr std::size_t kMaxTodos = 200, kMaxTodoChars = 500;

// ------------------------------------------------------------------------------------------------- seams

// The permission-rules engine (astrala/rules.py), provided by WP-14 through svc.provide<PermissionRules>().
// Absent: no rule applies and no suggestion is offered (so a "rule" answer is refused). The audit_log rows are
// written by the agent itself through svc.audit().
class PermissionRules {
public:
    PermissionRules() = default;
    PermissionRules(const PermissionRules&) = delete;
    PermissionRules& operator=(const PermissionRules&) = delete;
    virtual ~PermissionRules() = default;
    // rules.evaluate(rules_for(user), tool, args, cwd): "deny" | "allow" | "" (no rule).
    [[nodiscard]] virtual std::string evaluate(std::string_view user, std::string_view tool, const Json& args,
                                               std::string_view cwd) = 0;
    // rules.suggestions(tool, args, cwd): [{"rule": {"effect","tool","pattern"}, "label": ...}, ...].
    [[nodiscard]] virtual Json suggestions(std::string_view tool, const Json& args, std::string_view cwd) = 0;
    // rules.add_rule(db, user, effect, tool, pattern).
    [[nodiscard]] virtual Status add_rule(std::string_view user, std::string_view effect, std::string_view tool,
                                          std::string_view pattern) = 0;
    // tools.command_blocked(cmd, deny patterns of `user`): {"deny", pattern} | {"unresolved", ""} | {"", ""}.
    [[nodiscard]] virtual std::pair<std::string, std::string> command_verdict(std::string_view user,
                                                                             std::string_view command) = 0;
};

// Where finished runs store their conversation (db.get_session / db.put_session), provided by WP-07.
// Absent: the built-in adapter over feat_chats::ChatStore when that library is linked, else nothing is stored.
class SessionSink {
public:
    SessionSink() = default;
    SessionSink(const SessionSink&) = delete;
    SessionSink& operator=(const SessionSink&) = delete;
    virtual ~SessionSink() = default;
    [[nodiscard]] virtual Result<std::optional<Json>> get(std::string_view id) = 0;   // with "user_id"
    [[nodiscard]] virtual Result<std::optional<std::string>> owner(std::string_view id) = 0;
    [[nodiscard]] virtual Status put(std::string_view id, const Json& chat) = 0;
};

// Runs custom-tool code (customtools.run_tool) and checks it (customtools.validate's compile()).
// Default: the `custom_tool` helper (cpp/helpers/custom_tool.py, WP-25) through HelperHost::once, under the helper
// sandbox; never in the server process. Result shape: {ok, result|error, traceback?, stdout, duration, timed_out}.
class CustomToolRunner {
public:
    CustomToolRunner() = default;
    CustomToolRunner(const CustomToolRunner&) = delete;
    CustomToolRunner& operator=(const CustomToolRunner&) = delete;
    virtual ~CustomToolRunner() = default;
    [[nodiscard]] virtual Json run(std::string_view code, const Json& args, double timeout_seconds,
                                   std::string_view cwd, std::stop_token stop) = 0;
    // nullopt = the code compiles; else Python's "syntax error on line N: msg" text (without the tool name).
    // An unavailable checker returns nullopt (the code is then checked when it runs).
    [[nodiscard]] virtual std::optional<std::string> syntax_problem(std::string_view code) = 0;
};

// Normalizers and knowledge hooks owned by other packages: knowledge.normalize_kb / delete_kb / copy_kb / sources /
// add_source (WP-08) and flows.clean_flows (flows package). Absent: knowledge entries keep their keys with a valid
// id/name/top_k, flows are kept when they are objects, and no knowledge-base data is deleted or copied (reported).
struct AgentNormalizers {
    std::function<Json(const Json& kb)> normalize_kb;
    std::function<Json(const Json& flows)> clean_flows;
    std::function<void(std::string_view kb_id)> delete_kb;
    std::function<void(std::string_view from_kb, std::string_view to_kb)> copy_kb;
    std::function<Json(std::string_view kb_id)> kb_sources;      // [{kind, ref, title}]
    std::function<Status(std::string_view kb_id, std::string_view kind, std::string_view ref, std::string_view title)>
        add_source;
};

// Per-model presets (models.ini: presets.effective / presets.sampling), provided by WP-04/05. Absent: none.
class ModelPresets {
public:
    ModelPresets() = default;
    ModelPresets(const ModelPresets&) = delete;
    ModelPresets& operator=(const ModelPresets&) = delete;
    virtual ~ModelPresets() = default;
    [[nodiscard]] virtual Json sampling(std::string_view model_id) const = 0;          // settings keys -> values
    [[nodiscard]] virtual std::string system_prompt(std::string_view model_id) const = 0;   // astrala-system-prompt
};

// ------------------------------------------------------------------------------------------------- policies

// access.tool_policy / server.policy_for as the JSON a prepared request carries under "_policy" (null = local mode,
// everything). Keys: all, names[], mcp, auto_mode, author_code, custom, ssrf_guard, no_approval, preapproved[].
[[nodiscard]] Json policy_to_json(const app::ToolPolicy& policy);
// The policy a nested run gets when nobody watches it (AG-3 fix, selftools UNATTENDED / runs.key_policy shape):
// no host tools (access.HOST_TOOLS and feature tools marked host), no MCP, no custom code, no Auto, never an
// approval card, web fetch through the SSRF guard. `base` is the caller's own policy JSON (null = everything).
[[nodiscard]] Json unattended_policy(const Json& base, const std::vector<std::string>& host_extra_tools = {});
// Intersection of two policy JSONs (a nested run never gets more than its parent).
[[nodiscard]] Json narrow_policy(const Json& parent, const Json& child);

// server.policy_for(p, agent): null in local mode; else the role's policy, custom code only when an author owns the
// agent, and access.shared_policy when someone else owns it.
[[nodiscard]] Json policy_for(app::Services& svc, const app::Principal& principal, const Json& agent);

// ------------------------------------------------------------------------------------------------- runs

// What a package passes when it starts a run.
struct RunOptions {
    std::string kind = "run";                        // RunSpec.kind: "chat" | "compact" | "run" | "test" | "pub"
    std::string request_id;                          // wanted id (kept if valid and unused)
    bool compact = false;                            // Agent.compact instead of Agent.run
    bool unattended = false;                         // apply unattended_policy() and force permission mode Ask
    std::optional<Json> policy_override;             // narrowed with the principal's policy (never widened), unless:
    // The override IS the run's policy, unchanged (Python: the agent uses req["_policy"] as the caller built it). Set
    // for published runs: publish.run_policy, where an admin's host-tool opt-in must survive whatever the owner's
    // role. Implied by kind "pub". Unattended narrowing (unattended_policy) is then not applied either; permission
    // mode is still forced to Ask. Only code calls start_run: a request body's "_policy" is always dropped.
    bool policy_as_given = false;
    Json agent_snapshot;                             // published snapshot ("_agent"), used instead of the stored agent
    Json channel;                                    // published-agent channel ("_channel": key_id, end_user, origin)
    std::function<void(const app::Event&)> observer; // sees every event before it is queued (recording, metrics)
};

// Binds `body` to `principal` (AgentLoop::prepare_for) and starts it on the run registry. HttpError carries the
// Python status/text (404 "No such agent", 429 quotas, ...). The returned handle streams the events.
[[nodiscard]] std::expected<std::unique_ptr<app::RunHandle>, app::HttpError>
start_run(app::Services& svc, const app::Principal& principal, Json body, RunOptions options);

// Rebuilds the transcript from events exactly as agent.Recorder does (what the browser shows).
class Recorder {
public:
    explicit Recorder(Json base_messages, bool continue_last = false);
    void feed(const app::Event& event);
    // The transcript without empty assistant messages (Recorder.result()).
    [[nodiscard]] Json result() const;

private:
    struct Scope {
        std::vector<std::size_t> path;   // (message index, tool-call index) pairs from messages_ to the "sub" list
        bool attached = true;            // false: the parent call was not found (events are dropped, as in Python)
        std::optional<std::size_t> current;   // index of the current assistant message in that list
    };
    [[nodiscard]] Json* list_at(const std::vector<std::size_t>& path);
    Scope& scope(const std::string& parent);
    [[nodiscard]] bool find_call(Json& list, const std::string& id, std::vector<std::size_t>& path);
    Json messages_;
    std::vector<std::pair<std::string, Scope>> scopes_;   // "" = the main conversation
    Json pending_sources_;
    bool continue_last_ = false;
};

// ------------------------------------------------------------------------------------------------- approvals

// Pending approvals (Agent.pending / pending_user / pending_suggest). An approval is bound to the run (a token
// unique to the run), the tool call id, the account that must answer, and a digest of the exact arguments shown on
// the card; the call only runs with those arguments. Thread-safe.
class ApprovalBroker {
public:
    struct Ticket {
        std::string call_id;
        std::string user;
        std::uint64_t run_token = 0;
        std::string args_digest;
        Json suggested_rules;          // [{effect, tool, pattern}] offered on the card
    };
    // Registers a pending approval; "conflict" when another run already waits on the same call id, "limit" past
    // kMaxPendingApprovals.
    [[nodiscard]] Status open(Ticket ticket);
    // Waits for the answer: "allow" | "always" | "deny" | "rule"; "deny" on stop/timeout. Removes the ticket.
    [[nodiscard]] std::string wait(std::string_view call_id, std::uint64_t run_token, std::stop_token stop,
                                   std::chrono::milliseconds timeout);
    // POST /api/permission. False when nothing is pending under this id, another account owns it, or (with a
    // rule) the rule is not exactly one of the offered suggestions or could not be saved.
    bool resolve(std::string_view call_id, std::string_view decision, std::string_view user, const Json* rule,
                 PermissionRules* rules);
    [[nodiscard]] std::size_t pending() const;
    // A process-wide unique token for a new run.
    [[nodiscard]] static std::uint64_t new_run_token() noexcept;

private:
    struct Entry;
    mutable std::mutex mu_;   // guards entries_ (and each entry's answer); cv_ signalled on every answer
    std::condition_variable_any cv_;
    std::vector<std::shared_ptr<Entry>> entries_;
};

// Canonical digest of tool arguments (sorted keys, compact) — what an approval is bound to.
[[nodiscard]] std::string args_digest(const Json& args);

}   // namespace astrala::feat_agent
