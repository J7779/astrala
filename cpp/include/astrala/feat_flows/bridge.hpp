// WP-13 feat_flows: the seam the agent package (WP-06) is asked to provide so a flow turn can call tools, the model
// and hand the run to another agent exactly as astrala/flows.py does through `self.agent` (Agent.build_tools,
// Agent._run_call, Agent._generate, Agent._retrieve, manager.stream for intent, and the RunContext fields that
// FlowRun._switch_agent writes). Header only, no link dependency: the agent package does
// `svc.provide<feat_flows::FlowAgentBridge>(...)` and feat_flows looks it up per turn.
//
// Until it is provided, a flow turn fails closed: tool nodes find no tool (their error path, or the error flow),
// generate nodes fail ("The model could not answer."), hand-offs to agents fail ("The agent to hand off to is not
// available here."), and intent recognition makes no model call (the fallback flow, if any, answers).
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/app/tool.hpp"
#include "astrala/base/json.hpp"

namespace astrala::feat_flows {

class FlowAgentBridge {
public:
    FlowAgentBridge() = default;
    FlowAgentBridge(const FlowAgentBridge&) = delete;
    FlowAgentBridge& operator=(const FlowAgentBridge&) = delete;
    virtual ~FlowAgentBridge() = default;

    struct CallResult {
        std::string text;
        bool is_error = false;
        Json meta;
    };
    // Agent.build_tools(ctx): names of the tools this run may call now (mode, roles, policy, tools_enabled applied).
    [[nodiscard]] virtual std::vector<std::string> tool_names(app::RunContext& run) = 0;
    // Agent._run_call(ctx, call, tools): every check of a model-requested call applies (approval card in Ask mode,
    // unattended/no_approval refusals, rules, audit). `call` = {"id", "name", "arguments"}.
    [[nodiscard]] virtual CallResult run_call(app::RunContext& run, const Json& call) = 0;
    // Agent._generate(ctx, messages, {}, step, topic=topic): streams assistant_start/text/stats; returns the
    // assistant message, or nullopt when the model could not answer. Rate limit and token quota apply as for any
    // model call of the run.
    [[nodiscard]] virtual std::optional<Json> generate(app::RunContext& run, const Json& messages, std::int64_t step,
                                                       std::string_view topic) = 0;
    // Agent._retrieve(ctx, query) for an agent with knowledge: sets ctx.sources and returns
    // {"sources": knowledge.public_sources(results), "context": knowledge.format_context(results)}, or null.
    [[nodiscard]] virtual Json knowledge(app::RunContext& run, std::string_view query) = 0;
    // manager.stream(ctx.model_id, messages, None, {"temperature": 0, "max_tokens": 60}, user=..., context=...):
    // the text (stop after 2000 characters); "" on an error event or failure.
    [[nodiscard]] virtual std::string quiet(app::RunContext& run, const Json& messages) = 0;
    // FlowRun._switch_agent's writes: ctx.policy = policy, ctx.mode = settings.permission_mode = mode,
    // settings.tools_enabled = tools_enabled, ctx.auto_allow = {}, ctx.agent = target, ctx.agent_name = target.name
    // (or unchanged). Returns false when this run cannot switch.
    [[nodiscard]] virtual bool switch_agent(app::RunContext& run, const Json& target, const Json& policy,
                                            std::string_view mode, bool tools_enabled) = 0;
    // req["topic_state"] = None for the rest of this run (the older topic engine must not read or clear it).
    virtual void forget_topic_state(app::RunContext& run) = 0;
};

}   // namespace astrala::feat_flows
