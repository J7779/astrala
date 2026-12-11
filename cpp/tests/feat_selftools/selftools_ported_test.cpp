// Port of tests/unit/test_selftools.py (builder port-u2b, see cpp/tests/PORTED_UNIT_UI.md (ledger of port-u2b)).
// Python ran the whole app in local mode as the local owner; here: local mode, the local owner, the selftools feature
// with the REAL route handlers of the packages in this build (agent, chats, runs, actions, workspace, studiotest,
// knowledge) through Services::dispatch, as e2e_test.cpp. The generation ("create") tests: Python finished the jobs
// with fake engines behind the real generator routes; here the generator routes are a scripted FakeRouteCaller (the
// tool side: request shape, job view, polling, cancel, list, refusal texts passed through, audit, approval). The
// generators' own caps, quotas and ownership are tested on their routes (named in port-u2b.md).
// Removed features (NOPY.md): speech / TTS (astrala_speech_generate) and 3-D (astrala_model3d_generate) are left out.
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <set>

#include "astrala/app/tool.hpp"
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
namespace stdfs = std::filesystem;
using sttest::FakeRouteCaller;
using sttest::FakeRun;

namespace {

std::vector<const app::Feature*> packages() {
    std::vector<const app::Feature*> v{&astrala_feature_agent()};
    [[maybe_unused]] auto add = [&](app::FeatureSet set) {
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
    return v;
}

void reset_limiter() {
    std::lock_guard l(sttest::accounts().mu);
    sttest::accounts().hits.clear();
}

// The real app (local mode, real routes).
struct World {
    sttest::AppSet set;
    app::Services& svc() { return set.app->services(); }
};
std::unique_ptr<World> real_world(std::string name) {
    reset_limiter();
    auto w = std::make_unique<World>();
    w->set = sttest::make_app(false, packages(), std::move(name), true);
    if (!w->set.app->ok()) std::fprintf(stderr, "  TestApp: %s\n", w->set.app->error().c_str());
    return w;
}
// Scripted routes (FakeRouteCaller); every tool's feature counts as loaded.
struct Fake {
    sttest::AppSet set;
    FakeRouteCaller* routes = nullptr;
    app::Services& svc() { return set.app->services(); }
};
std::unique_ptr<Fake> fake_world(std::string name) {
    reset_limiter();
    auto f = std::make_unique<Fake>();
    f->set = sttest::make_app(false, {}, std::move(name), false);
    f->routes = dynamic_cast<FakeRouteCaller*>(f->set.caller.get());
    if (f->set.app->ok())
        if (auto s = st::state_of(f->svc())) s->feature_loaded = [](std::string_view) { return true; };
    return f;
}

const app::Principal& owner() { return app::local_owner(); }

std::pair<bool, std::string> run(app::Services& svc, std::string_view name, const Json& args, std::string_view via = "try",
                                 app::RunContext* ctx = nullptr, bool confirmed = true) {
    st::Caller c{.svc = &svc, .p = owner(), .via = std::string(via), .ctx = ctx, .confirmed = confirmed};
    return st::execute(c, name, args);
}
// Python j(): the result must be ok; the data note line is dropped.
Json parse_out(std::string text) {
    if (text.starts_with(st::kDataNote)) text = text.substr(text.find('\n') + 1);
    auto parsed = Json::parse(text);
    return parsed ? *parsed : Json();
}
Json j(const std::pair<bool, std::string>& res) {
    if (!res.first) std::fprintf(stderr, "  tool refused: %s\n", res.second.c_str());
    CHECK(res.first);
    std::string text = res.second;
    if (text.starts_with(st::kDataNote)) text = text.substr(text.find('\n') + 1);
    auto parsed = Json::parse(text);
    if (!parsed) std::fprintf(stderr, "  not JSON: %s\n", text.substr(0, 200).c_str());
    return parsed ? *parsed : Json();
}
Json J(std::string_view s) { return Json::parse(s).value_or(Json()); }
Json route(app::Services& svc, std::string_view method, std::string_view path, const Json& body = Json(), int* status = nullptr) {
    auto r = svc.dispatch(owner(), method, path, Json::object(), body);
    if (status) *status = r ? r->status : 0;
    if (!r || r->status >= 300) return Json();
    return r->json();
}
Json studio_get(app::Services& svc, std::string_view id) { return route(svc, "GET", "/api/agents/" + std::string(id)); }
bool has_agent_named(app::Services& svc, std::string_view name) {
    for (const auto& a : route(svc, "GET", "/api/agents")["agents"].items())
        if (a["name"].str() == name) return true;
    return false;
}
Json audit_rows(app::Services& svc, std::string_view where = {}) {
    auto rows = svc.db().query("SELECT * FROM selftools_audit " + std::string(where) + " ORDER BY id", {});
    return rows ? db::to_json(*rows).value_or(Json::array()) : Json::array();
}
void mark(app::Services& svc, FakeRun& r, std::string_view tool) {
    st::state_of(svc)->with_run(&r, [&](st::RunState& s) { s.pending.emplace_back(std::string(tool), std::string()); });
}
bool contains(std::string_view hay, std::string_view needle) { return hay.find(needle) != std::string_view::npos; }

}   // namespace

// ----------------------------------------------------------------- catalogue

TEST(selftools_ported_catalogue_is_well_formed) {
    const auto& cat = st::catalogue();
    CHECK(cat.size() >= 50u);
    std::set<std::string> areas;
    for (const auto& a : st::kAreas) areas.insert(std::string(a.key));
    for (const auto& t : cat) {
        CHECK(t.name.starts_with("astrala_"));
        CHECK(areas.contains(t.area));
        CHECK(!t.description.empty() && !t.title.empty());
        const Json sch = t.input_schema();
        CHECK(sch["additionalProperties"] == Json(false));
        for (const auto& r : t.required) CHECK(sch["properties"].contains(r));
        for (const auto& [k, v] : sch["properties"].members()) {
            if (v["type"] == Json("string") && !v["maxLength"].truthy()) std::fprintf(stderr, "  %s.%s has no maxLength\n", t.name.c_str(), k.c_str());
            if (v["type"] == Json("string")) CHECK(v["maxLength"].truthy());
        }
        if (sch["properties"].contains("limit")) CHECK(sch["properties"]["limit"]["maximum"].int_or(999) <= 50);
        if (t.always_ask) CHECK(t.mutating);
    }
    for (std::string_view must : {"agent_create", "agent_update", "agent_delete", "kb_create", "test_message", "publish", "chat_delete",
                                  "schedule_create", "model_load", "settings_set", "help"})
        CHECK(st::find_tool("astrala_" + std::string(must)) != nullptr);
}

// Python: GET /api/tools. The registry entries that route serialises (isolation_test.cpp checks every tool).
TEST(selftools_ported_registered_as_agent_tools_marked_like_the_ui_expects) {
    auto w = real_world("st-registered");
    REQUIRE(w->set.app->ok());
    const app::ToolDef* create = w->svc().tools().find("astrala_agent_create");
    const app::ToolDef* list = w->svc().tools().find("astrala_agent_list");
    REQUIRE(create != nullptr && list != nullptr);
    CHECK(create->needs_approval);
    CHECK(!create->read_only);
    CHECK(list->read_only);
    CHECK(create->label.starts_with("Astrala management"));
}

TEST(selftools_ported_validation) {
    auto f = fake_world("st-validation");
    REQUIRE(f->set.app->ok());
    auto& svc = f->svc();
    auto r = run(svc, "astrala_agent_create", J(R"({"name":"x","bogus":1})"));
    CHECK(!r.first && contains(r.second, "Unknown argument"));
    r = run(svc, "astrala_agent_create", Json::object({{"name", std::string(61, 'x')}}));
    CHECK(!r.first && contains(r.second, "too long"));
    r = run(svc, "astrala_agent_create", J(R"({"name":"x","permission_mode":"auto"})"));
    CHECK(!r.first && contains(r.second, "one of"));
    r = run(svc, "astrala_agent_list", J(R"({"limit":500})"));
    CHECK(!r.first && contains(r.second, "between"));
    r = run(svc, "astrala_agent_get", Json::object());
    CHECK(!r.first && contains(r.second, "required"));
    CHECK(!run(svc, "astrala_nope", Json::object()).first);
    CHECK(f->routes->calls.empty());
}

// ----------------------------------------------------------------- agents

TEST(selftools_ported_agents_create_update_topics_duplicate_delete) {
    auto w = real_world("st-agents");
    REQUIRE(w->set.app->ok());
    auto& svc = w->svc();
    const Json made = j(run(svc, "astrala_agent_create", J(R"({"name":"UBot","instructions":"Hello {{name}}","tools":["web_search"],
                                                               "starters":["hi"],"settings":{"temperature":0.3}})")));
    const std::string aid = made["created"].str();
    REQUIRE(!aid.empty());
    CHECK_EQ(made["permission_mode"].str(), std::string("ask"));
    Json a = studio_get(svc, aid);
    CHECK_EQ(a["instructions"].str(), std::string("Hello {{name}}"));   // stored as data, not rendered
    CHECK(a["tools"] == J(R"(["web_search"])"));
    // management tools and Auto mode cannot be granted by a tool
    auto r = run(svc, "astrala_agent_update", Json::object({{"agent", aid}, {"changes", J(R"({"tools":["web_search","astrala_agent_list"]})")}}));
    CHECK(!r.first && contains(r.second, "person in the agent editor"));
    r = run(svc, "astrala_agent_update", Json::object({{"agent", aid}, {"changes", J(R"({"tools":["no_such_tool"]})")}}));
    CHECK(!r.first && contains(r.second, "Unknown tool"));
    r = run(svc, "astrala_agent_update", Json::object({{"agent", aid}, {"changes", J(R"({"model":"nope::model"})")}}));
    CHECK(!r.first && contains(r.second, "Unknown model"));
    const Json upd = j(run(svc, "astrala_agent_update", J(R"({"agent":"UBot","changes":{"description":"Helps","permission_mode":"plan"}})")));
    CHECK(upd["changed"] == J(R"(["description","permission_mode"])"));
    a = studio_get(svc, aid);
    CHECK_EQ(a["description"].str(), std::string("Helps"));
    CHECK(a["starters"] == J(R"(["hi"])"));
    CHECK(a["settings"]["temperature"].double_or(0) == 0.3);   // the rest kept
    const Json got = j(run(svc, "astrala_agent_get", Json::object({{"agent", aid}})));
    CHECK_EQ(got["name"].str(), std::string("UBot"));
    CHECK_EQ(got["permission_mode"].str(), std::string("plan"));
    // topics
    const Json t = j(run(svc, "astrala_topic_add", Json::object({{"agent", aid}, {"name", "Refunds"}, {"triggers", J(R"(["refund"])")},
                                                                 {"instructions", "Be kind"}})));
    CHECK_EQ(j(run(svc, "astrala_topic_list", Json::object({{"agent", aid}})))["topics"][std::size_t{0}]["kind"].str(), std::string("instructions"));
    (void)j(run(svc, "astrala_topic_update", Json::object({{"agent", aid}, {"topic", t["topic"]}, {"enabled", false}})));
    CHECK(studio_get(svc, aid)["topics"][std::size_t{0}]["enabled"] == Json(false));
    (void)j(run(svc, "astrala_topic_remove", Json::object({{"agent", aid}, {"topic", t["topic"]}})));
    CHECK(studio_get(svc, aid)["topics"] == Json::array());
    // an agent whose owner switched management tools on: the copy does not inherit them, nor Auto
    Json full = studio_get(svc, aid);
    full.set("tools", J(R"(["web_search","astrala_agent_list"])"));
    full.set("permission_mode", "auto");
    int status = 0;
    (void)route(svc, "PUT", "/api/agents/" + aid, full, &status);
    CHECK_EQ(status, 200);
    const Json copy = j(run(svc, "astrala_agent_duplicate", Json::object({{"agent", aid}})));
    const Json c = studio_get(svc, copy["created"].str());
    bool has_mgmt = false;
    for (const auto& x : c["tools"].items()) has_mgmt = has_mgmt || x.str() == "astrala_agent_list";
    CHECK(!has_mgmt);
    CHECK_EQ(c["permission_mode"].str(), std::string("ask"));
    // keeping an already granted management tool is fine; export has no secrets
    CHECK(run(svc, "astrala_agent_update", Json::object({{"agent", aid}, {"changes", J(R"({"tools":["astrala_agent_list"]})")}})).first);
    CHECK(contains(run(svc, "astrala_agent_export", Json::object({{"agent", aid}})).second, "\"agent\""));
    (void)j(run(svc, "astrala_agent_delete", Json::object({{"agent", copy["created"]}})));
    (void)j(run(svc, "astrala_agent_delete", Json::object({{"agent", aid}})));
    (void)route(svc, "GET", "/api/agents/" + aid, Json(), &status);
    CHECK_EQ(status, 404);
    CHECK(!run(svc, "astrala_agent_get", Json::object({{"agent", aid}})).first);
}

#if defined(ASTRALA_HAVE_KNOWLEDGE)
TEST(selftools_ported_knowledge_tools) {
    auto w = real_world("st-knowledge");
    REQUIRE(w->set.app->ok());
    auto& svc = w->svc();
    const std::string aid = j(run(svc, "astrala_agent_create", J(R"({"name":"KBot"})")))["created"].str();
    const Json kb = j(run(svc, "astrala_kb_create", Json::object({{"agent", aid}, {"name", "Docs"}})))["kb"];
    const Json src = j(run(svc, "astrala_kb_add_text", Json::object({{"agent", aid}, {"kb", kb}, {"text", "The office opens at nine."}, {"title", "Hours"}})));
    const Json listed = j(run(svc, "astrala_kb_list", Json::object({{"agent", aid}})))["knowledge"][std::size_t{0}];
    CHECK(listed["id"] == kb);
    CHECK_EQ(listed["sources"][std::size_t{0}]["title"].str(), std::string("Hours"));
    // URLs: only public addresses (guarded for tools in local mode too)
    for (std::string_view bad : {"http://127.0.0.1:8080/api/settings", "http://169.254.169.254/latest", "file:///etc/passwd"}) {
        auto r = run(svc, "astrala_kb_add_url", Json::object({{"agent", aid}, {"kb", kb}, {"url", std::string(bad)}}));
        if (r.first) std::fprintf(stderr, "  accepted %s\n", std::string(bad).c_str());
        CHECK(!r.first);
    }
    // files: only through an agent run's working folder, never outside it
    const stdfs::path tmp = stdfs::path(w->set.app->folder()) / "kbfiles-cwd";
    stdfs::create_directories(tmp);
    std::ofstream(tmp / "notes.txt") << "hello";
    auto r = run(svc, "astrala_kb_add_file", Json::object({{"agent", aid}, {"kb", kb}, {"path", "notes.txt"}}));
    CHECK(!r.first && contains(r.second, "working folder"));   // "try" has no folder
    FakeRun ctx;
    ctx.p = owner();
    ctx.mode_ = "auto";
    ctx.cwd_ = tmp.string();
    ctx.aid = aid;
    ctx.agent_ = studio_get(svc, aid);
    ctx.agent_.set("tools", J(R"(["astrala_kb_add_file"])"));
    ctx.agent_.set("owner_id", "owner");
    r = run(svc, "astrala_kb_add_file", Json::object({{"agent", aid}, {"kb", kb}, {"path", "../" + tmp.filename().string() + "/../x"}}), "tool", &ctx);
    CHECK(!r.first && (contains(r.second, "outside") || contains(r.second, "No such")));
    r = run(svc, "astrala_kb_add_file", Json::object({{"agent", aid}, {"kb", kb}, {"path", "notes.txt"}}), "tool", &ctx);
    if (!r.first) std::fprintf(stderr, "  kb_add_file: %s\n", r.second.c_str());
    CHECK(r.first);
    st::state_of(svc)->end_run(&ctx);
    (void)j(run(svc, "astrala_kb_remove_source", Json::object({{"agent", aid}, {"kb", kb}, {"source", src["source"]}})));
    CHECK(run(svc, "astrala_kb_reindex", Json::object({{"agent", aid}, {"kb", kb}})).first);
    CHECK(run(svc, "astrala_kb_search", Json::object({{"agent", aid}, {"kb", kb}, {"query", "office"}})).first);
    (void)j(run(svc, "astrala_kb_delete", Json::object({{"agent", aid}, {"kb", kb}})));
    CHECK(studio_get(svc, aid)["knowledge"] == Json::array());
    (void)run(svc, "astrala_agent_delete", Json::object({{"agent", aid}}));
}
#endif

TEST(selftools_ported_other_areas_happy_paths) {
    auto w = real_world("st-other");
    REQUIRE(w->set.app->ok());
    auto& svc = w->svc();
    // astrala_model_list reads /api/models (the providers feature). It is not installed here: it would probe the
    // local Ollama and LM Studio ports (processes this test did not start). Its answer is then "not available".
    auto ml = run(svc, "astrala_model_list", Json::object());
    if (svc.feature_loaded("providers")) CHECK(ml.first);
    else CHECK(!ml.first && contains(ml.second, "not available"));
    for (std::string_view n : {"astrala_model_status", "astrala_chat_list", "astrala_memory_list", "astrala_prompt_list",
                               "astrala_project_list", "astrala_settings_get", "astrala_usage", "astrala_status", "astrala_tools_list",
                               "astrala_help", "astrala_schedule_list", "astrala_subagent_list"}) {
        auto r = run(svc, n, Json::object());
        if (!r.first) std::fprintf(stderr, "  %s: %s\n", std::string(n).c_str(), r.second.c_str());
        CHECK(r.first);
    }
    CHECK(j(run(svc, "astrala_settings_set", J(R"({"theme":"dark"})"))) == J(R"({"theme":"dark"})"));
    CHECK(!run(svc, "astrala_settings_set", J(R"({"cwd":"/"})")).first);   // not on the allow-list
    CHECK(!run(svc, "astrala_settings_set", J(R"({"permission_mode":"auto"})")).first);
    const Json m = j(run(svc, "astrala_memory_add", J(R"({"text":"Likes green tea"})")))["memory"];
    (void)j(run(svc, "astrala_memory_update", Json::object({{"memory", m}, {"text", "Likes black tea"}})));
    CHECK(contains(run(svc, "astrala_memory_list", J(R"({"query":"tea"})")).second, "black tea"));
    (void)j(run(svc, "astrala_memory_delete", Json::object({{"memory", m}})));
    const Json pid = j(run(svc, "astrala_project_create", J(R"({"name":"Proj"})")))["project"];
    (void)j(run(svc, "astrala_project_update", Json::object({{"project", pid}, {"description", "D"}})));
    (void)j(run(svc, "astrala_prompt_add", J(R"({"title":"Greeting","text":"Say hi"})")));
    const Json s = j(run(svc, "astrala_schedule_create", J(R"({"name":"Daily","prompt":"hi","schedule":"every day at 09:00"})")));
    auto row = svc.db().one("SELECT mode, preapproved, cwd FROM runs_schedules WHERE id=?", {db::Value(s["created"].str())});
    REQUIRE(row && *row);
    CHECK_EQ(std::string((*row)->text_or("mode", "")), std::string("ask"));
    CHECK(J((*row)->text_or("preapproved", "")) == Json::array());
    CHECK(!(*row)->truthy("cwd"));
    (void)j(run(svc, "astrala_schedule_update", Json::object({{"schedule_id", s["created"]}, {"enabled", false}})));
    (void)j(run(svc, "astrala_schedule_delete", Json::object({{"schedule_id", s["created"]}})));
    const std::string aid = j(run(svc, "astrala_agent_create", J(R"({"name":"VBot"})")))["created"].str();
    // astrala_publish_status reads the publish package's routes, not linked into this test executable either
    auto ps = run(svc, "astrala_publish_status", Json::object({{"agent", aid}}));
    if (svc.feature_loaded("publish")) CHECK(j(ps)["published"] == Json(false));
    else CHECK(!ps.first && contains(ps.second, "not available"));
    CHECK(run(svc, "astrala_env_list", Json::object({{"agent", aid}})).first);
    const Json sid = j(run(svc, "astrala_test_suite_create", Json::object({{"agent", aid}, {"name", "S"}})))["suite"];
    CHECK_EQ(j(run(svc, "astrala_test_case_add", Json::object({{"suite", sid}, {"message", "hi"}, {"expect_contains", "hello"}})))["cases"].int_or(0), 1);
    CHECK_EQ(j(run(svc, "astrala_test_suite_list", Json::object({{"agent", aid}})))["suites"][std::size_t{0}]["cases"].int_or(0), 1);
    CHECK(j(run(svc, "astrala_trigger_list", Json::object({{"agent", aid}})))["triggers"] == Json::array());
    // astrala_flow_get needs the flows package, which this test executable does not link: refused as "not available"
    auto fl = run(svc, "astrala_flow_get", Json::object({{"agent", aid}}));
    if (svc.feature_loaded("flows")) CHECK(j(fl)["flows"] == Json::array());
    else CHECK(!fl.first && contains(fl.second, "not available"));
    (void)run(svc, "astrala_agent_delete", Json::object({{"agent", aid}}));
}

#if defined(ASTRALA_HAVE_CHATS)
TEST(selftools_ported_chat_tools_rename_read_delete) {
    auto w = real_world("st-chats");
    REQUIRE(w->set.app->ok());
    auto& svc = w->svc();
    int status = 0;
    (void)route(svc, "PUT", "/api/chats/chatsel0001",
                J(R"({"title":"Old","messages":[{"role":"user","content":"hello there"},{"role":"assistant","content":"hi"}]})"), &status);
    REQUIRE(status == 200);
    (void)j(run(svc, "astrala_chat_rename", J(R"({"chat":"chatsel0001","title":"New title"})")));
    const Json got = j(run(svc, "astrala_chat_read", J(R"({"chat":"chatsel0001"})")));
    CHECK_EQ(got["title"].str(), std::string("New title"));
    CHECK_EQ(got["items"][std::size_t{0}]["content"].str(), std::string("hello there"));
    bool listed = false;
    for (const auto& c : j(run(svc, "astrala_chat_list", J(R"({"query":"hello"})")))["items"].items()) listed = listed || c["id"].str() == "chatsel0001";
    CHECK(listed);
    (void)j(run(svc, "astrala_chat_delete", J(R"({"chat":"chatsel0001"})")));
    CHECK(!run(svc, "astrala_chat_read", J(R"({"chat":"chatsel0001"})")).first);
}
#endif

// ----------------------------------------------------------------- approvals and limits

namespace {
// _approve_flow: a run of an agent that lists the tool (owner "owner"); the pre_tool mark; the tool asks on its card.
struct Flow {
    bool ok = false;
    std::string text;
    std::vector<Json> sent, asked;
};
Flow approve_flow(app::Services& svc, std::string_view name, const Json& args, std::string_view mode, std::string_view decision) {
    FakeRun r;
    r.p = owner();
    r.mode_ = std::string(mode);
    r.aid = "selftoolsagent";
    r.agent_ = Json::object({{"id", "selftoolsagent"}, {"tools", Json(Json::Array{Json(std::string(name))})}, {"owner_id", "owner"}});
    r.answer = decision.empty() ? std::string("deny") : std::string(decision);
    mark(svc, r, name);
    auto [ok, text] = run(svc, name, args, "tool", &r);
    st::state_of(svc)->end_run(&r);
    return {ok, text, r.sent, r.asked};
}
}   // namespace

TEST(selftools_ported_ask_mode_asks_with_a_description_and_deny_does_nothing) {
    auto w = real_world("st-ask");
    REQUIRE(w->set.app->ok());
    auto& svc = w->svc();
    auto f = approve_flow(svc, "astrala_agent_create", J(R"({"name":"Asked"})"), "ask", "deny");
    REQUIRE(f.asked.size() == 1u);
    CHECK(f.asked[0]["id"].truthy());   // Python: the running call's id ("call_sel_1"); here the agent loop's or a fresh one
    CHECK(contains(f.asked[0]["summary"].str(), "create agent 'Asked'"));
    bool notice = false;
    for (const auto& e : f.sent) notice = notice || (e["type"] == Json("notice") && contains(e["message"].str(), "Approval needed"));
    CHECK(notice);
    CHECK(!f.ok && contains(f.text, "declined"));
    CHECK(!has_agent_named(svc, "Asked"));
    f = approve_flow(svc, "astrala_agent_create", J(R"({"name":"Asked"})"), "ask", "allow");
    CHECK(f.ok);
    CHECK(has_agent_named(svc, "Asked"));
    const Json rows = audit_rows(svc, "WHERE tool='astrala_agent_create'");
    REQUIRE(rows.size() == 2u);
    CHECK_EQ(rows[std::size_t{0}]["outcome"].str(), std::string("denied"));
    CHECK_EQ(rows[std::size_t{1}]["outcome"].str(), std::string("ok"));
    CHECK_EQ(rows[std::size_t{0}]["via"].str(), std::string("tool"));
    for (const auto& r : rows.items()) CHECK(!contains(r["summary"].str(), "Asked"));   // argument content never in the audit
}

TEST(selftools_ported_auto_mode_runs_plain_changes_but_always_ask_still_asks) {
    auto w = real_world("st-auto");
    REQUIRE(w->set.app->ok());
    auto& svc = w->svc();
    auto f = approve_flow(svc, "astrala_memory_add", J(R"({"text":"auto memo"})"), "auto", "");
    if (!f.ok) std::fprintf(stderr, "  memory_add in auto: %s\n", f.text.c_str());
    CHECK(f.ok);
    CHECK(f.asked.empty());
    int status = 0;
    const Json doomed = route(svc, "POST", "/api/agents", J(R"({"name":"Doomed"})"), &status);
    REQUIRE(doomed["id"].is_string());
    f = approve_flow(svc, "astrala_agent_delete", Json::object({{"agent", doomed["id"]}}), "auto", "allow");
    CHECK(f.ok);
    REQUIRE(f.asked.size() == 1u);
    CHECK(f.asked[0]["every_time"] == Json(true));   // asked in Auto mode, no "always"
    f = approve_flow(svc, "astrala_memory_add", J(R"({"text":"plan"})"), "plan", "");
    CHECK(!f.ok && contains(f.text, "Plan mode"));
}

TEST(selftools_ported_limits) {
    auto w = real_world("st-limits");
    REQUIRE(w->set.app->ok());
    auto& svc = w->svc();
    REQUIRE(st::save_limits(svc.db(), J(R"({"per_run":2,"per_minute":200,"creates_per_day":1})")).has_value());
    FakeRun ctx;
    ctx.p = owner();
    ctx.mode_ = "auto";
    ctx.aid = "x";
    ctx.agent_ = J(R"({"id":"x","tools":["astrala_memory_add"],"owner_id":"owner"})");
    std::vector<std::pair<bool, std::string>> outs;
    for (int i = 0; i < 3; ++i) outs.push_back(run(svc, "astrala_memory_add", Json::object({{"text", std::format("m{}", i)}}), "tool", &ctx));
    CHECK(outs[0].first && outs[1].first && !outs[2].first);
    CHECK(contains(outs[2].second, "per run"));
    st::state_of(svc)->end_run(&ctx);
    auto a1 = run(svc, "astrala_agent_create", J(R"({"name":"Lim1"})"));
    auto a2 = run(svc, "astrala_agent_create", J(R"({"name":"Lim2"})"));
    CHECK(a1.first && !a2.first);
    CHECK(contains(a2.second, "per day"));
    REQUIRE(st::save_limits(svc.db(), J(R"({"per_minute":1})")).has_value());
    reset_limiter();   // Python: svc.auth.limiter.reset("selftools:owner") in the fixture
    (void)run(svc, "astrala_memory_add", J(R"({"text":"pm1"})"));
    auto pm2 = run(svc, "astrala_memory_add", J(R"({"text":"pm2"})"));
    CHECK(!pm2.first && contains(pm2.second, "per minute"));
}

// ----------------------------------------------------------------- settings routes

TEST(selftools_ported_settings_routes) {
    auto w = real_world("st-settings");
    REQUIRE(w->set.app->ok());
    const auto port = w->set.app->port();
    auto http = [&](std::string_view method, std::string_view path, const Json& body = Json()) {
        return testing::http_request(port, method, path, body.is_null() ? std::string() : body.dump(), "Content-Type: application/json\r\n");
    };
    const Json state = http("GET", "/api/selftools/state").json();
    CHECK_EQ(state["prefs"]["mcp"]["agents"].str(), std::string("read"));
    CHECK_EQ(state["prefs"]["app"]["agents"].str(), std::string("off"));
    CHECK_EQ(state["tools"].size(), st::catalogue().size());
    auto r = http("PUT", "/api/selftools/prefs", J(R"({"app":{"agents":"write"},"mcp":{"chats":"read"}})"));
    CHECK_EQ(r.status, 200);
    CHECK_EQ(r.json()["app"]["agents"].str(), std::string("write"));
    CHECK_EQ(http("PUT", "/api/selftools/prefs", J(R"({"app":{"agents":"admin"}})")).status, 400);
    CHECK_EQ(http("PUT", "/api/selftools/prefs", J(R"({"app":{"nope":"read"}})")).status, 400);
    r = http("POST", "/api/selftools/try", J(R"({"tool":"astrala_memory_add","args":{"text":"x"}})"));
    CHECK(r.json()["ok"] == Json(false));
    CHECK(contains(r.json()["result"].str(), "Confirm"));
    r = http("POST", "/api/selftools/try", J(R"({"tool":"astrala_memory_add","args":{"text":"x"},"confirm":true})"));
    if (!r.json()["ok"].truthy()) std::fprintf(stderr, "  try: %s\n", r.body.c_str());
    CHECK(r.json()["ok"] == Json(true));
    const Json rows = http("GET", "/api/selftools/audit?tool=astrala_memory_add").json()["rows"];
    REQUIRE(rows.size() == 2u);
    CHECK_EQ(rows[std::size_t{0}]["outcome"].str(), std::string("ok"));
    CHECK_EQ(rows[std::size_t{1}]["outcome"].str(), std::string("refused"));
    CHECK_EQ(rows[std::size_t{0}]["via"].str(), std::string("try"));
    CHECK_EQ(http("PUT", "/api/selftools/admin", J(R"({"limits":{"per_run":0}})")).status, 400);
    CHECK_EQ(http("PUT", "/api/selftools/admin", J(R"({"limits":{"per_run":5}})")).json()["limits"]["per_run"].int_or(0), 5);
    CHECK_EQ(http("PUT", "/api/selftools/admin", J(R"({"roles":{"user":{"chats":"write"}}})")).json()["roles"]["user"]["chats"].str(),
             std::string("write"));
    (void)http("PUT", "/api/selftools/admin", J(R"({"roles":{"user":{"chats":"read"}}})"));
}

// =============================================================================== the "create" area

namespace {
const std::vector<std::string> kCreate = {"astrala_image_generate", "astrala_music_generate", "astrala_video_generate",
                                          "astrala_create_job_status", "astrala_create_job_cancel", "astrala_create_list", "astrala_create_models"};
FakeRouteCaller::Reply ok(Json v) { return {true, std::move(v), {}}; }
FakeRouteCaller::Reply refuse(int status, std::string detail) { return {false, Json(), st::RouteFailure{status, Json(std::move(detail)), false}}; }
std::size_t posts_to(FakeRouteCaller& r, std::string_view path) {
    std::lock_guard l(r.mu);
    std::size_t n = 0;
    for (const auto& c : r.calls) n += (c.method == "POST" && c.path == path) ? 1u : 0u;
    return n;
}
}   // namespace

TEST(selftools_ported_create_area_in_catalogue_and_marked_like_other_changes) {
    bool area = false;
    for (const auto& a : st::kAreas) area = area || a.key == "create";
    CHECK(area);
    CHECK(st::default_app()["create"] == Json("off"));
    CHECK(st::default_mcp()["create"] == Json("off"));
    CHECK(st::default_roles()["user"]["create"] == Json("write"));   // the Create routes are role "user"
    std::vector<std::string> got;
    for (const auto& t : st::catalogue())
        if (t.area == "create") got.push_back(t.name);
    std::ranges::sort(got);
    auto want = kCreate;
    std::ranges::sort(want);
    CHECK(got == want);
    for (const auto& n : kCreate) {
        const st::Tool* t = st::find_tool(n);
        REQUIRE(t != nullptr);
        CHECK(t->min_role == app::Role::user && !t->always_ask && !t->host && t->mcp && !t->creates);
        CHECK_EQ(t->mutating, n.ends_with("_generate") || n.ends_with("_cancel"));
    }
    CHECK(!st::find_tool("astrala_video_generate")->props.contains("source_image"));   // text to video only
    CHECK(!st::find_tool("astrala_video_generate")->props.contains("image_b64"));
    auto w = real_world("st-create-cat");
    REQUIRE(w->set.app->ok());
    auto& svc = w->svc();
    const app::ToolDef* ig = svc.tools().find("astrala_image_generate");
    const app::ToolDef* cl = svc.tools().find("astrala_create_list");
    REQUIRE(ig != nullptr && cl != nullptr);
    CHECK(ig->needs_approval && !ig->read_only);
    CHECK(cl->read_only);
    const Json state = testing::http_request(w->set.app->port(), "GET", "/api/selftools/state").json();
    CHECK(state["areas"]["create"].str().starts_with("Create"));
    bool listed = false;
    for (const auto& t : state["tools"].items()) listed = listed || t["name"] == Json("astrala_image_generate");
    CHECK(listed);
    // an agent on "all tools" never gets them; a run of an agent that lists one does (owner only)
    st::state_of(svc)->feature_loaded = [](std::string_view) { return true; };   // the generator packages are not in this executable
    FakeRun r;
    r.p = owner();
    r.agent_ = J(R"({"id":"a","tools":["astrala_image_generate"],"owner_id":"owner"})");
    CHECK(!st::in_app_block(svc, &r, *st::find_tool("astrala_image_generate")).has_value());
    st::state_of(svc)->end_run(&r);
    r.agent_ = J(R"({"id":"a","tools":null,"owner_id":"owner"})");
    CHECK(st::in_app_block(svc, &r, *st::find_tool("astrala_image_generate")).has_value());
    st::state_of(svc)->end_run(&r);
}

TEST(selftools_ported_create_validation) {
    auto f = fake_world("st-create-validation");
    REQUIRE(f->set.app->ok());
    auto& svc = f->svc();
    auto r = run(svc, "astrala_image_generate", J(R"({"prompt":"x","image_b64":"AAAA"})"));
    CHECK(!r.first && contains(r.second, "Unknown argument"));
    r = run(svc, "astrala_create_job_status", J(R"({"kind":"image","job":"../../admin"})"));
    CHECK(!r.first && contains(r.second, "No such job"));
    r = run(svc, "astrala_create_job_status", J(R"({"kind":"sculpture","job":"x"})"));
    CHECK(!r.first && contains(r.second, "must be one of"));
    CHECK(f->routes->calls.empty());
}

TEST(selftools_ported_image_generate_status_list_and_isolation) {
    auto f = fake_world("st-image");
    REQUIRE(f->set.app->ok());
    auto& svc = f->svc();
    const Json job = J(R"({"id":"igjob1","status":"done","images":[{"id":"img1","url":"/api/media/files/f1"}]})");
    f->routes->script["POST /api/imagegen/jobs"] = ok(job);
    f->routes->script["GET /api/imagegen/jobs/igjob1"] = ok(job);
    f->routes->script["GET /api/imagegen/images"] =
        ok(J(R"({"images":[{"id":"img1","prompt":"a lighthouse at dusk","url":"/api/media/files/f1","created":1}],"total":1})"));
    f->routes->script["GET /api/imagegen/jobs/otherjob"] = {false, Json(), st::RouteFailure{404, Json("No such job."), false}};
    const Json v = j(run(svc, "astrala_image_generate", J(R"({"prompt":"a lighthouse at dusk","size":"512x512","steps":4,"seed":7})")));
    CHECK_EQ(v["status"].str(), std::string("done"));
    CHECK(v["percent"].double_or(0) == 100.0);
    CHECK_EQ(v["kind"].str(), std::string("image"));
    const Json item = v["results"][std::size_t{0}];
    CHECK(item == J(R"({"id":"img1","url":"/api/media/files/f1"})"));
    {
        std::lock_guard l(f->routes->mu);
        REQUIRE(!f->routes->calls.empty());
        const Json& body = f->routes->calls[0].body;   // what the Create page sends
        CHECK(body == J(R"({"prompt":"a lighthouse at dusk","size":"512x512","steps":4,"seed":7,"n":1})"));
    }
    CHECK(j(run(svc, "astrala_create_job_status", J(R"({"kind":"image","job":"igjob1"})")))["results"] == Json(Json::Array{item}));
    const Json lst = j(run(svc, "astrala_create_list", J(R"({"kind":"image","limit":5})")));
    CHECK_EQ(lst["items"][std::size_t{0}]["id"].str(), std::string("img1"));
    CHECK_EQ(lst["items"][std::size_t{0}]["title"].str(), std::string("a lighthouse at dusk"));
    // another account's job: the route's own "not found" comes back as the tool's answer
    auto other = run(svc, "astrala_create_job_status", J(R"({"kind":"image","job":"otherjob"})"));
    CHECK(!other.first && contains(other.second, "No such job"));
    // the audit has the argument names, never the prompt
    const Json rows = audit_rows(svc);
    bool summary = false;
    for (const auto& r : rows.items()) {
        CHECK(!contains(r["summary"].str(), "lighthouse"));
        summary = summary || (r["tool"] == Json("astrala_image_generate") && r["summary"] == Json("Generate an image (prompt; seed; size; steps)"));
    }
    CHECK(summary);
}

TEST(selftools_ported_video_returns_promptly_then_status_and_cancel) {
    auto f = fake_world("st-video");
    REQUIRE(f->set.app->ok());
    auto& svc = f->svc();
    auto& s = f->routes->script;
    s["POST /api/videogen/jobs"] = ok(J(R"({"id":"vjob1","status":"queued","position":1})"));
    s["GET /api/videogen/jobs/vjob1"] = ok(J(R"({"id":"vjob1","status":"running","step":1,"steps":4})"));
    const auto t0 = std::chrono::steady_clock::now();
    const Json v = j(run(svc, "astrala_video_generate", J(R"({"prompt":"waves on rocks","frames":33,"size":"832x480"})")));
    const double took = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    CHECK(took < st::kQuickWait + 2.0);   // Python: QUICK_WAIT 0.3 s, < 3 s; the C++ wait is the fixed kQuickWait
    CHECK((v["status"] == Json("queued") || v["status"] == Json("running")));
    CHECK(contains(v["next"].str(), "astrala_create_job_status"));
    // one clip per account: the generator's refusal comes back word for word
    s["POST /api/videogen/jobs"] = refuse(429, "You already have a clip in the queue. Wait for it to finish.");
    auto again = run(svc, "astrala_video_generate", J(R"({"prompt":"again"})"));
    CHECK(!again.first && contains(again.second, "already have a clip"));
    s["POST /api/videogen/jobs/vjob1/cancel"] = ok(J(R"({"ok":true})"));
    CHECK(j(run(svc, "astrala_create_job_cancel", J(R"({"kind":"video","job":"vjob1"})"))) == J(R"({"cancelled":"vjob1"})"));
    CHECK_EQ(posts_to(*f->routes, "/api/videogen/jobs/vjob1/cancel"), std::size_t{1});
    s["GET /api/videogen/jobs/vjob1"] = ok(J(R"({"id":"vjob1","status":"cancelled"})"));
    CHECK_EQ(j(run(svc, "astrala_create_job_status", J(R"({"kind":"video","job":"vjob1"})")))["status"].str(), std::string("cancelled"));
    s["POST /api/videogen/jobs"] = ok(J(R"({"id":"vjob2","status":"queued"})"));
    s["GET /api/videogen/jobs/vjob2"] = ok(J(R"({"id":"vjob2","status":"done","video":{"id":"vid2","url":"/api/media/files/v2","poster":"/api/media/files/p2"}})"));
    const Json done = j(run(svc, "astrala_video_generate", J(R"({"prompt":"waves on rocks"})")));
    CHECK_EQ(done["status"].str(), std::string("done"));
    CHECK(done["results"][std::size_t{0}]["url"].str().starts_with("/api/media/files/"));
    s["GET /api/videogen/videos"] = ok(J(R"({"videos":[{"id":"vid2","prompt":"waves on rocks","url":"/api/media/files/v2","created":2}],"total":1})"));
    CHECK_EQ(j(run(svc, "astrala_create_list", J(R"({"kind":"video"})")))["items"][std::size_t{0}]["id"].str(), std::string("vid2"));
}

// Python test_speech_and_music: the speech half is a removed feature; music remains.
TEST(selftools_ported_music) {
    auto f = fake_world("st-music");
    REQUIRE(f->set.app->ok());
    auto& svc = f->svc();
    auto& s = f->routes->script;
    s["GET /api/imagegen/status"] = ok(J(R"({"ready":true,"models":[]})"));
    s["GET /api/audiogen/status"] = ok(J(R"({"ready":true,"music":{"models":[{"id":"acestep","ready":true}]}})"));
    s["GET /api/videogen/status"] = ok(J(R"({"ready":false,"models":[]})"));
    const Json models = j(run(svc, "astrala_create_models", Json::object()));
    for (std::string_view k : {"image", "music", "video"}) CHECK(models.contains(k));
    s["POST /api/audiogen/jobs"] = ok(J(R"({"id":"ajob1","status":"queued"})"));
    s["GET /api/audiogen/jobs/ajob1"] =
        ok(J(R"({"id":"ajob1","status":"done","item":{"id":"mus1","url":"/api/audiogen/items/mus1/audio","m4a_url":"/api/audiogen/items/mus1/m4a"}})"));
    const Json v = j(run(svc, "astrala_music_generate", J(R"({"caption":"calm piano","seconds":5,"model":"acestep","lyrics":"[verse] la la"})")));
    CHECK_EQ(v["status"].str(), std::string("done"));
    CHECK_EQ(v["results"][std::size_t{0}]["url"].str(), std::string("/api/audiogen/items/mus1/audio"));
    {
        std::lock_guard l(f->routes->mu);
        bool sent = false;
        for (const auto& c : f->routes->calls)
            if (c.method == "POST" && c.path == "/api/audiogen/jobs")
                sent = c.body == J(R"({"kind":"music","caption":"calm piano","lyrics":"[verse] la la","model":"acestep","duration":5})");
        CHECK(sent);
    }
    s["GET /api/audiogen/items"] = ok(J(R"({"items":[{"id":"mus1","title":"calm piano","url":"/api/audiogen/items/mus1/audio","created":3}],"total":1})"));
    const Json items = j(run(svc, "astrala_create_list", J(R"({"kind":"music"})")))["items"];
    CHECK_EQ(items[std::size_t{0}]["id"].str(), std::string("mus1"));
    CHECK(items[std::size_t{0}]["url"].str().ends_with("/audio"));
}

// Python: the owner's queue is full (the generator's cap), the route answers 429, the tool returns the same text and
// the audit says "error"; ig / vg / td / ag-speech -> image / video / music here.
TEST(selftools_ported_per_account_job_cap_refuses_through_tool_and_route) {
    auto f = fake_world("st-caps");
    REQUIRE(f->set.app->ok());
    auto& svc = f->svc();
    struct Case {
        std::string tool, route, detail;
        Json args;
    };
    const std::vector<Case> cases = {
        {"astrala_image_generate", "/api/imagegen/jobs", "You already have 3 image jobs waiting. Wait for one to finish.", J(R"({"prompt":"p"})")},
        {"astrala_video_generate", "/api/videogen/jobs", "You already have a clip in the queue. Wait for it to finish.", J(R"({"prompt":"p"})")},
        {"astrala_music_generate", "/api/audiogen/jobs", "You already have 3 audio jobs waiting. Wait for one to finish.", J(R"({"caption":"p"})")}};
    for (const auto& c : cases) {
        f->routes->script["POST " + c.route] = refuse(429, c.detail);
        auto r = run(svc, c.tool, c.args);
        CHECK(!r.first);
        CHECK_EQ(r.second, c.detail);
        auto row = svc.db().one("SELECT outcome FROM selftools_audit WHERE tool=? ORDER BY id DESC", {db::Value(c.tool)});
        REQUIRE(row && *row);
        CHECK_EQ(std::string((*row)->text_or("outcome", "")), std::string("error"));
    }
}

TEST(selftools_ported_daily_quotas_refuse_through_tool_and_route) {
    auto f = fake_world("st-quotas");
    REQUIRE(f->set.app->ok());
    auto& svc = f->svc();
    f->routes->script["POST /api/imagegen/jobs"] = refuse(429, "Daily image quota reached (1 per day).");
    auto r = run(svc, "astrala_image_generate", J(R"({"prompt":"one more"})"));
    CHECK(!r.first);
    CHECK_EQ(r.second, std::string("Daily image quota reached (1 per day)."));
    f->routes->script["POST /api/audiogen/jobs"] = refuse(429, "Daily audio quota reached.");
    r = run(svc, "astrala_music_generate", J(R"({"caption":"hello hello hello"})"));
    CHECK(!r.first);
    CHECK_EQ(r.second, std::string("Daily audio quota reached."));
}

TEST(selftools_ported_generation_asks_in_ask_mode_and_deny_starts_nothing) {
    auto f = fake_world("st-gen-ask");
    REQUIRE(f->set.app->ok());
    auto& svc = f->svc();
    f->routes->script["POST /api/imagegen/jobs"] = ok(J(R"({"id":"g1","status":"done","images":[{"id":"i1","url":"/api/media/files/x"}]})"));
    f->routes->script["GET /api/imagegen/images"] = ok(J(R"({"images":[],"total":0})"));
    auto d = approve_flow(svc, "astrala_image_generate", J(R"({"prompt":"a red fox"})"), "ask", "deny");
    REQUIRE(d.asked.size() == 1u);
    CHECK(d.asked[0]["id"].truthy());
    CHECK(contains(d.asked[0]["summary"].str(), "generate an image: a red fox"));
    CHECK(d.asked[0]["every_time"] == Json(false));   // plain "asks" class, not always-ask
    CHECK(!d.ok && contains(d.text, "declined"));
    CHECK_EQ(posts_to(*f->routes, "/api/imagegen/jobs"), std::size_t{0});
    auto a = approve_flow(svc, "astrala_image_generate", J(R"({"prompt":"a red fox"})"), "ask", "allow");
    CHECK(a.ok);
    CHECK_EQ(parse_out(a.text)["status"].str(), std::string("done"));
    CHECK_EQ(posts_to(*f->routes, "/api/imagegen/jobs"), std::size_t{1});
    // read-only tools never ask; Plan mode refuses generation
    auto l = approve_flow(svc, "astrala_create_list", J(R"({"kind":"image"})"), "ask", "");
    CHECK(l.ok);
    CHECK(l.asked.empty());
    auto p = approve_flow(svc, "astrala_image_generate", J(R"({"prompt":"x"})"), "plan", "");
    CHECK(!p.ok && contains(p.text, "Plan mode"));
}
