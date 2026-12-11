// Agent tools and the agent loop seams. CONTRACT header (lead): ports the tool part of astrala/agent.py (ToolSpec,
// RunContext, register_tool, build_tools rules, hooks, prompt parts, turn handlers) so that feature packages can add
// tools without the agent package. WP-06 implements ToolRegistry and AgentLoop. See ARCHITECTURE §7.2.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/app/events.hpp"
#include "astrala/app/context.hpp"
#include "astrala/app/policy.hpp"
#include "astrala/app/principal.hpp"
#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::app {

class Context;
struct HttpError;

// Where a tool comes from (ToolSpec.kind).
enum class ToolKind : std::uint8_t { builtin, internal, extra, mcp, custom };

// The state of one run as tools see it (agent.RunContext). Owned by the run thread; tools get a reference that is
// valid for the duration of the call only.
class RunContext {
public:
    RunContext() = default;
    RunContext(const RunContext&) = delete;
    RunContext& operator=(const RunContext&) = delete;
    virtual ~RunContext() = default;

    [[nodiscard]] virtual const std::string& session_id() const noexcept = 0;   // empty for temporary chats
    [[nodiscard]] virtual const std::string& agent_id() const noexcept = 0;     // "default" when none
    [[nodiscard]] virtual const Json& agent() const noexcept = 0;               // the agent object or null
    [[nodiscard]] virtual const Json& settings() const noexcept = 0;            // effective settings of this run
    [[nodiscard]] virtual std::string_view mode() const noexcept = 0;           // "plan" | "ask" | "auto"
    [[nodiscard]] virtual const std::string& cwd() const noexcept = 0;
    [[nodiscard]] virtual const std::string& model_id() const noexcept = 0;
    [[nodiscard]] virtual const std::string& user() const noexcept = 0;          // account the run belongs to
    [[nodiscard]] virtual const Principal* principal() const noexcept = 0;       // null for system runs
    [[nodiscard]] virtual const ToolPolicy* policy() const noexcept = 0;         // null = everything (local mode)
    [[nodiscard]] virtual const Json& channel() const noexcept = 0;              // published-agent channel or null
    [[nodiscard]] virtual int depth() const noexcept = 0;                        // 0 = main loop, 1 = subagent
    [[nodiscard]] virtual const std::string& parent() const noexcept = 0;        // delegate call id of a subagent
    [[nodiscard]] virtual bool temporary() const noexcept = 0;                   // nothing about it is stored
    // RunContext.host_ok: may this run touch the server's files at all?
    [[nodiscard]] virtual bool host_ok(std::string_view tool) const noexcept = 0;
    // RunContext.send: publishes an event (adds "parent" for subagents).
    virtual bool send(Event event) = 0;
    // Asks the person (approval card) and waits; returns "allow" | "always" | "deny" (resolve_permission).
    [[nodiscard]] virtual Result<std::string> ask_permission(const Json& call, const Json& suggestions) = 0;
    [[nodiscard]] virtual std::stop_token stop_token() const noexcept = 0;
    // RunContext.owner_cols(): {"user_id", "channel", "end_user"} for metric rows.
    [[nodiscard]] virtual Json owner_columns() const = 0;
    // RunContext.sources (additive, WP-06 follow-up): the knowledge excerpts already shown in this run, in order, so a
    // tool numbers its own excerpts after them ([offset + 1], ...). Default: none.
    [[nodiscard]] virtual Json sources() const { return Json::array(); }
    // ctx.sources = ctx.sources + items: appends excerpts and returns how many there were before (the offset).
    // Default: nothing is kept, offset 0.
    virtual std::size_t add_sources(const Json& items) {
        (void)items;
        return 0;
    }
};

// A tool result: the text the model sees, optional UI metadata (diff, checkpoint, files...), error flag.
struct ToolResult {
    std::string text;
    Json meta;                 // null when none
    bool is_error = false;
};

using ToolHandler = std::function<Result<ToolResult>(const Json& args, RunContext& run)>;

// One registered tool (Agent.register_tool + ToolSpec). Approval class: `needs_approval` (or `needs_approval_fn`
// per run) decides whether an Ask-mode run shows a card; `read_only` tools are the only ones in Plan mode; `host`
// tools act on the server machine and need an explicit grant in server mode.
struct ToolDef {
    Json schema;               // OpenAI function format {"type":"function","function":{"name","description","parameters"}}
    std::string label;
    ToolKind kind = ToolKind::extra;
    std::string source = "astrala";     // built-in | astrala | custom | <mcp server name>
    bool read_only = true;
    bool needs_approval = false;
    bool host = false;
    std::function<bool(const RunContext&)> needs_approval_fn;   // optional, overrides needs_approval
    std::function<bool(const RunContext&)> available;           // optional; false hides the tool for this run
    ToolHandler handler;
    [[nodiscard]] std::string_view name() const noexcept;       // schema.function.name
};

// Tools of the whole process. Registration during startup only; lookups thread-safe afterwards.
class ToolRegistry {
public:
    ToolRegistry() = default;
    ToolRegistry(const ToolRegistry&) = delete;
    ToolRegistry& operator=(const ToolRegistry&) = delete;
    virtual ~ToolRegistry() = default;

    // Adds or replaces a tool by name. "invalid" when the schema has no function name.
    [[nodiscard]] virtual Status add(ToolDef tool) = 0;
    // Every tool with UI metadata (Agent.available_tools: name, label, source, needs_approval, read_only, enabled,
    // host, description).
    [[nodiscard]] virtual Json describe(const Json& disabled_tools) const = 0;
    [[nodiscard]] virtual const ToolDef* find(std::string_view name) const noexcept = 0;
};

// Seams the agent loop offers to features (agent.prompt_parts, hooks, turn_handlers).
using PromptPart = std::function<std::optional<std::string>(const RunContext& run, const Json& request)>;
// pre_tool: a returned reason blocks the call.
using PreToolHook = std::function<std::optional<std::string>(RunContext& run, std::string_view tool, const Json& args)>;
// post_tool: may return replacement text for what the model sees.
using PostToolHook = std::function<std::optional<std::string>(RunContext& run, std::string_view tool, const Json& args,
                                                              const ToolResult& result)>;
using SessionHook = std::function<void(RunContext& run)>;
// A turn handler answers a whole turn (topic flows); true = handled, the model is not called.
using TurnHandler = std::function<Result<bool>(RunContext& run, const Json& request, const Json& client_messages)>;

// The agent loop (agent.Agent) as other packages use it.
class AgentLoop {
public:
    AgentLoop() = default;
    AgentLoop(const AgentLoop&) = delete;
    AgentLoop& operator=(const AgentLoop&) = delete;
    virtual ~AgentLoop() = default;

    // server._prepare_run: binds a chat request to the caller (ownership, quotas, tool policy, shared-agent
    // restrictions); strips client keys starting with "_". Errors carry the Python status and text.
    [[nodiscard]] virtual std::expected<Json, HttpError> prepare(const Context& ctx, Json body) = 0;
    // The same binding for a principal outside a request (background runs, published agents, tests).
    [[nodiscard]] virtual std::expected<Json, HttpError> prepare_for(const Principal& principal, Json body) = 0;
    // Agent.run / Agent.compact: executes on the calling (run) thread, publishing events.
    [[nodiscard]] virtual Status run(const Json& prepared, const EmitFn& emit, std::stop_token stop) = 0;
    [[nodiscard]] virtual Status compact(const Json& prepared, const EmitFn& emit, std::stop_token stop) = 0;
    // POST /api/permission. False when no such pending call or another account owns it.
    virtual bool resolve_permission(std::string_view call_id, std::string_view decision, const Principal& caller,
                                    const Json& rule) = 0;

    // Registration (startup only).
    virtual void add_prompt_part(PromptPart part) = 0;
    virtual void add_pre_tool_hook(PreToolHook hook) = 0;
    virtual void add_post_tool_hook(PostToolHook hook) = 0;
    virtual void add_session_start_hook(SessionHook hook) = 0;
    virtual void add_session_stop_hook(SessionHook hook) = 0;
    virtual void add_turn_handler(TurnHandler handler) = 0;
    // A check run before every run starts (licence gate, ARCHITECTURE §14); an Error refuses the run.
    virtual void add_before_run(std::function<Status(const Json& prepared)> check) = 0;
};

}   // namespace astrala::app
