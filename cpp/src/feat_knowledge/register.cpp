// Features of the knowledge package (ARCHITECTURE §5): "knowledge" (order 40: server.py's knowledge-base routes,
// /api/embeddings, the Knowledge and Embeddings services) and "knowledgex" (113: astrala/features/knowledgex.py).
// knowledgex.POLICY is copied verbatim; the server.py routes are covered by access.POLICY (core). The kb_sources /
// kb_chunks tables are the core schema (astrala/db.py); knowledgex.SCHEMA is copied verbatim (schema.sql.inc).
#include <array>
#include <chrono>
#include <memory>
#include <mutex>
#include <cmath>
#include <cstdlib>
#include <span>

#include "astrala/app/feature.hpp"
#include "astrala/app/services.hpp"
#include "astrala/feat_knowledge/knowledge.hpp"
#include "astrala/feat_localmodels/library.hpp"
#include "astrala/feat_providers/scheduler.hpp"
#include "astrala/feat_localmodels/localmodels.hpp"
#include "kb_internal.hpp"
#include "routes.hpp"

namespace astrala::feat_knowledge {
namespace {

using app::Feature;
using app::PolicyRule;
using app::Role;
using app::SchemaStep;

constexpr std::string_view kSchemaSql =
#include "schema.sql.inc"
    ;

// features/knowledgex.POLICY, verbatim.
constexpr PolicyRule kKnowledgexPolicy[] = {
    {app::kAnyMethod, R"(^/api/kbx/chatfile(/|$))", Role::user},
    {app::kAnyMethod, R"(^/api/kbx/)", Role::builder},
};
constexpr SchemaStep kKnowledgexSchema[] = {{kSchemaSql, {}, {}, {}}};

double watch_poll_seconds() {
    // features/knowledgex.WATCH_POLL: ASTRALA_KBX_WATCH_POLL (default 5 s)
    if (const char* v = std::getenv("ASTRALA_KBX_WATCH_POLL"); v != nullptr && *v != '\0') {
        char* end = nullptr;
        const double d = std::strtod(v, &end);
        if (end != v && std::isfinite(d) && d > 0) return d;
    }
    return 5.0;
}

// WP-05's Library (HF cache + models/embeddings, hub.py Library) as the embedder's model list. Without the
// localmodels feature (installed at order 25, before this one) the <models>/embeddings folder scan is used.
class LibraryEmbeddingModels final : public EmbeddingModels {
public:
    explicit LibraryEmbeddingModels(std::shared_ptr<feat_localmodels::Library> lib) : lib_(std::move(lib)) {}
    Json embedding_models() override {
        Json out = Json::array();
        const Json all = lib_->scan();
        for (const auto& m : all.items())
            if (m["type"].is_string() && m["type"].str() == "embedding") out.push_back(m);
        return out;
    }
    std::optional<std::string> embedding_path(std::string_view repo) override { return lib_->embedding_path(repo); }

private:
    std::shared_ptr<feat_localmodels::Library> lib_;
};

std::shared_ptr<EmbeddingModels> embedding_models_for(app::Services& svc) {
    if (auto lm = svc.find<feat_localmodels::LocalModels>(); lm && lm->library) return std::make_shared<LibraryEmbeddingModels>(lm->library);
    return folder_embedding_models(svc.paths().models);
}

Status install_knowledge(app::Routes& routes, app::Services& svc) {
    // one store per Services instance, found by the other hooks through svc.find<>
    auto emb = std::make_shared<EmbeddingsService>(embedding_models_for(svc), &svc);
    KnowledgeOptions opt;
    opt.guard_urls = svc.config().is_server();
    opt.kb_files = svc.paths().kb_files;
    opt.data_dir = svc.paths().data;
    opt.work_dir = std::filesystem::path(svc.paths().runtime) / "kb-extract";
    auto store = std::make_shared<KnowledgeStore>(&svc, svc.db(), *emb, std::move(opt));
    auto watch = std::make_shared<WatchState>();
    if (auto st = svc.set_embeddings(emb); !st) return st;
    if (auto st = svc.set_knowledge(store); !st) return st;
    if (auto st = svc.provide<EmbeddingsService>(emb); !st) return st;
    if (auto st = svc.provide<KnowledgeStore>(store); !st) return st;
    if (auto st = svc.provide<WatchState>(watch); !st) return st;
    return install_kb_routes(routes, svc, store, emb, watch);
}

Status startup_knowledge(app::Services& svc) {
    // manager.sweepers.append(embeddings.sweep): the scheduler's reaper calls it after each sweep with the idle
    // seconds (0 = free now). sweep() only takes the embedder's own lock; it never calls back into the scheduler.
    std::weak_ptr<EmbeddingsService> weak = svc.find<EmbeddingsService>();
    if (auto sched = svc.find<feat_providers::SchedulerView>()) {
        sched->add_sweeper([weak](double idle) {
            if (auto e = weak.lock()) (void)e->sweep(idle);
        });
        return {};
    }
    // A build without the providers package has no scheduler: the same sweep on a 60 s timer.
    app::Services* s = &svc;
    svc.background().every("embeddings-sweep", std::chrono::seconds(60), std::chrono::seconds(60), [weak, s](std::stop_token) {
        if (auto e = weak.lock()) {
            const double idle = s->settings().settings()["idle_unload_seconds"].double_or(0);
            if (idle > 0) (void)e->sweep(idle);
        }
    });
    return {};
}

Status shutdown_knowledge(app::Services& svc) {
    if (auto st = svc.find<KnowledgeStore>()) st->stop_all();
    return {};
}

Status install_knowledgex(app::Routes& routes, app::Services& svc) {
    auto store = svc.find<KnowledgeStore>();
    if (!store) return fail("unavailable", "the knowledge feature is not installed", 503);
    return install_kbx_routes(routes, svc, store, svc.find<EmbeddingsService>(), svc.find<WatchState>());
}

Status startup_knowledgex(app::Services& svc) {
    auto store = svc.find<KnowledgeStore>();
    if (!store) return {};
    // speech-to-text for audio sources: the media package sets it with KnowledgeStore::set_transcriber
    if (auto st = register_tools(svc, store); !st)
        svc.log().write(app::LogLevel::info, "astrala.knowledgex", "knowledgex tools: " + st.error().message);
    std::weak_ptr<KnowledgeStore> ws = store;
    std::weak_ptr<WatchState> ww = svc.find<WatchState>();
    const auto poll = std::chrono::milliseconds(static_cast<std::int64_t>(watch_poll_seconds() * 1000));
    svc.background().every("kbx-watch", poll, poll, [ws, ww](std::stop_token) {
        auto s = ws.lock();
        auto w = ww.lock();
        if (s && w) (void)watch_once(*s, *w);
    });
    return {};
}

Json maintenance_knowledgex(app::Services& svc) {
    auto store = svc.find<KnowledgeStore>();
    if (!store) return Json::object({{"temp_removed", 0}});
    return temp_maintenance(*store);
}

const Feature kKnowledge{.name = "knowledge", .order = 40, .policy = {}, .schema = {}, .install = install_knowledge,
                         .startup = startup_knowledge, .shutdown = shutdown_knowledge, .maintenance = {}};
const Feature kKnowledgex{.name = "knowledgex", .order = 113, .policy = kKnowledgexPolicy, .schema = kKnowledgexSchema,
                          .install = install_knowledgex, .startup = startup_knowledgex, .shutdown = {}, .maintenance = maintenance_knowledgex};
constexpr std::array<const Feature*, 2> kAll = {&kKnowledge, &kKnowledgex};

}   // namespace
}   // namespace astrala::feat_knowledge

// The accessor the generated feature table calls (ASTRALA_FEATURE_SET).
astrala::app::FeatureSet astrala_features_knowledge();
astrala::app::FeatureSet astrala_features_knowledge() { return astrala::feat_knowledge::kAll; }
