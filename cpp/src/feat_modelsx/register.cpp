// WP-19 modelsx: feature "modelsx" (order 117). Python: astrala/features/modelsx.py (POLICY, SCHEMA, install, startup,
// shutdown, maintenance, _monitor).
//
// Policy: the module's POLICY list verbatim and in order (template/render takes a caller-supplied template: a
// host-level tool, administrators only).
#include <format>
#include <memory>

#include "astrala/app/feature.hpp"
#include "astrala/app/policy.hpp"
#include "astrala/app/services.hpp"
#include "astrala/db/database.hpp"
#include "astrala/feat_localmodels/localmodels.hpp"
#include "astrala/feat_localmodels/presets.hpp"
#include "astrala/feat_modelsx/tools.hpp"
#include "astrala/feat_providers/manager.hpp"
#include "astrala/proc/process.hpp"
#include "astrala/proc/sysinfo.hpp"
#include "routes.hpp"

namespace {

using namespace astrala;
using namespace astrala::feat_modelsx;
namespace fp = astrala::feat_providers;
namespace lm = astrala::feat_localmodels;

#include "schema.sql.inc"

constexpr app::PolicyRule kPolicy[] = {
    {app::kAnyMethod, R"(^/api/modelsx/(settings|bench|disk|updates|import|lora|template/override|template/render|events)(/|$))",
     app::Role::admin},
    {app::kAnyMethod, R"(^/api/modelsx(/|$))", app::Role::user},
};

constexpr app::SchemaStep kSchema[] = {
    {kModelsxSchema, {}, {}, {}},
};

constexpr std::chrono::seconds kMonitorPeriod{5};      // _monitor: asyncio.sleep(5)
constexpr double kKeepEventsDays = 90;                 // maintenance: mx_events / mx_loads older than 90 days

Json read_power() {
    proc::SpawnOptions so;
    so.argv = {"/usr/bin/pmset", "-g", "batt"};
    proc::CaptureLimits lim;
    lim.timeout = std::chrono::seconds(3);
    auto r = proc::run_capture(std::move(so), lim);
    if (!r) return Json::object({{"source", Json()}, {"on_battery", false}, {"has_battery", false}, {"percent", Json()}});
    return parse_pmset(r->head + r->tail);
}

std::string read_pressure() {
    switch (proc::memory_pressure()) {
        case proc::MemoryPressure::normal: return "normal";
        case proc::MemoryPressure::warning: return "warn";
        case proc::MemoryPressure::critical: return "critical";
        default: return "unknown";
    }
}

std::optional<std::pair<std::int64_t, std::int64_t>> read_memory() {
    auto m = proc::system_memory();
    if (!m || m->total == 0) return std::nullopt;
    return std::pair{static_cast<std::int64_t>(m->total), static_cast<std::int64_t>(m->used)};
}

Status install(app::Routes& routes, app::Services& svc) {
    ModelsxOptions opts;
    if (auto o = svc.find<ModelsxOptions>()) opts = *o;
    app::Services* s = &svc;
    auto before = [s](std::string_view kind) {
        return [s, k = std::string(kind)](const Json& info) -> std::optional<std::string> {
            if (auto no = s->check_before_start(k, info)) return no->message;
            return std::nullopt;
        };
    };
    auto mgr = svc.find<fp::ProviderManager>();
    ToolsDeps td;
    td.db = &svc.db();
    td.manager = mgr;
    td.now = [s] { return s->clock().now(); };
    td.store_settings = [s] { return s->settings().settings(); };
    td.preset_values = [s](std::string_view mid) {
        std::map<std::string, std::string, std::less<>> out;
        if (auto p = s->find<lm::Presets>()) {
            for (auto& [k, v] : p->effective(mid)) out[k] = v;
        } else if (auto m = s->find<fp::ProviderManager>(); m && m->presets()) {
            for (auto& [k, v] : m->presets()->effective(mid)) out[k] = v;
        }
        return out;
    };
    td.info = [s](std::string_view mid) -> std::optional<fp::ModelInfo> {
        auto m = s->find<fp::ProviderManager>();
        if (!m || !m->meta()) return std::nullopt;
        return m->meta()->info(mid);
    };
    td.default_context = [s](std::string_view mid, const fp::ModelInfo& info) -> std::optional<std::int64_t> {
        auto m = s->find<fp::ProviderManager>();
        if (!m || !m->meta()) return std::nullopt;
        return m->meta()->default_context(mid, info);
    };
    td.mlx_library_size = [s](std::string_view name) -> std::optional<std::int64_t> {
        auto lmods = s->find<lm::LocalModels>();
        if (!lmods || !lmods->library) return std::nullopt;
        auto e = lmods->library->find("mlx", name);
        if (!e) return std::nullopt;
        return (*e)["size"].int_or(0);
    };
    td.memory = opts.memory ? opts.memory : read_memory;
    td.pressure = opts.pressure ? opts.pressure : read_pressure;
    td.power = opts.power ? opts.power : read_power;
    td.before_start = before("load");
    auto tools = std::make_shared<Tools>(td);
    auto bench = std::make_shared<Bench>(BenchDeps{&svc.db(), mgr, td.now, before("load")});
    if (auto st = svc.provide<ModelsxState>(std::make_shared<ModelsxState>(ModelsxState{tools, bench})); !st) return st;
    return install_routes(routes, svc, tools, bench, opts);
}

Status startup(app::Services& svc) {
    auto state = svc.find<ModelsxState>();
    if (!state) return {};
    state->tools->install_hooks();
    ModelsxOptions opts;
    if (auto o = svc.find<ModelsxOptions>()) opts = *o;
    if (opts.monitor) {
        std::weak_ptr<Tools> weak = state->tools;
        svc.background().every("modelsx", kMonitorPeriod, std::chrono::milliseconds(1000), [weak](std::stop_token) {
            if (auto t = weak.lock()) t->monitor_tick();
        });
    }
    return {};
}

Status shutdown(app::Services& svc) {
    if (auto state = svc.find<ModelsxState>()) {
        (void)state->bench->cancel();
        state->bench->join();
    }
    return {};
}

Json maintenance(app::Services& svc) {
    const double cut = svc.clock().now() - kKeepEventsDays * 86400;
    (void)svc.db().execute("DELETE FROM mx_events WHERE ts < ?", {db::Value(cut)});
    (void)svc.db().execute("DELETE FROM mx_loads WHERE ts < ?", {db::Value(cut)});
    return Json::object({{"modelsx", "ok"}});
}

}   // namespace

const astrala::app::Feature& astrala_feature_modelsx();
const astrala::app::Feature& astrala_feature_modelsx() {
    static const astrala::app::Feature f{
        .name = "modelsx", .order = 117, .policy = kPolicy, .schema = kSchema, .install = install,
        .startup = startup, .shutdown = shutdown, .maintenance = maintenance,
    };
    return f;
}
