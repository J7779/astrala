// Python matched: astrala/features/runs.py (POLICY, SCHEMA, install, startup, shutdown, maintenance) and
// astrala/features/insights.py (POLICY, SCHEMA, install, maintenance; its startup work is the background sampler).
#include <chrono>
#include <string_view>

#include "astrala/app/feature.hpp"
#include "astrala/app/policy.hpp"
#include "astrala/app/store_impl.hpp"
#include "routes.hpp"

namespace astrala::feat_runs {
namespace {

#include "schema.sql.inc"

using app::Feature;
using app::Method;
using app::PolicyRule;
using app::Role;
using app::SchemaStep;
using app::Services;

constexpr app::MethodSet kAny = app::kAnyMethod;   // access.ANY
const PolicyRule kRunsPolicy[] = {{kAny, R"(^/api/runs(/|$))", Role::user}};
const PolicyRule kInsightsPolicy[] = {{kAny, R"(^/api/insights/(live|memory|admin|reports)(/|$))", Role::admin},
                                      {kAny, R"(^/api/insights(/|$))", Role::user}};
constexpr SchemaStep kRunsSchemaSteps[] = {{kRunsSchema, {}, {}, {}}};
constexpr SchemaStep kInsightsSchemaSteps[] = {{kInsightsSchema, {}, {}, {}}};

double retention_days(Services& svc) {
    if (auto plan = svc.find<app::RetentionPlan>()) return plan->plan().first;
    return 28;
}

std::chrono::milliseconds ms(double seconds) {
    return std::chrono::milliseconds(static_cast<std::int64_t>(std::max(seconds, 0.001) * 1000));
}

Status runs_install(app::Routes& routes, Services& svc) {
    auto st = std::make_shared<RunsState>();
    if (auto p = svc.provide<RunsState>(st); !p) return p;
    if (auto p = svc.provide<RunsApi>(make_runs_api(st, svc)); !p) return p;
    return install_runs_routes(routes, st);
}

Status runs_startup(Services& svc) {
    auto st = svc.find<RunsState>();
    if (!st) return fail("unavailable", "runs: install did not run");
    auto executor = svc.find<Executor>();
    if (!executor) executor = agent_executor();
    auto m = std::make_shared<RunManager>(svc, std::move(executor), Limits::from_env());
    m->on_finish([&svc](const Json& row) { on_run_finished(svc, row); });
    const Json info = m->recover();
    if (info["interrupted"].int_or(0) > 0)
        svc.log().write(app::LogLevel::warning, "astrala.features.runs",
                        std::format("{} background runs were interrupted by the last shutdown", info["interrupted"].int_or(0)));
    st->set(m);
    m->begin();
    // A disabled, set-aside or deleted account: its waiting runs fail now and its running runs stop (the schedules
    // of such an account do not fire: tick checks the owner's current account each time).
    std::weak_ptr<RunsState> weak = st;
    auto off = [weak](std::string_view uid) {
        if (auto s = weak.lock()) {
            if (auto mm = s->manager()) mm->account_off(uid);
        }
    };
    svc.auth().on_account_off(off);
    svc.auth().on_account_deleted(off);
    const double tick = m->limits().tick;
    svc.background().every("runs-schedules", ms(tick), ms(tick), [weak, &svc](std::stop_token) {
        auto s = weak.lock();
        auto mm = s ? s->manager() : nullptr;
        if (!mm || mm->closing()) return;
        (void)tick_schedules(*mm, svc, svc.clock().now());
    });
    return {};
}

Status runs_shutdown(Services& svc) {
    if (auto st = svc.find<RunsState>()) {
        if (auto m = st->manager()) {
            m->close();
            st->set(nullptr);
        }
    }
    return {};
}

Json runs_maintenance(Services& svc) {
    auto st = svc.find<RunsState>();
    auto m = st ? st->manager() : nullptr;
    if (!m) return Json();
    const auto days = static_cast<std::int64_t>(retention_days(svc));
    return days > 0 ? m->purge(static_cast<double>(days), svc.clock().now()) : Json::object({{"runs", 0}});
}

}   // namespace

const Feature& astrala_feature_runs();
const Feature& astrala_feature_runs() {
    static const Feature f{.name = "runs", .order = 115, .policy = kRunsPolicy, .schema = kRunsSchemaSteps,
                           .install = runs_install, .startup = runs_startup, .shutdown = runs_shutdown,
                           .maintenance = runs_maintenance};
    return f;
}

const Feature& astrala_feature_insights();
const Feature& astrala_feature_insights() {
    static const Feature f{
        .name = "insights", .order = 118, .policy = kInsightsPolicy, .schema = kInsightsSchemaSteps,
        .install = insights_install, .startup = insights_startup, .shutdown = {},
        .maintenance = insights_maintenance,
    };
    return f;
}

}   // namespace astrala::feat_runs

astrala::app::FeatureSet astrala_features_runs();
astrala::app::FeatureSet astrala_features_runs() {
    static const astrala::app::Feature* const all[] = {&astrala::feat_runs::astrala_feature_runs(),
                                                        &astrala::feat_runs::astrala_feature_insights()};
    return all;
}
