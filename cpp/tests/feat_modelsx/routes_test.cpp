// WP-19: the /api/modelsx routes over real HTTP (server mode). Stand-ins: a header-switched AuthService (alice and
// bob builders, carol user, root admin), the scheduler with tests/feat_providers FakeProviders, a minimal `users`
// table. Ownership: every route is called by every account (table driven); the arena and notes are per account and a
// battle of another account is "No such battle" on every route that takes an id.
#include <format>
#include <thread>

#include "astrala/app/services.hpp"
#include "astrala/db/database.hpp"
#include "astrala/feat_modelsx/tools.hpp"
#include "astrala/proc/process.hpp"
#include "app/support.hpp"
#include "astrala/app/feature.hpp"
#include "fake.hpp"
#include "support.hpp"
#include "test.hpp"

const astrala::app::Feature& astrala_feature_modelsx();

using namespace astrala;
using astrala::testing::TestApp;
using astrala::testing::TestAppOptions;

namespace {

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
    void on_account_off(std::function<void(std::string_view)>) override {}
};

struct World {
    std::shared_ptr<SwitchAuth> auth = std::make_shared<SwitchAuth>();
    std::shared_ptr<fptest::FakeProvider> prov = std::make_shared<fptest::FakeProvider>("fake", true, true, 0.01);
    fptest::Rig rig;
    app::Feature feature;
    std::unique_ptr<TestApp> app;

    World() {
        prov->gen_time = 0.01;
        rig = fptest::make_manager({prov});
        feature.name = "test_world";
        feature.order = -1;
        static constexpr app::SchemaStep kUsers[] = {
            {"CREATE TABLE IF NOT EXISTS users (id TEXT PRIMARY KEY, email TEXT, name TEXT, role TEXT, disabled INTEGER DEFAULT 0);"
             "INSERT OR IGNORE INTO users (id, email, name, role) VALUES ('alice','a@x','alice','builder'),('bob','b@x','bob','builder'),"
             "('carol','c@x','carol','user'),('root','r@x','root','admin');",
             {}, {}, {}}};
        feature.schema = kUsers;
        feature.install = [this](app::Routes&, app::Services& svc) -> Status {
            if (auto s = svc.provide<app::AuthService>(auth); !s) return s;
            if (auto s = svc.provide<feat_providers::ProviderManager>(rig.m); !s) return s;
            auto o = std::make_shared<feat_modelsx::ModelsxOptions>();
            o->memory = [] { return std::optional<std::pair<std::int64_t, std::int64_t>>(std::pair<std::int64_t, std::int64_t>{64LL << 30, 8LL << 30}); };
            o->pressure = [] { return std::string("normal"); };
            o->power = [] { return Json::object({{"source", "ac"}, {"on_battery", false}, {"has_battery", false}, {"percent", Json()}}); };
            o->home = wp19::scratch("routes-home");
            o->monitor = false;
            return svc.provide<feat_modelsx::ModelsxOptions>(o);
        };
        TestAppOptions opts;
        opts.features = {&feature, &astrala_feature_modelsx()};
        opts.scratch = std::string(WP19_SCRATCH) + "/core";
        opts.name = "routes";
        opts.config = Json::object({{"mode", "server"}, {"server", Json::object({{"allow_insecure_http", true}})}});
        app = std::make_unique<TestApp>(opts);
    }
    static std::string as(std::string_view user) { return user.empty() ? std::string() : std::format("X-Test-User: {}\r\n", user); }
    testing::HttpReply call(std::string_view user, std::string_view method, std::string_view target, const Json& body = Json()) {
        if (method == "GET") return app->get(target, as(user));
        if (method == "DELETE") return app->del(target, as(user));
        const std::string b = body.is_null() ? std::string("{}") : python_json_dumps(body);
        if (method == "PUT") return app->put(target, b, as(user));
        return app->post(target, b, as(user));
    }
};

Json jl(std::initializer_list<const char*> xs) {
    Json a = Json::array();
    for (const char* x : xs) a.push_back(Json(x));
    return a;
}

Json parse(const testing::HttpReply& r) {
    auto j = Json::parse(r.body);
    return j ? *j : Json();
}

std::string battle_id_from(const std::string& sse) {
    const auto at = sse.find("\"type\": \"battle\"");
    if (at == std::string::npos) return {};
    const auto id = sse.find("\"id\": \"", at);
    return id == std::string::npos ? std::string() : sse.substr(id + 7, 16);
}

struct RouteCase {
    const char* method;
    const char* path;
    bool admin;
};
// The 36 routes (astrala/features/modelsx.py install), in its order.
constexpr RouteCase kRoutes[] = {
    {"GET", "/api/modelsx/fit?model=fake::a", false},
    {"POST", "/api/modelsx/fit/sizes", false},
    {"GET", "/api/modelsx/fit/pair?main=fake::a&helper=fake::b", false},
    {"GET", "/api/modelsx/autocontext?model=fake::a", false},
    {"GET", "/api/modelsx/status", false},
    {"GET", "/api/modelsx/settings", true},
    {"PUT", "/api/modelsx/settings", true},
    {"GET", "/api/modelsx/events", true},
    {"POST", "/api/modelsx/route", false},
    {"POST", "/api/modelsx/fallback/load", false},
    {"POST", "/api/modelsx/bench", true},
    {"GET", "/api/modelsx/bench", true},
    {"POST", "/api/modelsx/bench/cancel", true},
    {"GET", "/api/modelsx/arena/pool", false},
    {"PUT", "/api/modelsx/arena/pool", false},
    {"POST", "/api/modelsx/arena/battles", false},
    {"GET", "/api/modelsx/arena/battles", false},
    {"GET", "/api/modelsx/arena/battles/0123456789abcdef", false},
    {"POST", "/api/modelsx/arena/battles/0123456789abcdef/vote", false},
    {"DELETE", "/api/modelsx/arena/battles/0123456789abcdef", false},
    {"GET", "/api/modelsx/arena/leaderboard", false},
    {"GET", "/api/modelsx/notes", false},
    {"PUT", "/api/modelsx/notes", false},
    {"GET", "/api/modelsx/disk", true},
    {"GET", "/api/modelsx/updates", true},
    {"GET", "/api/modelsx/import", true},
    {"POST", "/api/modelsx/import", true},
    {"GET", "/api/modelsx/template?model=fake::a", false},
    {"POST", "/api/modelsx/template/render", true},
    {"PUT", "/api/modelsx/template/override", true},
    {"GET", "/api/modelsx/lora", true},
    {"PUT", "/api/modelsx/lora", true},
};

}   // namespace

TEST(routes_role_table_every_route_every_account) {
    World w;
    REQUIRE(w.app->ok());
    CHECK_EQ(std::size(kRoutes), 32U);
    for (const auto& rc : kRoutes) {
        const auto anon = w.call("", rc.method, rc.path);
        if (anon.status != 401) ::astrala::test::report("anon", std::format("{} {} -> {}", rc.method, rc.path, anon.status), std::source_location::current());
        for (const char* u : {"alice", "bob", "carol"}) {
            const auto r = w.call(u, rc.method, rc.path);
            const bool forbidden = r.status == 403;
            if (forbidden != rc.admin || r.status == 401 || r.status == 405 || r.status >= 500)
                ::astrala::test::report("role", std::format("{} {} {} -> {} {}", u, rc.method, rc.path, r.status, r.body.substr(0, 200)),
                                        std::source_location::current());
        }
        const auto r = w.call("root", rc.method, rc.path);
        if (r.status == 401 || r.status == 403 || r.status == 405 || (r.status >= 500 && r.status != 503))
            ::astrala::test::report("admin", std::format("{} {} -> {} {}", rc.method, rc.path, r.status, r.body.substr(0, 200)), std::source_location::current());
    }
}

TEST(routes_arena_is_per_account) {
    World w;
    REQUIRE(w.app->ok());
    // Pools are per account.
    auto p = w.call("alice", "PUT", "/api/modelsx/arena/pool", Json::object({{"pool", jl({"fake::a", "fake::b", "nope::x"})}}));
    CHECK_EQ(p.status, 200);
    CHECK_EQ(python_json_dumps(parse(p)["pool"]), R"(["fake::a", "fake::b"])");
    CHECK_EQ(parse(w.call("bob", "GET", "/api/modelsx/arena/pool"))["pool"].size(), 0U);
    auto none = w.call("bob", "POST", "/api/modelsx/arena/battles", Json::object({{"prompt", "hi"}}));
    CHECK_EQ(none.status, 400);
    CHECK_EQ(parse(none)["detail"].str(), "Pick at least two models for the arena pool first.");
    auto bad = w.call("alice", "POST", "/api/modelsx/arena/battles", Json::object({{"prompt", "  "}}));
    CHECK_EQ(parse(bad)["detail"].str(), "prompt is required (at most 20,000 characters)");

    auto s = w.call("alice", "POST", "/api/modelsx/arena/battles", Json::object({{"prompt", "Which is larger?"}, {"max_tokens", 32}}));
    CHECK_EQ(s.status, 200);
    const std::string bid = battle_id_from(s.body);
    REQUIRE(bid.size() == 16);
    CHECK(s.body.find("\"type\": \"side_done\"") != std::string::npos);
    CHECK(s.body.find("\"type\": \"done\"") != std::string::npos);
    // The models stay hidden until the vote.
    auto mine = parse(w.call("alice", "GET", "/api/modelsx/arena/battles/" + bid));
    CHECK(!mine["left"].contains("model"));
    CHECK(mine["left"]["answer"].str().starts_with("reply from "));

    // Bob never sees, votes on or deletes alice's battle.
    for (const auto& [m, path] : {std::pair<const char*, std::string>{"GET", "/api/modelsx/arena/battles/" + bid},
                                  {"POST", "/api/modelsx/arena/battles/" + bid + "/vote"},
                                  {"DELETE", "/api/modelsx/arena/battles/" + bid}}) {
        auto r = w.call("bob", m, path, Json::object({{"vote", "left"}}));
        CHECK_EQ(r.status, 404);
        CHECK_EQ(parse(r)["detail"].str(), "No such battle");
    }
    CHECK_EQ(parse(w.call("bob", "GET", "/api/modelsx/arena/battles"))["battles"].size(), 0U);
    CHECK_EQ(parse(w.call("bob", "GET", "/api/modelsx/arena/leaderboard"))["votes"].int_or(-1), 0);
    CHECK_EQ(parse(w.call("root", "GET", "/api/modelsx/arena/battles"))["battles"].size(), 0U);

    auto badvote = w.call("alice", "POST", "/api/modelsx/arena/battles/" + bid + "/vote", Json::object({{"vote", "maybe"}}));
    CHECK_EQ(parse(badvote)["detail"].str(), "vote must be left, right, tie or bad");
    auto v = w.call("alice", "POST", "/api/modelsx/arena/battles/" + bid + "/vote", Json::object({{"vote", "left"}}));
    CHECK_EQ(v.status, 200);
    CHECK(parse(v)["left"]["model"].str().starts_with("fake::"));
    auto again = w.call("alice", "POST", "/api/modelsx/arena/battles/" + bid + "/vote", Json::object({{"vote", "right"}}));
    CHECK_EQ(again.status, 409);
    CHECK_EQ(parse(again)["detail"].str(), "This battle already has a vote.");
    auto lb = parse(w.call("alice", "GET", "/api/modelsx/arena/leaderboard"));
    CHECK_EQ(lb["votes"].int_or(0), 1);
    CHECK_EQ(lb["leaderboard"].size(), 2U);
    CHECK_EQ(w.call("alice", "GET", "/api/modelsx/arena/battles/zzz").status, 404);
    CHECK_EQ(w.call("alice", "DELETE", "/api/modelsx/arena/battles/" + bid).status, 200);
    CHECK_EQ(w.call("alice", "GET", "/api/modelsx/arena/battles/" + bid).status, 404);
}

TEST(routes_notes_are_per_account) {
    World w;
    REQUIRE(w.app->ok());
    auto r = w.call("alice", "PUT", "/api/modelsx/notes",
                    Json::object({{"model", "fake::a"}, {"favorite", true}, {"tags", jl({"b", "a", "a"})}, {"note", "n"}}));
    CHECK_EQ(r.status, 200);
    auto mine = parse(w.call("alice", "GET", "/api/modelsx/notes"))["notes"];
    REQUIRE(mine.size() == 1U);
    CHECK_EQ(python_json_dumps(mine[0]["tags"]), R"(["a", "b"])");
    CHECK(mine[0]["favorite"].bool_or(false));
    CHECK_EQ(parse(w.call("bob", "GET", "/api/modelsx/notes"))["notes"].size(), 0U);
    auto bad = w.call("bob", "PUT", "/api/modelsx/notes", Json::object({{"model", "fake::a"}, {"tags", "x"}}));
    CHECK_EQ(parse(bad)["detail"].str(), "tags must be up to 20 short strings");
    auto rm = parse(w.call("alice", "PUT", "/api/modelsx/notes", Json::object({{"model", "fake::a"}})));
    CHECK(rm["removed"].bool_or(false));
}

TEST(routes_settings_fit_and_texts) {
    World w;
    REQUIRE(w.app->ok());
    auto s = parse(w.call("root", "GET", "/api/modelsx/settings"));
    CHECK_EQ(s["fit_mode"].str(), "warn");
    CHECK(s["hooks"].bool_or(false));
    auto bad = w.call("root", "PUT", "/api/modelsx/settings", Json::object({{"fit_mode", "maybe"}}));
    CHECK_EQ(bad.status, 400);
    auto badb = w.call("root", "PUT", "/api/modelsx/settings", Json::object({{"memory_budget_gb", 5000}}));
    CHECK_EQ(parse(badb)["detail"].str(), "memory_budget_gb is out of range");
    auto ok = parse(w.call("root", "PUT", "/api/modelsx/settings", Json::object({{"fit_mode", "refuse"}, {"memory_budget_gb", 6}})));
    CHECK_EQ(ok["fit_mode"].str(), "refuse");
    CHECK_EQ(ok["memory_budget_gb"].double_or(0), 6.0);
    auto nm = w.call("alice", "GET", "/api/modelsx/fit?model=nope::x");
    CHECK_EQ(nm.status, 404);
    CHECK_EQ(parse(nm)["detail"].str(), "No such model");
    auto rng = w.call("alice", "GET", "/api/modelsx/fit?model=fake::a&context=100");
    CHECK_EQ(parse(rng)["detail"].str(), "context is out of range");
    auto fit = parse(w.call("alice", "GET", "/api/modelsx/fit?model=fake::a&context=8192"));
    CHECK(fit["total"].int_or(0) > 0);
    CHECK_EQ(fit["limit_reason"].str(), "memory budget");
    auto st = parse(w.call("carol", "GET", "/api/modelsx/status"));
    CHECK(!st.contains("settings"));
    CHECK(parse(w.call("root", "GET", "/api/modelsx/status")).contains("settings"));
    auto tpl = w.call("alice", "POST", "/api/modelsx/template/render", Json::object({{"template", "x"}}));
    CHECK_EQ(tpl.status, 403);
    auto ov = w.call("root", "PUT", "/api/modelsx/template/override", Json::object({{"model", "fake::a"}, {"template", "x"}}));
    CHECK_EQ(parse(ov)["detail"].str(), "Overriding the template is available for llama.cpp models only.");
    auto lora = w.call("root", "PUT", "/api/modelsx/lora", Json::object({{"model", "fake::a"}, {"adapters", Json::array()}}));
    CHECK_EQ(parse(lora)["detail"].str(), "LoRA adapters are attached to llama.cpp models here.");
    auto imp = w.call("root", "POST", "/api/modelsx/import", Json::object({{"path", "/etc/passwd"}}));
    CHECK_EQ(imp.status, 404);
    CHECK_EQ(parse(imp)["detail"].str(), "Not a detected Ollama or LM Studio GGUF file.");
    auto big = w.app->post("/api/modelsx/notes", std::string(70'000, ' '), World::as("alice"));
    CHECK(big.status == 413 || big.status == 405);
    auto junk = w.app->put("/api/modelsx/notes", "[1]", World::as("alice"));
    CHECK_EQ(parse(junk)["detail"].str(), "Expected a JSON object.");
    auto toolarge = w.app->put("/api/modelsx/notes", std::string(70'000, ' '), World::as("alice"));
    CHECK_EQ(toolarge.status, 413);
}


// Data compatibility with the Python app (compat.py writing / reading a data folder) was dropped on 2026-12-10 with
// the Python app; the tables and columns are the ones of schema.sql.inc, which matches astrala/db.py.

TEST(routes_mlx_conversion_is_gone) {
    World w;
    REQUIRE(w.app->ok());
    for (const auto& [m, p] : std::initializer_list<std::pair<const char*, const char*>>{
             {"GET", "/api/modelsx/convert"}, {"POST", "/api/modelsx/convert"}, {"POST", "/api/modelsx/convert/cancel"},
             {"GET", "/api/modelsx/convert/estimate?repo=org/m"}}) {
        const auto r = w.call("root", m, p);
        CHECK_EQ(r.status, 404);
    }
}
