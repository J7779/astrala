// Feature "providers" (order 20): the model scheduler and the remote providers (server.py lifespan: ModelManager with
// CFG.scheduler limits, PoolProvider for CFG.backends, ModelMeta; manager.start(); the "models and providers"
// routes). The usage ledger schema (astrala/usage.py SCHEMA) is applied and pruned by feature "dataops"
// (astrala/features/dataops.py SCHEMA = usage.SCHEMA), so this feature has no schema step or maintenance of its own.
//
// Policy: access.POLICY (the core's base table) already classifies every path served here (/api/models user read,
// /api/models/info and /api/models/load user, /api/models/(unload|sleep|loaded|context|delete) admin, /api/providers
// admin), so kPolicy is empty.
#include <memory>

#include "astrala/app/feature.hpp"
#include "astrala/app/services.hpp"
#include "astrala/feat_providers/manager.hpp"
#include "astrala/feat_providers/openai_compat.hpp"
#include "astrala/feat_providers/pool.hpp"
#include "routes.hpp"

namespace {

using astrala::Json;
using astrala::Status;
using astrala::app::Services;
namespace fp = astrala::feat_providers;

Status install(astrala::app::Routes& routes, Services& svc) {
    const auto& cfg = svc.config();
    fp::ProviderManager::Options o;
    o.limits.memory_budget_gb = cfg.scheduler.memory_budget_gb;
    o.limits.max_concurrent_per_model = cfg.scheduler.max_concurrent_per_model;
    o.limits.per_user_concurrent = cfg.is_server() ? cfg.scheduler.per_user_concurrent : 0;
    o.limits.queue_max = cfg.scheduler.queue_max;
    auto* settings = &svc.settings();
    o.store.settings = [settings] { return settings->settings(); };
    o.store.config = [settings] { return settings->config(); };
    o.save_providers = [settings](const Json& providers) { return settings->set_config("providers", providers); };
    o.presets = svc.find<fp::PresetStore>();
    if (!o.presets) o.presets = fp::ini_presets(svc.paths().presets_path);
    o.runtime_dir = svc.paths().runtime;
    fp::set_media_root(svc.paths().data + "/media");   // audioin.openai_part: media.media_root()
    auto mgr = std::make_shared<fp::ProviderManager>(std::move(o));
    if (!cfg.backends.empty()) mgr->add_provider(std::make_shared<fp::PoolProvider>(cfg.backends, fp::PoolProvider::Options{}));
    auto meta = std::make_shared<fp::ModelMeta>(*mgr, svc.paths().runtime);
    mgr->set_meta(meta);

    if (auto st = svc.set_models(mgr); !st) return st;
    if (auto st = svc.provide<fp::ProviderManager>(mgr); !st) return st;
    if (auto st = svc.provide<fp::ModelStatusQuery>(mgr); !st) return st;
    if (auto st = svc.provide<fp::SchedulerView>(mgr); !st) return st;
    if (auto st = svc.provide<fp::ModelMeta>(meta); !st) return st;
    return fp::install_routes(routes, svc, std::move(mgr), std::move(meta));
}

Status startup(Services& svc) {
    if (auto mgr = svc.find<fp::ProviderManager>()) mgr->start();
    return {};
}

Status shutdown(Services& svc) {
    if (auto mgr = svc.find<fp::ProviderManager>()) mgr->shutdown();
    return {};
}

}   // namespace

// The accessor the generated feature table calls (ARCHITECTURE §5).
const astrala::app::Feature& astrala_feature_providers();
const astrala::app::Feature& astrala_feature_providers() {
    static const astrala::app::Feature feature{
        .name = "providers",
        .order = 20,
        .policy = {},
        .schema = {},
        .install = install,
        .startup = startup,
        .shutdown = shutdown,
        .maintenance = {},
    };
    return feature;
}
