// WP-14 feat_studiotest: the two features of this library (ARCHITECTURE §5 order): rules 104, studiotest 112.
// POLICY and SCHEMA are copied verbatim from astrala/features/rules.py (= astrala/rules.py SCHEMA) and
// astrala/features/studiotest.py.
#include <memory>

#include "astrala/app/feature.hpp"
#include "astrala/app/services.hpp"
#include "astrala/feat_agent/agent.hpp"
#include "astrala/feat_agent/run_seams.hpp"
#include "astrala/feat_studiotest/rules.hpp"
#include "rules_routes.hpp"
#include "schema.hpp"
#include "service.hpp"

namespace {

using astrala::app::kAnyMethod;
using astrala::app::PolicyRule;
using astrala::app::Role;
using astrala::app::SchemaStep;
namespace st = astrala::feat_studiotest;

constexpr PolicyRule kRulesPolicy[] = {
    {kAnyMethod, R"(^/api/(audit|rules)(/|$))", Role::user},
};
constexpr SchemaStep kRulesSchemaSteps[] = {{st::kRulesSchema, {}, {}, {}}};

constexpr PolicyRule kStudioTestPolicy[] = {
    {kAnyMethod, R"(^/api/studiotest(/|$))", Role::builder},
};
constexpr SchemaStep kStudioTestSchemaSteps[] = {{st::kStudioTestSchema, {}, {}, {}}};

// The run guard is provided by whichever of the two features installs first, before anything that can fail, so an
// agent with guardrails saved is refused (not run unguarded) when the studiotest feature itself did not install.
std::shared_ptr<st::GuardGate> guard_gate(astrala::app::Services& svc) {
    if (auto g = svc.find<st::GuardGate>()) return g;
    auto g = std::make_shared<st::GuardGate>(svc);
    if (!svc.provide<st::GuardGate>(g)) return nullptr;
    if (!svc.provide<astrala::feat_agent::RunGuard>(g)) return nullptr;   // another package holds the slot
    return g;
}

astrala::Status install_rules(astrala::app::Routes& routes, astrala::app::Services& svc) {
    if (!guard_gate(svc)) return astrala::fail("conflict", "the agent run guard is already provided by another package");
    auto engine = std::make_shared<st::rules::RulesService>(svc);
    if (auto s = svc.provide<astrala::feat_agent::PermissionRules>(engine); !s) return s;
    return st::install_rules_routes(routes, svc);
}

astrala::Status install_studiotest(astrala::app::Routes& routes, astrala::app::Services& svc) {
    auto gate = guard_gate(svc);
    if (!gate) return astrala::fail("conflict", "the agent run guard is already provided by another package");
    auto service = std::make_shared<st::StudioTestService>(svc);
    if (auto s = svc.provide<st::StudioTest>(service); !s) return s;
    if (auto s = svc.provide<st::StudioTestService>(service); !s) return s;
    if (auto s = service->install(routes); !s) return s;
    gate->attach(service);   // only a fully installed service guards; until then guarded agents are refused
    return {};
}

astrala::Status startup_studiotest(astrala::app::Services& svc) {
    auto service = svc.find<st::StudioTestService>();
    return service ? service->startup() : astrala::Status{};
}

astrala::Status shutdown_studiotest(astrala::app::Services& svc) {
    if (auto service = svc.find<st::StudioTestService>()) service->shutdown();
    return {};
}

astrala::Json maintenance_studiotest(astrala::app::Services& svc) {
    auto service = svc.find<st::StudioTestService>();
    return service ? service->maintenance() : astrala::Json::object();
}

}   // namespace

namespace astrala::feat_studiotest {

// The "rules" feature (features/rules.py).
const app::Feature& rules_feature() {
    static const app::Feature f{.name = "rules", .order = 104, .policy = kRulesPolicy, .schema = kRulesSchemaSteps,
                                .install = install_rules, .startup = {}, .shutdown = {}, .maintenance = rules_maintenance,
                                .critical = true};   // provides the RunGuard (core.md item 33)
    return f;
}

// The "studiotest" feature (features/studiotest.py).
const app::Feature& studiotest_feature() {
    static const app::Feature f{.name = "studiotest", .order = 112, .policy = kStudioTestPolicy, .schema = kStudioTestSchemaSteps,
                                .install = install_studiotest, .startup = startup_studiotest, .shutdown = shutdown_studiotest,
                                .maintenance = maintenance_studiotest, .critical = true};   // the guardrails run guard
    return f;
}

}   // namespace astrala::feat_studiotest

astrala::app::FeatureSet astrala_features_studiotest();
// Both features of this library, for the server's feature table.
astrala::app::FeatureSet astrala_features_studiotest() {
    static const astrala::app::Feature* const all[] = {&astrala::feat_studiotest::rules_feature(), &astrala::feat_studiotest::studiotest_feature()};
    return all;
}
