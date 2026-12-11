// Read-only view of the model scheduler, plus its event log, sweeper and rerank hooks (WP-04). HEADER-ONLY for the
// caller: packages use it through `svc.find<astrala::feat_providers::SchedulerView>()` without linking
// astrala_feat_providers (the ProviderManager provides it at install). Every method is thread-safe and never blocks
// on a model load; rerank() makes one bounded network request.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::feat_providers {

// manager.DEFAULT_LIMITS.
struct SchedulerLimits {
    double memory_budget_gb = 0.0;
    int max_concurrent_per_model = 1;
    int remote_concurrency = 4;
    int per_user_concurrent = 0;
    int queue_max = 64;
    double slice_seconds = 45.0;
    double load_timeout = 900.0;
};

// One slot of the scheduler (manager.Slot), copied.
struct SlotInfo {
    std::string model;                       // "<provider>::<name>"
    std::string provider;
    std::string state;                       // loading | downloading | ready | unloading | error
    int generating = 0;                      // Slot.active: generations running on it now
    int queued = 0;                          // requests waiting for this model (preloads not counted)
    std::optional<double> loaded_at;         // time.time() when it became ready
    double last_used = 0;
    std::optional<std::int64_t> context;     // the context it was (re)started with (Slot.context)
    std::optional<std::int64_t> context_size;   // what the provider reports while ready
    std::int64_t est_bytes = 0;              // the estimate used for the memory budget
};

// rerank.py limits.
inline constexpr std::size_t kRerankMaxDocs = 100;          // MAX_DOCS
inline constexpr std::size_t kRerankMaxDocChars = 4000;     // MAX_DOC_CHARS (code points)
inline constexpr std::size_t kRerankMaxQueryChars = 2000;   // query[:2000]
inline constexpr double kRerankTimeout = 60.0;              // model_scores timeout (seconds)

// Optional provider capability: rerank.model_scores against the provider's own endpoint (/v1/rerank, then /rerank).
// The provider adds its own credentials; nothing about the endpoint (URL, headers, key) is returned. One score per
// document in `texts` (at most kRerankMaxDocs are sent). Errors carry rerank.py's messages.
class Reranking {
public:
    Reranking() = default;
    Reranking(const Reranking&) = delete;
    Reranking& operator=(const Reranking&) = delete;
    virtual ~Reranking() = default;
    [[nodiscard]] virtual Result<std::vector<double>> rerank(std::string_view name, std::string_view query,
                                                             const std::vector<std::string>& texts, std::stop_token stop) = 0;
};

class SchedulerView {
public:
    SchedulerView() = default;
    SchedulerView(const SchedulerView&) = delete;
    SchedulerView& operator=(const SchedulerView&) = delete;
    virtual ~SchedulerView() = default;

    // Every slot, in load order.
    [[nodiscard]] virtual std::vector<SlotInfo> slots() const = 0;
    // The limits in force; memory_budget_gb is the settings value when set (as the scheduler uses it), else config.
    [[nodiscard]] virtual SchedulerLimits limits() const = 0;
    // Generations in flight right now (manager.generating, a count).
    [[nodiscard]] virtual int generating() const = 0;
    // Requests waiting in the queue (preloads not counted).
    [[nodiscard]] virtual int queued() const = 0;
    // manager.events: [{"t", "action", "model", ...extra}] oldest first, at most kEventLog (200) entries. Actions:
    // load {seconds, context}, unload {reason, verified, freed_bytes, note}, load_failed / load_refused {error},
    // plus what packages append (fit_warning {need_bytes, limit_bytes}).
    [[nodiscard]] virtual Json events() const = 0;
    // Appends {"t": now, "action": action, "model": model, ...extra (object members)} to the event log.
    virtual void log_event(std::string_view action, std::string_view model, const Json& extra) = 0;
    // manager.sweepers: called after each sweep with the idle seconds (0 = force: free everything idle now).
    // Runs on the scheduler's reaper thread; must not block for long and must not call back into the scheduler.
    virtual void add_sweeper(std::function<void(double)> fn) = 0;
    // rerank.model_scores(manager, model_id, query, texts): through the provider's Reranking capability.
    // Errors ("invalid" 400 / "unavailable" 502) carry Python's texts, e.g. "Unknown rerank model 'x'." or
    // "This provider has no HTTP endpoint for reranking (add the rerank server as a custom provider)."; the caller
    // falls back to its built-in reranker as rerank.rerank does.
    [[nodiscard]] virtual Result<std::vector<double>> rerank(std::string_view model_id, std::string_view query,
                                                             const std::vector<std::string>& texts, std::stop_token stop) = 0;
};

}   // namespace astrala::feat_providers
