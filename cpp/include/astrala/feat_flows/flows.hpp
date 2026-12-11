// WP-13 feat_flows: topic flows (conversation graphs stored with a studio agent, `agent["flows"]`).
// Python reference: astrala/flows.py (model, validation, expression language, templates, entities, intent parsing,
// state, FlowRun interpreter, stricter_mode) and astrala/features/flows.py (routes, StateStore table, resolver).
//
// Everything here is data-only: an expression can read variables and call the 13 listed functions, nothing else
// (no attribute access, no indexing, no file or environment access, no code). Values a step produces are inserted
// into later text as data in one pass: they are never parsed again and cannot change the flow's structure.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <set>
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

namespace astrala::feat_flows {

// ------------------------------------------------------------------------------------------------ limits (Python)
inline constexpr std::size_t kMaxFlows = 50;               // MAX_FLOWS
inline constexpr std::size_t kMaxNodes = 100;              // MAX_NODES
inline constexpr std::size_t kMaxBranches = 10;            // MAX_BRANCHES
inline constexpr std::int64_t kMaxStepsPerTurn = 50;       // MAX_STEPS_PER_TURN
inline constexpr std::size_t kMaxExprChars = 500;          // MAX_EXPR_CHARS (code points)
inline constexpr int kMaxExprDepth = 32;                   // MAX_EXPR_DEPTH
inline constexpr int kMaxEvalOps = 2000;                   // MAX_EVAL_OPS
inline constexpr std::size_t kMaxText = 8000;              // MAX_TEXT (code points)
inline constexpr std::size_t kMaxVars = 100;               // MAX_VARS
inline constexpr double kMaxNumber = 1e15;                 // MAX_NUMBER
inline constexpr std::size_t kIntentCache = 256;           // INTENT_CACHE
inline constexpr std::size_t kMaxListItems = 50;           // a list literal / stored list
inline constexpr std::size_t kMaxListConcat = 200;         // list + list
inline constexpr std::size_t kMaxFuncArgs = 4;
inline constexpr std::size_t kMatchChars = 4000;           // features/flows match route: text[:4000]
inline constexpr int kStateDays = 30;                      // features/flows STATE_DAYS
inline constexpr std::size_t kMaxToolArgsJson = 20000;     // clean_node: json.dumps(args) longer -> {}

// NODE_TYPES, ENTITIES, SYSTEM_KINDS, SYSTEM_VARS, FUNCTIONS, DEFAULT_ESCALATE_PHRASES (Python order).
[[nodiscard]] const std::vector<std::string>& node_types();
[[nodiscard]] const std::vector<std::string>& entities();
[[nodiscard]] const std::vector<std::string>& system_kinds();
[[nodiscard]] const std::vector<std::string>& system_vars();
[[nodiscard]] const std::vector<std::string>& functions();

// ------------------------------------------------------------------------------------------------ expressions
// A parsed expression (the Python tuple tree). Error code "expr" carries ExprError's text; "flow" FlowError's.
struct Expr {
    enum class Kind : std::uint8_t { lit, var, list, not_, neg, and_, or_, bin, call };
    Kind kind = Kind::lit;
    Json value;                 // lit
    std::string name;           // var name, function name, or binary operator
    std::vector<Expr> kids;
};
using Lookup = std::function<Json(std::string_view name)>;

// parse_expr: the tree or Error{"expr", Python's text}.
[[nodiscard]] Result<Expr> parse_expr(std::string_view src);
// evaluate: the value or Error{"expr", text}. `lookup` returns null for an unset variable.
[[nodiscard]] Result<Json> evaluate(const Expr& tree, const Lookup& lookup);
// eval_expr = evaluate(parse_expr(src)).
[[nodiscard]] Result<Json> eval_expr(std::string_view src, const Lookup& lookup);
// expr_vars: every variable an expression reads.
[[nodiscard]] std::set<std::string> expr_vars(const Expr& tree);

// to_text / _truthy as Python (yes/no for booleans, integral floats without ".0", lists joined with ", ").
[[nodiscard]] std::string to_text(const Json& v);
[[nodiscard]] bool truthy(const Json& v);

// ------------------------------------------------------------------------------------------------ templates
// template_vars: {name}, {global.name}, {sys.name} names in a text.
[[nodiscard]] std::set<std::string> template_vars(std::string_view text);
// render: one pass; inserted values are never scanned again; at most 2 * MAX_TEXT code points.
[[nodiscard]] std::string render(std::string_view text, const Lookup& lookup);
// render_value: a field that is exactly one {var} keeps the variable's type (tool arguments).
[[nodiscard]] Json render_value(const Json& value, const Lookup& lookup);

// ------------------------------------------------------------------------------------------------ entities
struct Date {
    int y = 1970, m = 1, d = 1;
};
// extract(entity, text, options, pattern, today): (ok, value) as Python.
[[nodiscard]] std::pair<bool, Json> extract(std::string_view entity, std::string_view text, const Json& options,
                                            std::string_view pattern, Date today);
[[nodiscard]] Date local_today();

// ------------------------------------------------------------------------------------------------ model
// clean_node / clean_flow / clean_flows. An Error{"internal"} stands for the TypeError Python raises on some
// hostile shapes (for example "nodes": {} or "nodes": 5); the route then answers 500 as FastAPI does.
[[nodiscard]] Result<Json> clean_node(const Json& n);              // null for "not a node"
[[nodiscard]] Result<Json> clean_flow(const Json& f);              // null for "not a flow"
[[nodiscard]] Result<Json> clean_flows(const Json& raw);
// edges: (label, target) of each outgoing connection.
[[nodiscard]] std::vector<std::pair<std::string, std::string>> edges(const Json& node);
// validate_flow / validate_flows: [{flow, node, level, message}] in Python's order.
[[nodiscard]] Result<Json> validate_flow(const Json& flow, const Json& flows);
[[nodiscard]] Result<Json> validate_flows(const Json& flows);
// runnable: enabled flows without errors, by id (object, Python dict order).
[[nodiscard]] Json runnable(const Json& flows);
// default_system_flows: {"escalate": ..., "error": ...}.
[[nodiscard]] const Json& default_system_flows();
// The GET/PUT payload of the routes: {flows, errors, defaults, meta}.
[[nodiscard]] Result<Json> payload(const Json& flows);

// ------------------------------------------------------------------------------------------------ intent
[[nodiscard]] Json intent_prompt(const Json& candidates, std::string_view text);
// parse_intent: (1-based flow number or 0, confidence).
[[nodiscard]] std::pair<std::int64_t, double> parse_intent(std::string_view reply, std::int64_t count);

// ------------------------------------------------------------------------------------------------ state
[[nodiscard]] Json new_state();
// clean_state: a stored or client-sent state checked against `flows` (object id -> flow).
[[nodiscard]] Json clean_state(const Json& raw, const Json& flows);
// stricter_mode: plan < ask < auto; unknown counts as ask.
[[nodiscard]] std::string stricter_mode(std::string_view a, std::string_view b);

// The key of a conversation's state (StateStore._key): nullopt for temporary chats / ids that are not plain.
struct StateKey {
    std::string user, session, agent;
};
[[nodiscard]] std::optional<StateKey> state_key(std::string_view user, std::string_view session_id, bool temporary,
                                                std::string_view agent_id);

// StateStore over the flow_state table (thread-safe: the Database serialises).
class StateStore {
public:
    explicit StateStore(db::Database* db) noexcept : db_(db) {}
    // The stored state (parsed) or null.
    [[nodiscard]] Json load(const StateKey& key) const;
    // Stores or (empty state) deletes. `now` = time.time().
    [[nodiscard]] Status save(const StateKey& key, const Json& state, double now);
    // Deletes rows older than `cutoff`; returns how many there were.
    [[nodiscard]] std::int64_t purge(double cutoff);

private:
    db::Database* db_;
};
// CREATE TABLE flow_state (StateStore.SCHEMA verbatim).
[[nodiscard]] std::string_view state_schema() noexcept;
// True when a state saves as "nothing" (no flow, no globals, no agent).
[[nodiscard]] bool state_empty(const Json& state);

// ------------------------------------------------------------------------------------------------ interpreter
// What a flow turn needs from the agent run it answers (FlowRun's ctx + agent). The server adapter implements it
// over app::RunContext and the agent package's FlowAgentBridge (bridge.hpp); tests implement it directly.
class FlowHost {
public:
    FlowHost() = default;
    FlowHost(const FlowHost&) = delete;
    FlowHost& operator=(const FlowHost&) = delete;
    virtual ~FlowHost() = default;

    virtual void send(Json event) = 0;                                  // ctx.send
    [[nodiscard]] virtual const Json& agent() const = 0;                // ctx.agent (null when none)
    [[nodiscard]] virtual std::string agent_id() const = 0;             // ctx.agent_id
    [[nodiscard]] virtual std::string agent_name() const = 0;           // ctx.agent_name
    [[nodiscard]] virtual std::string user() const = 0;                 // ctx.user ("" = local owner)
    [[nodiscard]] virtual std::string session_id() const = 0;
    [[nodiscard]] virtual bool temporary() const = 0;
    [[nodiscard]] virtual Json channel() const = 0;                     // null outside published runs
    [[nodiscard]] virtual int depth() const = 0;
    [[nodiscard]] virtual std::string parent() const = 0;
    [[nodiscard]] virtual bool prefix_mode() const = 0;                 // ctx.prefix_mode set (continue / prefill)
    [[nodiscard]] virtual std::string model_id() const = 0;
    [[nodiscard]] virtual Json policy() const = 0;                      // ctx.policy (null = no restriction)
    [[nodiscard]] virtual std::string mode() const = 0;                 // ctx.mode
    [[nodiscard]] virtual bool tools_enabled() const = 0;               // ctx.settings["tools_enabled"]
    [[nodiscard]] virtual std::stop_token stop() const = 0;

    // Agent.build_tools(ctx): names of the tools this run may call (permission mode, roles, policy applied).
    [[nodiscard]] virtual std::vector<std::string> tool_names() = 0;
    struct CallResult {
        std::string text;
        bool is_error = false;
        Json meta;
    };
    // Agent._run_call: permission mode, approvals, roles, rules and audit apply.
    [[nodiscard]] virtual CallResult run_call(const Json& call) = 0;
    // Agent._generate(ctx, messages, {}, step, topic=label): streams the reply; nullopt = the model could not answer.
    [[nodiscard]] virtual std::optional<Json> generate(const Json& messages, std::int64_t step, std::string_view topic) = 0;
    // The knowledge part of a generate node: {"sources": public_sources, "context": format_context} or null.
    [[nodiscard]] virtual Json knowledge(std::string_view query) = 0;
    // FlowRun._quiet: one short model call the user does not see; "" on any error.
    [[nodiscard]] virtual std::string quiet(const Json& messages) = 0;
    // resolver: the agent a flow may hand the conversation to (with "_handoff_policy" when one applies), or null.
    [[nodiscard]] virtual Json resolve_agent(std::string_view agent_id) = 0;
    // Applies a hand-off: the run continues as `target` with `policy` (already narrowed), `mode`, `tools_enabled`,
    // and no "always allow" answers. False when the run cannot switch agents (then the hand-off fails closed).
    [[nodiscard]] virtual bool switch_agent(const Json& target, const Json& policy, std::string_view mode, bool tools_enabled) = 0;
    // self.req["topic_state"] = None: the older topic engine must not read or clear flow state.
    virtual void forget_topic_state() = 0;
};

// FlowRun._prepare: runnable flows by id (+ the default system flows not overridden), system kind -> flow, and
// the ids of the topic (non-system) flows in order.
struct Prepared {
    Json flows = Json::object();
    Json system = Json::object();
    std::vector<std::string> topic_ids;
};
[[nodiscard]] Prepared prepare_flows(const Json& cleaned_flows);
// FlowRun.match: (flow, trigger text) of the phrase / pattern trigger a message hits (escalate included).
[[nodiscard]] std::optional<std::pair<Json, std::string>> match_prepared(const Prepared& p, std::string_view text);
// The /match route's answer {flow, name, trigger} for an agent's raw flows (no model call).
[[nodiscard]] Result<Json> match_flow(const Json& agent, std::string_view text);

// The state store a FlowRun uses: the DB (when the key is plain) or the client's topic_state (temporary chats).
struct FlowStorage {
    StateStore* store = nullptr;        // null: always the client's topic_state
};

// One turn of flows for one conversation (FlowRun). turn() returns true when a flow answered the turn, false when
// the normal agent loop should answer.
class FlowRun {
public:
    FlowRun(FlowHost& host, const Json& request, FlowStorage storage, std::optional<Date> today = std::nullopt);
    [[nodiscard]] bool turn(const Json& client_messages);
    // The result of the last turn's state (for tests).
    [[nodiscard]] const Json& state() const noexcept { return state_; }
    // FlowRun._switch_agent's decision without applying it: (policy, mode, tools_enabled) for `target`.
    struct Handoff {
        Json policy;
        std::string mode;
        bool tools_enabled = true;
    };
    [[nodiscard]] static Handoff handoff_terms(const Json& current_policy, std::string_view current_mode,
                                               bool current_tools_enabled, const Json& target);

private:
    enum class Outcome : std::uint8_t { wait, agent, end, end_conversation };
    void trace(std::string_view event, Json kw);
    void say(const std::string& text);
    [[nodiscard]] Json lookup(std::string_view name) const;
    [[nodiscard]] Json system_vars() const;
    [[nodiscard]] Status assign(const std::string& name, Json value);
    [[nodiscard]] std::pair<Json, bool> intent(const std::string& text);
    [[nodiscard]] bool start(const Json& flow, const std::string& trigger);
    [[nodiscard]] bool run(const Json& flow, const std::string& node_id, std::optional<std::string> answer);
    [[nodiscard]] Result<Outcome> execute(Json flow, std::string node_id, std::optional<std::string> answer);
    [[nodiscard]] Result<bool> tool(const Json& node);
    [[nodiscard]] Status generate(const Json& node);
    [[nodiscard]] bool switch_agent(const Json& target);
    void clear_flow();
    [[nodiscard]] Json load_state() const;
    void save();

    FlowHost* host_;
    Json req_;
    FlowStorage storage_;
    std::optional<Date> today_;
    std::int64_t steps_ = 0;
    bool started_ = false;
    std::string user_text_, label_;
    Json state_;
    Prepared p_;
};

// The intent cache (process-wide, at most INTENT_CACHE entries; thread-safe). Exposed for tests.
void clear_intent_cache();
[[nodiscard]] std::size_t intent_cache_size();

}   // namespace astrala::feat_flows
