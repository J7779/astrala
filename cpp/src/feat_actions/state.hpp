// Private: the feature's shared state (features/actions.py STATE) and the store (actions.Store).
#pragma once

#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "astrala/app/context.hpp"
#include "astrala/app/feature.hpp"
#include "astrala/db/database.hpp"
#include "astrala/db/value.hpp"
#include "astrala/app/principal.hpp"
#include "astrala/app/services.hpp"
#include "astrala/app/tool.hpp"
#include "astrala/feat_actions/api.hpp"
#include "engine.hpp"

namespace astrala::feat_actions {

inline constexpr std::string_view kToolAction = "call_action", kToolHandoff = "ask_agent";
inline constexpr int kMaxHandoffDepth = 2;
inline constexpr std::size_t kMaxHandoffTargets = 10;
inline constexpr int kRunTimeoutSeconds = 600;
inline constexpr int kConcurrentTriggerRuns = 2;      // STATE["sem"] = asyncio.Semaphore(2)
inline constexpr int kMaxQueuedRuns = 3;              // start_run: running >= 3 -> 429
inline constexpr int kTickSeconds = 20;               // STATE.get("tick", 20)
inline constexpr std::size_t kMaxPromptActions = 60;
inline constexpr std::size_t kOpenapiBodyBytes = 1'572'864;   // svc._read_body(request, 1.5)
inline constexpr std::size_t kMaxImportOps = 50;
inline constexpr std::size_t kMaxCandidates = 200;
inline constexpr std::size_t kMaxErrorChars = 2000;
inline constexpr std::size_t kMaxPauseChars = 300;

// actions.Store over svc.db(): every read and write is scoped to an account.
class Store {
public:
    explicit Store(db::Database& db) : db_(db) {}
    [[nodiscard]] Result<Json> connections(std::string_view user, bool include_deployment = true);
    [[nodiscard]] Result<std::optional<Json>> connection(std::string_view user, std::string_view cid, bool write = false,
                                                         bool is_admin = false);
    [[nodiscard]] Result<Json> save_connection(std::string_view user, const Json& clean, std::string_view cid, std::string_view scope, double now);
    [[nodiscard]] Status delete_connection(std::string_view cid);
    [[nodiscard]] Result<Json> actions(std::string_view agent_id, std::optional<std::string_view> user);
    [[nodiscard]] Result<std::optional<Json>> action(std::string_view aid);
    [[nodiscard]] Result<Json> save_action(std::string_view user, std::string_view agent_id, const Json& clean, std::string_view aid, double now);
    [[nodiscard]] Status delete_action(std::string_view aid);

private:
    db::Database& db_;
};

// The shared state of one installed feature.
class State final : public ActionsService, public std::enable_shared_from_this<State> {
public:
    State(app::Services& svc, Net net);
    ~State() override;
    State(const State&) = delete;
    State& operator=(const State&) = delete;

    app::Services& svc;
    Net net;
    std::unique_ptr<Vault> vault_ptr;
    Store store;
    RateLimiter hook_fail{kWebhookFailsPerMinute};
    RateLimiter hook_global{kWebhookGlobalPerMinute};
    RateLimiter hook_trigger{kWebhookPerMinute};
    ReplayCache hook_seen{kSignatureWindow};

    [[nodiscard]] bool server() const noexcept;
    [[nodiscard]] double now() const noexcept;

    // ---- ActionsService
    [[nodiscard]] Result<Json> call_action(const app::Principal& caller, std::string_view agent_id, std::string_view action_name,
                                           const Json& args, std::stop_token stop) override;
    [[nodiscard]] std::expected<std::string, app::HttpError> fire_trigger(std::string_view trigger_id, std::string_view source,
                                                                          std::optional<std::string> payload) override;
    [[nodiscard]] Vault& vault() noexcept override { return *vault_ptr; }

    // ---- helpers shared by routes and tools
    // The account's public record from feat_auth (Users.get: id, email, name, role, disabled), or nullopt.
    [[nodiscard]] std::optional<Json> account(std::string_view user_id);
    // The principal a trigger run acts as (server mode: an enabled account with a known role, Via::run; local mode:
    // the local owner).
    [[nodiscard]] std::optional<app::Principal> principal_for(std::string_view user_id);
    // Whether the account exists, is enabled and is an admin (the deployment-connection author rule).
    [[nodiscard]] bool enabled_admin(std::string_view user_id);
    [[nodiscard]] Json handoff_targets(std::string_view agent_id, const app::Principal* principal);
    [[nodiscard]] Json usable_actions(std::string_view agent_id, std::string_view user);
    [[nodiscard]] bool tool_is_host(std::string_view name) const;
    [[nodiscard]] bool may_grant_host(const app::Principal* principal) const;
    [[nodiscard]] Json trigger_policy(const app::Principal& principal, const Json& agent, const Json& base,
                                      const std::vector<std::string>& preapproved, const std::vector<std::string>& tools) const;
    [[nodiscard]] std::optional<std::string> trigger_block(const Json& trig, const Json* agent, const app::Principal* principal,
                                                           const std::vector<std::string>* tools);
    void pause(std::string_view tid, std::string_view reason);
    [[nodiscard]] std::expected<std::string, app::HttpError> start_run(const Json& trig, std::string_view source,
                                                                       std::optional<std::string> payload);
    void execute_run(const Json& trig, const std::string& rid, const std::optional<std::string>& payload, std::stop_token stop);
    void tick(std::stop_token stop);
    void owner_gone(std::string_view user_id, bool deleted);
    [[nodiscard]] Result<Json> run_action(const Json& action, const Json& conn_row, const Json& args, std::string_view actor,
                                          std::stop_token stop);

    // The actions `run` may call: the agent's usable actions; inside a hand-off started by ask_agent, only those whose
    // upstream operation (connection, method, path) the calling run could also call.
    [[nodiscard]] Json run_actions(const app::RunContext& run);
    // The operation key of an action (connection id, method, path).
    [[nodiscard]] static std::string op_key(const Json& action);
    // The hand-off key of a run: its account, chat and the call id that started (or would start) a nested run.
    [[nodiscard]] static std::string nested_key(const app::RunContext& run, std::string_view call_id);
    // Records what a nested run under `key` may call; the grant is removed when the returned holder is destroyed.
    class NestedGrant {
    public:
        NestedGrant(State& s, std::uint64_t id) : s_(&s), id_(id) {}
        NestedGrant(const NestedGrant&) = delete;
        NestedGrant& operator=(const NestedGrant&) = delete;
        ~NestedGrant() { s_->drop_grant(id_); }

    private:
        State* s_;
        std::uint64_t id_;
    };
    [[nodiscard]] std::unique_ptr<NestedGrant> grant_nested(std::string key, std::set<std::string> ops);
    // The operations a nested run under `key` may call (intersection when two grants share a key), or nullopt.
    [[nodiscard]] std::optional<std::set<std::string>> nested_ops(const std::string& key) const;
    void drop_grant(std::uint64_t id) noexcept;

    // Trigger-run concurrency (the asyncio semaphore of 2).
    [[nodiscard]] bool acquire_slot(std::stop_token stop);
    void release_slot();

    [[nodiscard]] std::size_t active_runs() const;

private:
    mutable std::mutex mu_;          // guards grants_, next_grant_, slots_, active_
    std::condition_variable_any cv_;
    std::map<std::uint64_t, std::pair<std::string, std::set<std::string>>> grants_;
    std::uint64_t next_grant_ = 1;
    int slots_ = kConcurrentTriggerRuns;
    std::size_t active_ = 0;
};

// tools.BUILTIN: name, label (spec[3]) and whether it needs approval (spec[2]).
struct BuiltinTool {
    std::string_view name, label;
    bool needs_approval;
};
inline constexpr BuiltinTool kBuiltinTools[] = {
    {"read_file", "Read file", false},   {"write_file", "Write file", true},   {"edit_file", "Edit file", true},
    {"list_directory", "List directory", false}, {"glob", "Find files", false}, {"grep", "Search files", false},
    {"run_command", "Terminal", true},   {"web_search", "Web search", false},  {"web_fetch", "Web fetch", true}};

// An act_triggers row as JSON, with "_has_hmac" for the hmac_blob column (blobs are not in row_json).
[[nodiscard]] Json trigger_row_json(const db::Row& row);

// Provides feat_mcp::SecretVault (optional/mcp_vault.cpp; only in builds that have feat_mcp).
[[nodiscard]] Status provide_mcp_vault(const std::shared_ptr<State>& state);

// Routes (routes.cpp), tools (tools.cpp).
[[nodiscard]] Status install_routes(app::Routes& routes, const std::shared_ptr<State>& state);
[[nodiscard]] Status install_tools(const std::shared_ptr<State>& state);

// Python's ID_RE.
[[nodiscard]] inline bool id_ok(std::string_view s) noexcept { return valid_id(s); }
}   // namespace astrala::feat_actions
