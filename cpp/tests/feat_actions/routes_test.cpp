// HTTP routes of feat_actions (WP-12) over real HTTP: ownership on every route (two builder accounts, table
// driven), the marker-secret test (a secret value never leaves the vault through any route, the DB, the files),
// webhook limits (404 then 429; a correct call still passes), HMAC + replay, SSRF probes and OpenAPI limits.
// Stand-ins: a header-switched AuthService, an in-memory Studio, a recording AgentLoop and tool registry; the accounts
// are a real feat_auth AuthCore (accounts.hpp); the fake API listens on 127.0.0.1:19102 behind the netclient test seam.
#include <sqlite3.h>

#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <thread>

#include "astrala/app/services.hpp"
#include "astrala/app/tool.hpp"
#include "astrala/db/database.hpp"
#include "astrala/feat_actions/api.hpp"
#include "accounts.hpp"
#include "engine.hpp"
#include "netclient/support.hpp"
#include "support.hpp"
#include "test.hpp"

const astrala::app::Feature& astrala_feature_actions();

using namespace astrala;
namespace fs = std::filesystem;
using astrala::testing::TestApp;
using astrala::testing::TestAppOptions;

namespace {

constexpr std::uint16_t kApiPort = 19102;
const std::string kMarker = "MARKER-7f3a9c-secret-value-XYZZY";

app::Principal person(std::string id, app::Role role) {
    app::Principal p;
    p.id = std::move(id);
    p.name = p.id;
    p.role = role;
    p.via = app::Via::session;
    return p;
}

class SwitchAuth final : public app::AuthService {
public:
    Result<std::optional<app::Principal>> authenticate(const app::Context& ctx) override {
        auto h = ctx.header("x-test-user");
        if (!h) return std::optional<app::Principal>();
        if (*h == "alice") return std::optional(person("alice", app::Role::builder));
        if (*h == "bob") return std::optional(person("bob", app::Role::builder));
        if (*h == "carol") return std::optional(person("carol", app::Role::user));
        if (*h == "root") return std::optional(person("root", app::Role::admin));
        return std::optional<app::Principal>();
    }
    bool credential_checks_out(const app::Context& ctx) override { return ctx.header("x-test-user").has_value(); }
    Status check_csrf(const app::Context&, const app::Principal&) override { return {}; }
    std::string login_url(const app::Context&) const override { return "/login"; }
    Json describe(const app::Principal& p) const override { return Json::object({{"id", p.id}}); }
    Json quotas_for(const app::Principal&) const override { return Json::object(); }
    std::pair<bool, double> hit(std::string_view, std::int64_t, double) override { return {true, 0.0}; }
    Result<Json> api_key(std::string_view) const override { return fail("not_found", "no"); }
    bool owner_claimed() const override { return true; }
    Result<Json> create_admin(std::string_view, std::string_view) override { return fail("unavailable", "no"); }
    Json maintenance() override { return Json::object(); }
    void on_account_off(std::function<void(std::string_view)> cb) override {
        std::lock_guard l(mu);
        off.push_back(std::move(cb));
    }
    void delete_account(std::string_view id) {
        std::vector<std::function<void(std::string_view)>> cbs;
        {
            std::lock_guard l(mu);
            cbs = off;
        }
        for (auto& cb : cbs) cb(id);
        account_deleted(id);
    }
    std::mutex mu;
    std::vector<std::function<void(std::string_view)>> off;
};

class FakeStudio final : public app::Studio {
public:
    Result<Json> get(std::string_view id) const override {
        std::lock_guard l(mu_);
        auto it = agents_.find(std::string(id));
        if (it == agents_.end()) return fail("not_found", "No such agent", 404);
        return it->second;
    }
    Result<Json> list(const app::Principal& p) const override {
        std::lock_guard l(mu_);
        Json out = Json::array();
        for (const auto& [_, a] : agents_)
            if (app::can_view_agent(a, p)) out.push_back(a);
        return out;
    }
    Result<Json> save(const app::Principal&, Json agent) override { return agent; }
    Status remove(const app::Principal&, std::string_view) override { return {}; }
    Json match_topic(const Json&, std::string_view) const override { return Json(); }
    void on_deleted(std::function<void(std::string_view)>) override {}
    void put(Json a) {
        std::lock_guard l(mu_);
        agents_[a["id"].str()] = std::move(a);
    }

private:
    mutable std::mutex mu_;
    std::map<std::string, Json> agents_;
};

class FakeAgent final : public app::AgentLoop {
public:
    std::expected<Json, app::HttpError> prepare(const app::Context&, Json body) override { return body; }
    std::expected<Json, app::HttpError> prepare_for(const app::Principal& p, Json body) override {
        body.set("_user", p.id);
        body.set("_policy", Json());
        return body;
    }
    Status run(const Json& prepared, const app::EmitFn& emit, std::stop_token) override {
        {
            std::lock_guard l(mu);
            runs.push_back(prepared);
        }
        (void)emit(Json::object({{"type", "assistant_start"}}));
        (void)emit(Json::object({{"type", "text"}, {"text", "trigger done"}}));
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
    std::mutex mu;
    std::vector<Json> runs;
};

class FakeTools final : public app::ToolRegistry {
public:
    Status add(app::ToolDef t) override {
        names.emplace_back(t.schema["function"]["name"].string_or(""));
        return {};
    }
    Json describe(const Json&) const override { return Json::array(); }
    const app::ToolDef* find(std::string_view) const noexcept override { return nullptr; }
    std::vector<std::string> names;
};

struct World {
    std::shared_ptr<SwitchAuth> auth = std::make_shared<SwitchAuth>();
    std::shared_ptr<FakeStudio> studio = std::make_shared<FakeStudio>();
    std::shared_ptr<FakeAgent> agent = std::make_shared<FakeAgent>();
    std::shared_ptr<FakeTools> tools = std::make_shared<FakeTools>();
    std::shared_ptr<feat_auth::AuthCore> accounts;
    nt::Recorder rec;
    std::unique_ptr<nt::RawServer> api;
    app::Feature feature;
    std::unique_ptr<TestApp> app;

    explicit World(bool server = true) {
        studio->put(Json::object({{"id", "agA"}, {"name", "Agent A"}, {"owner_id", "alice"}, {"visibility", "private"}}));
        studio->put(Json::object({{"id", "agB"}, {"name", "Agent B"}, {"owner_id", "bob"}, {"visibility", "private"}}));
        studio->put(Json::object({{"id", "agOrg"}, {"name", "Shared"}, {"owner_id", "bob"}, {"visibility", "org"}}));
        rec.respond = [](const nt::SeenRequest& q) {
            const std::string auth = q.headers.contains("authorization") ? q.headers.at("authorization") : std::string();
            return nt::http_response(200, {{"Content-Type", "application/json"}},
                                     python_json_dumps(Json::object({{"echo", auth}, {"target", q.target}, {"body", q.body}})));
        };
        api = std::make_unique<nt::RawServer>(kApiPort, rec.handler());
        feature.name = "test_world";
        feature.order = -1;
        feature.install = [this, server](app::Routes&, app::Services& svc) -> Status {
            auto core = actions_test::provide_accounts(svc, {{"alice", "builder"}, {"bob", "builder"}, {"carol", "user"}, {"root", "admin"}});
            if (!core) return std::unexpected(core.error());
            accounts = *core;
            if (server)
                if (auto s = svc.provide<app::AuthService>(auth); !s) return s;
            (void)svc.set_studio(studio);
            (void)svc.set_agent(agent);
            (void)svc.set_tools(tools);
            auto net = std::make_shared<feat_actions::ActionsNet>();
            auto r = std::make_shared<nt::FakeResolver>();
            r->set("api.example.com", {"93.184.216.34"});
            net->resolver = r;
            net->test.connect_override = [](const netclient::IpAddress&, std::uint16_t) {
                return std::optional<netclient::Endpoint>(netclient::Endpoint{*netclient::parse_ip("127.0.0.1"), kApiPort});
            };
            return svc.provide<feat_actions::ActionsNet>(net);
        };
        TestAppOptions o;
        o.features = {&feature, &astrala_feature_actions()};
        o.scratch = ASTRALA_APP_SCRATCH;
        o.name = "routes";
        if (server) o.config = Json::object({{"mode", "server"}, {"server", Json::object({{"allow_insecure_http", true}})}});
        app = std::make_unique<TestApp>(o);
    }
    static std::string as(std::string_view user) { return std::format("X-Test-User: {}\r\n", user); }
    testing::HttpReply get(std::string_view u, std::string_view t) { return app->get(t, as(u)); }
    testing::HttpReply post(std::string_view u, std::string_view t, const Json& b) { return app->post(t, python_json_dumps(b), as(u)); }
    testing::HttpReply put(std::string_view u, std::string_view t, const Json& b) { return app->put(t, python_json_dumps(b), as(u)); }
    testing::HttpReply del(std::string_view u, std::string_view t) { return app->del(t, as(u)); }
};

Json jarr_of(std::initializer_list<const char*> items) {
    Json out = Json::array();
    for (const char* x : items) out.push_back(x);
    return out;
}

std::string slurp(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

// Every text cell of every table except act_secrets (whose blob is the ciphertext), as one string.
std::string dump_db(const std::string& path) {
    std::string out;
    sqlite3* db = nullptr;
    if (sqlite3_open_v2(path.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) return out;
    std::vector<std::string> tables;
    sqlite3_stmt* st = nullptr;
    sqlite3_prepare_v2(db, "SELECT name FROM sqlite_master WHERE type='table'", -1, &st, nullptr);
    while (sqlite3_step(st) == SQLITE_ROW) tables.emplace_back(reinterpret_cast<const char*>(sqlite3_column_text(st, 0)));
    sqlite3_finalize(st);
    for (const auto& t : tables) {
        if (t == "act_secrets") continue;
        sqlite3_prepare_v2(db, ("SELECT * FROM \"" + t + "\"").c_str(), -1, &st, nullptr);
        while (sqlite3_step(st) == SQLITE_ROW)
            for (int i = 0; i < sqlite3_column_count(st); ++i) {
                const void* b = sqlite3_column_blob(st, i);
                if (b != nullptr) out.append(static_cast<const char*>(b), static_cast<std::size_t>(sqlite3_column_bytes(st, i)));
                out += '\n';
            }
        sqlite3_finalize(st);
    }
    sqlite3_close(db);
    return out;
}

template <class F>
bool eventually(F f) {
    for (int i = 0; i < 200; ++i) {
        if (f()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    return false;
}

struct Made {
    std::string conn, action, trigger, hook_url, secret = "TOKEN";
};

Made setup_alice(World& w) {
    Made m;
    CHECK_EQ(w.put("alice", "/api/actions/secrets/TOKEN", Json::object({{"value", kMarker}})).status, 200);
    auto c = w.post("alice", "/api/actions/connections",
                    Json::object({{"name", "Ex"}, {"base_url", "http://api.example.com"},
                                  {"auth", Json::object({{"type", "bearer"}, {"value", "{{secret:TOKEN}}"}})}}));
    CHECK_EQ(c.status, 200);
    m.conn = c.jstr("id");
    auto a = w.post("alice", "/api/actions/agents/agA/actions",
                    Json::object({{"name", "echo"}, {"method", "GET"}, {"path", "/echo/{q}"}, {"connection_id", m.conn},
                                  {"params", Json::object({{"properties", Json::object({{"q", Json::object({{"type", "string"}, {"x-in", "path"}})}})}})}}));
    CHECK_EQ(a.status, 200);
    m.action = a.jstr("id");
    auto t = w.post("alice", "/api/actions/agents/agA/triggers", Json::object({{"kind", "webhook"}, {"name", "Hook"}, {"prompt", "Do it"}}));
    CHECK_EQ(t.status, 200);
    m.trigger = t.jstr("id");
    m.hook_url = t.jstr("url");
    return m;
}

}   // namespace

TEST(routes_ownership_table_two_builders) {
    World w;
    REQUIRE(w.app->ok());
    const Made m = setup_alice(w);
    REQUIRE(!m.conn.empty() && !m.action.empty() && !m.trigger.empty());
    struct Row {
        std::string method, path;
        Json body;
        int bob, carol;
    };
    const Json empty = Json::object();
    const std::vector<Row> table = {
        {"GET", "/api/actions/agents/agA", empty, 404, 404},
        {"POST", "/api/actions/agents/agA/actions", Json::object({{"name", "x"}, {"connection_id", m.conn}}), 404, 404},
        {"PUT", "/api/actions/items/" + m.action, Json::object({{"name", "x"}, {"connection_id", m.conn}}), 404, 404},
        {"POST", "/api/actions/items/" + m.action + "/test", empty, 404, 404},
        {"DELETE", "/api/actions/items/" + m.action, empty, 404, 404},
        {"PUT", "/api/actions/connections/" + m.conn, Json::object({{"name", "x"}, {"base_url", "http://api.example.com"}}), 404, 404},
        {"DELETE", "/api/actions/connections/" + m.conn, empty, 404, 404},
        {"POST", "/api/actions/agents/agA/import", Json::object({{"operations", Json::array()}}), 404, 404},
        {"PUT", "/api/actions/agents/agA/handoffs", Json::object({{"targets", Json::array()}}), 404, 404},
        {"POST", "/api/actions/agents/agA/triggers", Json::object({{"kind", "webhook"}, {"prompt", "x"}}), 404, 404},
        {"PUT", "/api/actions/triggers/" + m.trigger, Json::object({{"name", "x"}}), 404, 404},
        {"POST", "/api/actions/triggers/" + m.trigger + "/token", empty, 404, 404},
        {"POST", "/api/actions/triggers/" + m.trigger + "/run", empty, 404, 404},
        {"GET", "/api/actions/triggers/" + m.trigger + "/runs", empty, 404, 404},
        {"DELETE", "/api/actions/triggers/" + m.trigger, empty, 404, 404},
        {"DELETE", "/api/actions/secrets/TOKEN", empty, 404, 404},
        {"GET", "/api/actions/deployment/secrets", empty, 403, 403},
        {"PUT", "/api/actions/deployment/secrets/X", Json::object({{"value", "abcdefghij"}}), 403, 403},
    };
    for (const auto& r : table) {
        for (auto [who, want] : {std::pair{std::string("bob"), r.bob}, std::pair{std::string("carol"), r.carol}}) {
            testing::HttpReply x;
            if (r.method == "GET") x = w.get(who, r.path);
            else if (r.method == "POST") x = w.post(who, r.path, r.body);
            else if (r.method == "PUT") x = w.put(who, r.path, r.body);
            else x = w.del(who, r.path);
            if (x.status != want)
                ::astrala::test::report(r.method + " " + r.path, std::format("{} got {} want {}: {}", who, x.status, want, x.body),
                                        std::source_location::current());
        }
    }
    // Nothing of alice's leaked into bob's lists; alice's things all still exist.
    auto bl = w.get("bob", "/api/actions/connections");
    CHECK(!bl.body.contains(m.conn));
    CHECK(!w.get("bob", "/api/actions/secrets").body.contains("TOKEN"));
    CHECK(!w.get("bob", "/api/actions/audit").body.contains(m.conn));
    auto al = w.get("alice", "/api/actions/agents/agA");
    REQUIRE(al.status == 200);
    CHECK(al.body.contains(m.action));
    CHECK(al.body.contains(m.trigger));
    // Unauthenticated: refused by the policy table.
    CHECK_EQ(w.app->get("/api/actions/connections").status, 401);
    // Handoff targets: only agents bob may view.
    CHECK_EQ(w.put("alice", "/api/actions/agents/agA/handoffs", Json::object({{"targets", jarr_of({"agB"})}})).status, 400);
    CHECK_EQ(w.put("alice", "/api/actions/agents/agA/handoffs", Json::object({{"targets", jarr_of({"agOrg"})}})).status, 200);
    // The admin may see and change another account's action.
    CHECK_EQ(w.get("root", "/api/actions/agents/agA").status, 200);
}

TEST(routes_marker_secret_never_leaves_the_vault) {
    World w;
    REQUIRE(w.app->ok());
    const Made m = setup_alice(w);
    std::string all;   // every response body
    auto keep = [&](const testing::HttpReply& r) {
        all += r.body;
        for (const auto& [k, v] : r.headers) all += k + ": " + v + "\n";
        return r;
    };
    keep(w.get("alice", "/api/actions/secrets"));
    keep(w.put("alice", "/api/actions/secrets/OTHER", Json::object({{"value", kMarker + "-2"}})));
    keep(w.get("alice", "/api/actions/connections"));
    keep(w.get("alice", "/api/actions/agents/agA"));
    keep(w.get("alice", "/api/actions/audit"));
    auto t = keep(w.post("alice", "/api/actions/items/" + m.action + "/test", Json::object({{"arguments", Json::object({{"q", "hello"}})}})));
    REQUIRE(t.status == 200);
    CHECK(t.json()["ok"] == Json(true));
    // The fake API really received the secret (and echoed it back): it was masked on the way out.
    bool sent = false;
    for (const auto& r : w.rec.all()) sent = sent || (r.headers.contains("authorization") && r.headers.at("authorization") == "Bearer " + kMarker);
    CHECK(sent);
    CHECK(t.body.contains("****"));
    // A model-supplied reference is sent literally, never resolved.
    keep(w.post("alice", "/api/actions/items/" + m.action + "/test", Json::object({{"arguments", Json::object({{"q", "{{secret:TOKEN}}"}})}})));
    // Through the API for other packages too.
    auto svc_actions = w.app->services().find<feat_actions::ActionsService>();
    REQUIRE(svc_actions != nullptr);
    auto out = svc_actions->call_action(person("alice", app::Role::builder), "agA", "echo", Json::object({{"q", "x"}}), {});
    REQUIRE(out.has_value());
    all += python_json_dumps(*out);
    // A failing call: the error text never carries the value.
    keep(w.put("alice", "/api/actions/connections/" + m.conn,
               Json::object({{"name", "Ex"}, {"base_url", "http://api.example.com"}, {"auth", Json::object({{"type", "bearer"}, {"value", "{{secret:NOPE}}"}})}})));
    keep(w.post("alice", "/api/actions/agents/agA/actions", Json::object({{"name", "bad"}, {"path", "/" + kMarker}})));
    keep(w.get("alice", "/api/actions/audit?limit=500"));
    keep(w.del("alice", "/api/actions/secrets/OTHER"));
    CHECK(!all.contains(kMarker));
    // Nothing outside the vault's own table holds it: every DB cell and every file of the data folder.
    const std::string data = w.app->folder() + "/data";
    CHECK(!dump_db(data + "/astrala.db").contains(kMarker));
    for (const auto& e : fs::recursive_directory_iterator(data)) {
        if (!e.is_regular_file()) continue;
        const std::string name = e.path().filename().string();
        if (name.starts_with("astrala.db")) continue;   // the database (and its WAL) was dumped above, minus act_secrets
        if (slurp(e.path()).contains(kMarker)) ::astrala::test::report("file", e.path().string(), std::source_location::current());
    }
}

TEST(routes_webhook_limits_hmac_and_replay) {
    World w;
    REQUIRE(w.app->ok());
    const Made m = setup_alice(w);
    REQUIRE(!m.hook_url.empty());
    // Unknown trigger / wrong token: 404, then 429 once the failure budget of this address is used.
    int n404 = 0, n429 = 0;
    for (int i = 0; i < 40; ++i) {
        auto r = w.app->post(std::format("/api/pub/hooks/{}/{}", m.trigger, std::string(40, static_cast<char>('a' + i % 26))), "{}");
        if (r.status == 404) ++n404;
        if (r.status == 429) ++n429;
        if (r.status == 429) CHECK_EQ(r.header("retry-after"), std::string("60"));
    }
    CHECK_EQ(n404, 30);
    CHECK_EQ(n429, 10);
    // The right token still works from the noisy address.
    auto ok = w.app->post(m.hook_url, R"({"event": "push"})", "Content-Type: application/json\r\n");
    CHECK_EQ(ok.status, 202);
    const std::string rid = ok.jstr("run_id");
    REQUIRE(!rid.empty());
    CHECK(eventually([&] { return w.get("alice", "/api/actions/triggers/" + m.trigger + "/runs").body.contains("trigger done"); }));
    {
        std::lock_guard l(w.agent->mu);
        REQUIRE(!w.agent->runs.empty());
        const Json& p = w.agent->runs.back();
        CHECK(p["_policy"]["no_approval"] == Json(true));
        CHECK(p["_policy"]["all"] == Json(false));
        CHECK(p["messages"][0]["content"].str().contains("<trigger_data>"));
        CHECK(p["_channel"]["kind"] == Json("trigger"));
    }
    // Body cap.
    CHECK_EQ(w.app->post(m.hook_url, std::string(70 * 1024, 'x')).status, 413);
}

TEST(routes_webhook_hmac_and_replay) {
    World w;   // a fresh limiter: the address above is noisy now (its failures answer 429, as in Python)
    REQUIRE(w.app->ok());
    const Made m = setup_alice(w);
    // HMAC: unsigned refused, signed accepted once, a replay refused.
    auto tok = w.post("alice", "/api/actions/triggers/" + m.trigger + "/token", Json::object({{"hmac", true}}));
    REQUIRE(tok.status == 200);
    const std::string url = tok.jstr("url"), secret = tok.jstr("hmac_secret");
    REQUIRE(!secret.empty());
    CHECK(!w.get("alice", "/api/actions/agents/agA").body.contains(secret));
    CHECK_EQ(w.app->post(url, "{}").status, 401);
    const std::string ts = std::to_string(static_cast<long long>(w.app->services().clock().now()));
    const std::string body = R"({"a": 1})";
    const std::string sig = feat_actions::sign_body(secret, body, ts);
    const std::string head = std::format("X-Astrala-Signature: {}\r\nX-Astrala-Timestamp: {}\r\n", sig, ts);
    CHECK_EQ(w.app->post(url, body, head).status, 202);
    CHECK_EQ(w.app->post(url, body, head).status, 409);
    CHECK(!dump_db(w.app->folder() + "/data/astrala.db").contains(secret));
}

TEST(routes_ssrf_probes_and_openapi_limits) {
    World w;
    REQUIRE(w.app->ok());
    for (auto url : {"http://127.0.0.1:8080", "http://localhost", "http://[::ffff:127.0.0.1]", "http://169.254.169.254", "http://10.1.2.3",
                     "http://2130706433", "http://api.example.com:22"}) {
        auto r = w.post("alice", "/api/actions/connections", Json::object({{"name", "x"}, {"base_url", url}, {"allow_local", true}}));
        CHECK_EQ(r.status, 400);
    }
    // Import never fetches a URL: it only takes operations.
    auto imp = w.post("alice", "/api/actions/agents/agA/import", Json::object({{"url", "http://169.254.169.254/spec.json"}}));
    CHECK_EQ(imp.status, 400);
    CHECK_EQ(imp.jstr("detail"), std::string("Pick 1 to 50 operations."));
    CHECK(w.rec.all().empty());
    auto bad = w.app->post("/api/actions/openapi/parse", "{not json", World::as("alice"));
    CHECK_EQ(bad.status, 400);
    CHECK_EQ(bad.jstr("detail"), std::string("Bad request body."));
    CHECK_EQ(w.app->post("/api/actions/openapi/parse", std::string(1'600'000, ' '), World::as("alice")).status, 413);
    auto parsed = w.post("alice", "/api/actions/openapi/parse",
                         Json::object({{"text", "openapi: 3.0.0\ninfo: {title: Y}\npaths:\n  /a:\n    get: {operationId: listA}\n"}}));
    CHECK_EQ(parsed.status, 200);
    CHECK(parsed.json()["operations"][0]["name"] == Json("list_a"));
    auto empty = w.post("alice", "/api/actions/openapi/parse", Json::object());
    CHECK_EQ(empty.status, 400);
    CHECK_EQ(empty.jstr("detail"), std::string("The document is empty."));
}

TEST(routes_account_deleted_removes_its_data) {
    World w;
    REQUIRE(w.app->ok());
    const Made m = setup_alice(w);
    w.auth->delete_account("alice");
    auto& db = w.app->services().db();
    for (auto sql : {"SELECT COUNT(*) n FROM act_secrets WHERE owner='alice'", "SELECT COUNT(*) n FROM act_connections WHERE user_id='alice'",
                     "SELECT COUNT(*) n FROM act_actions WHERE user_id='alice'", "SELECT COUNT(*) n FROM act_triggers WHERE user_id='alice'"}) {
        auto r = db.one(sql);
        REQUIRE(r && *r);
        CHECK_EQ((**r).int_or("n", -1), 0);
    }
}
