// End to end over the REAL routes through Services::dispatch (the production RouteCaller), server mode, two
// accounts: every one of the 72 tools, run as account B with account A's ids, returns, changes and reveals nothing
// of A's agents, chats, memories, projects, schedules, triggers, suites, knowledge bases or secrets (the answer reads
// exactly like the answer for a missing id; A's marker never appears; A's objects are unchanged). Also: a disabled
// account's call is refused at dispatch; a builder cannot reach an admin-only route through a tool, even past the
// tool's own backstop; the three mutation limits hold across dispatch.
#include <set>

#include "astrala/db/database.hpp"
#include "astrala/db/json.hpp"
#include "st_support.hpp"
#include "test.hpp"

const astrala::app::Feature& astrala_feature_agent();
#if defined(ASTRALA_HAVE_CHATS)
astrala::app::FeatureSet astrala_features_chats();
#endif
#if defined(ASTRALA_HAVE_RUNS)
astrala::app::FeatureSet astrala_features_runs();
#endif
#if defined(ASTRALA_HAVE_ACTIONS)
const astrala::app::Feature& astrala_feature_actions();
#endif
#if defined(ASTRALA_HAVE_WORKSPACE)
astrala::app::FeatureSet astrala_features_workspace();
#endif
#if defined(ASTRALA_HAVE_STUDIOTEST)
astrala::app::FeatureSet astrala_features_studiotest();
#endif
#if defined(ASTRALA_HAVE_KNOWLEDGE)
astrala::app::FeatureSet astrala_features_knowledge();
#endif

using namespace astrala;
namespace st = astrala::feat_selftools;

namespace {

constexpr std::string_view kMarker = "sk-SELFTOOLS-E2E-MARKER-41c9d2";   // secret-shaped (vault, instructions)
constexpr std::string_view kPlain = "zebracandle41c9d2";                 // plain words (memory refuses secrets)

std::vector<const app::Feature*> packages() {
    std::vector<const app::Feature*> v{&astrala_feature_agent()};
    auto add = [&](app::FeatureSet set) {
        for (const auto* f : set) v.push_back(f);
    };
#if defined(ASTRALA_HAVE_CHATS)
    add(astrala_features_chats());
#endif
#if defined(ASTRALA_HAVE_RUNS)
    add(astrala_features_runs());
#endif
#if defined(ASTRALA_HAVE_ACTIONS)
    v.push_back(&astrala_feature_actions());
#endif
#if defined(ASTRALA_HAVE_WORKSPACE)
    add(astrala_features_workspace());
#endif
#if defined(ASTRALA_HAVE_STUDIOTEST)
    add(astrala_features_studiotest());
#endif
#if defined(ASTRALA_HAVE_KNOWLEDGE)
    add(astrala_features_knowledge());
#endif
    (void)add;
    return v;
}

std::pair<bool, std::string> call(app::Services& svc, const app::Principal& p, std::string_view tool, const Json& args) {
    st::Caller c{.svc = &svc, .p = p, .via = "try", .confirmed = true};
    return st::execute(c, tool, args);
}
Json as(app::Services& svc, const app::Principal& p, std::string_view method, std::string_view path, const Json& body = Json()) {
    auto r = svc.dispatch(p, method, path, Json::object(), body);
    if (!r || r->status >= 300) {
        if (method != "GET")
            std::fprintf(stderr, "  seed %s %s: %s\n", std::string(method).c_str(), std::string(path).c_str(),
                         r ? (std::to_string(r->status) + " " + r->body.substr(0, 200)).c_str() : r.error().message.c_str());
        return Json();
    }
    return r->json();
}
std::string replace_all(std::string s, const std::string& from, const std::string& to) {
    if (from.empty()) return s;
    for (auto i = s.find(from); i != std::string::npos; i = s.find(from, i + to.size())) s.replace(i, from.size(), to);
    return s;
}
std::string missing_like(const std::string& id) {
    std::string m = id;
    for (char& ch : m) ch = (ch >= '0' && ch <= '9') ? '7' : (ch == '-' || ch == '_') ? ch : 'q';
    if (m == id) m += "q";
    return m;
}

struct World {
    sttest::AppSet set;
    app::Principal a, b, admin;
    std::map<std::string, Json> ids;   // argument name -> A's id
    app::Services& svc() { return set.app->services(); }
};

std::unique_ptr<World> make_world(std::string name) {
    auto w = std::make_unique<World>();
    {
        std::lock_guard l(sttest::accounts().mu);
        sttest::accounts().hits.clear();
        sttest::accounts().disabled.clear();
    }
    w->set = sttest::make_app(true, packages(), std::move(name), true);
    w->a = sttest::person("e2e_alice", app::Role::builder);
    w->b = sttest::person("e2e_bob", app::Role::builder);
    w->admin = sttest::person("e2e_admin", app::Role::admin);
    return w;
}

// A's objects, each holding the marker.
void seed(World& w) {
    auto& svc = w.svc();
    const std::string m(kMarker);
    const Json ag = as(svc, w.a, "POST", "/api/agents", Json::object({{"name", "Alice private " + m}, {"instructions", m}}));
    REQUIRE(ag["id"].is_string());
    w.ids["agent"] = ag["id"];
    // a topic on it
    Json topics = Json(Json::Array{Json::object({{"id", "tpalice01"}, {"name", m}, {"triggers", Json(Json::Array{Json(m)})},
                                                 {"instructions", m}, {"enabled", true}, {"kind", "instructions"}})});
    Json full = as(svc, w.a, "GET", "/api/agents/" + ag["id"].str());
    full.set("topics", topics);
    (void)as(svc, w.a, "PUT", "/api/agents/" + ag["id"].str(), full);
    w.ids["topic"] = Json("tpalice01");
#if defined(ASTRALA_HAVE_CHATS)
    (void)as(svc, w.a, "PUT", "/api/chats/alicechat0001",
             Json::object({{"title", m}, {"messages", Json(Json::Array{Json::object({{"role", "user"}, {"content", m}})})}}));
    w.ids["chat"] = Json("alicechat0001");
#endif
#if defined(ASTRALA_HAVE_WORKSPACE)
    const Json mem = as(svc, w.a, "POST", "/api/workspace/memory", Json::object({{"text", "alice likes " + std::string(kPlain)}}));
    if (!mem["id"].is_null()) w.ids["memory"] = mem["id"];
    const Json pr = as(svc, w.a, "POST", "/api/workspace/projects", Json::object({{"name", "p"}, {"instructions", m}}));
    if (!pr["id"].is_null()) w.ids["project"] = pr["id"];
#endif
#if defined(ASTRALA_HAVE_RUNS)
    const Json sc = as(svc, w.a, "POST", "/api/runs/schedules",
                       Json::object({{"name", "s"}, {"prompt", m}, {"schedule", "every day at 09:00"}, {"enabled", false}}));
    if (sc["id"].is_string()) w.ids["schedule_id"] = sc["id"];
#endif
#if defined(ASTRALA_HAVE_ACTIONS)
    const Json tr = as(svc, w.a, "POST", "/api/actions/agents/" + ag["id"].str() + "/triggers",
                       Json::object({{"name", "t"}, {"kind", "schedule"}, {"schedule", "0 9 * * *"}, {"prompt", m}, {"enabled", false}}));
    if (tr["id"].is_string()) w.ids["trigger"] = tr["id"];
    (void)as(svc, w.a, "PUT", "/api/actions/secrets/ALICE_TOKEN", Json::object({{"value", m}}));
#endif
#if defined(ASTRALA_HAVE_STUDIOTEST)
    const Json su = as(svc, w.a, "POST", "/api/studiotest/agents/" + ag["id"].str() + "/suites",
                       Json::object({{"name", m}, {"cases", Json::array()}}));
    if (su["id"].is_string()) w.ids["suite"] = su["id"];
#endif
#if defined(ASTRALA_HAVE_KNOWLEDGE)
    const Json kb = as(svc, w.a, "POST", "/api/kb/new", Json::object({{"name", m}}));
    if (kb["id"].is_string()) {
        w.ids["kb"] = kb["id"];
        Json f2 = as(svc, w.a, "GET", "/api/agents/" + ag["id"].str());
        Json ks = Json::array();
        ks.push_back(kb);
        f2.set("knowledge", ks);
        (void)as(svc, w.a, "PUT", "/api/agents/" + ag["id"].str(), f2);
    }
#endif
}

// Every package in this build really gave A an object (else the sweep would prove nothing for it).
void check_seeded(World& w) {
    std::string have;
    for (const auto& [k, v] : w.ids) have += k + " ";
    std::fprintf(stderr, "  seeded: %s\n", have.c_str());
    for (std::string_view k : {"agent", "topic"
#if defined(ASTRALA_HAVE_CHATS)
                               , "chat"
#endif
#if defined(ASTRALA_HAVE_WORKSPACE)
                               , "memory", "project"
#endif
#if defined(ASTRALA_HAVE_RUNS)
                               , "schedule_id"
#endif
#if defined(ASTRALA_HAVE_ACTIONS)
                               , "trigger"
#endif
#if defined(ASTRALA_HAVE_STUDIOTEST)
                               , "suite"
#endif
#if defined(ASTRALA_HAVE_KNOWLEDGE)
                               , "kb"
#endif
         })
        CHECK(w.ids.contains(std::string(k)));
}

// What A owns, as A sees it (compared before and after B's calls).
std::string snapshot(World& w) {
    auto& svc = w.svc();
    Json s = Json::object();
    s.set("agent", as(svc, w.a, "GET", "/api/agents/" + w.ids["agent"].str()));
    for (const std::string& p : {std::string("/api/chats"), std::string("/api/workspace/memory"), std::string("/api/workspace/projects"),
                                 std::string("/api/runs/schedules"), "/api/actions/agents/" + w.ids["agent"].str()})
        s.set(p, as(svc, w.a, "GET", p));
    return s.dump();
}

Json args_for(World& w, const st::Tool& t, bool theirs) {
    Json args = Json::object();
    for (const auto& [k, sch] : t.props.members()) {
        const bool req = std::ranges::find(t.required, k) != t.required.end();
        if (w.ids.contains(k)) {
            const Json& id = w.ids[k];
            if (theirs) args.set(k, id);
            else if (id.is_string()) args.set(k, missing_like(id.str()));
            else args.set(k, id.int_or(0) + 7777777);
            continue;
        }
        if (!req) continue;
        if (sch["type"] == Json("integer")) args.set(k, sch["minimum"].truthy() ? sch["minimum"] : Json(1));
        else if (sch["type"] == Json("array")) args.set(k, Json::array());
        else if (sch["type"] == Json("object")) args.set(k, Json::object({{"name", "x"}}));
        else if (sch.contains("enum")) args.set(k, sch["enum"][0]);
        else if (k == "url") args.set(k, "https://example.com/");
        else args.set(k, "zzq");
    }
    return args;
}

}   // namespace

TEST(e2e_no_tool_returns_changes_or_reveals_another_accounts_data) {
    auto w = make_world("e2e-iso");
    REQUIRE(w->set.app->ok());
    auto& svc = w->svc();
    seed(*w);
    check_seeded(*w);
    Json on = Json::object();
    for (const auto& a : st::kAreas) on.set(a.key, "write");
    REQUIRE(st::save_prefs(svc.db(), w->b.id, &on, &on, true, 1.0).has_value());
    REQUIRE(st::save_limits(svc.db(), Json::object({{"per_minute", 200}, {"creates_per_day", 500}})).has_value());
    const std::string before = snapshot(*w);
    REQUIRE(before.find(kMarker) != std::string::npos);   // the markers are really there for A
#if defined(ASTRALA_HAVE_WORKSPACE)
    REQUIRE(before.find(kPlain) != std::string::npos);
#endif
    std::size_t n = 0, compared = 0;
    for (const auto& t : st::catalogue()) {
        // tools that create B's own objects run too: they must still show nothing of A
        const Json theirs = args_for(*w, t, true);
        const Json missing = args_for(*w, t, false);
        auto got = call(svc, w->b, t.name, theirs);
        ++n;
        const bool leak = got.second.find(kMarker) != std::string::npos || got.second.find(kPlain) != std::string::npos;
        if (leak) std::fprintf(stderr, "  LEAK %s: %s\n", t.name.c_str(), got.second.substr(0, 300).c_str());
        CHECK(!leak);
        bool uses_id = false;
        for (const auto& [k, v] : theirs.members()) uses_id = uses_id || w->ids.contains(k);
        if (!uses_id) continue;
        auto want = call(svc, w->b, t.name, missing);
        std::string g = got.second, m = want.second;
        for (const auto& [k, v] : theirs.members()) {
            if (!w->ids.contains(k)) continue;
            const std::string id = v.is_string() ? v.str() : st::py_str(v);
            const std::string mid = missing[k].is_string() ? missing[k].str() : st::py_str(missing[k]);
            g = replace_all(g, id, "<id>");
            m = replace_all(m, mid, "<id>");
        }
        ++compared;
        if (g != m) std::fprintf(stderr, "  %s: theirs '%s' vs missing '%s'\n", t.name.c_str(), g.substr(0, 200).c_str(), m.substr(0, 200).c_str());
        CHECK_EQ(g, m);   // list tools filtered by A's id answer like an unknown filter (empty), the rest refuse alike
    }
    CHECK_EQ(n, std::size_t{72});
    CHECK(compared > 30);
    CHECK_EQ(snapshot(*w), before);
    auto rows = svc.db().query("SELECT * FROM selftools_audit WHERE user_id=?", {db::Value(w->b.id)});
    REQUIRE(rows.has_value());
    const std::string audit = db::to_json(*rows).value_or(Json()).dump();
    CHECK(audit.find(kMarker) == std::string::npos);
    CHECK(audit.find(kPlain) == std::string::npos);
}

TEST(e2e_disabled_account_admin_routes_and_limits_across_dispatch) {
    auto w = make_world("e2e-guard");
    REQUIRE(w->set.app->ok());
    auto& svc = w->svc();
    Json on = Json::object();
    for (const auto& a : st::kAreas) on.set(a.key, "write");
    REQUIRE(st::save_prefs(svc.db(), w->a.id, &on, &on, false, 1.0).has_value());
    // works while the account is active
    CHECK(call(svc, w->a, "astrala_agent_list", Json::object()).first);
    // switched off: the next call is refused at dispatch (the principal object the caller holds is stale)
    {
        std::lock_guard l(sttest::accounts().mu);
        sttest::accounts().disabled.insert(w->a.id);
    }
    auto off = call(svc, w->a, "astrala_agent_list", Json::object());
    CHECK(!off.first);
    CHECK_EQ(off.second, "This account is no longer active.");
    {
        std::lock_guard l(sttest::accounts().mu);
        sttest::accounts().disabled.erase(w->a.id);
    }
    // deployment-wide settings: the settings handler refuses a builder, nothing changes
    auto set = call(svc, w->a, "astrala_settings_set", Json::object({{"permission_mode", "plan"}}));
    CHECK(!set.first);
    // an admin-only route (POLICY admin) through the production RouteCaller: refused by dispatch's own guard even
    // without the tool's backstop, and a stale principal claiming admin gets the store's role
    auto rc = svc.find<st::RouteCaller>();
    REQUIRE(rc != nullptr);
    const Json lim = Json::object({{"limits", Json::object({{"per_run", 50}})}});
    auto direct = rc->call(w->a, "PUT", "/api/selftools/admin", lim, Json::object(), {});
    CHECK(!direct.has_value());
    if (!direct) CHECK_EQ(direct.error().status, 403);
    app::Principal claims = w->a;
    claims.role = app::Role::admin;
    auto claimed = rc->call(claims, "PUT", "/api/selftools/admin", lim, Json::object(), {});
    CHECK(!claimed.has_value());
    // the builder's API key with the item 34 opt-in set: still refused on an admin-only route
    app::Principal key = w->a;
    key.via = app::Via::api_key;
    key.key = app::KeyScope{};
    key.key->key_id = "k_e2e_builder";
    auto keyed = rc->call(key, "PUT", "/api/selftools/admin", lim, Json::object(), {.key_app_routes = true});
    CHECK(!keyed.has_value());
    CHECK_EQ(st::limits(svc.db())["per_run"].int_or(0), std::int64_t{10});
    // the tool's own backstop on the same kind of route (role row checked before any dispatch)
    st::Caller bc{.svc = &svc, .p = w->a, .via = "try", .confirmed = true};
    auto back = st::call_route(bc, "PUT", "/api/selftools/admin", lim);
    CHECK(!back.has_value());
    if (!back) CHECK_EQ(back.error().message, "Your role may not do this.");
#if defined(ASTRALA_HAVE_WORKSPACE)
    // the three limits across dispatch (fresh per-minute buckets)
    {
        std::lock_guard l(sttest::accounts().mu);
        sttest::accounts().hits.clear();
    }
    REQUIRE(st::save_limits(svc.db(), Json::object({{"per_run", 2}, {"per_minute", 3}, {"creates_per_day", 1}})).has_value());
    sttest::FakeRun run;
    run.p = w->a;
    run.mode_ = "auto";
    st::Caller tc{.svc = &svc, .p = w->a, .via = "tool", .ctx = &run};
    CHECK(st::execute(tc, "astrala_memory_add", Json::object({{"text", "one"}})).first);
    CHECK(st::execute(tc, "astrala_memory_add", Json::object({{"text", "two"}})).first);
    CHECK_EQ(st::execute(tc, "astrala_memory_add", Json::object({{"text", "three"}})).second,
             "At most 2 changes per run. Ask the person to continue in a new message.");
    st::state_of(svc)->end_run(&run);
    auto first = call(svc, w->a, "astrala_agent_create", Json::object({{"name", "first"}}));
    if (!first.first) std::fprintf(stderr, "  first create: %s\n", first.second.c_str());
    CHECK(first.first);
    CHECK_EQ(call(svc, w->a, "astrala_agent_create", Json::object({{"name", "second"}})).second,
             "At most 3 changes per minute. Wait a moment.");
    {
        std::lock_guard l(sttest::accounts().mu);
        sttest::accounts().hits.clear();
    }
    CHECK_EQ(call(svc, w->a, "astrala_agent_create", Json::object({{"name", "second"}})).second,
             "At most 1 agents / knowledge bases created by tools per day.");
    auto mems = as(svc, w->a, "GET", "/api/workspace/memory");
    CHECK_EQ(mems["memories"].size(), std::size_t{2});
#endif
}

// Core item 33: when a critical feature failed, Services::dispatch refuses everything with a 503. Every one of the
// 72 tools then answers with a clean error (never "ok" after a change) and no table but the selftools audit changes.
TEST(e2e_a_failed_critical_feature_leaves_every_tool_refused_and_nothing_changed) {
    {
        std::lock_guard l(sttest::accounts().mu);
        sttest::accounts().hits.clear();
        sttest::accounts().disabled.clear();
    }
    app::Feature crit{.name = "wp24_guard", .order = 101, .policy = {}, .schema = {},
                      .install = [](app::Routes&, app::Services&) -> Status { return astrala::fail("internal", "guard tables missing"); },
                      .startup = {}, .shutdown = {}, .maintenance = {}};
    crit.critical = true;
    std::vector<const app::Feature*> feats = packages();
    feats.push_back(&crit);
    auto set = sttest::make_app(true, feats, "e2e-crit", true);
    REQUIRE(set.app->ok());
    auto& svc = set.app->services();
    const app::Principal admin = sttest::person("crit_admin", app::Role::admin);
    Json on = Json::object();
    for (const auto& a : st::kAreas) on.set(a.key, "write");
    REQUIRE(st::save_prefs(svc.db(), admin.id, &on, &on, true, 1.0).has_value());
    REQUIRE(st::save_limits(svc.db(), Json::object({{"per_minute", 200}, {"creates_per_day", 500}})).has_value());
    const std::string msg = "Astrala could not start a required part: wp24_guard. See the log.";
    auto d = svc.dispatch(admin, "GET", "/api/agents");
    REQUIRE(!d.has_value());
    CHECK_EQ(d.error().status, 503);
    auto tables = [&] {
        Json s = Json::object();
        auto names = svc.db().query("SELECT name FROM sqlite_master WHERE type='table' AND name NOT IN ('selftools_audit','sqlite_sequence') ORDER BY name", {});
        REQUIRE(names.has_value());
        for (const auto& row : db::to_json(*names).value_or(Json::array()).items()) {
            const std::string t = row["name"].str();
            auto rows = svc.db().query("SELECT * FROM \"" + t + "\"", {});
            const Json got = rows ? db::to_json(*rows).value_or(Json()) : Json("unreadable");
            if (got != Json::array()) s.set(t, got);   // an empty table a read created lazily is not a change
        }
        return s.dump();
    };
    const std::string before = tables();
    std::size_t n = 0, with_msg = 0, ok = 0;
    for (const auto& t : st::catalogue()) {
        ++n;
        Json args = Json::object();
        for (const auto& [k, sch] : t.props.members()) {
            if (std::ranges::find(t.required, k) == t.required.end()) continue;
            if (sch["type"] == Json("integer")) args.set(k, sch["minimum"].truthy() ? sch["minimum"] : Json(1));
            else if (sch["type"] == Json("array")) args.set(k, Json::array());
            else if (sch["type"] == Json("object")) args.set(k, Json::object({{"name", "x"}}));
            else if (sch.contains("enum")) args.set(k, sch["enum"][0]);
            else if (k == "url") args.set(k, "https://example.com/");
            else args.set(k, "zzq");
        }
        auto r = call(svc, admin, t.name, args);
        if (r.first) {
            ++ok;
            std::fprintf(stderr, "  item 33: %s answered ok (no route behind it)\n", t.name.c_str());
            if (t.mutating) std::fprintf(stderr, "  %s answered ok while refusing: %s\n", t.name.c_str(), r.second.substr(0, 160).c_str());
            CHECK(!t.mutating);   // only a read that needs no route may still answer
        } else {
            CHECK(!r.second.empty());
            if (r.second.find(msg) != std::string::npos) ++with_msg;
        }
    }
    CHECK_EQ(n, std::size_t{72});
    std::fprintf(stderr, "  item 33: %zu tools answered the 503 message, %zu answered ok (reads with no route)\n", with_msg, ok);
    CHECK(with_msg > 40);
    CHECK_EQ(tables(), before);
}
