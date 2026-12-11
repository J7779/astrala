// Private: the HTTP routes and background work of the knowledge features.
#pragma once

#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

#include "astrala/app/feature.hpp"
#include "astrala/app/services.hpp"
#include "astrala/feat_knowledge/knowledge.hpp"

namespace astrala::feat_knowledge {

// features/knowledgex._WATCH: source id -> last scan and whether an update is running.
struct WatchState {
    struct Entry {
        std::optional<std::map<std::string, std::string>> snap;
        bool busy = false;
    };
    std::mutex mu;
    std::map<std::string, Entry> entries;
    void forget(const std::string& source_id);
};

[[nodiscard]] Status install_kb_routes(app::Routes& routes, app::Services& svc, std::shared_ptr<KnowledgeStore> store,
                                       std::shared_ptr<EmbeddingsService> emb, std::shared_ptr<WatchState> watch);
[[nodiscard]] Status install_kbx_routes(app::Routes& routes, app::Services& svc, std::shared_ptr<KnowledgeStore> store,
                                        std::shared_ptr<EmbeddingsService> emb, std::shared_ptr<WatchState> watch);
// features/knowledgex.drop_temp / maintenance / watch_once / _register_tools.
[[nodiscard]] Status drop_temp(KnowledgeStore& store, std::string_view kb_id);
[[nodiscard]] Json temp_maintenance(KnowledgeStore& store);
Json watch_once(KnowledgeStore& store, WatchState& watch);
[[nodiscard]] Status register_tools(app::Services& svc, std::shared_ptr<KnowledgeStore> store);

}   // namespace astrala::feat_knowledge
