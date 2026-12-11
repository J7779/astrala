// Agent tools and the prompt part. Python reference: astrala/features/actions.py (_ask, tool_call_action,
// tool_ask_agent, prompt_part, startup's register_tool calls). The approval of `action:<name>` (Agent._approve) and the
// in-loop hand-off run are the agent loop's, reached through feat_agent::RunBridge (run_seams.hpp, header only): this
// package keeps no allow list and no nesting code of its own.
#include <algorithm>
#include <format>
#include <set>

#include "astrala/app/policy.hpp"
#include "astrala/feat_agent/run_seams.hpp"   // RunBridge (header-only use, no link)
#include "common.hpp"
#include "state.hpp"

namespace astrala::feat_actions {

namespace {

Json function_schema(std::string_view name, std::string_view description, Json properties, Json required) {
    return Json::object({{"type", "function"},
                         {"function", Json::object({{"name", name}, {"description", description},
                                                    {"parameters", Json::object({{"type", "object"}, {"properties", std::move(properties)},
                                                                                 {"required", std::move(required)}})}})}});
}

// Agent._approve for `action:<name>` through the loop (deny rule, Auto, the chat's "always", the admin's
// pre-approved names of an unattended or published run, an allow rule, then the card on the running call).
feat_agent::Approval approve(State& st, app::RunContext& run, const std::string& name, const Json& args) {
    auto bridge = st.svc.find<feat_agent::RunBridge>();
    if (!bridge) return {false, "no_card"};   // no agent loop to ask through: refused (fails closed)
    return bridge->approve(run, "action:" + name, args, false);
}

Result<app::ToolResult> text_result(std::string text, Json meta = Json()) { return app::ToolResult{std::move(text), std::move(meta), false}; }

Result<app::ToolResult> call_action_tool(State& st, const Json& args, app::RunContext& run) {
    const Json actions = st.run_actions(run);
    std::string name(py_strip(py_str_or_empty(args["action"])));
    Json params = args["arguments"];
    if (name.empty() && actions.size() == 1) name = actions[0]["name"].str();
    if (!params.is_object()) {
        params = Json::object();
        for (const auto& [k, v] : args.members())
            if (k != "action" && k != "arguments") params.set(k, v);
    }
    const Json* action = nullptr;
    for (const auto& a : actions.items())
        if (a["name"] == Json(name)) action = &a;
    if (action == nullptr) {
        std::string avail;
        for (const auto& a : actions.items()) avail += (avail.empty() ? "" : ", ") + a["name"].str();
        return text_result(std::format("No action named '{}'. Available: {}.", name, avail.empty() ? "none" : avail));
    }
    const std::string method((*action)["method"].string_or("GET"));
    if (run.mode() == "plan" && method != "GET")
        return text_result(std::format("'{}' changes data ({}): not available in Plan mode.", name, method));
    auto c = st.svc.db().one("SELECT * FROM act_connections WHERE id=?", {db::Value((*action)["connection_id"].string_or(""))});
    if (!c) return std::unexpected(c.error());
    if (!*c || ((**c).text_or("scope", "") == "user" && (**c).text_or("user_id", "") != (*action)["user_id"].string_or("")))
        return text_result(std::format("The connection of '{}' no longer exists.", name));
    bool needs = (*action)["needs_approval"].truthy();
    // Python: an action asks when its needs_approval is set (default: every method but GET; a GET with side effects
    // runs without a card unless its author ticked "needs approval"); a deployment connection's action written by
    // anyone but an enabled admin always asks.
    if (st.server() && (**c).text_or("scope", "") == "deployment" && !needs) needs = !st.enabled_admin((*action)["user_id"].string_or(""));
    if (needs) {
        const auto [ok, how] = approve(st, run, name, params);
        if (!ok) {
            st.vault().audit(run.user(), "action.denied", name, how);
            return text_result(std::format("The call to '{}' was not approved ({}). Do not retry it; tell the user.", name, how));
        }
    }
    const std::string actor = run.user().empty() ? std::string("owner") : run.user();
    auto out = st.run_action(*action, row_json(**c), params, actor, run.stop_token());
    if (!out) {
        st.vault().audit(run.user(), "action.error", name, out.error().message);
        return text_result(std::format("The action '{}' failed: {}", name, out.error().message));
    }
    std::string host;
    if (auto o = url_origin((**c).text_or("base_url", ""))) host = o->host;
    if (host.starts_with('[') && host.ends_with(']')) host = host.substr(1, host.size() - 2);
    st.vault().audit(run.user(), "action.call", name, std::format("{} {} -> {}", method, host, (*out)["status"].int_or(0)));
    return text_result((*out)["text"].str(),
                       Json::object({{"action", name}, {"status", (*out)["status"]}, {"url", (*out)["request"]["url"]}}));
}

Result<app::ToolResult> ask_agent_tool(State& st, const Json& args, app::RunContext& run) {
    const Json targets = st.handoff_targets(run.agent_id(), run.principal());
    const std::string want(py_strip(py_str_or_empty(args["agent"])));
    std::string question(py_strip(py_str_or_empty(args["question"])));
    if (question.empty()) {
        std::vector<std::string> others;
        for (const auto& [k, v] : args.members())
            if (k != "agent" && v.is_string() && !py_strip(v.str()).empty()) others.push_back(v.str());
        question = others.size() == 1 ? std::string(py_strip(others[0])) : std::string();
    }
    const Json* target = nullptr;
    for (const auto& t : targets.items())
        if (t["id"] == Json(want) || t["name"] == Json(want)) {
            target = &t;
            break;
        }
    if (target == nullptr && targets.size() == 1 && want.empty()) target = &targets[0];
    auto missing = [&] {
        std::string names;
        for (const auto& t : targets.items()) names += (names.empty() ? "" : ", ") + py_str(t["name"]);
        return text_result(std::format("No agent named '{}' to hand off to. Available: {}.", want, names.empty() ? "none" : names));
    };
    if (target == nullptr) return missing();
    if (question.empty()) return text_result("The question for the other agent is empty.");
    auto bridge = st.svc.find<feat_agent::RunBridge>();
    if (!bridge) return text_result("The other agent's model could not be loaded: the agent loop is not running.");
    const std::string call_id = bridge->current_call_id(run);
    const app::Principal& principal = run.principal() != nullptr ? *run.principal() : app::local_owner();
    if (auto refusal = st.svc.check_before_start("run", Json::object({{"kind", "handoff"}, {"user", principal.id}})))
        return text_result("The other agent's model could not be loaded: " + refusal->message);
    // The target may only call actions whose operation this run could call too (the loop narrows tools and policy).
    std::set<std::string> ops;
    for (const auto& a : st.run_actions(run).items()) ops.insert(State::op_key(a));
    auto grant = st.grant_nested(State::nested_key(run, call_id), std::move(ops));
    auto r = bridge->run_nested(run, feat_agent::NestedRun{std::string((*target)["id"].string_or("")), question, {}});
    grant.reset();
    if (!r) {
        if (r.error().code == "not_found") return missing();   // gone or not visible: as a missing agent
        return text_result(r.error().message);                  // depth, loop and model texts are Python's
    }
    st.vault().audit(run.user(), "handoff", (*target)["id"].string_or(""), "from " + run.agent_id());
    const std::string final_text(py_strip(r->text));
    return text_result(final_text.empty() ? std::string("[The other agent finished without an answer.]") : final_text,
                       Json::object({{"handoff", r->agent_name}}));
}

}   // namespace

Status install_tools(const std::shared_ptr<State>& state) {
    std::weak_ptr<State> weak = state;
    app::ToolDef action;
    action.schema = function_schema(kToolAction,
                                    "Call one of this agent's HTTP actions (listed under '# Actions' in your instructions). "
                                    "Some actions ask the user for approval first.",
                                    Json::object({{"action", Json::object({{"type", "string"}, {"description", "The action name."}})},
                                                  {"arguments", Json::object({{"type", "object"}, {"description", "The action's parameters."}})}}),
                                    jarr({"action"}));
    action.label = "HTTP action";
    action.read_only = true;
    action.needs_approval = false;
    action.available = [weak](const app::RunContext& run) {
        auto s = weak.lock();
        return s && s->run_actions(run).size() > 0;
    };
    action.handler = [weak](const Json& args, app::RunContext& run) -> Result<app::ToolResult> {
        auto s = weak.lock();
        if (!s) return fail("unavailable", "The actions feature is not running.");
        return call_action_tool(*s, args, run);
    };
    if (auto st = state->svc.tools().add(std::move(action)); !st) return st;

    app::ToolDef handoff;
    handoff.schema = function_schema(kToolHandoff,
                                     "Ask another agent (listed under '# Other agents') a self-contained question and get its answer. "
                                     "It does not see this conversation: include everything it needs.",
                                     Json::object({{"agent", Json::object({{"type", "string"}, {"description", "The agent's name."}})},
                                                   {"question", Json::object({{"type", "string"}, {"description", "The complete question or task."}})}}),
                                     jarr({"agent", "question"}));
    handoff.label = "Ask another agent";
    handoff.read_only = true;
    handoff.needs_approval = false;
    handoff.available = [weak](const app::RunContext& run) {
        auto s = weak.lock();
        return s && run.agent().is_object() && run.depth() < kMaxHandoffDepth && s->handoff_targets(run.agent_id(), run.principal()).size() > 0;
    };
    handoff.handler = [weak](const Json& args, app::RunContext& run) -> Result<app::ToolResult> {
        auto s = weak.lock();
        if (!s) return fail("unavailable", "The actions feature is not running.");
        return ask_agent_tool(*s, args, run);
    };
    if (auto st = state->svc.tools().add(std::move(handoff)); !st) return st;

    state->svc.agent().add_prompt_part([weak](const app::RunContext& run, const Json&) -> std::optional<std::string> {
        auto s = weak.lock();
        if (!s || !run.agent().is_object()) return std::nullopt;
        std::vector<std::string> parts;
        const Json acts = s->run_actions(run);
        if (acts.size() > 0) {
            std::string lines;
            std::size_t n = 0;
            for (const auto& a : acts.items()) {
                if (n++ >= kMaxPromptActions) break;
                std::string sig;
                const Json& req = a["params"]["required"];
                for (const auto& [k, p] : a["params"]["properties"].members()) {
                    bool required = false;
                    for (const auto& r : req.items()) required = required || r == Json(k);
                    sig += (sig.empty() ? "" : ", ") + k + ": " + py_str(p["type"]) + (required ? "" : "?");
                }
                const std::string desc = a["description"].truthy() ? a["description"].str() : a["method"].str() + " " + a["path"].str();
                lines += (lines.empty() ? "" : "\n") + std::format("- {}({}) — {}", a["name"].str(), sig, cp_head(desc, 200));
            }
            parts.push_back("# Actions\nCall these with the call_action tool: {\"action\": name, \"arguments\": {...}}.\n" + lines);
        }
        if (run.depth() < kMaxHandoffDepth) {
            const Json targets = s->handoff_targets(run.agent_id(), run.principal());
            if (targets.size() > 0) {
                std::string lines;
                for (const auto& t : targets.items())
                    lines += (lines.empty() ? "" : "\n") + std::format("- {}: {}", py_str(t["name"]), cp_head(py_str_or_empty(t["description"]), 200));
                parts.push_back("# Other agents\nYou can ask these agents with the ask_agent tool:\n" + lines);
            }
        }
        if (parts.empty()) return std::string();
        std::string out;
        for (const auto& p : parts) out += (out.empty() ? "" : "\n\n") + p;
        return out;
    });
    return {};
}

}   // namespace astrala::feat_actions
