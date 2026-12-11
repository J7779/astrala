// The local-model services this package creates at install (server.py's module globals `presets`, `library`, `hub`,
// `downloads` and the llama.cpp provider). Other packages find them with svc.find<feat_localmodels::LocalModels>().
#pragma once

#include <memory>

#include "astrala/feat_localmodels/hfhub.hpp"
#include "astrala/feat_localmodels/library.hpp"
#include "astrala/feat_localmodels/llamacpp.hpp"
#include "astrala/feat_localmodels/presets.hpp"

namespace astrala::feat_localmodels {

struct LocalModels {
    std::shared_ptr<Presets> presets;            // <data>/models.ini
    std::shared_ptr<Library> library;            // HF cache + models/ scan
    std::shared_ptr<HubClient> hub;              // huggingface.co, pinned revisions
    std::shared_ptr<DownloadManager> downloads;  // verified downloads into the HF cache / models/embeddings
    LlamaRuntimeConfig llama_runtime;            // where llama.cpp is looked for and runs (set at install)
    std::shared_ptr<LlamaCppProvider> llamacpp;  // registered with svc.models() at install
    std::shared_ptr<LlamaReranker> reranker;     // also provided as Reranker (rerank.hpp)
};

// The after-restore listener's work (Python: svc.presets.load() after a restore): re-reads models.ini into the
// presets store and invalidates the library cache. A running llama-server is left alone. Errors from
// Presets::reload() are returned (the previous presets stay).
[[nodiscard]] Status reload_after_restore(LocalModels& lm);

}   // namespace astrala::feat_localmodels
