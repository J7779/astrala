// Two features from this library (ASTRALA_FEATURE_SET):
//
//  "presets" (order 19): the one models.ini store (astrala/presets.py Presets). Provided as feat_localmodels::Presets
//      and, before the provider package (order 20) installs, as feat_providers::PresetStore, so the model manager uses
//      this store and its fallback ini writer never exists: one writer of models.ini.
//  "localmodels" (order 25): the model library, the Hugging Face hub client and downloads, the llama.cpp provider
//      (registered with the model manager), /api/preset(s) and /api/hub/* routes, ModelLibrary for
//      POST /api/models/delete, the "llama_processes" part of GET /api/models/loaded and the llama.cpp stray sweep.
//      Python: server.py (preset and hub routes, lifespan, delete_model, models_loaded), astrala/hub.py,
//      astrala/providers/llamacpp.py, providers/manager.py sweep().
//
// Policy: access.POLICY has (_ANY, ^/api/presets?$, admin) and (_ANY, ^/api/hub/, admin); the same rules are declared
// here (existing rules win, so this is a no-op with the base table and keeps the routes closed if it changes).
// Schema: the downloads table of astrala/db.py (also in the core schema; IF NOT EXISTS makes the copy harmless).
#include <cstdlib>
#include <format>
#include <memory>
#include <span>

#include "astrala/app/feature.hpp"
#include "astrala/app/policy.hpp"
#include "astrala/app/services.hpp"
#include "astrala/feat_agent/subagents.hpp"
#include "astrala/feat_localmodels/localmodels.hpp"
#include "astrala/feat_providers/manager.hpp"
#include "astrala/feat_providers/scheduler.hpp"
#include "astrala/proc/sysinfo.hpp"
#include "routes.hpp"

namespace astrala::feat_localmodels {

Status reload_after_restore(LocalModels& lm) {
    if (auto st = lm.presets->reload(); !st) return fail(st.error().code, std::format("models.ini was not reloaded: {}", st.error().message));
    lm.library->invalidate();
    return {};
}

}   // namespace astrala::feat_localmodels

namespace {

using namespace astrala;
using namespace astrala::feat_localmodels;
namespace fp = astrala::feat_providers;

#include "schema.sql.inc"

constexpr app::PolicyRule kPolicy[] = {
    {app::kAnyMethod, R"(^/api/presets?$)", app::Role::admin},
    {app::kAnyMethod, R"(^/api/hub/)", app::Role::admin},
};

constexpr app::SchemaStep kSchema[] = {
    {kDownloadsSchema, {}, {}, {}},
    {{}, "downloads", "user_id", "TEXT NOT NULL DEFAULT 'owner'"},
};

std::string env_or_empty(const char* name) {
    const char* v = std::getenv(name);   // NOLINT(concurrency-mt-unsafe): read-only
    return v != nullptr ? std::string(v) : std::string();
}

// The model manager's view of the presets store.
class PresetStoreAdapter final : public fp::PresetStore {
public:
    explicit PresetStoreAdapter(std::shared_ptr<Presets> p) : p_(std::move(p)) {}
    [[nodiscard]] std::map<std::string, std::string> effective(std::string_view model_id) const override {
        std::map<std::string, std::string> out;
        for (auto& [k, v] : p_->effective(model_id)) out[k] = v;
        return out;
    }
    [[nodiscard]] bool has(std::string_view section) const override { return p_->has(section); }
    [[nodiscard]] Status update(std::string_view section, const std::map<std::string, std::string>& values) override {
        Json patch = Json::object();
        for (const auto& [k, v] : values) patch.set(k, Json(v));
        return p_->update(section, patch);
    }
    [[nodiscard]] const std::shared_ptr<Presets>& presets() const noexcept { return p_; }

private:
    std::shared_ptr<Presets> p_;
};

class ModelLibraryAdapter final : public fp::ModelLibrary {
public:
    explicit ModelLibraryAdapter(std::shared_ptr<Library> l) : l_(std::move(l)) {}
    [[nodiscard]] Result<Json> delete_model(std::string_view kind, std::string_view name) override { return l_->delete_model(kind, name); }

private:
    std::shared_ptr<Library> l_;
};

Status install_presets(app::Routes&, app::Services& svc) {
    auto presets = std::make_shared<Presets>(svc.paths().presets_path);
    if (auto st = svc.provide<Presets>(presets); !st) return st;
    return svc.provide<fp::PresetStore>(std::make_shared<PresetStoreAdapter>(presets));
}

Status install(app::Routes& routes, app::Services& svc) {
    const auto& p = svc.paths();
    auto lm = std::make_shared<LocalModels>();
    lm->presets = svc.find<Presets>();
    if (!lm->presets) return fail("unavailable", "localmodels needs the presets feature in this build");
    app::SettingsStore* settings = &svc.settings();
    LibraryPaths lp;
    lp.hf_hub = p.hf_hub;
    lp.models = p.models;
    lp.download_dir = [settings] {
        if (auto e = app::path_env("DOWNLOAD_DIR"); e && !e->empty()) return *e;
        return std::string(settings->settings()["download_dir"].string_or(""));
    };
    lm->library = std::make_shared<Library>(std::move(lp), lm->presets);
    HubConfig hc;
    hc.token = [settings] { return std::string(settings->settings()["hf_token"].string_or("")); };
    hc.memory_total = []() -> std::optional<std::uint64_t> {
        auto m = proc::system_memory();
        if (!m) return std::nullopt;
        return m->total;
    };
    lm->hub = std::make_shared<HubClient>(std::move(hc), lm->library);
    DownloadManager::Options dopt;
    dopt.embeddings_dir = std::filesystem::path(p.models) / "embeddings";
    dopt.db = &svc.db();
    lm->downloads = std::make_shared<DownloadManager>(lm->hub, lm->library, dopt);
    app::StatusBoard* board = &svc.status();
    board->set("downloads_active", Json(false));
    std::weak_ptr<DownloadManager> weak = lm->downloads;
    lm->downloads->on_done([board, weak](const Json&) {
        if (auto d = weak.lock()) board->set("downloads_active", Json(d->active()));
    });
    lm->llama_runtime.root = p.root;
    lm->llama_runtime.runtime = p.runtime;
    lm->llama_runtime.logs = p.logs;
    const double budget = svc.config().scheduler.memory_budget_gb;
    lm->llama_runtime.subagent_room = [settings, budget]() -> LlamaRuntimeConfig::SubagentRoom {
        const Json s = settings->settings();
        const auto limits = feat_agent::subagent_limits(s);
        // With a memory budget the estimate of one model decides what else stays loaded: no memory beyond it.
        if (limits.parallel == 1 || !s["subagents_enabled"].truthy() || s["memory_budget_gb"].double_or(0) > 0 || budget > 0) return {};
        return {limits.most(), limits.context > 0 ? limits.context : 64'000, limits.parallel > 0 ? 1'048'576 : 524'288};
    };
    lm->llama_runtime.guardian = env_or_empty("ASTRALA_NO_GUARDIAN").empty();
    // llamacpp.py LlamaCppProvider(): reaps servers a crashed or killed Astrala left behind.
    lm->llamacpp = std::make_shared<LlamaCppProvider>(lm->presets, lm->llama_runtime);
    // imagegen.py Reranker: GGUF rerankers through `llama serve --rerank` (found by feat_imagegen as Reranker).
    LlamaRerankerOptions ro;
    ro.runtime = lm->llama_runtime;
    {
        std::weak_ptr<Library> wl = lm->library;
        const std::filesystem::path models_dir = p.models;
        ro.model_roots = [wl, models_dir] {
            std::vector<std::filesystem::path> roots{models_dir};
            if (auto l = wl.lock()) for (auto& r : l->roots()) roots.push_back(std::move(r));
            return roots;
        };
        app::Services* sv = &svc;
        ro.before_start = [sv](const Json& info) { return sv->check_before_start("load", info); };
    }
    lm->reranker = std::make_shared<LlamaReranker>(std::move(ro));
    if (auto st = svc.provide<Reranker>(lm->reranker); !st) return st;
    if (auto st = svc.provide<LocalModels>(lm); !st) return st;
    if (auto st = svc.provide<fp::ModelLibrary>(std::make_shared<ModelLibraryAdapter>(lm->library)); !st) return st;
    svc.models().add_provider(lm->llamacpp);
    auto mgr = svc.find<fp::ProviderManager>();
    if (mgr) {
        const std::filesystem::path runtime = p.runtime;
        mgr->add_loaded_reporter([runtime](Json& out) {   // server.py models_loaded: find_servers()
            Json list = Json::array();
            for (const auto& s : find_servers(runtime)) list.push_back(s.to_json());
            out.set("llama_processes", list);
        });
    }
    if (auto view = svc.find<fp::SchedulerView>()) {
        std::weak_ptr<LlamaCppProvider> wp = lm->llamacpp;
        fp::SchedulerView* v = view.get();
        // manager.sweep(): llama.cpp servers of this process without a server object, logged as Python's
        // _log("unload", "llamacpp::<model>", reason="stray", verified=True).
        view->add_sweeper([wp, v](double) {
            auto prov = wp.lock();
            if (!prov) return;
            for (const auto& id : prov->sweep_strays())
                v->log_event("unload", id, Json::object({{"reason", Json("stray")}, {"verified", Json(true)}}));
        });
        // features/imagegen.py _reap_loop: the reranker child stops after idle_unload_seconds (0 = keep).
        std::weak_ptr<LlamaReranker> wr = lm->reranker;
        const std::filesystem::path runtime = p.runtime;
        view->add_sweeper([wr, settings, runtime](double) {
            if (auto rr = wr.lock()) (void)rr->reap(settings->settings()["idle_unload_seconds"].double_or(0));
            (void)reap_rerank_strays(runtime);
        });
    }
    // Data restore (core item 26): re-read models.ini, drop the cached model lists.
    std::weak_ptr<LocalModels> wlm = lm;
    std::weak_ptr<fp::ProviderManager> wmgr = mgr;
    svc.add_after_restore("localmodels.presets", [wlm, wmgr]() -> Status {
        auto l = wlm.lock();
        if (!l) return {};
        if (auto st = reload_after_restore(*l); !st) return st;
        if (auto m = wmgr.lock()) m->invalidate_models();
        return {};
    });
    return install_routes(routes, svc, lm);
}

Status shutdown(app::Services& svc) {
    if (auto lm = svc.find<LocalModels>()) {
        if (lm->downloads) lm->downloads->shutdown();
        if (lm->llamacpp) lm->llamacpp->shutdown();
        if (lm->reranker) lm->reranker->stop();
    }
    return {};
}

const app::Feature kPresetsFeature{
    .name = "presets",
    .order = 19,
    .policy = {},
    .schema = {},
    .install = install_presets,
    .startup = {},
    .shutdown = {},
    .maintenance = {},
};

const app::Feature kLocalModelsFeature{
    .name = "localmodels",
    .order = 25,
    .policy = kPolicy,
    .schema = kSchema,
    .install = install,
    .startup = {},
    .shutdown = shutdown,
    .maintenance = {},
};

constexpr const app::Feature* kFeatures[] = {&kPresetsFeature, &kLocalModelsFeature};

}   // namespace

astrala::app::FeatureSet astrala_features_localmodels();
astrala::app::FeatureSet astrala_features_localmodels() { return kFeatures; }
