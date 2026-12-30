// Fitting a llama.cpp model into the Mac's memory before it is loaded (see memfit.hpp). New in the C++ core
// (2026-12-10): the Python app had no memory check.
#include "astrala/feat_localmodels/memfit.hpp"

#include <algorithm>
#include <array>
#include <format>
#include <utility>

#include "astrala/base/text.hpp"
#include "astrala/proc/memguard.hpp"

namespace astrala::feat_localmodels {

namespace {

constexpr std::uint64_t kMiB = std::uint64_t{1} << 20;

// llama-fit-params options that change the memory (checked against the bundled engine on 2026-12-10). true: takes a
// value. --kv-unified, --mmproj, --spec-* and --cache-ram are llama-server options it refuses; the projector and the
// draft model are counted by the caller (extras), the prompt cache by the plan.
struct FitOption {
    std::string_view name;
    bool value;
};
constexpr std::array kFitOptions{
    FitOption{"-m", true},              FitOption{"--model", true},
    FitOption{"-c", true},              FitOption{"--ctx-size", true},
    FitOption{"-np", true},             FitOption{"--parallel", true},
    FitOption{"-b", true},              FitOption{"--batch-size", true},
    FitOption{"-ub", true},             FitOption{"--ubatch-size", true},
    FitOption{"-ctk", true},            FitOption{"--cache-type-k", true},
    FitOption{"-ctv", true},            FitOption{"--cache-type-v", true},
    FitOption{"-fa", true},             FitOption{"--flash-attn", true},
    FitOption{"-ngl", true},            FitOption{"--gpu-layers", true},
    FitOption{"--n-gpu-layers", true},  FitOption{"-ncmoe", true},
    FitOption{"--n-cpu-moe", true},     FitOption{"-cmoe", false},
    FitOption{"--cpu-moe", false},      FitOption{"--swa-full", false},
    FitOption{"-nkvo", false},          FitOption{"--no-kv-offload", false},
    FitOption{"--kv-offload", false},   FitOption{"-ot", true},
    FitOption{"--override-tensor", true}, FitOption{"--override-kv", true},
};

const FitOption* find_fit_option(std::string_view arg) {
    for (const auto& o : kFitOptions)
        if (o.name == arg) return &o;
    return nullptr;
}

std::vector<std::string> with_ctx(std::vector<std::string> args, std::int64_t ctx) {
    args.emplace_back("--ctx-size");
    args.push_back(std::to_string(ctx));
    return args;
}

// Makes the pool larger than one conversation's context when the memory for it is really spare. The context's memory
// grows linearly, so two estimates give the size that fits and a third one checks it.
template <typename NeedAt>
void grow_pool(FitPlan& plan, const FitRequest& rq, const NeedAt& need_at) {
    if (rq.extra_slots <= 0 || plan.ctx <= 0) return;
    const std::uint64_t keep = std::max(kPoolKeepFree, rq.spare / 4);
    if (rq.spare < keep || plan.need >= rq.spare - keep) return;
    const std::uint64_t limit = rq.spare - keep;
    const int slots = rq.extra_slots + 1;
    const std::int64_t want = std::min(plan.ctx + rq.extra_tokens, rq.max_pool) / 1024 * 1024;
    const std::int64_t least = plan.ctx + std::min(kMinPoolGain, plan.ctx);
    if (want < least) return;
    std::int64_t pool = want;
    auto need = need_at(pool, slots);
    if (!need) return;
    if (*need > limit) {
        const double share = static_cast<double>(limit - plan.need) / static_cast<double>(*need - plan.need);
        pool = (plan.ctx + static_cast<std::int64_t>(static_cast<double>(want - plan.ctx) * share)) / 1024 * 1024;
        if (pool < least) return;
        need = need_at(pool, slots);
        if (!need || *need > limit) return;
    }
    plan.pool = pool;
    plan.slots = slots;
    plan.need = *need;
}

}   // namespace

std::optional<FitEstimate> parse_fit_print(std::string_view out) {
    FitEstimate e;
    bool any = false;
    for (auto line : text::split(out, "\n")) {
        line = text::trim(line);
        std::vector<std::string_view> f;
        for (auto w : text::split(line, " "))
            if (!w.empty()) f.push_back(w);
        if (f.size() != 4) continue;
        const auto m = text::parse_int<std::uint64_t>(f[1]);
        const auto c = text::parse_int<std::uint64_t>(f[2]);
        const auto k = text::parse_int<std::uint64_t>(f[3]);
        if (!m || !c || !k) continue;
        e.model += *m * kMiB;
        e.context += *c * kMiB;
        e.compute += *k * kMiB;
        any = true;
    }
    if (!any) return std::nullopt;
    return e;
}

std::vector<std::string> fit_args(std::span<const std::string> server_args) {
    std::vector<std::string> out;
    for (std::size_t i = 0; i < server_args.size(); ++i) {
        const auto* o = find_fit_option(server_args[i]);
        if (o == nullptr) continue;
        if (!o->value) {
            out.push_back(server_args[i]);
            continue;
        }
        if (i + 1 >= server_args.size()) break;
        out.push_back(server_args[i]);
        out.push_back(server_args[++i]);
    }
    return out;
}

std::optional<std::int64_t> last_ctx(std::span<const std::string> args) {
    std::optional<std::int64_t> ctx;
    for (std::size_t i = 0; i + 1 < args.size(); ++i) {
        if (args[i] != "-c" && args[i] != "--ctx-size") continue;
        if (auto v = text::parse_int<std::int64_t>(args[i + 1])) ctx = *v;
    }
    return ctx;
}

Result<FitPlan> plan_fit(const FitRequest& request, const FitEstimator& estimate, std::string_view model_name) {
    FitPlan plan;
    const auto base = fit_args(request.server_args);
    std::int64_t ctx = last_ctx(request.server_args).value_or(0);
    if (ctx <= 0) ctx = request.default_ctx;
    const auto need_at = [&](std::int64_t c) -> std::optional<std::uint64_t> {
        if (!estimate) return std::nullopt;
        auto e = c > 0 ? estimate(with_ctx(base, c)) : estimate(base);
        if (!e) return std::nullopt;
        return e->total() + request.extras;
    };
    const std::string what = std::format("the model {}", model_name);
    auto first = need_at(ctx);
    if (!first) {
        // No estimate: the weights and extras must fit; the context cannot be sized without llama.cpp's numbers.
        plan.need = request.model_file + request.extras;
        if (auto st = proc::check_fits_in(plan.need, request.spare, what); !st) return std::unexpected(st.error());
        plan.warnings.push_back("Astrala could not estimate this model's context memory; only its files were checked "
                                "against free memory.");
    } else {
        plan.estimated = true;
        plan.need = *first;
        if (plan.need > request.spare) {
            // The largest context (a multiple of 1024, not under kMinFitContext) whose need fits.
            const std::int64_t floor = ctx > 0 ? std::min(ctx, kMinFitContext) : kMinFitContext;
            auto at_floor = need_at(floor);
            if (!at_floor || *at_floor > request.spare) {
                const std::uint64_t shown = at_floor ? *at_floor : plan.need;
                return std::unexpected(Error{"memory",
                    std::format("Not enough free memory for {}: even with a {}-token context it needs about {}, and "
                                "only {} can be used while keeping 1 GB free for macOS. Close other apps or unload other "
                                "models, or use a smaller model.", what, floor, proc::format_gb(shown),
                                proc::format_gb(request.spare))});
            }
            std::int64_t lo = floor, hi = ctx > 0 ? ctx : floor;   // need(lo) fits, need(hi) does not
            std::uint64_t lo_need = *at_floor;
            while (hi - lo > 1024) {
                std::int64_t mid = ((lo + hi) / 2) / 1024 * 1024;
                if (mid <= lo) mid = lo + 1024;
                if (mid >= hi) break;
                auto n = need_at(mid);
                if (n && *n <= request.spare) {
                    lo = mid;
                    lo_need = *n;
                } else {
                    hi = mid;
                }
            }
            plan.warnings.push_back(std::format("Context lowered from {} to {} tokens so the Mac keeps 1 GB of memory free "
                                                "({} spare when the model was loaded).", ctx, lo,
                                                proc::format_gb(request.spare)));
            ctx = lo;
            plan.need = lo_need;
        }
        plan.ctx = ctx;
        if (plan.warnings.empty()) {   // the context was not lowered: there may be room for more conversations
            grow_pool(plan, request, [&](std::int64_t tokens, int slots) -> std::optional<std::uint64_t> {
                auto args = with_ctx(base, tokens);
                args.emplace_back("--parallel");
                args.push_back(std::to_string(slots));
                auto e = estimate(args);
                if (!e) return std::nullopt;
                return e->total() + request.extras;
            });
        }
    }
    // The prompt cache gets what is left, capped at the preset's value (no limit = llama.cpp's default).
    const std::int64_t wanted = request.cache_ram_mib < 0 ? kDefaultCacheRamMiB : request.cache_ram_mib;
    const std::uint64_t left = request.spare > plan.need ? request.spare - plan.need : 0;
    std::int64_t cache = std::min<std::int64_t>(wanted, static_cast<std::int64_t>(left / kMiB));
    if (cache < kMinCacheRamMiB) cache = 0;
    if (cache < wanted && wanted > 0)
        plan.warnings.push_back(cache == 0 ? std::string("Prompt cache switched off to keep 1 GB of memory free.")
                                           : std::format("Prompt cache limited to {} MiB to keep 1 GB of memory free.", cache));
    plan.cache_ram_mib = cache;
    return plan;
}

std::vector<std::string> apply_fit(std::vector<std::string> server_args, const FitPlan& plan) {
    if (plan.ctx > 0) {
        server_args.emplace_back("--ctx-size");
        server_args.push_back(std::to_string(plan.pool > 0 ? plan.pool : plan.ctx));
    }
    if (plan.pool > 0) {
        server_args.insert(server_args.end(), {"--parallel", std::to_string(plan.slots), "--kv-unified",
                                               "--kv-unified-per-slot", std::to_string(plan.ctx)});
    }
    server_args.emplace_back("--cache-ram");
    server_args.push_back(std::to_string(plan.cache_ram_mib));
    return server_args;
}

}   // namespace astrala::feat_localmodels
