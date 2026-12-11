// Feature "actions" (ARCHITECTURE §5, order 111). Python reference: astrala/features/actions.py (POLICY, SCHEMA,
// install, startup, shutdown, maintenance), astrala/triggers.py migrate, astrala/vault.py migrate.
#include <chrono>
#include <format>
#include <mutex>
#include <string_view>

#include "astrala/app/feature.hpp"
#include "astrala/app/services.hpp"
#include "common.hpp"
#include "state.hpp"

namespace astrala::feat_actions {
namespace {

#include "schema.sql.inc"

using app::PolicyRule;
using app::Role;
using app::SchemaStep;

constexpr PolicyRule kPolicy[] = {
    {app::kAnyMethod, R"(^/api/actions/deployment(/|$))", Role::admin},
    {app::kAnyMethod, R"(^/api/actions(/|$))", Role::user},
    {app::methods(app::Method::post), R"(^/api/pub/hooks/[^/]+/[^/]+$)", Role::public_},
};

constexpr SchemaStep kSchemaSteps[] = {
    {kSchema, {}, {}, {}},
    {{}, "act_secrets", "short", "INTEGER DEFAULT 0"},      // vault.migrate
    {{}, "act_triggers", "paused_reason", "TEXT"},          // triggers.migrate
};

// The installed state: the ActionsService this feature provided (a State).
std::shared_ptr<State> current(app::Services& svc) { return std::static_pointer_cast<State>(svc.find<ActionsService>()); }

Status install(app::Routes& routes, app::Services& svc) {
    Net net;
    if (auto seam = svc.find<ActionsNet>()) {
        net.resolver = seam->resolver;
        net.test = seam->test;
    }
    auto state = std::make_shared<State>(svc, std::move(net));
    if (auto s = svc.provide<ActionsService>(state); !s) return s;
#ifdef ASTRALA_ACTIONS_WITH_MCP
    if (auto s = provide_mcp_vault(state); !s) return s;
#endif
    std::weak_ptr<State> weak = state;
    svc.auth().on_account_off([weak](std::string_view id) {
        if (auto s = weak.lock()) s->owner_gone(id, false);
    });
    svc.auth().on_account_deleted([weak](std::string_view id) {
        if (auto s = weak.lock()) s->owner_gone(id, true);
    });
    return install_routes(routes, state);
}

Status startup(app::Services& svc) {
    auto state = current(svc);
    if (!state) return fail("unavailable", "The actions feature was not installed.");
    if (auto s = install_tools(state); !s) return s;
    if (auto rows = svc.db().query("SELECT id, schedule FROM act_triggers WHERE kind='schedule' AND enabled=1")) {
        for (const auto& r : *rows) {
            if (auto n = next_run_ts(r.text_or("schedule", ""), svc.clock().now()))
                (void)svc.db().execute("UPDATE act_triggers SET next_run=? WHERE id=?", {db::Value(*n), db::Value(r.text_or("id", ""))});
        }
    }
    std::weak_ptr<State> weak = state;
    svc.background().every("actions-triggers", std::chrono::seconds(kTickSeconds), std::chrono::seconds(kTickSeconds),
                           [weak](std::stop_token stop) {
                               if (auto s = weak.lock()) s->tick(stop);
                           });
    return {};
}

Status shutdown(app::Services&) {
    token_cache().clear();
    return {};
}

Json maintenance(app::Services& svc) {
    std::int64_t gone = 0;
    constexpr std::pair<std::string_view, std::string_view> kCols[] = {
        {"act_actions", "agent_id"}, {"act_handoffs", "agent_id"}, {"act_handoffs", "target_id"}, {"act_triggers", "agent_id"}};
    for (const auto& [table, col] : kCols) {
        auto rows = svc.db().query(std::format("SELECT DISTINCT {} a FROM {}", col, table));
        if (!rows) continue;
        for (const auto& r : *rows) {
            const std::string a(r.text_or("a", ""));
            if (auto agent = svc.studio().get(a); agent && agent->is_object()) continue;
            else if (agent || agent.error().code == "not_found") {
                if (auto e = svc.db().execute(std::format("DELETE FROM {} WHERE {}=?", table, col), {db::Value(a)})) gone += e->rowcount;
            }
        }
    }
    return Json::object({{"actions_removed", static_cast<long long>(gone)}});
}

const app::Feature kFeature{.name = "actions", .order = 111, .policy = kPolicy, .schema = kSchemaSteps, .install = install,
                            .startup = startup, .shutdown = shutdown, .maintenance = maintenance};

}   // namespace
}   // namespace astrala::feat_actions

// The accessor the generated feature table calls.
const astrala::app::Feature& astrala_feature_actions();
const astrala::app::Feature& astrala_feature_actions() { return astrala::feat_actions::kFeature; }
