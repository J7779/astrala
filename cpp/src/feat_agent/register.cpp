// Feature "agent" (ARCHITECTURE §5, order 30): the agent loop, the tool registry, the agent studio and their routes.
// No policy rules (every route is covered by access.POLICY in the core). Schema: rules.py SCHEMA (audit_log); agents,
// checkpoints, tool_events, approvals and replies are core tables.
#include <memory>

#include "astrala/app/feature.hpp"
#include "astrala/app/services.hpp"
#include "service.hpp"

namespace {

// astrala/rules.py SCHEMA, which Agent._audit creates on first use (permrules.ensure_schema); idempotent, so the rules
// package may declare it too.
constexpr astrala::app::SchemaStep kSchema[] = {
    {R"(CREATE TABLE IF NOT EXISTS permission_rules (
    id INTEGER PRIMARY KEY AUTOINCREMENT, user_id TEXT NOT NULL, effect TEXT NOT NULL, tool TEXT NOT NULL,
    pattern TEXT NOT NULL, created REAL NOT NULL);
CREATE INDEX IF NOT EXISTS permission_rules_user ON permission_rules(user_id);
CREATE TABLE IF NOT EXISTS audit_log (
    id INTEGER PRIMARY KEY AUTOINCREMENT, ts REAL NOT NULL, user_id TEXT, session_id TEXT, agent_id TEXT, tool TEXT,
    source TEXT, arguments TEXT, decision TEXT, how TEXT, ok INTEGER, duration REAL, result_size INTEGER, cwd TEXT);
CREATE INDEX IF NOT EXISTS audit_log_user_ts ON audit_log(user_id, ts);)", {}, {}, {}},
};

astrala::Status install(astrala::app::Routes& routes, astrala::app::Services& svc) {
    using namespace astrala::feat_agent;
    auto tools = std::make_shared<ToolRegistryImpl>(svc);
    auto studio = std::make_shared<StudioStore>(svc, svc.db());
    auto agent = std::make_shared<AgentService>(svc, tools, studio);
    if (auto s = svc.provide<AgentService>(agent); !s) return s;
    if (auto s = svc.provide<StudioStore>(studio); !s) return s;
    if (auto s = svc.provide<RunBridge>(make_run_bridge(*agent)); !s) return s;
    // The flows package's tool / model / hand-off steps (feat_flows/bridge.hpp). Not replaced when a test harness
    // installed its own first (feat_flows' unit tests); in a server build only this package provides it.
    if (!svc.find<astrala::feat_flows::FlowAgentBridge>()) {
        if (auto s = svc.provide<astrala::feat_flows::FlowAgentBridge>(make_flow_bridge(*agent)); !s) return s;
    }
    if (auto s = svc.set_agent(agent); !s) return s;
    if (auto s = svc.set_tools(tools); !s) return s;
    if (auto s = svc.set_studio(studio); !s) return s;
    if (auto n = studio->import_agent_files(svc.paths().agents); !n) return std::unexpected(n.error());
    return install_routes(routes, svc);
}

}   // namespace

const astrala::app::Feature& astrala_feature_agent();
const astrala::app::Feature& astrala_feature_agent() {
    static const astrala::app::Feature f{
        .name = "agent", .order = 30, .policy = {}, .schema = kSchema, .install = install,
        .startup = {}, .shutdown = {}, .maintenance = {},
    };
    return f;
}
