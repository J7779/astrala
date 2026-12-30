// Sizing parallel subagents (see subagents.hpp).
#include "astrala/feat_agent/subagents.hpp"

#include <algorithm>
#include <vector>

namespace astrala::feat_agent {

namespace {

// The sizes to try, largest first: the chosen one, or those of the table, never more than one conversation may use.
std::vector<std::int64_t> sizes(const app::ContextPool& pool, const SubagentLimits& limits) {
    std::vector<std::int64_t> out;
    const auto add = [&](std::int64_t s) {
        if (pool.per_conversation > 0) s = std::min(s, pool.per_conversation);
        if (s >= kMinSubagentContext && (out.empty() || s < out.back())) out.push_back(s);
    };
    if (limits.context > 0) add(limits.context);
    else for (const auto s : kSubagentSizes) add(s);
    return out;
}

// 2% stays free: token counts between two steps are estimates.
std::int64_t free_tokens(const app::ContextPool& pool, std::int64_t used) { return pool.tokens - pool.tokens / 50 - std::max<std::int64_t>(used, 0); }

int fits(std::int64_t free, std::int64_t size, int most) {
    return free < size ? 0 : static_cast<int>(std::min<std::int64_t>(free / size, most));
}

}   // namespace

SubagentPlan plan_subagents(const app::ContextPool& pool, std::int64_t used, const SubagentLimits& limits, int want) {
    // One slot stays with the main conversation, so that its cached prompt survives.
    want = std::min({want, limits.most(), pool.slots - 1});
    if (want < 2) return {};
    if (!pool.shared) return {want, pool.per_conversation, false};   // every slot has its own part already
    const auto free = free_tokens(pool, used);
    const auto all = sizes(pool, limits);
    for (const auto size : all)
        if (fits(free, size, want) == want) return {want, size, true};
    if (all.empty()) return {};
    const int n = fits(free, all.back(), want);
    return n >= 2 ? SubagentPlan{n, all.back(), true} : SubagentPlan{};
}

Json subagent_capacity(const app::ContextPool& pool, std::int64_t used, const SubagentLimits& limits) {
    Json out = Json::array();
    const int most = std::min(limits.most(), pool.slots - 1);
    const auto add = [&](std::int64_t size, int n) {
        if (n >= 2) out.push_back(Json::object({{"tokens", size}, {"count", n}}));
    };
    if (!pool.shared) add(pool.per_conversation, most);
    else for (const auto size : sizes(pool, limits)) add(size, fits(free_tokens(pool, used), size, most));
    return out;
}

std::unique_ptr<PoolLedger::Share> PoolLedger::reserve(std::string_view model, app::ContextPool pool, std::int64_t used,
                                                       const SubagentLimits& limits, int want) {
    std::scoped_lock lock(mu_);
    auto& held = held_[std::string(model)];
    pool.slots -= held.slots;
    const auto plan = plan_subagents(pool, used + held.tokens, limits, want);
    if (plan.count < 2) return std::make_unique<Share>(nullptr, std::string(), plan);
    held.slots += plan.count;
    if (plan.shared) held.tokens += plan.tokens * plan.count;
    return std::make_unique<Share>(this, std::string(model), plan);
}

PoolLedger::Share::~Share() {
    if (ledger_ == nullptr) return;
    std::scoped_lock lock(ledger_->mu_);
    auto& held = ledger_->held_[model_];
    held.slots -= plan_.count;
    if (plan_.shared) held.tokens -= plan_.tokens * plan_.count;
}

}   // namespace astrala::feat_agent
