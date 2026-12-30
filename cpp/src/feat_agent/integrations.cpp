// Default seams over other packages when their libraries are linked into the same binary: the model presets
// (feat_providers PresetStore: presets.sampling / effective["astrala-system-prompt"]) and the knowledge store
// (feat_knowledge KnowledgeStore: delete_kb, copy_kb, sources, add_source) and flows.clean_flows (feat_flows). A package that provides the seam itself
// with svc.provide<T>() wins.
#include "astrala/base/text.hpp"
#include "internal.hpp"
#include "service.hpp"

#if defined(ASTRALA_HAVE_PROVIDERS)
#include "astrala/feat_providers/manager.hpp"
#endif
#if defined(ASTRALA_HAVE_FLOWS)
#include "astrala/feat_flows/flows.hpp"
#endif
#if defined(ASTRALA_HAVE_KNOWLEDGE)
#include "astrala/feat_knowledge/knowledge.hpp"
#include "astrala/feat_knowledge/retrieval.hpp"
#endif

namespace astrala::feat_agent {

#if defined(ASTRALA_HAVE_PROVIDERS)
namespace {
class PresetSeam final : public ModelPresets {
public:
    explicit PresetSeam(app::Services& svc) : svc_(&svc) {}
    [[nodiscard]] Json sampling(std::string_view model_id) const override {
        Json out = Json::object();
        auto* store = presets();
        if (store == nullptr) return out;
        const auto values = store->effective(model_id);
        static const std::pair<std::string_view, std::string_view> keys[] = {
            {"temp", "temperature"}, {"top-p", "top_p"}, {"top-k", "top_k"}, {"min-p", "min_p"},
            {"repeat-penalty", "repeat_penalty"}, {"presence-penalty", "presence_penalty"},
            {"frequency-penalty", "frequency_penalty"}, {"seed", "seed"}};
        for (const auto& [key, param] : keys) {
            auto it = values.find(std::string(key));
            if (it == values.end()) continue;
            if (param == "top_k" || param == "seed") {
                if (auto i = detail::py_int(Json(it->second))) out.set(param, *i);
            } else if (auto d = text::parse_double(text::trim(it->second))) {
                out.set(param, *d);
            }
        }
        if (auto it = values.find("astrala-max-tokens"); it != values.end() && !it->second.empty()) {
            if (auto i = detail::py_int(Json(it->second))) out.set("max_tokens", *i);
        }
        if (auto it = values.find("astrala-reasoning"); it != values.end()) {
            const std::string& r = it->second;
            if (feat_providers::is_reasoning_setting(r)) out.set("reasoning", r);
        }
        return out;
    }
    [[nodiscard]] std::string system_prompt(std::string_view model_id) const override {
        auto* store = presets();
        if (store == nullptr) return {};
        const auto values = store->effective(model_id);
        auto it = values.find("astrala-system-prompt");
        return it == values.end() ? std::string() : it->second;
    }

private:
    feat_providers::PresetStore* presets() const {
        if (auto p = svc_->find<feat_providers::PresetStore>()) return p.get();
        if (auto m = svc_->find<feat_providers::ProviderManager>()) return m->presets();
        return nullptr;
    }
    app::Services* svc_;
};
}   // namespace
std::shared_ptr<ModelPresets> default_presets(app::Services& svc) { return std::make_shared<PresetSeam>(svc); }

namespace {
class ManagerHold final : public ModelHold {
public:
    ManagerHold(std::shared_ptr<feat_providers::ProviderManager> mgr, std::string model)
        : mgr_(mgr), model_(std::move(model)), hold_(mgr->hold(model_)) {}
    ~ManagerHold() override {
        if (auto m = mgr_.lock()) m->unhold(hold_);
    }
    [[nodiscard]] const std::string& model() const noexcept override { return model_; }
    void pause(bool paused) override {
        if (auto m = mgr_.lock()) m->pause_hold(hold_, paused);
    }

private:
    std::weak_ptr<feat_providers::ProviderManager> mgr_;
    std::string model_;
    std::shared_ptr<feat_providers::Hold> hold_;
};
}   // namespace

std::unique_ptr<ModelHold> hold_model(app::Services& svc, std::string_view model_id) {
    auto mgr = svc.find<feat_providers::ProviderManager>();
    if (!mgr) return nullptr;
    return std::make_unique<ManagerHold>(std::move(mgr), std::string(model_id));
}

ConcurrencyLimits concurrency_limits(app::Services& svc) {
    ConcurrencyLimits out;
    if (auto view = svc.find<feat_providers::SchedulerView>()) {
        const auto l = view->limits();
        out = {std::max(1, l.max_concurrent_per_model), std::max(1, l.remote_concurrency), std::max(0, l.per_user_concurrent)};
    }
    return out;
}
#else
std::shared_ptr<ModelPresets> default_presets(app::Services&) { return nullptr; }
std::unique_ptr<ModelHold> hold_model(app::Services&, std::string_view) { return nullptr; }
ConcurrencyLimits concurrency_limits(app::Services&) { return {}; }
#endif

std::optional<AgentNormalizers> default_normalizers([[maybe_unused]] app::Services& svc) {
    std::optional<AgentNormalizers> out;
#if defined(ASTRALA_HAVE_KNOWLEDGE)
    if (auto store = svc.find<feat_knowledge::KnowledgeStore>()) {
        AgentNormalizers& n = out.emplace();
        std::weak_ptr<feat_knowledge::KnowledgeStore> weak = store;
        n.normalize_kb = [](const Json& kb) { return feat_knowledge::normalize_kb(kb); };   // knowledge.normalize_kb
        n.delete_kb = [weak](std::string_view kb) {
            if (auto s = weak.lock()) (void)s->delete_kb(kb);
        };
        n.copy_kb = [weak](std::string_view from, std::string_view to) {
            if (auto s = weak.lock()) (void)s->copy_kb(from, to);
        };
        n.kb_sources = [weak](std::string_view kb) -> Json {
            auto s = weak.lock();
            if (!s) return Json::array();
            auto r = s->sources(kb);
            return r && r->is_array() ? *r : Json::array();
        };
        n.add_source = [weak](std::string_view kb, std::string_view kind, std::string_view ref, std::string_view title) -> Status {
            auto s = weak.lock();
            if (!s) return fail("unavailable", "knowledge");
            auto r = s->add_source(kb, kind, ref, title);
            if (!r) return std::unexpected(r.error());
            return {};
        };
    }
#endif
#if defined(ASTRALA_HAVE_FLOWS)
    // studio.normalize -> flows.clean_flows (studio.py:100). Null = Python's TypeError (normalize_agent: 500).
    if (!out) out.emplace();
    out->clean_flows = [](const Json& flows) -> Json { return feat_flows::clean_flows(flows).value_or(Json()); };
#endif
    return out;
}

}   // namespace astrala::feat_agent
