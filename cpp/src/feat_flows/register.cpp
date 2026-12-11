// Feature "flows" (order 110): the editor routes, the flow_state table, the daily purge and the turn handler.
// Python reference: astrala/features/flows.py (POLICY, SCHEMA, STATE_DAYS, resolver, make_handler, has_flows,
// install, _Probe, startup, maintenance).
#include <chrono>
#include <format>

#include "astrala/app/context.hpp"
#include "astrala/app/feature.hpp"
#include "astrala/app/policy.hpp"
#include "astrala/app/services.hpp"
#include "astrala/app/tool.hpp"
#include "astrala/feat_agent/agent.hpp"
#include "astrala/feat_agent/studio.hpp"
#include "astrala/feat_flows/bridge.hpp"
#include "astrala/feat_flows/flows.hpp"
#include "astrala/feat_flows/service.hpp"
#include "pytext.hpp"
#if defined(ASTRALA_FLOWS_HAVE_PUBLISH)
#include "astrala/feat_publish/publish.hpp"
#endif

namespace astrala::feat_flows {

namespace {

// The agent a principal may edit (server._agent(agent_id, edit=True)); 404 "No such agent" otherwise, the same
// answer for a foreign id and a missing one.
std::expected<Json, app::HttpError> editable(app::Context& ctx, std::string_view agent_id) {
    app::Services& svc = ctx.services();
    std::optional<Json> a;
    if (feat_agent::valid_id(agent_id)) {
        if (auto got = svc.studio().get(agent_id); got && got->is_object()) a = std::move(*got);
    }
    if (!a || (svc.config().is_server() && !app::can_edit_agent(*a, ctx.me())))
        return std::unexpected(app::http_error(404, "No such agent"));
    return *a;
}

std::expected<Json, app::HttpError> flows_body(const Json& body) {
    if (!body.is_object() || !body["flows"].is_array()) return std::unexpected(app::http_error(400, "Send {\"flows\": [...]}."));
    if (body["flows"].size() > kMaxFlows)
        return std::unexpected(app::http_error(400, std::format("At most {} flows per agent.", kMaxFlows)));
    auto flows = clean_flows(body["flows"]);
    if (!flows) return std::unexpected(app::http_error(500, "Internal Server Error"));
    return *flows;
}

app::HandlerResult json_reply(Json j) { return app::Reply(app::JsonReply{std::move(j), 200, {}}); }

double now_seconds() {
    return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
}

// FlowHost over the agent loop's RunContext (+ the agent package's bridge when it provides one).
class RunHost final : public FlowHost {
public:
    RunHost(app::Services& svc, app::RunContext& run, const Json& req, std::shared_ptr<FlowAgentBridge> bridge)
        : svc_(&svc), run_(&run), req_(&req), bridge_(std::move(bridge)) {}

    void send(Json event) override { (void)run_->send(std::move(event)); }
    const Json& agent() const override { return run_->agent(); }
    std::string agent_id() const override { return run_->agent_id(); }
    std::string agent_name() const override {
        const Json& a = run_->agent();
        return a.is_object() && a.contains("name") ? py::str(a["name"]) : std::string("Astrala");
    }
    std::string user() const override { return run_->user(); }
    std::string session_id() const override { return run_->session_id(); }
    bool temporary() const override { return run_->temporary(); }
    Json channel() const override { return run_->channel(); }
    int depth() const override { return run_->depth(); }
    std::string parent() const override { return run_->parent(); }
    bool prefix_mode() const override {
        return (*req_)["continue"].truthy() || ((*req_)["prefill"].is_string() && !(*req_)["prefill"].str().empty());
    }
    std::string model_id() const override { return run_->model_id(); }
    Json policy() const override {
        const app::ToolPolicy* p = run_->policy();
        return p == nullptr ? Json() : feat_agent::policy_to_json(*p);
    }
    std::string mode() const override { return std::string(run_->mode()); }
    bool tools_enabled() const override {
        const Json& s = run_->settings();
        return !s.contains("tools_enabled") || s["tools_enabled"].truthy();
    }
    std::stop_token stop() const override { return run_->stop_token(); }

    std::vector<std::string> tool_names() override { return bridge_ ? bridge_->tool_names(*run_) : std::vector<std::string>{}; }
    CallResult run_call(const Json& call) override {
        if (!bridge_) return CallResult{"This tool is not available here.", true, Json()};
        auto r = bridge_->run_call(*run_, call);
        return CallResult{std::move(r.text), r.is_error, std::move(r.meta)};
    }
    std::optional<Json> generate(const Json& messages, std::int64_t step, std::string_view topic) override {
        return bridge_ ? bridge_->generate(*run_, messages, step, topic) : std::nullopt;
    }
    Json knowledge(std::string_view query) override { return bridge_ ? bridge_->knowledge(*run_, query) : Json(); }
    std::string quiet(const Json& messages) override { return bridge_ ? bridge_->quiet(*run_, messages) : std::string(); }
    Json resolve_agent(std::string_view agent_id) override {
        HandoffCaller who;
        who.agent_id = run_->agent_id();
        who.agent = run_->agent();
        who.user = run_->user();
        who.channel = run_->channel();
        if (const app::Principal* p = run_->principal()) who.principal = *p;
        who.policy = policy();
        return resolve_handoff(*svc_, who, agent_id);
    }
    bool switch_agent(const Json& target, const Json& policy, std::string_view mode, bool tools_enabled) override {
        return bridge_ ? bridge_->switch_agent(*run_, target, policy, mode, tools_enabled) : false;
    }
    void forget_topic_state() override {
        if (bridge_) bridge_->forget_topic_state(*run_);
    }

private:
    app::Services* svc_;
    app::RunContext* run_;
    const Json* req_;
    std::shared_ptr<FlowAgentBridge> bridge_;
};

constexpr app::PolicyRule kPolicy[] = {
    {app::kAnyMethod, R"(^/api/flows(/|$))", app::Role::builder},
};

Status install(app::Routes& routes, app::Services& svc) {
    auto store = std::make_shared<StateStore>(&svc.db());
    if (auto st = svc.provide<StateStore>(store); !st) return st;

    if (auto st = routes.get("/api/flows/{agent_id}", [](app::Context& ctx) -> app::HandlerResult {
            auto a = editable(ctx, ctx.path_param("agent_id"));
            if (!a) return std::unexpected(a.error());
            auto flows = clean_flows((*a)["flows"]);
            if (!flows) return std::unexpected(app::http_error(500, "Internal Server Error"));
            auto p = payload(*flows);
            if (!p) return std::unexpected(app::http_error(500, "Internal Server Error"));
            return json_reply(std::move(*p));
        }); !st)
        return st;

    if (auto st = routes.put("/api/flows/{agent_id}", [](app::Context& ctx) -> app::HandlerResult {
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            auto a = editable(ctx, ctx.path_param("agent_id"));
            if (!a) return std::unexpected(a.error());
            auto flows = flows_body(*body);
            if (!flows) return std::unexpected(flows.error());
            Json agent = *a;
            agent.set("flows", *flows);
            auto saved = ctx.services().studio().save(ctx.me(), std::move(agent));
            if (!saved) return std::unexpected(app::to_http_error(saved.error()));
            auto again = clean_flows((*saved)["flows"]);
            if (!again) return std::unexpected(app::http_error(500, "Internal Server Error"));
            auto p = payload(*again);
            if (!p) return std::unexpected(app::http_error(500, "Internal Server Error"));
            return json_reply(std::move(*p));
        }); !st)
        return st;

    if (auto st = routes.post("/api/flows/{agent_id}/validate", [](app::Context& ctx) -> app::HandlerResult {
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            auto a = editable(ctx, ctx.path_param("agent_id"));
            if (!a) return std::unexpected(a.error());
            auto flows = flows_body(*body);
            if (!flows) return std::unexpected(flows.error());
            auto errs = validate_flows(*flows);
            if (!errs) return std::unexpected(app::http_error(500, "Internal Server Error"));
            return json_reply(Json::object({{"flows", *flows}, {"errors", std::move(*errs)}}));
        }); !st)
        return st;

    if (auto st = routes.post("/api/flows/{agent_id}/match", [](app::Context& ctx) -> app::HandlerResult {
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            auto a = editable(ctx, ctx.path_param("agent_id"));
            if (!a) return std::unexpected(a.error());
            const Json& tv = (*body)["text"];
            const std::string text(py::head(tv.truthy() ? py::str(tv) : std::string(), kMatchChars));
            auto hit = match_flow(*a, text);
            if (!hit) return std::unexpected(app::http_error(500, "Internal Server Error"));
            return json_reply(std::move(*hit));
        }); !st)
        return st;
    return {};
}

void startup(app::Services& svc) {
    auto store = svc.find<StateStore>();
    app::Services* s = &svc;
    svc.agent().add_turn_handler([s, store](app::RunContext& run, const Json& req, const Json& client_messages) -> Result<bool> {
        return handle_turn(*s, store.get(), run, req, client_messages);
    });
}

}   // namespace

Json resolve_handoff(app::Services& svc, const HandoffCaller& who, std::string_view agent_id) {
    if (agent_id.empty() || (who.agent["id"].is_string() && who.agent["id"].str() == agent_id) || who.agent_id == agent_id)
        return Json();
    auto got = svc.studio().get(agent_id);
    if (!got || !got->is_object()) return Json();
    const Json& draft = *got;
    const std::string me = who.user.empty() ? std::string("owner") : who.user;
    const std::string owner = draft["owner_id"].truthy() ? py::str(draft["owner_id"]) : std::string("owner");
    if (who.channel.truthy()) {
#if defined(ASTRALA_FLOWS_HAVE_PUBLISH)
        auto pub = svc.find<feat_publish::PublishStore>();
        if (!pub) return Json();
        auto live = pub->live(agent_id);
        if (!live || !*live || owner != me) return Json();
        // The target's own published policy: what an admin enabled for IT, not for the agent that hands off.
        Json out = (*live)->second;
        out.set("id", std::string(agent_id));
        out.set("_handoff_policy", feat_publish::run_policy((*live)->second, (*live)->first["host_tools"]));
        return out;
#else
        return Json();   // no publisher in this build: a published conversation hands off to nobody
#endif
    }
    const bool server = svc.config().is_server();
    if (server && owner != me && draft["visibility"] != Json("org")) return Json();
    Json out = Json::object();
    for (const auto& [k, v] : draft.members())
        if (k != "owner_id" && k != "visibility") out.set(k, v);
    if (server) out.set("_handoff_policy", who.principal ? feat_agent::policy_for(svc, *who.principal, draft) : who.policy);
    return out;
}

Result<bool> handle_turn(app::Services& svc, StateStore* store, app::RunContext& run, const Json& req, const Json& client_messages) {
    // has_flows(ctx, req) / not ctx.depth: the wrapper's gate (FlowRun.turn repeats the strict checks).
    const Json& a = run.agent();
    bool has = false;
    for (const auto& f : a["flows"].items())
        if (f.is_object() && (!f.contains("enabled") || f["enabled"].truthy())) has = true;
    if (!has && !(req["topic_state"].is_object() && req["topic_state"].contains("flows"))) return false;
    if (run.depth() != 0) return false;
    RunHost host(svc, run, req, svc.find<FlowAgentBridge>());
    FlowRun fr(host, req, FlowStorage{store});
    return fr.turn(client_messages);
}

Json maintenance(app::Services& svc) {
    StateStore store(&svc.db());
    return Json::object({{"flow_states", store.purge(now_seconds() - kStateDays * 86400.0)}});
}

}   // namespace astrala::feat_flows

namespace {
constexpr astrala::app::SchemaStep kSchema[] = {
    {"CREATE TABLE IF NOT EXISTS flow_state (user_id TEXT NOT NULL, session_id TEXT NOT NULL, agent_id TEXT NOT NULL, "
     "data TEXT NOT NULL, updated REAL NOT NULL, PRIMARY KEY (user_id, session_id, agent_id));"
     "CREATE INDEX IF NOT EXISTS flow_state_updated ON flow_state(updated);",
     {}, {}, {}},
};
}   // namespace

const astrala::app::Feature& astrala_feature_flows();
const astrala::app::Feature& astrala_feature_flows() {
    static const astrala::app::Feature f{
        .name = "flows", .order = 110,
        .policy = astrala::feat_flows::kPolicy, .schema = kSchema, .install = astrala::feat_flows::install,
        .startup = [](astrala::app::Services& svc) -> astrala::Status {
            astrala::feat_flows::startup(svc);
            return {};
        },
        .shutdown = {},
        .maintenance = [](astrala::app::Services& svc) { return astrala::feat_flows::maintenance(svc); },
    };
    return f;
}
