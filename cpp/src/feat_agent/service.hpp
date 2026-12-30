// Private: the AgentLoop / ToolRegistry implementations of feat_agent (agent.Agent).
#pragma once

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <span>
#include <stop_token>
#include <string>
#include <vector>

#include "astrala/app/feature.hpp"
#include "astrala/app/services.hpp"
#include "astrala/app/tool.hpp"
#include "astrala/feat_agent/agent.hpp"
#include "astrala/feat_agent/run_seams.hpp"
#include "astrala/feat_agent/studio.hpp"
#include "astrala/feat_agent/subagents.hpp"
#include "astrala/feat_agent/tools.hpp"
#include "astrala/feat_flows/bridge.hpp"

namespace astrala::feat_agent {

inline constexpr std::chrono::hours kApprovalTimeout{6};   // an unanswered card is denied after this

// Network seams for the web tools in tests (never provided in production).
struct ToolNetwork {
    std::shared_ptr<netclient::Resolver> resolver;
    std::shared_ptr<netclient::TestSeam> test;
    std::string search_url;
};

// agent.Agent.extra_tools + the describe() of available_tools.
class ToolRegistryImpl final : public app::ToolRegistry {
public:
    explicit ToolRegistryImpl(app::Services& svc) : svc_(&svc) {}
    [[nodiscard]] Status add(app::ToolDef tool) override;
    [[nodiscard]] Json describe(const Json& disabled_tools) const override;
    [[nodiscard]] const app::ToolDef* find(std::string_view name) const noexcept override;
    [[nodiscard]] std::vector<std::shared_ptr<const app::ToolDef>> all() const;

private:
    app::Services* svc_;
    mutable std::mutex mu_;   // guards tools_ (registration at startup, reads afterwards)
    std::vector<std::shared_ptr<const app::ToolDef>> tools_;
};

class RunCtx;
struct Spec;
struct GuardState;   // the RunFilter of one run and its lock (loop.cpp)
using Specs = std::vector<std::pair<std::string, Spec>>;

class AgentService final : public app::AgentLoop {
public:
    AgentService(app::Services& svc, std::shared_ptr<ToolRegistryImpl> tools, std::shared_ptr<StudioStore> studio);
    ~AgentService() override;

    [[nodiscard]] std::expected<Json, app::HttpError> prepare(const app::Context& ctx, Json body) override;
    [[nodiscard]] std::expected<Json, app::HttpError> prepare_for(const app::Principal& principal, Json body) override;
    [[nodiscard]] Status run(const Json& prepared, const app::EmitFn& emit, std::stop_token stop) override;
    [[nodiscard]] Status compact(const Json& prepared, const app::EmitFn& emit, std::stop_token stop) override;
    bool resolve_permission(std::string_view call_id, std::string_view decision, const app::Principal& caller,
                            const Json& rule) override;
    void add_prompt_part(app::PromptPart part) override;
    void add_pre_tool_hook(app::PreToolHook hook) override;
    void add_post_tool_hook(app::PostToolHook hook) override;
    void add_session_start_hook(app::SessionHook hook) override;
    void add_session_stop_hook(app::SessionHook hook) override;
    void add_turn_handler(app::TurnHandler handler) override;
    void add_before_run(std::function<Status(const Json& prepared)> check) override;

    // agent.available_tools (GET /api/tools before the role filter).
    [[nodiscard]] Json available_tools() const;
    [[nodiscard]] ApprovalBroker& broker() noexcept { return broker_; }
    [[nodiscard]] StudioStore& studio() noexcept { return *studio_; }
    // The tools a run gets (Agent.build_tools). Public for tests.
    [[nodiscard]] Specs build_tools(const RunCtx& ctx, const Json* only = nullptr) const;

    // Internals used by RunCtx.
    [[nodiscard]] std::string ask(RunCtx& ctx, const Json& call, const Json& suggestions);
    // RunBridge (run_seams.hpp): Agent._approve for a package action on the current call's card; in-loop nested run.
    [[nodiscard]] Approval approve_package(RunCtx& ctx, std::string_view name, const Json& args, bool every_time);
    [[nodiscard]] Result<NestedResult> run_nested(RunCtx& ctx, const NestedRun& spec);

private:
    friend class RunCtx;
    friend class FlowBridge;   // feat_flows::FlowAgentBridge over this loop's own members (loop.cpp)
    // The flows bridge's quiet intent call and agent switch (loop.cpp).
    [[nodiscard]] std::string quiet(RunCtx& ctx, const Json& messages);
    [[nodiscard]] bool switch_agent(RunCtx& ctx, const Json& target, const Json& policy, std::string_view mode, bool tools_enabled);
    struct Hooks {
        std::vector<app::PromptPart> prompt_parts;
        std::vector<app::PreToolHook> pre_tool;
        std::vector<app::PostToolHook> post_tool;
        std::vector<app::SessionHook> session_start, session_stop;
        // Boxed: libc++ ADL on iterators of vector<function<expected<...>(...)>> recurses in expected's operator==.
        struct TurnBox {
            app::TurnHandler fn;
        };
        std::vector<TurnBox> turn_handlers;
        std::vector<std::function<Status(const Json&)>> before_run;
    };
    [[nodiscard]] Hooks hooks() const;
    [[nodiscard]] std::unique_ptr<RunCtx> context(const Json& req, app::EmitFn emit, std::stop_token stop);
    [[nodiscard]] Result<std::string> ensure_model(RunCtx& ctx, const std::string& wanted);
    void run_turn(RunCtx& ctx, const Json& req, const Json& client_messages);
    std::string loop(RunCtx& ctx, Json& messages, const Specs& tools);
    struct Generated {
        Json assistant;
        std::vector<Json> calls;
        Json stats;
    };
    [[nodiscard]] std::optional<Generated> generate(RunCtx& ctx, Json& messages, const Specs& tools, std::int64_t step,
                                                    const std::string& topic = {}, const Json* params = nullptr);
    struct CallResult {
        std::string text;
        bool is_error = false;
        Json meta;
    };
    // `plan`: the room of a subagent that runs beside others (delegate only).
    CallResult run_call(RunCtx& ctx, const Json& call, const Specs& tools, const SubagentPlan* plan = nullptr);
    std::pair<std::string, std::string> approve(RunCtx& ctx, const Json& call, const Spec& spec, bool every_time = false);
    // The RunGuard seam (run_seams.hpp): the run's filter (null = not guarded), or an Error (refuse).
    [[nodiscard]] Result<std::shared_ptr<GuardState>> begin_guard(const Json& req) const;
    CallResult delegate(RunCtx& ctx, const Json& call, const Json& args, const SubagentPlan* plan = nullptr);
    // The model a subagent runs on: its own, else the caller's.
    [[nodiscard]] std::string subagent_model(const RunCtx& ctx, const Json& sub) const;
    // Runs consecutive `delegate` calls of one reply, as many at a time as the model has room for; `finish` gets the
    // results in call order, on the calling thread. False = the run was stopped.
    bool run_delegates(RunCtx& ctx, std::span<const Json> calls, const Specs& tools,
                       const std::function<void(const Json& call, CallResult result)>& finish);
    [[nodiscard]] std::unique_ptr<PoolLedger::Share> reserve_subagents(RunCtx& ctx, const std::string& model, int want, const Json& first_call);
    std::string todo(RunCtx& ctx, const Json& args);
    std::string knowledge_tool(RunCtx& ctx, const Json& args);
    Json retrieve(RunCtx& ctx, const std::string& query);
    void run_script(RunCtx& ctx, const Json& topic, const Json& state, const std::string& user_text);
    std::pair<std::string, Json> system_prompt(RunCtx& ctx, const Json& req, bool with_tools, const std::string* summary);
    std::pair<Json, Json> build_messages(const Json& client_messages, const std::string& system, RunCtx& ctx, bool vision, bool audio_ok);
    void apply_options(RunCtx& ctx, Json& messages);
    void save_session(RunCtx& ctx, const Json& req, const Recorder& recorder);
    void audit(RunCtx& ctx, std::string_view name, std::string_view source, const Json& args, std::string_view decision,
               std::string_view how, bool ok, double duration = 0, std::size_t size = 0);
    void record_reply(RunCtx& ctx, const Json& stats, std::int64_t step, std::size_t n_calls);
    [[nodiscard]] bool offline() const;
    [[nodiscard]] bool offline_blocked(std::string_view name, const Spec* spec) const;
    [[nodiscard]] Json subagents_for(const RunCtx& ctx) const;
    [[nodiscard]] ToolEnv tool_env(RunCtx& ctx) const;
    [[nodiscard]] SessionSink* sessions() const;
    [[nodiscard]] PermissionRules* rules() const;
    [[nodiscard]] std::shared_ptr<ModelPresets> model_presets() const;
    [[nodiscard]] bool hears_audio(std::string_view model_id) const;
    [[nodiscard]] Status before_start(const Json& req) const;

    app::Services* svc_;
    std::shared_ptr<ToolRegistryImpl> tools_;
    std::shared_ptr<StudioStore> studio_;
    ApprovalBroker broker_;
    PoolLedger pools_;        // context reserved by running subagents
    mutable std::mutex mu_;   // guards hooks_ and default_sessions_
    Hooks hooks_;
    mutable std::shared_ptr<SessionSink> default_sessions_;
    mutable std::shared_ptr<ModelPresets> default_presets_;
};

// manager.Hold for one run (Agent._ensure_model / ctx.hold): keeps the model from the idle unloader and from another
// account's load between the steps of the run. Destruction = manager.unhold. pause(true) while an approval waits
// (the hold stops protecting after HOLD_PAUSE_GRACE), pause(false) when the answer came.
class ModelHold {
public:
    ModelHold() = default;
    ModelHold(const ModelHold&) = delete;
    ModelHold& operator=(const ModelHold&) = delete;
    virtual ~ModelHold() = default;
    [[nodiscard]] virtual const std::string& model() const noexcept = 0;
    virtual void pause(bool paused) = 0;
};
// How many requests the scheduler runs at once: per local model, per remote provider, and per account (0 = no cap).
struct ConcurrencyLimits {
    int local = 1, remote = 4, per_user = 0;
};
[[nodiscard]] ConcurrencyLimits concurrency_limits(app::Services& svc);
// Null when feat_providers::ProviderManager is not in the build or not provided (no scheduler, nothing to hold).
[[nodiscard]] std::unique_ptr<ModelHold> hold_model(app::Services& svc, std::string_view model_id);

// Seams over feat_providers / feat_knowledge when those libraries are linked (integrations.cpp); null otherwise.
[[nodiscard]] std::shared_ptr<ModelPresets> default_presets(app::Services& svc);
[[nodiscard]] std::optional<AgentNormalizers> default_normalizers(app::Services& svc);

// The RunBridge feat_agent provides (loop.cpp).
[[nodiscard]] std::shared_ptr<RunBridge> make_run_bridge(AgentService& agent);

// feat_flows::FlowAgentBridge over this loop (loop.cpp; the interface is header-only, no link dependency).
class FlowBridge;
[[nodiscard]] std::shared_ptr<feat_flows::FlowAgentBridge> make_flow_bridge(AgentService& agent);

// Adds the routes of this package (routes.cpp).
[[nodiscard]] Status install_routes(app::Routes& routes, app::Services& svc);

// The SessionSink over feat_chats::ChatStore (chats_adapter.cpp); nullptr when that library is not linked.
[[nodiscard]] std::shared_ptr<SessionSink> chat_store_sink(app::Services& svc);
// The CustomToolRunner over the custom_tool helper (WP-25 protocol; helper_runner.cpp).
[[nodiscard]] std::shared_ptr<CustomToolRunner> helper_tool_runner(app::Services& svc);

}   // namespace astrala::feat_agent
