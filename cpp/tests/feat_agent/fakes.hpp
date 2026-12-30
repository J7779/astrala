// Test support for feat_agent: a scripted model manager (no model is ever loaded), a header-selected principal
// (two accounts over real HTTP), SSE parsing and scratch folders.
#pragma once

#include <atomic>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <format>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "astrala/app/feature.hpp"
#include "astrala/app/provider.hpp"
#include "astrala/app/services.hpp"
#include "support.hpp"

#if ASTRALA_WINDOWS
#include <process.h>
inline long long astrala_test_pid() { return ::_getpid(); }
#else
#include <unistd.h>
inline long long astrala_test_pid() { return ::getpid(); }
#endif

namespace astrala::agent_test {

using namespace std::chrono_literals;
using app::ProviderEvent;

inline std::filesystem::path scratch(const std::string& name) {
    auto p = std::filesystem::path(ASTRALA_APP_SCRATCH) / "unit" / std::format("{}-{}", name, astrala_test_pid());
    std::error_code ec;
    std::filesystem::remove_all(p, ec);
    std::filesystem::create_directories(p, ec);
    return std::filesystem::weakly_canonical(p);
}

inline ProviderEvent text_ev(std::string t) {
    ProviderEvent e;
    e.kind = ProviderEvent::Kind::text;
    e.text = std::move(t);
    return e;
}
inline ProviderEvent call_ev(std::string id, std::string name, Json args) {
    ProviderEvent e;
    e.kind = ProviderEvent::Kind::tool_call;
    e.call_id = std::move(id);
    e.call_name = std::move(name);
    e.arguments = std::move(args);
    return e;
}
inline ProviderEvent done_ev(std::string finish = "stop") {
    ProviderEvent e;
    e.kind = ProviderEvent::Kind::done;
    e.stats.prompt_tokens = 10;
    e.stats.output_tokens = 5;
    e.stats.finish_reason = std::move(finish);
    return e;
}

// One scripted turn: what the "model" sends for one stream() call. `hold` blocks until the run is stopped.
struct Turn {
    std::vector<ProviderEvent> events;
    bool hold = false;
};

class FakeProvider final : public app::Provider {
public:
    std::string_view id() const noexcept override { return "fake"; }
    std::string_view kind() const noexcept override { return "custom"; }
    std::string_view label() const noexcept override { return "Fake"; }
    std::optional<app::ContextPool> pool;   // set = a local model with this context pool, limit 1; set before a run
    bool managed() const noexcept override { return pool.has_value(); }
    std::optional<app::ContextPool> context_pool(std::string_view) const override { return pool; }
    bool multi() const noexcept override { return true; }
    Json detect(std::stop_token) override { return Json::object({{"available", true}, {"detail", ""}}); }
    Result<Json> list_models(std::stop_token) override { return Json::array(); }
    Status load(std::string_view, std::optional<std::int64_t>) override { return {}; }
    Status unload(std::string_view) override { return {}; }
    Json status(std::string_view) const override { return Json::object({{"state", "ready"}}); }
    std::vector<std::string> loaded() const override { return {}; }
    bool verify_unloaded(std::string_view) override { return true; }
    std::optional<std::int64_t> context_size(std::string_view) const override { return 4096; }
    bool supports_vision(std::string_view) const override { return false; }
    std::optional<int> concurrency(std::string_view) const override { return pool ? 1 : 4; }
    std::set<std::string> request_features(std::string_view) const override { return {"seed", "stop"}; }
    std::optional<std::int64_t> memory_bytes() const override { return std::nullopt; }
    void stream(std::string_view, const app::ChatRequest&, const app::ProviderSink&, std::stop_token) override {}
    Result<std::vector<std::vector<float>>> embed(std::string_view, const std::vector<std::string>&, std::stop_token) override {
        return fail("unsupported", "no");
    }
    void shutdown() noexcept override {}
};

class FakeModels final : public app::ModelManager {
public:
    void script(std::vector<Turn> turns) {
        std::scoped_lock l(mu_);
        for (auto& t : turns) turns_.push_back(std::move(t));
    }
    std::vector<app::ChatRequest> requests() const {
        std::scoped_lock l(mu_);
        return requests_;
    }
    std::atomic<int> streams{0};
    // Instead of the script: the turn for a request (called from the generating threads, one at a time).
    std::function<Turn(const app::ChatRequest&, const app::StreamOptions&)> reply;
    std::chrono::milliseconds takes{0};                 // how long a stream() call of `reply` lasts
    std::atomic<int> running{0}, most_running{0};
    FakeProvider& fake() { return *provider_; }

    void add_provider(std::shared_ptr<app::Provider>) override {}
    std::shared_ptr<app::Provider> provider(std::string_view id) const override { return id == "fake" ? provider_ : nullptr; }
    std::vector<std::shared_ptr<app::Provider>> providers() const override { return {provider_}; }
    Result<Json> list_models(bool, std::stop_token) override { return Json::array(); }
    std::string resolve(std::string_view wanted) const override {
        return wanted.starts_with("fake::") ? std::string(wanted) : std::string();
    }
    std::string default_model() const override { return "fake::m"; }
    Status load(std::string_view, std::optional<std::int64_t>) override { return {}; }
    Status unload(std::string_view) override { return {}; }
    Result<std::unique_ptr<app::Lease>> acquire(std::string_view, const app::StreamOptions&, std::stop_token) override {
        return fail("unsupported", "no");
    }
    void stream(std::string_view, const app::ChatRequest& request, const app::StreamOptions& options, const app::ProviderSink& sink,
                std::stop_token stop) override {
        ++streams;
        Turn turn;
        {
            std::scoped_lock l(mu_);
            requests_.push_back(request);
            if (reply) {
                turn = reply(request, options);
            } else if (turns_.empty()) {
                turn.events = {text_ev("(no script)"), done_ev()};
            } else {
                turn = std::move(turns_.front());
                turns_.pop_front();
            }
        }
        struct Count {
            FakeModels& m;
            explicit Count(FakeModels& f) : m(f) {
                const int n = ++m.running;
                for (int seen = m.most_running; n > seen && !m.most_running.compare_exchange_weak(seen, n);) {}
            }
            Count(const Count&) = delete;
            Count& operator=(const Count&) = delete;
            ~Count() { --m.running; }
        } count(*this);
        if (reply) std::this_thread::sleep_for(takes);
        for (const auto& e : turn.events) {
            if (stop.stop_requested()) break;
            if (!sink(e)) return;
        }
        if (turn.hold) {
            while (!stop.stop_requested()) std::this_thread::sleep_for(2ms);
            ProviderEvent d = done_ev();
            d.stats.cancelled = true;
            (void)sink(d);
        }
    }
    Result<std::vector<std::vector<float>>> embed(std::string_view, const std::vector<std::string>&, std::stop_token) override {
        return fail("unsupported", "no");
    }
    std::optional<std::int64_t> context_size(std::string_view) const override { return 4096; }
    bool supports_vision(std::string_view) const override { return false; }
    std::set<std::string> request_features(std::string_view) const override { return {"seed", "stop"}; }
    Json status() const override { return Json::object(); }
    void shutdown() noexcept override {}

private:
    mutable std::mutex mu_;
    std::deque<Turn> turns_;
    std::vector<app::ChatRequest> requests_;
    std::shared_ptr<FakeProvider> provider_ = std::make_shared<FakeProvider>();
};

// Every request is the principal named by the X-Test-User header: "admin", "builder*" (builder role), "none"
// (signed out), anything else a plain user.
class HeaderAuth final : public app::AuthService {
public:
    static app::Principal person(std::string_view who) {
        app::Principal p;
        p.id = std::string(who);
        p.name = std::string(who);
        p.email = std::string(who) + "@example.test";
        p.role = who == "admin" ? app::Role::admin : who.starts_with("builder") ? app::Role::builder : app::Role::user;
        p.via = app::Via::session;
        return p;
    }
    Result<std::optional<app::Principal>> authenticate(const app::Context& ctx) override {
        auto h = ctx.header("x-test-user");
        if (!h || *h == "none") return std::optional<app::Principal>();
        return std::optional<app::Principal>(person(*h));
    }
    bool credential_checks_out(const app::Context& ctx) override { return ctx.header("x-test-user").has_value(); }
    Status check_csrf(const app::Context&, const app::Principal&) override { return {}; }
    std::string login_url(const app::Context&) const override { return "/login"; }
    Json describe(const app::Principal& p) const override { return Json::object({{"id", p.id}}); }
    Json quotas_for(const app::Principal& p) const override {
        if (p.id == "quota") return Json::object({{"tokens_day", 1}});
        return Json::object();
    }
    std::pair<bool, double> hit(std::string_view, std::int64_t, double) override { return {true, 0.0}; }
    Result<Json> api_key(std::string_view) const override { return fail("not_found", "no"); }
    bool owner_claimed() const override { return true; }
    Result<Json> create_admin(std::string_view, std::string_view) override { return fail("unavailable", "no"); }
    Json maintenance() override { return Json::object(); }
    void on_account_off(std::function<void(std::string_view)>) override {}
};

// The test plumbing feature: fake models (and, in server mode, the header-selected principal).
struct Plumbing {
    std::shared_ptr<FakeModels> models = std::make_shared<FakeModels>();
    app::Feature feature;
    explicit Plumbing(bool header_auth) {
        feature.name = "agent_test_plumbing";
        feature.order = -2;
        auto m = models;
        feature.install = [m, header_auth](app::Routes&, app::Services& svc) -> Status {
            if (auto s = svc.set_models(m); !s) return s;
            if (header_auth) return svc.provide<app::AuthService>(std::make_shared<HeaderAuth>());
            return {};
        };
    }
};

inline std::string user_header(std::string_view who) { return std::format("X-Test-User: {}\r\n", who); }

// Events of an SSE body ("data: {...}\n\n").
inline std::vector<Json> sse_events(const std::string& body) {
    std::vector<Json> out;
    std::size_t pos = 0;
    while ((pos = body.find("data: ", pos)) != std::string::npos) {
        const std::size_t end = body.find('\n', pos);
        auto j = Json::parse(std::string_view(body).substr(pos + 6, end == std::string::npos ? std::string::npos : end - pos - 6));
        if (j) out.push_back(std::move(*j));
        pos = end == std::string::npos ? body.size() : end;
    }
    return out;
}
inline std::vector<Json> of_type(const std::vector<Json>& evs, std::string_view type) {
    std::vector<Json> out;
    for (const auto& e : evs) {
        if (e["type"].is_string() && e["type"].str() == type) out.push_back(e);
    }
    return out;
}

}   // namespace astrala::agent_test
