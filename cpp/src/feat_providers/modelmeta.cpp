// Ports astrala/modelmeta.py (ModelMeta: _static, info, refresh, observe, default_context, context_payload,
// reasoning_known, public). GGUF / MLX-folder sources come from providers implementing ModelInfoSource (WP-05, WP-25).
#include <algorithm>
#include <cmath>
#include <format>

#include "astrala/feat_providers/manager.hpp"
#include "astrala/feat_providers/openai_compat.hpp"
#include "internal.hpp"

namespace astrala::feat_providers {
namespace {
bool digits_positive(const std::string& s, std::int64_t& out) {
    if (s.empty() || !std::ranges::all_of(s, [](char c) { return c >= '0' && c <= '9'; })) return false;
    if (std::from_chars(s.data(), s.data() + s.size(), out).ec != std::errc()) return false;
    return out > 0;
}
Json opt(const std::optional<std::int64_t>& v) { return v ? Json(static_cast<long long>(*v)) : Json(); }
}   // namespace

ModelMeta::ModelMeta(ProviderManager& manager, std::string runtime_dir) : manager_(manager) {
    if (!runtime_dir.empty()) disk_ = std::make_unique<InfoCache>(std::filesystem::path(runtime_dir) / "modelinfo.json");
}

void ModelMeta::invalidate(std::string_view model_id) {
    std::lock_guard lock(mu_);
    if (model_id.empty()) mem_.clear();
    else if (auto it = mem_.find(model_id); it != mem_.end()) mem_.erase(it);
}

ModelInfo ModelMeta::static_info(std::string_view model_id) {
    const auto [pid, name] = split_id(model_id);
    const auto p = manager_.provider(pid);
    if (!p) return {};
    if (auto* src = dynamic_cast<ModelInfoSource*>(p.get())) return src->static_info(name).value_or(ModelInfo{});
    const auto* rm = dynamic_cast<const RemoteMeta*>(p.get());
    const Json raw = rm != nullptr ? rm->meta(name) : Json();
    if (!raw.truthy() || !raw.is_object()) return {};
    if (p->kind() == "ollama") return from_ollama_show(raw);
    if (p->kind() == "lmstudio") return from_lmstudio_model(raw);
    return from_openai_model(raw);
}

ModelInfo ModelMeta::info(std::string_view model_id) {
    const auto [pid, name] = split_id(model_id);
    const auto p = manager_.provider(pid);
    auto* src = p ? dynamic_cast<ModelInfoSource*>(p.get()) : nullptr;
    std::optional<ModelInfo> live = src != nullptr ? src->live_info(name) : std::nullopt;
    const double now = clock::now_unix();
    {
        std::lock_guard lock(mu_);
        if (auto it = mem_.find(model_id); it != mem_.end() && now - it->second.first < (live ? 60.0 : 5.0) && !it->second.second.sources.empty())
            return it->second.second;
    }
    ModelInfo info = static_info(model_id);
    if (live) info = info.merge(*live);
    std::lock_guard lock(mu_);
    if (auto it = observed_.find(model_id); it != observed_.end()) info = info.merge(it->second);
    mem_[std::string(model_id)] = {now, info};
    return info;
}

ModelInfo ModelMeta::refresh(std::string_view model_id, std::stop_token stop) {
    const auto [pid, name] = split_id(model_id);
    const auto p = manager_.provider(pid);
    if (p && p->kind() == "ollama") {
        if (auto* rm = dynamic_cast<RemoteMeta*>(p.get()); rm != nullptr && rm->meta(name).is_null()) {
            (void)rm->show(name, stop);
            std::lock_guard lock(mu_);
            if (auto it = mem_.find(model_id); it != mem_.end()) mem_.erase(it);
        }
    }
    return info(model_id);
}

void ModelMeta::observe(std::string_view model_id, bool saw_reasoning, bool saw_tool_call) {
    if (!saw_reasoning && !saw_tool_call) return;
    const ModelInfo base = info(model_id);
    if ((!saw_reasoning || base.reasoning.supported) && (!saw_tool_call || base.tools == std::optional<bool>(true))) return;
    std::lock_guard lock(mu_);
    observed_[std::string(model_id)] = feat_providers::observe(base, saw_reasoning, saw_tool_call);
    if (auto it = mem_.find(model_id); it != mem_.end()) mem_.erase(it);
}

std::optional<std::int64_t> ModelMeta::default_context(std::string_view model_id, const ModelInfo& info) {
    const auto [pid, name] = split_id(model_id);
    std::map<std::string, std::string> v;
    if (auto* ps = manager_.presets()) v = ps->effective(model_id);
    std::int64_t n = 0;
    if (pid == "llamacpp") {
        const auto it = v.find("ctx-size");
        if (it != v.end() && digits_positive(it->second, n)) return n;
        if (it != v.end() && it->second == "0") return info.context_max;   // asked for: the trained context
        return default_context_max(info);
    }
    if (auto it = v.find("astrala-context"); it != v.end() && digits_positive(it->second, n)) return n;
    if (info.context_default && *info.context_default != 0) return info.context_default;
    const auto p = manager_.provider(pid);
    if (p) {
        if (auto c = p->context_size(name); c && *c != 0) return c;
        if (p->managed()) return default_context_max(info);   // runs in this machine's memory
    }
    return info.context_max;
}

Json ModelMeta::context_payload(std::string_view model_id, std::optional<std::int64_t> override_) {
    const ModelInfo inf = info(model_id);
    const auto [pid, name] = split_id(model_id);
    const auto p = manager_.provider(pid);
    const auto def = default_context(model_id, inf);
    const std::optional<std::int64_t> current = override_ && *override_ != 0 ? override_ : def;
    bool ready = false;
    for (const auto& row : manager_.loaded_public().items())
        if (row["model"].string_or("") == model_id && row["state"].string_or("") == "ready") ready = true;
    const auto loaded = (p && ready) ? p->context_size(name) : std::nullopt;
    int kv_bits = 16;
    if (pid == "mlx" && manager_.presets() != nullptr) {
        const auto eff = manager_.presets()->effective(model_id);
        std::int64_t b = 0;
        if (auto it = eff.find("astrala-mlx-kv-bits"); it != eff.end() && digits_positive(it->second, b) && b < 64) kv_bits = static_cast<int>(b);
    }
    auto est = [&](std::optional<std::int64_t> n) -> Json {
        if (!n || *n == 0) return Json();
        return opt(estimate_context_memory(inf, *n, kv_bits));
    };
    // The cost of 1000 more tokens at the current size: windowed layers stop growing, so it is less than the first 1000.
    const auto now = current && *current >= 1000 ? estimate_context_memory(inf, *current, kv_bits) : std::nullopt;
    const Json per_1k = now ? Json(static_cast<long long>(std::llround(static_cast<double>(*now) / static_cast<double>(*current) * 1000.0))) : est(1000);
    const std::string kind = p ? std::string(p->kind()) : std::string();
    const std::string applies = kind == "llamacpp" ? "reload" : kind == "ollama" ? "request" : kind == "lmstudio" ? "reload" : "limit";
    const std::string note = applies == "reload"    ? "The model restarts with the new size; the conversation is kept."
                             : applies == "request" ? "Sent with each request (num_ctx); Ollama reloads the model when the size changes."
                                                    : "Enforced by Astrala: the meter and automatic compaction use this size.";
    return Json::object({{"current", opt(current)}, {"default", opt(def)}, {"max", opt(inf.context_max)},
                         {"min", static_cast<long long>(kMinContext)},
                         {"override", override_ && *override_ != 0 ? opt(override_) : Json()}, {"loaded", opt(loaded)},
                         {"memory_bytes", est(current)}, {"memory_bytes_max", est(inf.context_max)}, {"bytes_per_1k", per_1k},
                         {"applies", applies}, {"note", note}});
}

bool ModelMeta::reasoning_known(const ModelInfo& info) {
    return info.reasoning.supported || (info.template_ && !info.template_->empty()) ||
           std::ranges::any_of(info.sources, [](const std::string& s) { return s.find("ollama") != std::string::npos || s == "observed"; });
}

Json ModelMeta::public_info(std::string_view model_id) {
    const ModelInfo inf = info(model_id);
    Json out = inf.to_public();
    out.set("context_default", opt(default_context(model_id, inf)));
    Json r = out["reasoning"].is_object() ? out["reasoning"] : Json::object();
    r.set("known", reasoning_known(inf));
    out.set("reasoning", std::move(r));
    return out;
}

}   // namespace astrala::feat_providers
