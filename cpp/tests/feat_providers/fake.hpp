// Test doubles for the scheduler: tests/fakes.py FakeProvider / FakeStore / make_manager in C++.
#pragma once

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "astrala/feat_providers/manager.hpp"

namespace fptest {

using astrala::Json;
namespace app = astrala::app;
namespace fp = astrala::feat_providers;

inline void sleep_for(double seconds) { std::this_thread::sleep_for(std::chrono::duration<double>(seconds)); }

struct History {
    std::string what, name;
    std::optional<std::int64_t> context;   // load
    std::vector<std::string> loaded;       // gen_start
};

// Behaves like a managed backend and records everything (tests/fakes.py FakeProvider).
class FakeProvider final : public app::Provider {
public:
    explicit FakeProvider(std::string pid = "fake", bool managed = true, bool multi = true, double load_time = 0.02)
        : id_(std::move(pid)), managed_(managed), multi_(multi), load_time_(load_time) {}
    ~FakeProvider() override { shutdown(); }

    std::map<std::string, std::int64_t> models{{"a", 4'000'000'000}, {"b", 4'000'000'000}, {"c", 4'000'000'000}};
    std::set<std::string> fail;
    std::map<std::string, int> parallel;
    std::vector<std::string> chunks;   // empty = "reply from <name>"
    std::set<std::string> features;
    double gen_time = 0.02;

    std::string_view id() const noexcept override { return id_; }
    std::string_view kind() const noexcept override { return id_; }
    std::string_view label() const noexcept override { return id_; }
    bool managed() const noexcept override { return managed_; }
    bool multi() const noexcept override { return multi_; }
    Json detect(std::stop_token) override { return Json::object({{"available", true}, {"detail", "fake"}}); }
    astrala::Result<Json> list_models(std::stop_token) override {
        std::lock_guard lock(mu_);
        Json out = Json::array();
        for (const auto& [n, size] : models)
            out.push_back(Json::object({{"name", n}, {"label", n}, {"type", "fake"}, {"size", static_cast<long long>(size)},
                                        {"vision", false}, {"loaded", mem_.contains(n)}, {"embedding", false}}));
        return out;
    }
    astrala::Status load(std::string_view name, std::optional<std::int64_t> context) override {
        std::lock_guard lock(mu_);
        const std::string n(name);
        mem_[n] = Mem{"loading", context};
        history_.push_back({"load", n, context, {}});
        max_loaded_ = std::max(max_loaded_, mem_.size());
        const std::uint64_t gen = ++load_gen_[n];
        timers_.emplace_back([this, n, gen](std::stop_token stop) {
            std::unique_lock l(mu_);
            cv_.wait_for(l, stop, std::chrono::duration<double>(load_time_), [] { return false; });
            if (auto it = mem_.find(n); it != mem_.end() && load_gen_[n] == gen) it->second.state = fail.contains(n) ? "error" : "ready";
        });
        return {};
    }
    astrala::Status unload(std::string_view name) override {
        std::lock_guard lock(mu_);
        if (auto it = mem_.find(name); it != mem_.end()) {
            mem_.erase(it);
            history_.push_back({"unload", std::string(name), std::nullopt, {}});
        }
        return {};
    }
    Json status(std::string_view name) const override {
        std::lock_guard lock(mu_);
        const auto it = mem_.find(name);
        if (it == mem_.end())
            return Json::object({{"state", "idle"}, {"model", Json()}, {"error", Json()}, {"progress", Json()}, {"memory_bytes", Json()}});
        const auto sz = models.find(std::string(name));
        return Json::object({{"state", it->second.state}, {"model", std::string(name)},
                             {"error", it->second.state == "error" ? Json("boom: the fake load failed") : Json()}, {"progress", Json()},
                             {"memory_bytes", sz != models.end() ? Json(static_cast<long long>(sz->second)) : Json()},
                             {"context", it->second.context ? Json(static_cast<long long>(*it->second.context)) : Json()}});
    }
    std::vector<std::string> loaded() const override {
        std::lock_guard lock(mu_);
        std::vector<std::string> out;
        for (const auto& [n, m] : mem_) out.push_back(n);
        return out;
    }
    bool verify_unloaded(std::string_view name) override {
        const auto l = loaded();
        return std::ranges::find(l, name) == l.end();
    }
    std::optional<std::int64_t> context_size(std::string_view name) const override {
        std::lock_guard lock(mu_);
        const auto it = mem_.find(name);
        if (it != mem_.end() && it->second.context && *it->second.context != 0) return it->second.context;
        return 8192;
    }
    bool supports_vision(std::string_view) const override { return false; }
    std::optional<int> concurrency(std::string_view name) const override {
        std::lock_guard lock(mu_);
        const auto it = parallel.find(std::string(name));
        return it == parallel.end() ? std::nullopt : std::optional(it->second);
    }
    std::set<std::string> request_features(std::string_view) const override { return features; }
    std::optional<std::int64_t> memory_bytes() const override { return std::nullopt; }
    void stream(std::string_view name, const app::ChatRequest& request, const app::ProviderSink& sink, std::stop_token stop) override {
        app::ProviderEvent ev;
        {
            std::unique_lock lock(mu_);
            const auto it = mem_.find(name);
            if (it == mem_.end() || it->second.state != "ready") {
                lock.unlock();
                ev.kind = app::ProviderEvent::Kind::error;
                ev.text = std::string(name) + " is not loaded";
                (void)sink(ev);
                return;
            }
            params_.push_back(request.params);
            seen_.push_back(request.messages);
            std::vector<std::string> names;
            for (const auto& [n, m] : mem_) names.push_back(n);
            history_.push_back({"gen_start", std::string(name), std::nullopt, names});
            cv_.wait_for(lock, stop, std::chrono::duration<double>(gen_time), [] { return false; });
        }
        bool finished = false;
        if (!stop.stop_requested()) {
            const std::vector<std::string> pieces = chunks.empty() ? std::vector<std::string>{"reply from " + std::string(name)} : chunks;
            bool alive = true;
            for (const auto& p : pieces) {
                ev.kind = app::ProviderEvent::Kind::text;
                ev.text = p;
                if (!sink(ev)) {
                    alive = false;
                    break;
                }
            }
            if (alive) {
                finished = true;
                app::ProviderEvent done;
                done.kind = app::ProviderEvent::Kind::done;
                done.stats.prompt_tokens = 3;
                done.stats.output_tokens = 3;
                done.stats.finish_reason = "stop";
                (void)sink(done);
            }
        }
        std::lock_guard lock(mu_);
        if (!finished) ++closed_;
        history_.push_back({"gen_end", std::string(name), std::nullopt, {}});
    }
    astrala::Result<std::vector<std::vector<float>>> embed(std::string_view, const std::vector<std::string>& texts, std::stop_token) override {
        return std::vector<std::vector<float>>(texts.size(), std::vector<float>{1.0F, 0.0F});
    }
    void shutdown() noexcept override {
        std::vector<std::jthread> t;
        {
            std::lock_guard lock(mu_);
            t.swap(timers_);
        }
        t.clear();
    }

    // ---- observations
    std::vector<History> history() const {
        std::lock_guard lock(mu_);
        return history_;
    }
    std::size_t max_loaded() const {
        std::lock_guard lock(mu_);
        return max_loaded_;
    }
    std::vector<Json> params() const {
        std::lock_guard lock(mu_);
        return params_;
    }
    int closed() const {
        std::lock_guard lock(mu_);
        return closed_;
    }
    std::optional<std::int64_t> mem_context(const std::string& name) const {
        std::lock_guard lock(mu_);
        const auto it = mem_.find(name);
        return it == mem_.end() ? std::nullopt : it->second.context;
    }
    int count(std::string_view what) const {
        const auto h = history();
        return static_cast<int>(std::ranges::count_if(h, [&](const History& x) { return x.what == what; }));
    }

private:
    struct Mem {
        std::string state;
        std::optional<std::int64_t> context;
    };
    std::string id_;
    bool managed_, multi_;
    double load_time_;
    mutable std::mutex mu_;
    std::condition_variable_any cv_;
    std::map<std::string, Mem, std::less<>> mem_;
    std::map<std::string, std::uint64_t> load_gen_;
    std::vector<History> history_;
    std::size_t max_loaded_ = 0;
    std::vector<Json> params_;
    std::vector<Json> seen_;
    int closed_ = 0;
    std::vector<std::jthread> timers_;
};

// FakeStore: settings (mutable by tests) and config.
struct FakeStore {
    std::mutex mu;
    Json settings = Json::object({{"idle_unload_seconds", 0}, {"memory_budget_gb", 0}, {"default_model", ""}});
    Json config = Json::object({{"providers", Json::object()}, {"model", Json()}});
    void set(std::string_view key, Json v) {
        std::lock_guard lock(mu);
        settings.set(key, std::move(v));
    }
};

struct Rig {
    std::shared_ptr<FakeStore> store = std::make_shared<FakeStore>();
    std::shared_ptr<fp::ProviderManager> m;
};

// make_manager(*providers, limits, **settings): only the fakes given; no remote providers.
inline Rig make_manager(std::vector<std::shared_ptr<app::Provider>> providers, fp::SchedulerLimits limits = {},
                        std::initializer_list<std::pair<std::string_view, Json>> settings = {}) {
    Rig r;
    for (const auto& [k, v] : settings) r.store->set(k, v);
    fp::ProviderManager::Options o;
    o.limits = limits;
    auto store = r.store;
    o.store.settings = [store] {
        std::lock_guard lock(store->mu);
        return store->settings;
    };
    o.store.config = [store] {
        std::lock_guard lock(store->mu);
        return store->config;
    };
    o.presets = fp::ini_presets("");
    o.make_remote = [](std::string_view, const Json&) -> std::shared_ptr<app::Provider> { return nullptr; };
    r.m = std::make_shared<fp::ProviderManager>(std::move(o));
    for (auto& p : providers) r.m->add_provider(std::move(p));
    return r;
}

struct Gen {
    std::vector<app::ProviderEvent> events;
    [[nodiscard]] std::string text() const {
        std::string out;
        for (const auto& e : events)
            if (e.kind == app::ProviderEvent::Kind::text) out += e.text;
        return out;
    }
};

inline Gen gen(fp::ProviderManager& m, std::string_view model, app::StreamOptions opts = {}, std::stop_token stop = {}) {
    Gen g;
    Json messages = Json::array();
    messages.push_back(Json::object({{"role", "user"}, {"content", "hi"}}));
    m.stream(model, app::ChatRequest{std::move(messages), Json(), Json::object()}, opts,
             [&](const app::ProviderEvent& e) {
                 g.events.push_back(e);
                 return true;
             },
             stop);
    return g;
}

inline Json loaded_row(fp::ProviderManager& m, std::string_view model) {
    for (const auto& r : m.loaded_public().items())
        if (r["model"].string_or("") == model) return r;
    return Json();
}

}   // namespace fptest
