// Test fakes for the auth package: a clock, a config builder, Services / Context / Routes fakes and a mini app that
// wires AuthCore the way tests/unit/conftest.py build_app wires AuthService (authenticate -> 401/303 for anonymous
// non-public requests -> CSRF -> handler). NOT the production pipeline (WP-01 owns that); tests only.
#pragma once

#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <map>
#include <memory>
#include <mutex>
#include <typeindex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/app/context.hpp"
#include "astrala/app/feature.hpp"
#include "astrala/app/services.hpp"
#include "astrala/db/database.hpp"
#include "astrala/feat_auth/auth.hpp"
#include "astrala/http/cookies.hpp"
#include "pages.hpp"
#include "routes.hpp"

namespace authtest {

using namespace astrala;
using feat_auth::AuthCore;

inline constexpr std::string_view kPw = "a perfectly fine passphrase";
// Low scrypt cost for tests (Python's tests lower SCRYPT_N the same way); one test uses the production cost.
inline constexpr crypto::ScryptParams kTestScrypt{1U << 4, 8, 1};

struct Clock {
    double t = 1'700'000'000.0;
    void advance(double s) { t += s; }
    feat_auth::ClockFn fn() { return [this] { return t; }; }
};

// SERVER_BASE of tests/unit/conftest.py: server mode, public_url http://localhost.
inline app::Config server_cfg() {
    app::Config c;
    c.mode = "server";
    c.server.public_url = "http://localhost";
    return c;
}

inline std::string scratch(std::string_view name) {
    const char* base = std::getenv("ASTRALA_AUTH_SCRATCH");
    std::filesystem::path p = base ? base : (std::filesystem::temp_directory_path() / "astrala-auth-tests");
    p /= name;
    std::filesystem::remove_all(p);
    std::filesystem::create_directories(p);
    return p.string();
}

inline db::Database memory_db() {
    auto db = db::Database::open(":memory:");
    if (!db) std::abort();
    return std::move(*db);
}

struct Site {
    Clock clock;
    app::Config cfg;
    db::Database db = memory_db();
    std::unique_ptr<AuthCore> core;
    explicit Site(app::Config c = server_cfg(), std::size_t max_sessions = feat_auth::kMaxSessionsPerUser) : cfg(std::move(c)) {
        AuthCore::Options o;
        o.clock = clock.fn();
        o.scrypt = kTestScrypt;
        o.max_sessions_per_user = max_sessions;
        auto made = AuthCore::create(cfg, db, std::move(o));
        if (!made) std::abort();
        core = std::move(*made);
    }
    Json add_user(std::string_view email, std::string_view role = "user", std::optional<std::string> password = std::string(kPw)) {
        feat_auth::Users::CreateOptions o;
        o.role = Json(role);
        o.password = std::move(password);
        o.email_verified = true;
        auto u = core->users().create(Json(email), o);
        if (!u) std::abort();
        return *u;
    }
    std::int64_t count(std::string_view sql) {
        auto r = db.one(sql);
        return (r && *r) ? (*r)->int_or("n", -1) : -1;
    }
};

// ------------------------------------------------------------------------------------------------ Services
class FakePublisher final : public app::Publisher {
public:
    Result<app::Principal> authenticate(std::string_view) override { return fail("unauthorized", "no", 401); }
};
class FakeLog final : public app::Log {
public:
    void write(app::LogLevel, std::string_view, std::string_view message) noexcept override {
        std::lock_guard l(m);
        lines.emplace_back(message);
    }
    std::mutex m;
    std::vector<std::string> lines;
};

[[noreturn]] inline void unused() { std::abort(); }

class FakeServices final : public app::Services {
public:
    FakeServices(const app::Config& c, db::Database& d, AuthCore& a) : cfg_(c), db_(d), auth_(a) {}
    const app::Config& config() const noexcept override { return cfg_; }
    const app::Paths& paths() const noexcept override { return paths_; }
    db::Database& db() noexcept override { return db_; }
    app::SettingsStore& settings() noexcept override { unused(); }
    app::AuthService& auth() noexcept override {
        auto it = provided_.find(std::type_index(typeid(app::AuthService)));
        return it == provided_.end() ? auth_ : *static_cast<app::AuthService*>(it->second.get());
    }
    app::PolicyTable& policy() noexcept override { unused(); }
    app::Log& log() noexcept override { return log_; }
    app::Audit& audit() noexcept override { unused(); }
    const app::Clock& clock() const noexcept override { unused(); }
    app::Background& background() noexcept override { unused(); }
    app::RunRegistry& runs() noexcept override { unused(); }
    app::HelperHost& helpers() noexcept override { unused(); }
    app::StatusBoard& status() noexcept override { unused(); }
    std::string_view version() const noexcept override { return "test"; }
    app::ModelManager& models() noexcept override { unused(); }
    app::AgentLoop& agent() noexcept override { unused(); }
    app::ToolRegistry& tools() noexcept override { unused(); }
    app::Studio& studio() noexcept override { unused(); }
    app::Embeddings& embeddings() noexcept override { unused(); }
    app::Knowledge& knowledge() noexcept override { unused(); }
    app::McpClients& mcp() noexcept override { unused(); }
    app::Publisher& publisher() noexcept override { return publisher_; }
    Status set_models(std::shared_ptr<app::ModelManager>) override { unused(); }
    Status set_agent(std::shared_ptr<app::AgentLoop>) override { unused(); }
    Status set_tools(std::shared_ptr<app::ToolRegistry>) override { unused(); }
    Status set_studio(std::shared_ptr<app::Studio>) override { unused(); }
    Status set_embeddings(std::shared_ptr<app::Embeddings>) override { unused(); }
    Status set_knowledge(std::shared_ptr<app::Knowledge>) override { unused(); }
    Status set_mcp(std::shared_ptr<app::McpClients>) override { unused(); }
    Status set_publisher(std::shared_ptr<app::Publisher>) override { unused(); }
    Status set_request_gate(app::RequestGate) override { unused(); }
    Status set_helpers(std::shared_ptr<app::HelperHost>) override { unused(); }
    FakeLog log_;

protected:
    Status provide_any(std::type_index type, std::shared_ptr<void> service) override {
        if (!provided_.emplace(type, std::move(service)).second) return fail("conflict", "already provided", 409);
        return {};
    }
    std::shared_ptr<void> find_any(std::type_index type) const override {
        auto it = provided_.find(type);
        return it == provided_.end() ? nullptr : it->second;
    }

private:
    const app::Config& cfg_;
    db::Database& db_;
    AuthCore& auth_;
    app::Paths paths_{.root = ASTRALA_REPO_ROOT};
    std::map<std::type_index, std::shared_ptr<void>> provided_;
    FakePublisher publisher_;
};

// ------------------------------------------------------------------------------------------------ Context
struct Request {
    std::string method = "GET";
    std::string path = "/";
    std::string query;                                   // raw, without '?'
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
    std::string client_ip = "203.0.113.5";
    bool https = false;
};

inline std::string lower(std::string_view s) {
    std::string o(s);
    for (char& c : o) c = static_cast<char>((c >= 'A' && c <= 'Z') ? c - 'A' + 'a' : c);
    return o;
}

class FakeContext final : public app::Context {
public:
    FakeContext(Request r, app::Services& s, std::map<std::string, std::string> path_params = {})
        : req_(std::move(r)), services_(s), params_(std::move(path_params)) {
        if (auto c = header("cookie")) cookies_ = http::parse_cookie_header(*c);
        std::string_view q = req_.query;
        while (!q.empty()) {
            const auto amp = q.find('&');
            const std::string_view piece = q.substr(0, amp);
            const auto eq = piece.find('=');
            std::string name(piece.substr(0, eq));
            std::string value = eq == std::string_view::npos ? std::string() : std::string(piece.substr(eq + 1));
            auto dec = [](std::string s) {
                std::string o;
                for (std::size_t i = 0; i < s.size(); ++i) {
                    if (s[i] == '+') o.push_back(' ');
                    else if (s[i] == '%' && i + 2 < s.size() && std::isxdigit(static_cast<unsigned char>(s[i + 1])) != 0 &&
                             std::isxdigit(static_cast<unsigned char>(s[i + 2])) != 0) {
                        o.push_back(static_cast<char>(std::stoi(s.substr(i + 1, 2), nullptr, 16)));
                        i += 2;
                    }
                    else o.push_back(s[i]);
                }
                return o;
            };
            query_.emplace_back(dec(name), dec(value));
            if (amp == std::string_view::npos) break;
            q = q.substr(amp + 1);
        }
    }
    std::string_view method() const noexcept override { return req_.method; }
    std::string_view path() const noexcept override { return req_.path; }
    std::string_view raw_query() const noexcept override { return req_.query; }
    std::optional<std::string_view> header(std::string_view name) const noexcept override {
        for (const auto& [k, v] : req_.headers) {
            if (lower(k) == lower(name)) return std::string_view(v);
        }
        return std::nullopt;
    }
    std::optional<std::string_view> cookie(std::string_view name) const noexcept override {
        std::optional<std::string_view> out;
        for (const auto& [k, v] : cookies_) {
            if (k == name) out = std::string_view(v);   // last value wins (Starlette)
        }
        return out;
    }
    std::string_view client_ip() const noexcept override { return req_.client_ip; }
    bool is_https() const noexcept override { return req_.https; }
    std::string_view listener() const noexcept override { return "main"; }
    const http::Request& raw() const noexcept override { unused(); }
    std::string_view path_param(std::string_view name) const noexcept override {
        auto it = params_.find(std::string(name));
        return it == params_.end() ? std::string_view() : std::string_view(it->second);
    }
    std::optional<std::string_view> query(std::string_view name) const noexcept override {
        std::optional<std::string_view> out;
        for (const auto& [k, v] : query_) {
            if (k == name) out = std::string_view(v);
        }
        return out;
    }
    std::expected<std::optional<std::int64_t>, app::HttpError> query_int(std::string_view) const override { unused(); }
    std::expected<std::optional<double>, app::HttpError> query_float(std::string_view) const override { unused(); }
    std::expected<std::optional<bool>, app::HttpError> query_bool(std::string_view) const override { unused(); }
    std::expected<std::int64_t, app::HttpError> path_int(std::string_view) const override { unused(); }
    std::expected<Json, app::HttpError> json_object() override { unused(); }
    std::expected<Json, app::HttpError> json_any() override { unused(); }
    std::expected<std::string, app::HttpError> bytes(std::size_t limit) override {
        if (req_.body.size() > limit) return std::unexpected(app::HttpError{413, Json("Request body too large."), {}});
        return req_.body;
    }
    std::expected<Form, app::HttpError> form(std::span<const std::string_view>, std::size_t) override { unused(); }
    const app::Principal* principal() const noexcept override { return principal_ ? &*principal_ : nullptr; }
    const app::Principal& me() const noexcept override { return *principal_; }
    std::string_view uid() const noexcept override { return principal_ ? std::string_view(principal_->id) : std::string_view(); }
    std::string_view csp_nonce() const noexcept override { return "test-nonce"; }
    void set_frame_ancestors(std::string) override {}
    void add_response_header(std::string, std::string) override {}
    app::Services& services() const noexcept override { return services_; }

    std::optional<app::Principal> principal_;

private:
    Request req_;
    app::Services& services_;
    std::map<std::string, std::string> params_;
    http::CookieList cookies_;
    std::vector<std::pair<std::string, std::string>> query_;
};

// ------------------------------------------------------------------------------------------------ Routes + app
class FakeRoutes final : public app::Routes {
public:
    Status add(app::MethodSet methods, std::string_view path_template, app::Handler handler, app::RouteOptions) override {
        entries.push_back({methods, std::string(path_template), std::move(handler)});
        return {};
    }
    struct Entry {
        app::MethodSet methods;
        std::string templ;
        app::Handler handler;
    };
    std::vector<Entry> entries;
};

struct Response {
    int status = 0;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
    std::string content_type;
    [[nodiscard]] Json json() const {
        auto j = Json::parse(body);
        return j ? *j : Json(nullptr);
    }
    [[nodiscard]] std::optional<std::string> header(std::string_view name) const {
        for (const auto& [k, v] : headers) {
            if (lower(k) == lower(name)) return v;
        }
        return std::nullopt;
    }
    [[nodiscard]] std::vector<std::string> cookies() const {
        std::vector<std::string> out;
        for (const auto& [k, v] : headers) {
            if (lower(k) == "set-cookie") out.push_back(v);
        }
        return out;
    }
};

inline std::optional<app::MethodSet> method_bit(std::string_view m) {
    using app::Method;
    if (m == "GET" || m == "HEAD") return app::methods(Method::get);
    if (m == "POST") return app::methods(Method::post);
    if (m == "PUT") return app::methods(Method::put);
    if (m == "DELETE") return app::methods(Method::del);
    if (m == "PATCH") return app::methods(Method::patch);
    return std::nullopt;
}

inline bool template_match(std::string_view templ, std::string_view path, std::map<std::string, std::string>& params) {
    params.clear();
    while (!templ.empty() || !path.empty()) {
        if (templ.empty() || path.empty() || templ.front() != '/' || path.front() != '/') return false;
        templ.remove_prefix(1);
        path.remove_prefix(1);
        const std::string_view ts = templ.substr(0, templ.find('/'));
        const std::string_view ps = path.substr(0, path.find('/'));
        if (ts.starts_with("{")) {
            if (ps.empty()) return false;
            params[std::string(ts.substr(1, ts.size() - 2))] = std::string(ps);
        } else if (ts != ps) {
            return false;
        }
        templ.remove_prefix(ts.size());
        path.remove_prefix(ps.size());
    }
    return true;
}

// The app of tests/unit/conftest.py build_app around the auth routes, with a cookie jar per client.
struct App {
    Site& site;
    FakeServices services;
    FakeRoutes routes;
    // Item 31: when set, every request runs as this principal instead of what authenticate() finds (an in-process
    // principal, e.g. a run's, that no request can produce).
    std::optional<app::Principal> force_principal;
    explicit App(Site& s) : site(s), services(s.cfg, s.db, *s.core) {
        static const auto templates = feat_auth::pages::load(ASTRALA_REPO_ROOT);
        if (!templates) std::abort();
        s.core->set_templates(std::make_shared<const textlib::Templates>(*templates));
        auto feature_install = feat_auth::routes::install(routes, *s.core);
        if (!feature_install) std::abort();
    }

    Response raw(Request r) {
        std::map<std::string, std::string> params;
        const app::Handler* handler = nullptr;
        bool path_known = false;
        for (const auto& e : routes.entries) {
            if (!template_match(e.templ, r.path, params)) continue;
            path_known = true;
            const auto m = method_bit(r.method);
            if (m && (e.methods & *m) != 0) {
                handler = &e.handler;
                break;
            }
        }
        FakeContext ctx(r, services, params);
        auto p = site.core->authenticate(ctx);
        if (!p) return Response{500, {}, "auth error", ""};
        if (force_principal) *p = force_principal;
        ctx.principal_ = *p;
        const bool test_route = r.path == "/" || r.path == "/api/echo";
        if (!*p && !site.core->is_public_path(r.path)) {
            if (r.path.starts_with("/api/")) return Response{401, {}, R"({"error":"Sign in to continue."})", "application/json"};
            return Response{303, {{"Location", site.core->login_url(ctx)}}, "", ""};
        }
        if (*p) {
            if (auto c = site.core->check_csrf(ctx, **p); !c) {
                return Response{403, {}, Json::object({{"error", Json(c.error().message)}}).dump(), "application/json"};
            }
        }
        if (test_route) {
            if (r.path == "/") return Response{200, {}, Json::object({{"hello", Json((*p)->id)}}).dump(), "application/json"};
            if (r.method == "POST") {
                return Response{200, {}, Json::object({{"who", Json((*p)->id)}, {"via", Json(site.core->describe(**p)["via"])}}).dump(),
                                "application/json"};
            }
        }
        if (handler == nullptr) return Response{path_known ? 405 : 404, {}, R"({"detail":"Not Found"})", "application/json"};
        auto result = (*handler)(ctx);
        if (!result) return Response{result.error().status, {}, Json::object({{"detail", result.error().detail}}).dump(), ""};
        Response out;
        if (auto* j = std::get_if<app::JsonReply>(&*result)) {
            out.status = j->status;
            out.headers = j->headers;
            out.body = j->body.dump();
            out.content_type = "application/json";
        } else if (auto* raw_reply = std::get_if<app::RawReply>(&*result)) {
            out.status = raw_reply->status;
            out.headers = raw_reply->headers;
            out.content_type = raw_reply->content_type;
            if (auto* s = std::get_if<std::string>(&raw_reply->body)) out.body = *s;
        }
        return out;
    }
};

struct Client {
    App& app;
    bool https = false;
    std::string ip = "203.0.113.5";
    std::map<std::string, std::string> jar;
    explicit Client(App& a) : app(a) {}

    Response request(std::string method, std::string target, std::string body = {}, std::string content_type = {},
                     std::vector<std::pair<std::string, std::string>> headers = {}) {
        Request r;
        r.method = std::move(method);
        const auto q = target.find('?');
        r.path = target.substr(0, q);
        if (q != std::string::npos) r.query = target.substr(q + 1);
        r.body = std::move(body);
        r.https = https;
        r.client_ip = ip;
        if (!content_type.empty()) r.headers.emplace_back("Content-Type", content_type);
        bool has_cookie = false;
        for (auto& h : headers) has_cookie = has_cookie || lower(h.first) == "cookie";
        if (!has_cookie && !jar.empty()) {
            std::string c;
            for (const auto& [k, v] : jar) c += (c.empty() ? "" : "; ") + k + "=" + v;
            r.headers.emplace_back("Cookie", c);
        }
        for (auto& h : headers) r.headers.push_back(std::move(h));
        Response resp = app.raw(std::move(r));
        for (const std::string& sc : resp.cookies()) {
            const auto eq = sc.find('=');
            const auto semi = sc.find(';');
            const std::string name = sc.substr(0, eq);
            const std::string value = sc.substr(eq + 1, semi - eq - 1);
            if (sc.find("Max-Age=0") != std::string::npos) jar.erase(name);
            else jar[name] = value;
        }
        return resp;
    }
    Response get(std::string target, std::vector<std::pair<std::string, std::string>> headers = {}) {
        return request("GET", std::move(target), {}, {}, std::move(headers));
    }
    Response json(std::string method, std::string target, const Json& body, std::vector<std::pair<std::string, std::string>> headers = {}) {
        return request(std::move(method), std::move(target), body.dump(), "application/json", std::move(headers));
    }
    Response form(std::string target, std::string body, std::vector<std::pair<std::string, std::string>> headers = {}) {
        return request("POST", std::move(target), std::move(body), "application/x-www-form-urlencoded", std::move(headers));
    }
    Response login(std::string_view email, std::string_view password = kPw, Json extra = Json::object()) {
        Json body = Json::object({{"email", Json(email)}, {"password", Json(password)}});
        for (const auto& [k, v] : extra.members()) body.set(k, v);
        return json("POST", "/auth/login", body);
    }
    std::vector<std::pair<std::string, std::string>> csrf() {
        return {{"X-CSRF-Token", get("/api/me").json()["csrf"].str()}};
    }
};

}   // namespace authtest
