// The 23 routes through the real HTTP pipeline (support.hpp TestApp) and /v1/mcp with the real sign-in package
// (feat_auth): roles, server-mode stdio rules, secrets never echoed, per-key limits, cross-origin refusal, the
// management-tool seam (two fake tools), the audit, and the astrala-mcp-stdio program against the endpoint.
#include <format>

#include "astrala/app/feature.hpp"
#include "astrala/app/store_impl.hpp"
#include "internal.hpp"   // app::config_from_json (core test seam)
#include "astrala/feat_mcp/mcp.hpp"
#include "astrala/proc/line_reader.hpp"
#include "mcp_support.hpp"
#include "support.hpp"
#include "first_cleanup.hpp"
#include "test.hpp"
#ifdef ASTRALA_HAVE_AUTH
#include "astrala/feat_auth/auth.hpp"
const astrala::app::Feature& astrala_feature_auth();
#endif

using namespace astrala;
using namespace astrala::feat_mcp;
using namespace mcp_test;
using astrala::testing::HttpReply;
using astrala::testing::TestApp;
using astrala::testing::TestAppOptions;

namespace {

std::vector<const app::Feature*> mcp_features() {
    std::vector<const app::Feature*> out;
    for (const app::Feature* f : astrala_features_mcp()) out.push_back(f);
    return out;
}

std::shared_ptr<MemoryVault> g_vault;

// Provides the vault stand-in before the mcp features install.
const app::Feature& vault_feature() {
    static const app::Feature f = [] {
        app::Feature x;
        x.name = "test_vault";
        x.order = -2;
        x.install = [](app::Routes&, app::Services& svc) {
            g_vault = std::make_shared<MemoryVault>();
            return svc.provide<SecretVault>(g_vault);
        };
        return x;
    }();
    return f;
}

app::Principal person(std::string id, app::Role role) {
    app::Principal p;
    p.id = std::move(id);
    p.role = role;
    p.via = app::Via::session;
    return p;
}

TestAppOptions server_app(app::Role role, Json config = Json::object()) {
    TestAppOptions o;
    o.features = mcp_features();
    o.features.push_back(&vault_feature());
    o.mode = "server";
    o.principal = person(role == app::Role::admin ? "admin1" : "user1", role);
    o.config = std::move(config);
    o.scratch = ASTRALA_APP_SCRATCH;
    o.name = "routes";
    return o;
}

constexpr std::string_view kCsrf = "X-Requested-With: astrala\r\n";

}   // namespace

TEST(roles_policy_for_mcp_routes) {
    TestApp app(server_app(app::Role::user));
    REQUIRE(app.ok());
    CHECK_EQ(app.get("/api/mcp").status, 403);
    CHECK_EQ(app.post("/api/mcp", R"({"url":"https://example.com/mcp"})", kCsrf).status, 403);
    CHECK_EQ(app.post("/api/mcpx/stdio", R"({"name":"x","command":"python3"})", kCsrf).status, 403);
    CHECK_EQ(app.post("/api/mcpx/pins/approve", R"({"server":"x","tool":"y"})", kCsrf).status, 403);
    CHECK_EQ(app.put("/api/mcpx/admin/settings", R"({"browser":true})", kCsrf).status, 403);
    CHECK_EQ(app.put("/api/mcpx/servers/x/options", R"({"timeout":5})", kCsrf).status, 403);
    auto st = app.get("/api/mcpx/state");
    CHECK_EQ(st.status, 200);
    CHECK(!st.json().contains("stdio"));
    CHECK(!st.json()["is_admin"].truthy());
    CHECK_EQ(st.json()["mode"].str(), std::string("server"));
    CHECK_EQ(app.get("/api/mcpx/serve").status, 200);
    CHECK_EQ(app.get("/api/mcpx/files/" + std::string(32, 'a')).status, 404);
    CHECK_EQ(app.get("/api/mcpx/files/..%2f..%2fetc").status, 404);
}

TEST(stdio_servers_admin_only_and_off_in_server_mode) {
    {
        TestApp app(server_app(app::Role::admin));
        REQUIRE(app.ok());
        auto r = app.post("/api/mcpx/stdio", std::format(R"({{"name":"x","command":"{}"}})", fake_stdio()), kCsrf);
        CHECK_EQ(r.status, 403);
        CHECK_EQ(r.jstr("detail"), std::string("Local MCP servers are off on this deployment (set tools.allow_stdio_mcp in astrala.toml)."));
        CHECK(!app.get("/api/mcpx/state").json()["stdio_allowed"].truthy());
    }
    {
        TestApp app(server_app(app::Role::admin, Json::object({{"tools", Json::object({{"allow_stdio_mcp", true}})}})));
        REQUIRE(app.ok());
        const std::string body = std::format(R"({{"name":"own","command":"{}","args":[],
            "secret_env":{{"API_TOKEN":"super-secret-value-42"}},"enabled":true}})", fake_stdio());
        auto r = app.post("/api/mcpx/stdio", body, kCsrf);
        CHECK_EQ(r.status, 200);
        CHECK(r.body.find("super-secret-value-42") == std::string::npos);
        CHECK_EQ(r.json()["env"]["API_TOKEN"].str(), std::string("{{secret:MCPX_OWN_API_TOKEN}}"));
        REQUIRE(g_vault != nullptr);
        CHECK_EQ(g_vault->size(), std::size_t{1});
        CHECK(wait_until([&] { return app.get("/api/mcpx/state").json()["stdio"][0]["status"].string_or("") == "connected"; }, std::chrono::seconds(30)));
        auto state = app.get("/api/mcpx/state");
        CHECK(state.body.find("super-secret-value-42") == std::string::npos);
        CHECK(state.json()["stdio_allowed"].truthy());
        // The log is masked (the server echoes nothing secret here; the masking path still runs).
        auto log = app.get("/api/mcpx/stdio/own/log");
        CHECK_EQ(log.status, 200);
        CHECK(log.body.find("super-secret-value-42") == std::string::npos);
        // Name clash with a URL server, bad actions, missing servers.
        (void)app.post("/api/mcp", R"({"url":"http://127.0.0.1:19099/mcp","name":"clash"})", kCsrf);
        auto clash = app.post("/api/mcpx/stdio", std::format(R"({{"name":"clash","command":"{}"}})", fake_stdio()), kCsrf);
        CHECK_EQ(clash.status, 409);
        CHECK_EQ(clash.jstr("detail"), std::string("A URL-based MCP server is already named 'clash'. Pick another name."));
        CHECK_EQ(app.post("/api/mcpx/stdio/own/dance", "{}", kCsrf).jstr("detail"), std::string("Unknown action"));
        CHECK_EQ(app.post("/api/mcpx/stdio/nope/start", "{}", kCsrf).status, 404);
        auto bad_secret = app.post("/api/mcpx/stdio", std::format(R"({{"name":"s2","command":"{}","secret_env":{{"K":""}}}})", fake_stdio()), kCsrf);
        CHECK_EQ(bad_secret.jstr("detail"), std::string("The secret value of K is empty."));
        const Json stopped = app.post("/api/mcpx/stdio/own/stop", "{}", kCsrf).json();
        CHECK_EQ(std::string(stopped["status"].string_or("")), std::string("stopped"));
        CHECK_EQ(app.del("/api/mcpx/stdio/own", kCsrf).status, 200);
        CHECK_EQ(app.del("/api/mcpx/stdio/own", kCsrf).jstr("detail"), std::string("No such local MCP server"));
    }
}

TEST(url_server_routes_local_mode) {
    TestAppOptions o;
    o.features = mcp_features();
    o.scratch = ASTRALA_APP_SCRATCH;
    o.name = "local";
    TestApp app(o);
    REQUIRE(app.ok());
    auto bad = app.post("/api/mcp", R"({"url":"ftp://x"})");
    CHECK_EQ(bad.status, 400);
    CHECK_EQ(bad.jstr("detail"), std::string("Enter a full http(s) URL, e.g. https://example.com/mcp"));
    auto ok = app.post("/api/mcp", R"({"url":"http://127.0.0.1:19098/mcp","name":"My Srv","token":"tok-123456789"})");
    CHECK_EQ(ok.status, 200);
    CHECK_EQ(ok.json()["name"].str(), std::string("my-srv"));
    auto list = app.get("/api/mcp");
    CHECK(list.body.find("tok-123456789") == std::string::npos);   // headers never listed
    CHECK_EQ(app.post("/api/mcp/nope/reconnect", "{}").jstr("detail"), std::string("No such server"));
    CHECK_EQ(app.post("/api/mcp/my-srv/enabled", R"({"enabled":false})").status, 200);
    CHECK_EQ(app.del("/api/mcp/my-srv").status, 200);
    CHECK_EQ(app.get("/api/mcp").json()["servers"].size(), std::size_t{0});
    CHECK_EQ(app.post("/api/mcpx/pins/approve", R"({"server":"a","tool":"b"})").jstr("detail"),
             std::string("No changed definition to approve for that tool"));
    CHECK_EQ(app.put("/api/mcpx/servers/nope/options", R"({"timeout":5})").jstr("detail"), std::string("No such MCP server"));
    auto serve = app.put("/api/mcpx/serve", R"({"enabled":true,"tools":"chat"})");
    CHECK_EQ(serve.jstr("detail"), std::string("'tools' must be a list of tool names."));
    auto s2 = app.put("/api/mcpx/serve", R"({"enabled":true,"tools":["chat"]})");
    CHECK(s2.json()["enabled"].truthy());
    CHECK(app.get("/api/mcpx/serve").json()["snippets"]["url"].str().ends_with("/v1/mcp"));
    // In local mode the endpoint wants an API key too.
    auto v1 = app.post("/v1/mcp", R"({"jsonrpc":"2.0","id":1,"method":"ping"})");
    CHECK_EQ(v1.status, 401);
}

#ifdef ASTRALA_HAVE_AUTH

namespace {

struct Seen {
    std::mutex mu;
    std::vector<McpCaller> callers;
};
Seen g_seen;

// Two fake management tools through the WP-24 seam.
class FakeManagement final : public ManagementTools {
public:
    Json mcp_tools(const app::Principal&) override {
        return Json(Json::Array{
            Json::object({{"name", "astrala_list_things"}, {"description", "List things."}, {"inputSchema", Json::object({{"type", "object"}})}}),
            Json::object({{"name", "astrala_start_test_run"}, {"description", "Start a test run."}, {"inputSchema", Json::object({{"type", "object"}})}})});
    }
    bool known(std::string_view name) const override { return name == "astrala_list_things" || name == "astrala_start_test_run"; }
    std::pair<bool, std::string> execute(const McpCaller& caller, std::string_view tool, const Json&, std::stop_token) override {
        std::lock_guard lock(g_seen.mu);
        g_seen.callers.push_back(caller);
        if (tool == "astrala_start_test_run") {
            // What WP-24 must do with the caller: unattended, narrowed to the key's models.
            if (!caller.unattended) return {false, "attended run over MCP"};
            return {true, std::format("started unattended; models {}", caller.key_models.size())};
        }
        return {true, "thing1\nthing2"};
    }
};

const app::Feature& mgmt_feature() {
    static const app::Feature f = [] {
        app::Feature x;
        x.name = "test_mgmt";
        x.order = -2;
        x.install = [](app::Routes&, app::Services& svc) { return svc.provide<ManagementTools>(std::make_shared<FakeManagement>()); };
        return x;
    }();
    return f;
}

// A server-mode app with the real sign-in package.
class AuthApp {
public:
    explicit AuthApp(std::vector<const app::Feature*> extra = {}, std::string_view role = "user") : role_(role) {
        folder_ = scratch(std::format("v1-{}", counter_++)).string();
        Json cfg = Json::object({{"mode", "server"}, {"server", Json::object({{"allow_insecure_http", true}, {"public_url", "http://localhost"}})}});
        auto config = app::config_from_json(std::move(cfg), "");
        REQUIRE(config.has_value());
        app::Paths paths = app::resolve_paths(repo());
        paths.data = folder_ + "/data";
        paths.workspace = folder_ + "/workspace";
        paths.models = folder_ + "/models";
        for (auto* p : {&paths.chats_legacy, &paths.uploads, &paths.agents, &paths.runtime, &paths.logs, &paths.lora, &paths.kb_files,
                        &paths.icons, &paths.backups})
            *p = paths.data + p->substr(p->rfind('/'));
        paths.db_path = paths.data + "/astrala.db";
        paths.legacy_db_path = paths.data + "/orrery.db";
        paths.presets_path = paths.data + "/models.ini";
        paths.config_path = paths.data + "/config.json";
        app::ServerArgs args;
        args.host = "127.0.0.1";
        args.port = 0;
        std::vector<const app::Feature*> features = mcp_features();
        features.push_back(&astrala_feature_auth());
        features.push_back(&mgmt_feature());
        for (const auto* f : extra) features.push_back(f);
        auto created = app::Application::create(std::move(*config), paths, args, features);
        REQUIRE(created.has_value());
        app_ = std::move(*created);
        REQUIRE(app_->listen().has_value());
        app_->startup();
        astrala::testing::wait_first_cleanup(*app_);
        core_ = std::dynamic_pointer_cast<feat_auth::AuthCore>(app_->services().find<app::AuthService>());
        REQUIRE(core_ != nullptr);
    }
    ~AuthApp() {
        if (app_) app_->shutdown();
    }
    AuthApp(const AuthApp&) = delete;
    AuthApp& operator=(const AuthApp&) = delete;
    std::string user(std::string_view email) {
        feat_auth::Users::CreateOptions o;
        o.role = Json(role_);
        o.email_verified = true;
        auto u = core_->users().create(Json(email), o);
        REQUIRE(u.has_value());
        return (*u)["id"].str();
    }
    std::string key(std::string_view uid, Json limits = Json::object()) {
        auto k = core_->users().create_api_key(uid, Json("k"), Json(), limits);
        REQUIRE(k.has_value());
        return k->first;
    }
    HttpReply rpc(std::string_view key, std::string_view body, std::string_view extra = {}) {
        return testing::http_request(app_->port(), "POST", "/v1/mcp", body,
                                  std::format("Authorization: Bearer {}\r\nContent-Type: application/json\r\n{}", key, extra));
    }
    app::Services& svc() { return app_->services(); }
    std::uint16_t port() const { return app_->port(); }

private:
    static inline int counter_ = 0;
    std::string role_;
    std::string folder_;
    std::unique_ptr<app::Application> app_;
    std::shared_ptr<feat_auth::AuthCore> core_;
};

}   // namespace

TEST(v1_mcp_auth_limits_and_methods) {
    AuthApp app;
    const std::string uid = app.user("a@example.com");
    const std::string key = app.key(uid);
    // No key, a bad key, a key for other surfaces.
    auto none = testing::http_request(app.port(), "POST", "/v1/mcp", R"({"jsonrpc":"2.0","id":1,"method":"ping"})", "Content-Type: application/json\r\n");
    CHECK_EQ(none.status, 401);
    CHECK_EQ(none.jstr("detail"), std::string("Send a personal API key or a published agent's web key as a Bearer token."));
    CHECK_EQ(app.rpc("ak_" + std::string(40, 'x'), R"({"jsonrpc":"2.0","id":1,"method":"ping"})").status, 401);
    const std::string chat_only = app.key(uid, Json::object({{"surfaces", Json(Json::Array{"openai"})}}));
    auto surf = app.rpc(chat_only, R"({"jsonrpc":"2.0","id":1,"method":"ping"})");
    CHECK_EQ(surf.status, 403);
    CHECK_EQ(surf.jstr("detail"), std::string("This API key may not use the mcp API."));
    // Cross-origin.
    auto xo = app.rpc(key, R"({"jsonrpc":"2.0","id":1,"method":"ping"})", "Origin: https://evil.example\r\n");
    CHECK_EQ(xo.status, 403);
    CHECK_EQ(xo.jstr("detail"), std::string("Cross-origin request refused."));
    // Off by default: 403 and an audit row.
    auto off = app.rpc(key, R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})");
    CHECK_EQ(off.status, 403);
    CHECK_EQ(off.jstr("error"), std::string("Astrala's MCP server is off for your account. Turn it on in Settings > MCP extras."));
    CHECK_EQ(recent_audit(app.svc().db(), uid)[0]["detail"].str(), std::string("disabled"));
    REQUIRE(save_serve_settings(app.svc().db(), uid, Json(true), Json(Json::Array{"list_models", "list_agents"})).has_value());
    // Protocol.
    auto init = app.rpc(key, R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-06-18"}})");
    CHECK_EQ(init.status, 200);
    CHECK_EQ(init.json()["result"]["protocolVersion"].str(), std::string("2025-06-18"));
    auto init2 = app.rpc(key, R"({"jsonrpc":"2.0","id":"a","method":"initialize","params":{"protocolVersion":"1999"}})");
    CHECK_EQ(init2.json()["result"]["protocolVersion"].str(), std::string("2025-11-25"));
    CHECK_EQ(init2.json()["id"].str(), std::string("a"));
    CHECK_EQ(app.rpc(key, R"({"jsonrpc":"2.0","method":"notifications/initialized"})").status, 202);
    auto batch = app.rpc(key, R"([{"jsonrpc":"2.0","id":1,"method":"ping"}])");
    CHECK_EQ(batch.status, 400);
    CHECK_EQ(batch.json()["error"]["message"].str(), std::string("Send one JSON-RPC 2.0 message (batches are not supported)."));
    CHECK_EQ(app.rpc(key, "{nope").json()["error"]["code"].int_or(0), std::int64_t{-32700});
    auto list = app.rpc(key, R"({"jsonrpc":"2.0","id":2,"method":"tools/list"})");
    const Json tools = list.json()["result"]["tools"];
    REQUIRE(tools.size() == 4);   // the two enabled + the two management tools
    CHECK_EQ(tools[0]["name"].str(), std::string("list_models"));
    CHECK_EQ(tools[3]["name"].str(), std::string("astrala_start_test_run"));
    auto unknown = app.rpc(key, R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"chat"}})");
    CHECK_EQ(unknown.json()["error"]["message"].str(), std::string("Unknown or disabled tool: chat"));
    CHECK_EQ(app.rpc(key, R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"astrala_nope"}})").json()["error"]["code"].int_or(0),
             std::int64_t{-32602});
    auto nf = app.rpc(key, R"({"jsonrpc":"2.0","id":4,"method":"resources/list"})");
    CHECK_EQ(nf.json()["error"]["message"].str(), std::string("Method not found: resources/list"));
    // The management seam: the caller is unattended and carries the key's model limits.
    const std::string narrow = app.key(uid, Json::object({{"models", Json(Json::Array{"mlx::qwen*"})}}));
    auto run = app.rpc(narrow, R"({"jsonrpc":"2.0","id":5,"method":"tools/call","params":{"name":"astrala_start_test_run","arguments":{}}})");
    CHECK_EQ(run.status, 200);
    CHECK(!run.json()["result"]["isError"].truthy());
    CHECK_EQ(run.json()["result"]["content"][0]["text"].str(), std::string("started unattended; models 1"));
    {
        std::lock_guard lock(g_seen.mu);
        REQUIRE(!g_seen.callers.empty());
        const McpCaller& c = g_seen.callers.back();
        CHECK(c.unattended);
        CHECK_EQ(c.channel, std::string("mcp"));
        CHECK_EQ(c.principal.id, uid);
        CHECK(!c.key_id.empty());
        CHECK_EQ(c.key_models.size(), std::size_t{1});
    }
    // GET is refused with Allow: POST.
    auto get = testing::http_request(app.port(), "GET", "/v1/mcp", {}, std::format("Authorization: Bearer {}\r\n", key));
    CHECK_EQ(get.status, 405);
    CHECK_EQ(get.header("allow"), std::string("POST"));
    // Body cap.
    auto big = app.rpc(key, std::string(1'000'100, ' '));
    CHECK_EQ(big.status, 413);
    // The audit has the calls.
    const Json audit = recent_audit(app.svc().db(), uid);
    CHECK(audit.size() >= 5);
    // Per-key rpm (apicompat hook fallback), then the endpoint's own 30 per minute.
    const std::string slow = app.key(uid, Json::object({{"rpm", 2}}));
    CHECK_EQ(app.rpc(slow, R"({"jsonrpc":"2.0","id":1,"method":"ping"})").status, 200);
    CHECK_EQ(app.rpc(slow, R"({"jsonrpc":"2.0","id":1,"method":"ping"})").status, 200);
    auto limited = app.rpc(slow, R"({"jsonrpc":"2.0","id":1,"method":"ping"})");
    CHECK_EQ(limited.status, 429);
    CHECK(!limited.header("retry-after").empty());
    int last = 0;
    for (int i = 0; i < 40 && last != 429; ++i) last = app.rpc(key, R"({"jsonrpc":"2.0","id":1,"method":"ping"})").status;
    CHECK_EQ(last, 429);
}

TEST(astrala_mcp_stdio_program_against_v1) {
    AuthApp app;
    const std::string uid = app.user("b@example.com");
    const std::string key = app.key(uid);
    REQUIRE(save_serve_settings(app.svc().db(), uid, Json(true), Json()).has_value());
    proc::SpawnOptions o;
    o.argv = {ASTRALA_MCP_STDIO_BRIDGE};
    o.env = proc::Environment::from_parent({"PATH", "HOME"});
    o.env.set("ASTRALA_URL", std::format("http://127.0.0.1:{}", app.port()));
    o.env.set("ASTRALA_API_KEY", key);
    o.in = proc::Stdio::pipe();
    o.out = proc::Stdio::pipe();
    auto p = proc::Process::spawn(o);
    REQUIRE(p.has_value());
    auto in = p->take_stdin();
    proc::LineReader out(p->take_stdout(), proc::LineLimits{1 << 20, 0, false});
    const std::string msgs =
        R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-06-18","capabilities":{},"clientInfo":{"name":"t","version":"1"}}})" "\n"
        R"({"jsonrpc":"2.0","method":"notifications/initialized"})" "\n"
        R"({"jsonrpc":"2.0","id":2,"method":"tools/list"})" "\n"
        R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"list_agents","arguments":{}}})" "\n";
    REQUIRE(proc::write_all(in.get(), msgs, std::chrono::seconds(10)).has_value());
    in.reset();
    std::vector<Json> answers;
    for (int i = 0; i < 3; ++i) {
        auto line = out.next(std::chrono::seconds(30));
        REQUIRE(line.has_value() && line->has_value());
        auto j = Json::parse((*line)->text);
        REQUIRE(j.has_value());
        answers.push_back(*j);
    }
    CHECK_EQ(answers[0]["result"]["serverInfo"]["name"].str(), std::string("astrala"));
    CHECK_EQ(answers[1]["result"]["tools"].size(), std::size_t{7});   // five + two management tools
    CHECK_EQ(answers[2]["id"].int_or(0), std::int64_t{3});
    CHECK(answers[2]["result"]["content"][0]["text"].is_string());
    (void)p->wait_for(std::chrono::seconds(10));
    (void)p->stop(std::chrono::seconds(1));
}

// ------------------------------------------------------------------------------------------------ quota and key limits
// Follow-up 2026-12-09: every MCP tool that reaches a model checks the account's daily token quota (usage.tokens_used:
// replies rows AND the usage ledger) and the key's limits BEFORE the model runs; usage is booked once.
namespace {

// usage.SCHEMA verbatim (feat_providers owns it in the server; Python astrala/usage.py).
constexpr std::string_view kLedgerSql = R"(
CREATE TABLE IF NOT EXISTS usage_ledger (
    user_id TEXT NOT NULL,
    bucket INTEGER NOT NULL,
    tokens INTEGER NOT NULL DEFAULT 0,
    images INTEGER NOT NULL DEFAULT 0,
    PRIMARY KEY (user_id, bucket)
);
CREATE TRIGGER IF NOT EXISTS usage_ledger_replies AFTER INSERT ON replies
BEGIN
    INSERT OR IGNORE INTO usage_ledger (user_id, bucket) VALUES (COALESCE(NEW.user_id, 'owner'), CAST(COALESCE(NEW.ts, CAST(strftime('%s','now') AS REAL)) / 3600 AS INTEGER));
    UPDATE usage_ledger
       SET tokens = tokens + MAX(0, COALESCE(NEW.prompt_tokens, 0)) + MAX(0, COALESCE(NEW.output_tokens, 0))
     WHERE user_id = COALESCE(NEW.user_id, 'owner') AND bucket = CAST(COALESCE(NEW.ts, CAST(strftime('%s','now') AS REAL)) / 3600 AS INTEGER);
END;
)";

// Two models; every stream call is counted. Usage 5 in, 7 out.
class CountingModels final : public app::ModelManager {
public:
    std::atomic<int> streams{0};
    void add_provider(std::shared_ptr<app::Provider>) override {}
    std::shared_ptr<app::Provider> provider(std::string_view) const override { return nullptr; }
    std::vector<std::shared_ptr<app::Provider>> providers() const override { return {}; }
    Result<Json> list_models(bool, std::stop_token) override {
        return Json::parse(R"([{"id":"fake::m1","label":"One"},{"id":"fake::m2"},{"id":"fake::emb","embedding":true}])");
    }
    std::string resolve(std::string_view w) const override {
        return w == "fake::m1" || w == "fake::m2" || w == "fake::emb" ? std::string(w) : std::string();
    }
    std::string default_model() const override { return "fake::m1"; }
    Status load(std::string_view, std::optional<std::int64_t>) override { return {}; }
    Status unload(std::string_view) override { return {}; }
    Result<std::unique_ptr<app::Lease>> acquire(std::string_view, const app::StreamOptions&, std::stop_token) override {
        return fail("unavailable", "no", 503);
    }
    void stream(std::string_view, const app::ChatRequest&, const app::StreamOptions&, const app::ProviderSink& sink, std::stop_token) override {
        ++streams;
        app::ProviderEvent t;
        t.kind = app::ProviderEvent::Kind::text;
        t.text = "hello back";
        (void)sink(t);
        app::ProviderEvent d;
        d.kind = app::ProviderEvent::Kind::done;
        d.stats.prompt_tokens = 5;
        d.stats.output_tokens = 7;
        (void)sink(d);
    }
    Result<std::vector<std::vector<float>>> embed(std::string_view, const std::vector<std::string>&, std::stop_token) override {
        return fail("unavailable", "no", 503);
    }
    std::optional<std::int64_t> context_size(std::string_view) const override { return std::nullopt; }
    bool supports_vision(std::string_view) const override { return false; }
    std::set<std::string> request_features(std::string_view) const override { return {}; }
    Json status() const override { return Json::object(); }
    void shutdown() noexcept override {}
};

// An agent loop that does NOT check any quota itself (so the endpoint's own check is what is tested); runs counted.
class CountingAgent final : public app::AgentLoop {
public:
    std::atomic<int> runs{0};
    std::expected<Json, app::HttpError> prepare(const app::Context&, Json b) override { return b; }
    std::expected<Json, app::HttpError> prepare_for(const app::Principal&, Json b) override { return b; }
    Status run(const Json& req, const app::EmitFn& emit, std::stop_token) override {
        ++runs;
        (void)emit(Json::object({{"type", "context"}, {"model", req["model"]}}));
        (void)emit(Json::object({{"type", "text"}, {"text", "agent answer"}}));
        (void)emit(Json::object({{"type", "stats"}, {"prompt_tokens", 3}, {"output_tokens", 4}}));
        return {};
    }
    Status compact(const Json&, const app::EmitFn&, std::stop_token) override { return {}; }
    bool resolve_permission(std::string_view, std::string_view, const app::Principal&, const Json&) override { return false; }
    void add_prompt_part(app::PromptPart) override {}
    void add_pre_tool_hook(app::PreToolHook) override {}
    void add_post_tool_hook(app::PostToolHook) override {}
    void add_session_start_hook(app::SessionHook) override {}
    void add_session_stop_hook(app::SessionHook) override {}
    void add_turn_handler(app::TurnHandler) override {}
    void add_before_run(std::function<Status(const Json&)>) override {}
};

// One agent "helper" (model fake::m2, one knowledge base with an embedding model) owned by `owner`.
class OneAgent final : public app::Studio {
public:
    std::string owner;
    Json agent() const {
        return Json::object({{"id", "ag1"}, {"name", "Helper"}, {"model", "fake::m2"}, {"owner_id", owner}, {"visibility", "private"},
                             {"knowledge", Json(Json::Array{Json::object({{"id", "kb1"}, {"retrieval", "hybrid"},
                                                                          {"embedding_model", "fake::emb"}, {"rerank", "off"}})})}});
    }
    Result<Json> get(std::string_view id) const override {
        if (id != "ag1") return fail("not_found", "no", 404);
        return agent();
    }
    Result<Json> list(const app::Principal&) const override { return Json(Json::Array{agent()}); }
    Result<Json> save(const app::Principal&, Json a) override { return a; }
    Status remove(const app::Principal&, std::string_view) override { return {}; }
    Json match_topic(const Json&, std::string_view) const override { return Json(); }
    void on_deleted(std::function<void(std::string_view)>) override {}
};

// Records the retrieval mode and the knowledge definition each search got.
class RecordingKnowledge final : public app::Knowledge {
public:
    std::mutex mu;
    std::vector<std::pair<std::string, Json>> seen;
    Result<Json> search(const Json& defs, std::string_view, std::int64_t, std::string_view mode, std::stop_token) override {
        std::lock_guard lock(mu);
        seen.emplace_back(std::string(mode), defs);
        return Json(Json::Array{Json::object({{"title", "doc"}, {"text", "excerpt"}, {"score", 1.0}})});
    }
};

// The per-key gate WP-10 provides: counts record() calls; refuses every request while `refuse` is set.
class CountingGate final : public V1Gate {
public:
    std::atomic<int> records{0};
    std::atomic<bool> refuse{false};
    std::optional<app::HttpError> check(const app::Context&, const app::Principal&) override {
        if (refuse) return app::http_error(429, "This API key's daily token limit is used up.");
        return std::nullopt;
    }
    void record(const app::Principal&, std::string_view, const Json&, int) noexcept override { ++records; }
};

struct ModelWorld {
    std::shared_ptr<CountingModels> models = std::make_shared<CountingModels>();
    std::shared_ptr<CountingAgent> agent = std::make_shared<CountingAgent>();
    std::shared_ptr<OneAgent> studio = std::make_shared<OneAgent>();
    std::shared_ptr<RecordingKnowledge> knowledge = std::make_shared<RecordingKnowledge>();
    std::shared_ptr<CountingGate> gate = std::make_shared<CountingGate>();
    app::Feature plug, gate_feature;
    explicit ModelWorld() {
        plug.name = "test_models";
        plug.order = -3;
        plug.install = [this](app::Routes&, app::Services& svc) -> Status {
            if (auto s = svc.set_models(models); !s) return s;
            if (auto s = svc.set_agent(agent); !s) return s;
            if (auto s = svc.set_studio(studio); !s) return s;
            if (auto s = svc.set_knowledge(knowledge); !s) return s;
            return svc.db().script(kLedgerSql);
        };
        gate_feature.name = "test_gate";
        gate_feature.order = -3;
        gate_feature.install = [this](app::Routes&, app::Services& svc) { return svc.provide<V1Gate>(gate); };
    }
};

std::string call_body(std::string_view tool, std::string_view args) {
    return std::format(R"({{"jsonrpc":"2.0","id":7,"method":"tools/call","params":{{"name":"{}","arguments":{}}}}})", tool, args);
}
// (isError, text) of a tools/call answer.
std::pair<bool, std::string> tool_text(const HttpReply& r) {
    const Json j = r.json();
    return {j["result"]["isError"].truthy(), std::string(j["result"]["content"][0]["text"].string_or(""))};
}
std::int64_t scalar(app::Services& svc, std::string_view sql, std::string_view uid) {
    auto row = svc.db().one(sql, {uid});
    return row && *row ? (**row).int_or("n", -1) : -1;
}

}   // namespace

TEST(v1_mcp_quota_checked_before_every_model_and_survives_deleted_replies) {
    ModelWorld w;
    AuthApp app({&w.plug, &w.gate_feature}, "builder");
    const std::string uid = app.user("q@example.com");
    w.studio->owner = uid;
    const std::string key = app.key(uid);
    REQUIRE(save_serve_settings(app.svc().db(), uid, Json(true), Json()).has_value());
    const std::string chat = call_body("chat", R"({"message":"hello","model":"fake::m1"})");
    const std::string ask = call_body("ask_agent", R"({"agent":"ag1","message":"hello"})");
    const std::string search = call_body("search_knowledge", R"({"agent":"ag1","query":"what"})");

    // Under quota: the model runs once, its usage is booked once (one replies row, the ledger, one key record).
    auto first = tool_text(app.rpc(key, chat));
    CHECK(!first.first);
    CHECK_EQ(first.second, std::string("hello back"));
    CHECK_EQ(w.models->streams.load(), 1);
    CHECK_EQ(w.gate->records.load(), 1);
    CHECK_EQ(scalar(app.svc(), "SELECT COUNT(*) AS n FROM replies WHERE user_id=?", uid), std::int64_t{1});
    CHECK_EQ(scalar(app.svc(), "SELECT COALESCE(SUM(tokens),0) AS n FROM usage_ledger WHERE user_id=?", uid), std::int64_t{12});
    auto asked = tool_text(app.rpc(key, ask));
    CHECK(!asked.first);
    CHECK_EQ(asked.second, std::string("agent answer"));
    CHECK_EQ(w.agent->runs.load(), 1);
    CHECK_EQ(w.gate->records.load(), 2);
    {   // under quota a search may use the knowledge base's embedding model
        auto s = tool_text(app.rpc(key, search));
        CHECK(!s.first);
        std::lock_guard lock(w.knowledge->mu);
        REQUIRE(w.knowledge->seen.size() == 1u);
        CHECK_EQ(w.knowledge->seen.back().first, std::string());
    }

    // Over quota: refused with Python's texts; neither the model nor the agent loop is called; nothing is booked.
    REQUIRE(app.svc().db().execute("UPDATE users SET quota_tokens_day=1 WHERE id=?", {uid}).has_value());
    auto check_refused = [&] {
        auto c = tool_text(app.rpc(key, chat));
        CHECK(c.first);
        CHECK_EQ(c.second, std::string("Your daily token quota is used up."));
        auto a = tool_text(app.rpc(key, ask));
        CHECK(a.first);
        CHECK_EQ(a.second, std::string("Your daily token quota is used up. It resets over the next 24 hours."));
        CHECK_EQ(w.models->streams.load(), 1);
        CHECK_EQ(w.agent->runs.load(), 1);
        CHECK_EQ(w.gate->records.load(), 2);
        // search_knowledge: keyword search only (no embedding, rerank or rewrite model).
        auto s = tool_text(app.rpc(key, search));
        CHECK(!s.first);
        std::lock_guard lock(w.knowledge->mu);
        CHECK_EQ(w.knowledge->seen.back().first, std::string("bm25"));
        CHECK_EQ(w.knowledge->seen.back().second[0]["rerank"].str(), std::string("off"));
        CHECK(!w.knowledge->seen.back().second[0]["rewrite"].truthy());
    };
    check_refused();
    // The account deletes its reply rows: the ledger keeps the usage, the quota still holds.
    REQUIRE(app.svc().db().execute("DELETE FROM replies WHERE user_id=?", {uid}).has_value());
    CHECK_EQ(scalar(app.svc(), "SELECT COUNT(*) AS n FROM replies WHERE user_id=?", uid), std::int64_t{0});
    check_refused();
    // Without a ledger (a build without the usage table) only the rows count: control that the ledger did it.
    REQUIRE(app.svc().db().script("DROP TRIGGER usage_ledger_replies; DROP TABLE usage_ledger;").has_value());
    CHECK(!tool_text(app.rpc(key, chat)).first);
    CHECK_EQ(w.models->streams.load(), 2);
    // Quota lifted: the same calls work again (the refusals above came from the quota).
    REQUIRE(app.svc().db().execute("UPDATE users SET quota_tokens_day=NULL WHERE id=?", {uid}).has_value());
    CHECK(!tool_text(app.rpc(key, ask)).first);
    CHECK_EQ(w.agent->runs.load(), 2);
    // The key's own daily limit is the gate's (V1Gate::check, before any tool): refused before the model.
    w.gate->refuse = true;
    auto gated = app.rpc(key, chat);
    CHECK_EQ(gated.status, 429);
    CHECK_EQ(gated.jstr("detail"), std::string("This API key's daily token limit is used up."));
    CHECK_EQ(w.models->streams.load(), 2);
}

TEST(v1_mcp_key_models_apply_to_every_model_tool) {
    ModelWorld w;
    AuthApp app({&w.plug, &w.gate_feature}, "builder");
    const std::string uid = app.user("m@example.com");
    w.studio->owner = uid;
    const std::string only_m1 = app.key(uid, Json::object({{"models", Json(Json::Array{"fake::m1"})}}));
    REQUIRE(save_serve_settings(app.svc().db(), uid, Json(true), Json()).has_value());
    auto other = tool_text(app.rpc(only_m1, call_body("chat", R"({"message":"hello","model":"fake::m2"})")));
    CHECK(other.first);
    CHECK_EQ(other.second, std::string("This API key may not use that model."));
    auto dflt = tool_text(app.rpc(only_m1, call_body("ask_agent", R"({"agent":"Helper","message":"hello"})")));
    CHECK(dflt.first);
    CHECK_EQ(dflt.second, std::string("This API key may not use that agent's model."));
    CHECK_EQ(w.models->streams.load(), 0);
    CHECK_EQ(w.agent->runs.load(), 0);
    CHECK_EQ(w.gate->records.load(), 0);
    auto listed = tool_text(app.rpc(only_m1, call_body("list_models", "{}")));
    CHECK_EQ(listed.second, std::string("fake::m1 (One)"));
    {   // the embedding model is not on the key's list: keyword search
        CHECK(!tool_text(app.rpc(only_m1, call_body("search_knowledge", R"({"agent":"ag1","query":"q"})"))).first);
        std::lock_guard lock(w.knowledge->mu);
        REQUIRE(!w.knowledge->seen.empty());
        CHECK_EQ(w.knowledge->seen.back().first, std::string("bm25"));
    }
    // The management seam gets the key's list (WP-24 applies it to its own model calls).
    (void)app.rpc(only_m1, call_body("astrala_start_test_run", "{}"));
    {
        std::lock_guard lock(g_seen.mu);
        REQUIRE(!g_seen.callers.empty());
        CHECK(g_seen.callers.back().key_models == std::vector<std::string>{"fake::m1"});
    }
    // The allowed model works.
    auto ok = tool_text(app.rpc(only_m1, call_body("chat", R"({"message":"hello","model":"fake::m1"})")));
    CHECK(!ok.first);
    CHECK_EQ(w.models->streams.load(), 1);
}

TEST(v1_mcp_key_daily_limit_without_gate_fails_closed) {
    ModelWorld w;
    AuthApp app({&w.plug}, "builder");   // no V1Gate: nothing would count the key's tokens
    const std::string uid = app.user("g@example.com");
    w.studio->owner = uid;
    const std::string limited = app.key(uid, Json::object({{"tokens_day", 100}}));
    const std::string plain = app.key(uid);
    REQUIRE(save_serve_settings(app.svc().db(), uid, Json(true), Json()).has_value());
    for (const char* tool : {"chat", "ask_agent"}) {
        const std::string args = std::string_view(tool) == "chat" ? R"({"message":"hi"})" : R"({"agent":"ag1","message":"hi"})";
        auto r = tool_text(app.rpc(limited, call_body(tool, args)));
        CHECK(r.first);
        CHECK_EQ(r.second, std::string("This API key's daily token limit cannot be checked in this build."));
    }
    CHECK_EQ(w.models->streams.load(), 0);
    CHECK_EQ(w.agent->runs.load(), 0);
    CHECK(!tool_text(app.rpc(plain, call_body("chat", R"({"message":"hi"})"))).first);
    CHECK_EQ(w.models->streams.load(), 1);
}

#endif

// ------------------------------------------------------------------------------------------------ Via::run (item 31)
namespace {

// The request's context with an in-process run principal in place of whoever the pipeline found (a run never
// arrives over HTTP, so this is how the gate's own refusal is reached).
class AsPrincipal final : public app::Context {
public:
    AsPrincipal(app::Context& inner, app::Principal p) : in_(inner), p_(std::move(p)) {}
    std::string_view method() const noexcept override { return in_.method(); }
    std::string_view path() const noexcept override { return in_.path(); }
    std::string_view raw_query() const noexcept override { return in_.raw_query(); }
    std::optional<std::string_view> header(std::string_view n) const noexcept override { return in_.header(n); }
    std::optional<std::string_view> cookie(std::string_view n) const noexcept override { return in_.cookie(n); }
    std::string_view client_ip() const noexcept override { return in_.client_ip(); }
    bool is_https() const noexcept override { return in_.is_https(); }
    std::string_view listener() const noexcept override { return in_.listener(); }
    const http::Request& raw() const noexcept override { return in_.raw(); }
    std::string_view path_param(std::string_view n) const noexcept override { return in_.path_param(n); }
    std::optional<std::string_view> query(std::string_view n) const noexcept override { return in_.query(n); }
    std::expected<std::optional<std::int64_t>, app::HttpError> query_int(std::string_view n) const override { return in_.query_int(n); }
    std::expected<std::optional<double>, app::HttpError> query_float(std::string_view n) const override { return in_.query_float(n); }
    std::expected<std::optional<bool>, app::HttpError> query_bool(std::string_view n) const override { return in_.query_bool(n); }
    std::expected<std::int64_t, app::HttpError> path_int(std::string_view n) const override { return in_.path_int(n); }
    std::expected<Json, app::HttpError> json_object() override { return in_.json_object(); }
    std::expected<Json, app::HttpError> json_any() override { return in_.json_any(); }
    std::expected<std::string, app::HttpError> bytes(std::size_t limit) override { return in_.bytes(limit); }
    std::expected<Form, app::HttpError> form(std::span<const std::string_view> f, std::size_t limit) override { return in_.form(f, limit); }
    const app::Principal* principal() const noexcept override { return &p_; }
    const app::Principal& me() const noexcept override { return p_; }
    std::string_view uid() const noexcept override { return p_.id; }
    std::string_view csp_nonce() const noexcept override { return in_.csp_nonce(); }
    void set_frame_ancestors(std::string v) override { in_.set_frame_ancestors(std::move(v)); }
    void add_response_header(std::string n, std::string v) override { in_.add_response_header(std::move(n), std::move(v)); }
    app::Services& services() const noexcept override { return in_.services(); }

private:
    app::Context& in_;
    app::Principal p_;
};

// /test/as/{via}: runs the /v1/mcp handlers as user1 with the given kind of principal.
const app::Feature& as_feature() {
    static const app::Feature f = [] {
        app::Feature x;
        x.name = "test_as";
        x.order = 200;
        x.install = [](app::Routes& routes, app::Services&) -> Status {
            auto who = [](app::Context& ctx) {
                app::Principal p = person("user1", app::Role::admin);
                p.via = ctx.path_param("via") == "run" ? app::Via::run : app::Via::session;
                return p;
            };
            if (auto s = routes.post("/test/as/{via}", [who](app::Context& ctx) {
                    AsPrincipal as(ctx, who(ctx));
                    return serve_post(as);
                }); !s) return s;
            return routes.get("/test/as/{via}", [who](app::Context& ctx) {
                AsPrincipal as(ctx, who(ctx));
                return serve_get(as);
            });
        };
        return x;
    }();
    return f;
}

}   // namespace

TEST(v1_mcp_refuses_a_run_principal_for_writes) {
    TestAppOptions o = server_app(app::Role::admin);
    o.features.push_back(&as_feature());
    o.name = "asrun";
    TestApp app(o);
    REQUIRE(app.ok());
    const std::string ping = R"({"jsonrpc":"2.0","id":1,"method":"ping"})";
    auto run = app.post("/test/as/run", ping, kCsrf);
    CHECK_EQ(run.status, 403);
    CHECK_EQ(run.jstr("detail"), std::string("CSRF token missing or invalid."));
    // Control: the same request as a session principal passes the CSRF step and stops at "API keys only".
    auto session = app.post("/test/as/session", ping, kCsrf);
    CHECK_EQ(session.status, 401);
    CHECK_EQ(session.jstr("detail"), std::string("Send a personal API key as a Bearer token (Settings > API keys)."));
    // A read is not a state change: a run gets the same "API keys only" answer as anyone without a key.
    auto read = app.get("/test/as/run");
    CHECK_EQ(read.status, 401);
    CHECK_EQ(read.jstr("detail"), std::string("Send a personal API key as a Bearer token (Settings > API keys)."));
}

