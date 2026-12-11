// Local GGUF reranking (Python: astrala/imagegen.py Reranker, used by features/imagegen.py v1_rerank).
//
// HEADER-ONLY for callers: `svc.find<astrala::feat_localmodels::Reranker>()` (provided by feature "localmodels",
// order 25) works without linking astrala_feat_localmodels. Thread-safe; calls are serialized (one child, one
// request at a time, as Python's asyncio.Lock).
#pragma once

#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/result.hpp"

namespace astrala::feat_localmodels {

class Reranker {
public:
    Reranker() = default;
    Reranker(const Reranker&) = delete;
    Reranker& operator=(const Reranker&) = delete;
    virtual ~Reranker() = default;

    // Reranker.rerank(path, query, docs): one relevance score per document, in input order (documents the server
    // leaves out score 0.0). Starts `llama serve -m <model_path> --rerank` on demand (or restarts it for another
    // model). `model_path` must be a local .gguf file inside the model folders (HF cache, models/, the download
    // folder) that passes require_safe_file; it is checked before anything starts.
    // Errors (Error.status is the HTTP status Python answers):
    //   503 "llama.cpp is not installed, so reranking is not available."
    //   500 "The reranker failed to start (see logs/rerank.log)."
    //   504 "The reranker did not become ready in time."
    //   502 "The reranker answered <code>."  (also 502 when the child cannot be reached)
    //   403 "The reranker model must be a GGUF file in the model library." (code "forbidden")
    //   422 require_safe_file's text (code "unsafe"); the licence gate's refusal (code "license", its status).
    [[nodiscard]] virtual Result<std::vector<double>> scores(std::string_view model_path, std::string_view query,
                                                             const std::vector<std::string>& documents,
                                                             std::stop_token stop) = 0;
};

}   // namespace astrala::feat_localmodels
