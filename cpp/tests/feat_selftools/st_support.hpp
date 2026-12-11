// Test support for feat_selftools: a fake run (RunContext), a principal-switching AuthService, route callers (one that
// reaches the real route handlers of the test app over its socket, as the core's in-process call would, and one
// that records calls), and app construction helpers.
#pragma once

#include <atomic>
#include <format>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "astrala/app/feature.hpp"
#include "astrala/app/services.hpp"
#include "astrala/app/tool.hpp"
#include "selftools.hpp"
#include "support.hpp"

namespace sttest {

using namespace astrala;
namespace st = astrala::feat_selftools;

inline std::string fixtures() { return ASTRALA_SELFTOOLS_FIXTURES; }

// ------------------------------------------------------------------------------------------------ fake run
class FakeRun final : public app::RunContext {
public:
    std::string sid, aid = "default", mode_ = "ask", cwd_ = "/tmp", model = "", user_ = "owner";
    Json agent_, settings_ = Json::object(), channel_;
    std::optional<app::Principal> p;
    std::optional<app::ToolPolicy> pol;
    int depth_ = 0;
    std::vector<Json> sent, asked;
    std::string answer = "allow";

    const std::string& session_id() const noexcept override { return sid; }
    const std::string& agent_id() const noexcept override { return aid; }
    const Json& agent() const noexcept override { return agent_; }
    const Json& settings() const noexcept override { return settings_; }
    std::string_view mode() const noexcept override { return mode_; }
    const std::string& cwd() const noexcept override { return cwd_; }
    const std::string& model_id() const noexcept override { return model; }
    const std::string& user() const noexcept override { return user_; }
    const app::Principal* principal() const noexcept override { return p ? &*p : nullptr; }
    const app::ToolPolicy* policy() const noexcept override { return pol ? &*pol : nullptr; }
    const Json& channel() const noexcept override { return channel_; }
    int depth() const noexcept override { return depth_; }
    const std::string& parent() const noexcept override { return empty_; }
    bool temporary() const noexcept override { return false; }
    bool host_ok(std::string_view) const noexcept override { return true; }
    bool send(app::Event e) override {
        sent.push_back(std::move(e));
        return true;
    }
    Result<std::string> ask_permission(const Json& call, const Json&) override {
        asked.push_back(call);
        return answer;
    }
    std::stop_token stop_token() const noexcept override { return {}; }
    Json owner_columns() const override { return Json::object({{"user_id", user_}, {"channel", Json()}, {"end_user", Json()}}); }

private:
    std::string empty_;
};

// ------------------------------------------------------------------------------------------------ auth
// Who a request is: the "X-Test-User" header names a registered principal; local mode without it = the owner.
struct Accounts {
    std::mutex mu;
    std::map<std::string, app::Principal> by_id;
    std::map<std::string, Json> keys;              // api key id -> row
    std::map<std::string, int> hits;               // limiter bucket -> count (window ignored: tests are short)
    std::set<std::string> disabled;                // accounts switched off (refresh refuses them)
};
inline Accounts& accounts() {
    static Accounts a;
    return a;
}
inline app::Principal person(std::string id, app::Role role, app::Via via = app::Via::session) {
    app::Principal p;
    p.id = std::move(id), p.email = p.id + "@example.com", p.name = p.id, p.role = role, p.via = via;
    std::lock_guard l(accounts().mu);
    if (via == app::Via::session) accounts().by_id[p.id] = p;
    return p;
}

class SwitchAuth final : public app::AuthService {
public:
    explicit SwitchAuth(bool server) : server_(server) {}
    Result<std::optional<app::Principal>> authenticate(const app::Context& ctx) override {
        auto h = ctx.header("x-test-user");
        if (!h) return server_ ? std::optional<app::Principal>() : std::optional<app::Principal>(app::local_owner());
        std::lock_guard l(accounts().mu);
        auto it = accounts().by_id.find(std::string(*h));
        if (it == accounts().by_id.end()) return std::optional<app::Principal>();
        return std::optional<app::Principal>(it->second);
    }
    bool credential_checks_out(const app::Context&) override { return true; }
    // In-process calls (Services::dispatch): the account as it stands now, with its CURRENT role.
    Result<std::optional<app::Principal>> refresh(const app::Principal& p) override {
        if (!server_) return p.id == "owner" ? std::optional<app::Principal>(p) : std::optional<app::Principal>();
        std::lock_guard l(accounts().mu);
        if (accounts().disabled.contains(p.id)) return std::optional<app::Principal>();
        auto it = accounts().by_id.find(p.id);
        if (it == accounts().by_id.end()) return std::optional<app::Principal>();
        app::Principal now = p;
        now.role = it->second.role;
        return std::optional<app::Principal>(now);
    }
    Status check_csrf(const app::Context&, const app::Principal&) override { return {}; }
    std::string login_url(const app::Context&) const override { return "/login"; }
    Json describe(const app::Principal& p) const override { return Json::object({{"id", p.id}}); }
    Json quotas_for(const app::Principal&) const override { return Json::object({{"tokens_day", 1000}, {"requests_minute", Json()}}); }
    std::pair<bool, double> hit(std::string_view bucket, std::int64_t limit, double) override {
        std::lock_guard l(accounts().mu);
        int& n = accounts().hits[std::string(bucket)];
        if (n >= limit) return {false, 1.0};
        ++n;
        return {true, 0.0};
    }
    Result<Json> api_key(std::string_view key_id) const override {
        std::lock_guard l(accounts().mu);
        auto it = accounts().keys.find(std::string(key_id));
        if (it == accounts().keys.end()) return fail("not_found", "no key", 404);
        return it->second;
    }
    bool owner_claimed() const override { return true; }
    Result<Json> create_admin(std::string_view, std::string_view) override { return fail("unavailable", "no", 503); }
    Json maintenance() override { return Json::object(); }
    void on_account_off(std::function<void(std::string_view)>) override {}

private:
    bool server_;
};

// ------------------------------------------------------------------------------------------------ route callers
// Records every call and answers from a script (method + " " + path -> reply or failure).
class FakeRouteCaller final : public st::RouteCaller {
public:
    struct Call {
        std::string principal, method, path;
        Json body, query;
        bool key_app_routes = false;
    };
    std::mutex mu;
    std::vector<Call> calls;
    struct Reply {
        bool ok = true;
        Json value;
        st::RouteFailure failure;
    };
    std::map<std::string, Reply> script;
    std::expected<Json, st::RouteFailure> call(const app::Principal& p, std::string_view method, std::string_view path, const Json& body,
                                               const Json& query, const st::RouteCallOptions& options) override {
        std::lock_guard l(mu);
        calls.push_back({p.id, std::string(method), std::string(path), body, query, options.key_app_routes});
        const std::string key = std::string(method) + " " + std::string(path);
        if (script.contains(key)) {
            const Reply& r = script.at(key);
            if (r.ok) return r.value;
            return std::unexpected(r.failure);
        }
        return std::unexpected(st::RouteFailure{404, Json("Not Found"), true});
    }
};

// ------------------------------------------------------------------------------------------------ apps
struct AppSet {
    std::unique_ptr<app::Feature> auth;
    std::unique_ptr<testing::TestApp> app;
    std::shared_ptr<st::RouteCaller> caller;
};
// A test app with selftools, the principal-switching auth and `extra` features. server: server mode.
// real_routes: the production RouteCaller (Services::dispatch); else a FakeRouteCaller (set.caller).
AppSet make_app(bool server, std::vector<const app::Feature*> extra, std::string name, bool real_routes);

}   // namespace sttest

const astrala::app::Feature& astrala_feature_selftools();
