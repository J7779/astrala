// Test support for feat_workspace: an AuthService that takes the caller from a header (two accounts on one data
// folder), a fake agent loop / tool registry that records what the workspace registers, a fake RunContext, and
// scratch helpers.
#pragma once

#include "programs.hpp"

#include <sys/stat.h>

#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "astrala/app/feature.hpp"
#include "astrala/app/services.hpp"
#include "astrala/app/tool.hpp"
#include "astrala/feat_workspace/workspace.hpp"
#include "http/testenv.hpp"
#include "support.hpp"
#include "test.hpp"

astrala::app::FeatureSet astrala_features_workspace();

namespace wstest {

using astrala::Json;
namespace app = astrala::app;
namespace fs = std::filesystem;

// "X-Test-As: <id>,<role>[,<via>]" -> that principal; no header -> nobody (401 on user routes).
class HeaderAuth final : public app::AuthService {
public:
    astrala::Result<std::optional<app::Principal>> authenticate(const app::Context& ctx) override {
        auto h = ctx.header("x-test-as");
        if (!h) return std::optional<app::Principal>{};
        std::string v(*h);
        app::Principal p;
        auto c1 = v.find(',');
        p.id = v.substr(0, c1);
        std::string rest = c1 == std::string::npos ? "user" : v.substr(c1 + 1);
        auto c2 = rest.find(',');
        p.role = app::parse_role(rest.substr(0, c2)).value_or(app::Role::user);
        p.via = app::Via::session;
        if (c2 != std::string::npos && rest.substr(c2 + 1) == "api_key") {
            p.via = app::Via::api_key;
            p.key = app::KeyScope{};
        }
        return std::optional<app::Principal>{p};
    }
    bool credential_checks_out(const app::Context& ctx) override { return ctx.header("x-test-as").has_value(); }
    astrala::Status check_csrf(const app::Context& ctx, const app::Principal&) override {
        if (ctx.method() != "GET" && ctx.header("x-test-nocsrf")) return astrala::fail("forbidden", "CSRF check failed.", 403);
        return {};
    }
    std::string login_url(const app::Context&) const override { return "/login"; }
    Json describe(const app::Principal& p) const override { return Json::object({{"id", p.id}}); }
    Json quotas_for(const app::Principal&) const override { return Json::object(); }
    std::pair<bool, double> hit(std::string_view, std::int64_t, double) override { return {true, 0.0}; }
    astrala::Result<Json> api_key(std::string_view) const override { return astrala::fail("not_found", "no"); }
    bool owner_claimed() const override { return true; }
    astrala::Result<Json> create_admin(std::string_view, std::string_view) override { return astrala::fail("unavailable", "no"); }
    Json maintenance() override { return Json::object(); }
    void on_account_off(std::function<void(std::string_view)> cb) override {
        std::lock_guard l(mu);
        off.push_back(std::move(cb));
    }
    void switch_off(std::string_view id) {
        std::vector<std::function<void(std::string_view)>> copy;
        {
            std::lock_guard l(mu);
            copy = off;
        }
        for (auto& f : copy) f(id);
    }
    std::mutex mu;
    std::vector<std::function<void(std::string_view)>> off;
};

// Records the workspace's seams.
class FakeAgent final : public app::AgentLoop, public app::ToolRegistry {
public:
    std::expected<Json, app::HttpError> prepare(const app::Context&, Json b) override { return b; }
    std::expected<Json, app::HttpError> prepare_for(const app::Principal&, Json b) override { return b; }
    astrala::Status run(const Json&, const app::EmitFn&, std::stop_token) override { return {}; }
    astrala::Status compact(const Json&, const app::EmitFn&, std::stop_token) override { return {}; }
    bool resolve_permission(std::string_view, std::string_view, const app::Principal&, const Json&) override { return false; }
    void add_prompt_part(app::PromptPart p) override { parts.push_back(std::move(p)); }
    void add_pre_tool_hook(app::PreToolHook h) override { pre.push_back(std::move(h)); }
    void add_post_tool_hook(app::PostToolHook h) override { post.push_back(std::move(h)); }
    void add_session_start_hook(app::SessionHook h) override { start.push_back(std::move(h)); }
    void add_session_stop_hook(app::SessionHook h) override { stop.push_back(std::move(h)); }
    void add_turn_handler(app::TurnHandler) override {}
    void add_before_run(std::function<astrala::Status(const Json&)>) override {}
    astrala::Status add(app::ToolDef t) override {
        tools[std::string(t.name())] = std::move(t);
        return {};
    }
    Json describe(const Json&) const override { return Json::array(); }
    const app::ToolDef* find(std::string_view n) const noexcept override {
        auto it = tools.find(std::string(n));
        return it == tools.end() ? nullptr : &it->second;
    }
    std::vector<app::PromptPart> parts;
    std::vector<app::PreToolHook> pre;
    std::vector<app::PostToolHook> post;
    std::vector<app::SessionHook> start, stop;
    std::map<std::string, app::ToolDef> tools;
};

class FakeRun final : public app::RunContext {
public:
    std::string session = "sess1", agent_id_ = "default", cwd_ = "/tmp", model = "m", user_ = "a", parent_;
    Json agent_, settings_ = Json::object({{"tools_enabled", true}}), channel_;
    std::string mode_ = "ask";
    int depth_ = 0;
    bool temporary_ = false, host = false;
    std::optional<app::ToolPolicy> policy_;
    std::optional<app::Principal> principal_;
    std::vector<Json> sent;
    const std::string& session_id() const noexcept override { return session; }
    const std::string& agent_id() const noexcept override { return agent_id_; }
    const Json& agent() const noexcept override { return agent_; }
    const Json& settings() const noexcept override { return settings_; }
    std::string_view mode() const noexcept override { return mode_; }
    const std::string& cwd() const noexcept override { return cwd_; }
    const std::string& model_id() const noexcept override { return model; }
    const std::string& user() const noexcept override { return user_; }
    const app::Principal* principal() const noexcept override { return principal_ ? &*principal_ : nullptr; }
    const app::ToolPolicy* policy() const noexcept override { return policy_ ? &*policy_ : nullptr; }
    const Json& channel() const noexcept override { return channel_; }
    int depth() const noexcept override { return depth_; }
    const std::string& parent() const noexcept override { return parent_; }
    bool temporary() const noexcept override { return temporary_; }
    bool host_ok(std::string_view) const noexcept override { return host; }
    bool send(app::Event e) override {
        sent.push_back(std::move(e));
        return true;
    }
    astrala::Result<std::string> ask_permission(const Json&, const Json&) override { return std::string("deny"); }
    std::stop_token stop_token() const noexcept override { return {}; }
    Json owner_columns() const override { return Json::object(); }
};

// A server-mode TestApp whose callers come from X-Test-As, with the workspace features (and an optional fake agent).
struct World {
    std::shared_ptr<HeaderAuth> auth = std::make_shared<HeaderAuth>();
    std::shared_ptr<FakeAgent> agent;
    app::Feature auth_feature;
    std::unique_ptr<astrala::testing::TestApp> app;

    explicit World(bool server = true, bool with_agent = false, std::string name = "ws") {
        if (with_agent) agent = std::make_shared<FakeAgent>();
        auth_feature.name = "test_auth_ws";
        auth_feature.order = -1;
        auto a = auth;
        auto ag = agent;
        auth_feature.install = [a, ag, server](app::Routes&, app::Services& svc) -> astrala::Status {
            if (ag) {
                if (auto st = svc.set_agent(ag); !st) return st;
                if (auto st = svc.set_tools(ag); !st) return st;
            }
            if (!server) return {};
            return svc.provide<app::AuthService>(a);
        };
        astrala::testing::TestAppOptions o;
        o.features = {&auth_feature};
        for (const auto* f : astrala_features_workspace()) o.features.push_back(f);
        o.mode = "local";
        o.name = std::move(name);
        if (server) o.config = Json::object({{"mode", "server"}, {"server", Json::object({{"allow_insecure_http", true}})}});
        app = std::make_unique<astrala::testing::TestApp>(std::move(o));
    }
    [[nodiscard]] app::Services& svc() { return app->services(); }
    [[nodiscard]] std::filesystem::path data() { return svc().paths().data; }
    [[nodiscard]] std::filesystem::path scratch() { return std::filesystem::path(app->folder()) / "work"; }
    static std::string as(std::string_view who) { return std::format("X-Test-As: {}\r\n", who); }
    astrala::testing::HttpReply req(std::string_view method, std::string_view who, std::string_view path, std::string_view body = {},
                                    std::string extra = {}) {
        // A cookie header so the pipeline applies the signed-in body limit (as a browser session would).
        std::string head = who.empty() ? std::string() : as(who) + "Cookie: astrala_session=test\r\n";
        head += extra;
        if (!body.empty()) head += "Content-Type: application/json\r\n";
        return astrala::testing::http_request(app->port(), method, path, body, head);
    }
};

inline std::string write_script(const fs::path& dir, const std::string& name, const std::string& body) {
    fs::create_directories(dir);
    const fs::path p = dir / name;
    std::ofstream(p) << "#!/bin/sh\n" << body;
#if ASTRALA_WINDOWS
    std::filesystem::permissions(p, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace);
#else
    ::chmod(p.c_str(), 0700);
#endif
    return p.string();
}

inline std::string read_file(const fs::path& p) {
    std::ifstream in(p);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

}   // namespace wstest
