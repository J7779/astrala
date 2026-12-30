// How many subagents run at the same time, and with how much context each.
//
// One model reply may call `delegate` several times. A local model holds its conversations in one context pool
// (app::ContextPool, sized to the free memory when the model is loaded), so the pool decides: the largest size of
// kSubagentSizes at which every subagent of the reply fits beside the main conversation, else as many as fit at the
// smallest one while the others wait. With a 400,000-token pool that is 3 at 100,000 tokens or 5 at 64,000. A model
// somewhere else (Ollama, a cloud provider) has no pool here: its concurrency limit decides.
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

#include "astrala/app/provider.hpp"
#include "astrala/base/json.hpp"

namespace astrala::feat_agent {

inline constexpr int kAutoSubagents = 8;                 // the most at once when the setting is 0 (automatic)
inline constexpr int kMaxParallelSubagents = 16;
inline constexpr std::int64_t kMinSubagentContext = 8'000;
inline constexpr std::array<std::int64_t, 4> kSubagentSizes{128'000, 100'000, 64'000, 32'000};

// The settings subagent_parallel (0 = automatic, 1 = one at a time, N = at most N) and subagent_context (0 = automatic).
struct SubagentLimits {
    int parallel = 0;
    std::int64_t context = 0;
    [[nodiscard]] int most() const noexcept { return parallel > 0 ? parallel : kAutoSubagents; }
};
[[nodiscard]] inline SubagentLimits subagent_limits(const Json& settings) {   // inline: feat_localmodels reads them too
    const auto number = [&](std::string_view key) -> std::int64_t {
        const Json& v = settings[key];
        if (v.is_bool() || !v.is_number()) return 0;
        return static_cast<std::int64_t>(std::clamp(v.double_or(0), 0.0, 1e9));
    };
    SubagentLimits out;
    out.parallel = static_cast<int>(std::min<std::int64_t>(number("subagent_parallel"), kMaxParallelSubagents));
    if (const auto c = number("subagent_context"); c > 0) out.context = std::max(c, kMinSubagentContext);
    return out;
}

struct SubagentPlan {
    int count = 1;              // how many run at once; 1 = one after another, as an ordinary request
    std::int64_t tokens = 0;    // the most context each may use; 0 = no limit of its own
    bool shared = false;        // the tokens are part of the model's context pool (StreamOptions::shared_context)
};

// `used`: tokens of the pool that are taken (the main conversation, what other runs reserved). `want`: subagents asked for.
[[nodiscard]] SubagentPlan plan_subagents(const app::ContextPool& pool, std::int64_t used, const SubagentLimits& limits, int want);

// [{"tokens", "count"}]: how many fit at each size, largest size first; sizes at which fewer than two fit are left out.
[[nodiscard]] Json subagent_capacity(const app::ContextPool& pool, std::int64_t used, const SubagentLimits& limits);

// What running groups of subagents hold of each model's pool, so that two runs never count the same tokens.
class PoolLedger {
public:
    class Share {
    public:
        Share() = default;
        Share(PoolLedger* ledger, std::string model, SubagentPlan plan) : ledger_(ledger), model_(std::move(model)), plan_(plan) {}
        Share(const Share&) = delete;
        Share& operator=(const Share&) = delete;
        ~Share();
        [[nodiscard]] const SubagentPlan& plan() const noexcept { return plan_; }

    private:
        PoolLedger* ledger_ = nullptr;
        std::string model_;
        SubagentPlan plan_;
    };
    // Plans against what is left of the pool and reserves it until the Share goes.
    [[nodiscard]] std::unique_ptr<Share> reserve(std::string_view model, app::ContextPool pool, std::int64_t used,
                                                 const SubagentLimits& limits, int want);

private:
    struct Held {
        std::int64_t tokens = 0;
        int slots = 0;
    };
    std::mutex mu_;   // guards held_
    std::map<std::string, Held, std::less<>> held_;
};

}   // namespace astrala::feat_agent
