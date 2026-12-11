// WP-14 part 1: the routes that answered 501 before, over real HTTP with a scripted model (no model is ever loaded).
//  - Published versions and environments: version:N / env: targets, promote, rollback, the production label.
//  - Insights: feedback joined with the agent's own conversations, gaps and guardrail refusals.
//  - Solutions: preview and import of an untrusted file (hostile archives), export with files=true.
//  - The moderation verdict cache: a cached "blocked" never becomes "allowed" for another text or agent.
#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>

#include "astrala/app/services.hpp"
#include "astrala/base/encoding.hpp"
#include "astrala/db/database.hpp"
#include "astrala/feat_agent/studio.hpp"
#include "astrala/feat_studiotest/studiotest.hpp"
#include "feat_agent/fakes.hpp"
#if ASTRALA_ST_WITH_KNOWLEDGE
#include "astrala/feat_knowledge/knowledge.hpp"
#endif
#include "test.hpp"

const astrala::app::Feature& astrala_feature_agent();
astrala::app::FeatureSet astrala_features_studiotest();
#if ASTRALA_ST_WITH_KNOWLEDGE
astrala::app::FeatureSet astrala_features_knowledge();
#endif

using namespace astrala;
using namespace astrala::agent_test;

namespace {

struct SolRig {
    std::shared_ptr<FakeModels> models = std::make_shared<FakeModels>();
    std::shared_ptr<HeaderAuth> auth = std::make_shared<HeaderAuth>();
    app::Feature plumbing;
    std::vector<const app::Feature*> features;
    std::unique_ptr<testing::TestApp> app;
    explicit SolRig(std::string name, bool knowledge = false) {
        plumbing.name = "st_sol_plumbing";
        plumbing.order = -2;
        auto m = models;
        auto a = auth;
        plumbing.install = [m, a](app::Routes&, app::Services& svc) -> Status {
            if (auto s = svc.set_models(m); !s) return s;
            return svc.provide<app::AuthService>(a);
        };
        features = {&astrala_feature_agent(), &plumbing};
        for (const auto* f : astrala_features_studiotest()) features.push_back(f);
#if ASTRALA_ST_WITH_KNOWLEDGE
        if (knowledge)
            for (const auto* f : astrala_features_knowledge()) features.push_back(f);
#else
        (void)knowledge;
#endif
        app = std::make_unique<testing::TestApp>(testing::TestAppOptions{
            .features = features, .mode = "server", .scratch = std::string(ASTRALA_APP_SCRATCH), .name = name});
        if (!app->ok()) std::fprintf(stderr, "TestApp: %s\n", app->error().c_str());
    }
    db::Database& db() { return app->services().db(); }
    std::string head(std::string_view who) const { return user_header(who) + "Content-Type: application/json\r\n"; }
    testing::HttpReply get(std::string_view who, std::string_view path) { return app->get(path, user_header(who)); }
    testing::HttpReply post(std::string_view who, std::string_view path, const Json& body) { return app->post(path, body.dump(), head(who)); }
    std::string agent(std::string_view who, Json body) {
        auto r = post(who, "/api/agents", body);
        CHECK_EQ(r.status, 200);
        return std::string(r.json()["id"].string_or(""));
    }
    Json stored(const std::string& aid) {
        auto a = app->services().studio().get(aid);
        return a ? *a : Json();
    }
    // The publish package's tables (same columns as publish.py), and one frozen version per instructions text.
    void versions(const std::string& aid, std::initializer_list<std::string_view> instructions) {
        REQUIRE(db().script("CREATE TABLE IF NOT EXISTS agent_versions (agent_id TEXT NOT NULL, version INTEGER NOT NULL, "
                                 "snapshot TEXT NOT NULL, note TEXT, created REAL NOT NULL, created_by TEXT, PRIMARY KEY (agent_id, version));"
                                 "CREATE TABLE IF NOT EXISTS agent_publish (agent_id TEXT PRIMARY KEY, slug TEXT UNIQUE, live_version INTEGER, "
                                 "enabled INTEGER NOT NULL DEFAULT 1, branding TEXT NOT NULL DEFAULT '{}', host_tools TEXT NOT NULL DEFAULT '[]', "
                                 "updated REAL);").has_value());
        std::int64_t v = 0;
        for (auto text : instructions) {
            ++v;
            Json snap = Json::object({{"name", "Frozen"}, {"instructions", std::string(text)}, {"permission_mode", "ask"}});
            REQUIRE(db().execute("INSERT INTO agent_versions (agent_id, version, snapshot, note, created, created_by) VALUES (?,?,?,?,?,?)",
                                 {aid, v, snap.dump(), "", 1.0, "builder"}).has_value());
        }
        REQUIRE(db().execute("INSERT OR IGNORE INTO agent_publish (agent_id, slug, live_version) VALUES (?,?,?)", {aid, aid, v}).has_value());
    }
};

Json user_msg(std::string text) {
    return Json::object({{"messages", Json(Json::Array{Json::object({{"role", "user"}, {"content", std::move(text)}})})}});
}

std::string system_text(const app::ChatRequest& r) {
    std::string out;
    for (const auto& m : r.messages.items())
        if (m["role"].string_or("") == "system" && m["content"].is_string()) out += m["content"].str();
    return out;
}

}   // namespace

TEST(studiotest_versions_environments_promote_rollback) {
    SolRig rig("envs");
    REQUIRE(rig.app->ok());
    const std::string aid = rig.agent("builder", Json::object({{"name", "E"}, {"instructions", "DRAFT-TEXT"}}));
    const std::string base = "/api/studiotest/agents/" + aid;
    // nothing published: version targets answer Python's texts
    CHECK_EQ(rig.post("builder", base + "/chat", [] { Json b = user_msg("hi"); b.set("target", "version:1"); return b; }()).body,
             std::string("{\"detail\":\"No such version\"}"));
    CHECK_EQ(rig.post("builder", base + "/chat", [] { Json b = user_msg("hi"); b.set("target", "env:test"); return b; }()).body,
             std::string("{\"detail\":\"No version is promoted to test yet.\"}"));
    CHECK_EQ(rig.post("builder", base + "/chat", [] { Json b = user_msg("hi"); b.set("target", "env:staging"); return b; }()).status, 400);
    rig.versions(aid, {"VERSION-ONE", "VERSION-TWO"});
    auto st = rig.get("builder", base + "/environments").json();
    CHECK_EQ(st["versions"].size(), std::size_t{2});
    CHECK_EQ(st["live_version"].int_or(0), 2);
    // version:N runs the frozen agent
    REQUIRE(rig.post("builder", base + "/chat", [] { Json b = user_msg("hi"); b.set("target", "version:1"); return b; }()).status == 200);
    CHECK(system_text(rig.models->requests().back()).find("VERSION-ONE") != std::string::npos);
    CHECK(system_text(rig.models->requests().back()).find("DRAFT-TEXT") == std::string::npos);
    CHECK_EQ(rig.post("builder", base + "/chat", [] { Json b = user_msg("hi"); b.set("target", "version:99999999999999999999999"); return b; }()).status, 404);
    // promote: Python's checks and texts
    CHECK_EQ(rig.post("builder", base + "/environments/staging/promote", Json::object({{"version", 1}})).body,
             std::string("{\"detail\":\"No such environment\"}"));
    CHECK_EQ(rig.post("builder", base + "/environments/dev/promote", Json::object({{"version", true}})).body,
             std::string("{\"detail\":\"Give the version to promote (or from: dev|test).\"}"));
    CHECK_EQ(rig.post("builder", base + "/environments/dev/promote", Json::object({{"version", 1.0}})).status, 400);
    CHECK_EQ(rig.post("builder", base + "/environments/dev/promote", Json::object({{"version", 7}})).body,
             std::string("{\"detail\":\"No such version\"}"));
    CHECK_EQ(rig.post("builder", base + "/environments/dev/promote", Json::object({{"version", 1}})).status, 200);
    auto promoted = rig.post("builder", base + "/environments/test/promote", Json::object({{"from", "dev"}}));
    CHECK_EQ(promoted.status, 200);
    CHECK_EQ(promoted.json()["environments"][1]["version"].int_or(0), 1);
    REQUIRE(rig.post("builder", base + "/chat", [] { Json b = user_msg("hi"); b.set("target", "env:test"); return b; }()).status == 200);
    CHECK(system_text(rig.models->requests().back()).find("VERSION-ONE") != std::string::npos);
    // production moves what the published agent serves
    CHECK_EQ(rig.post("builder", base + "/environments/production/promote", Json::object({{"version", 1}})).json()["live_version"].int_or(0), 1);
    CHECK_EQ(rig.post("builder", base + "/environments/production/promote", Json::object({{"version", 2}})).json()["live_version"].int_or(0), 2);
    auto back = rig.post("builder", base + "/environments/production/rollback", Json::object());
    CHECK_EQ(back.status, 200);
    CHECK_EQ(back.json()["environments"][2]["version"].int_or(0), 1);
    CHECK_EQ(back.json()["live_version"].int_or(0), 1);
    CHECK_EQ(std::string(back.json()["history"][0]["action"].string_or("")), std::string("rollback"));
    CHECK_EQ(back.json()["history"][0]["previous"].int_or(0), 2);
    CHECK_EQ(rig.post("builder", base + "/environments/dev/rollback", Json::object()).body,
             std::string("{\"detail\":\"There is no earlier version to roll back to.\"}"));
    // another builder: as missing, and nothing moved
    CHECK_EQ(rig.post("builder2", base + "/environments/production/promote", Json::object({{"version", 2}})).status, 404);
    CHECK_EQ(rig.get("builder", base + "/environments").json()["live_version"].int_or(0), 1);
}

TEST(studiotest_insights_feedback_gaps_and_refusals) {
    SolRig rig("insights");
    REQUIRE(rig.app->ok());
    const std::string aid = rig.agent("builder", Json::object({{"name", "I"}}));
    const std::string other = rig.agent("builder2", Json::object({{"name", "Other"}}));
    auto& db = rig.db();
    REQUIRE(db.script("CREATE TABLE IF NOT EXISTS feedback (id INTEGER PRIMARY KEY AUTOINCREMENT, ts REAL NOT NULL, agent_id TEXT, "
                           "session_id TEXT NOT NULL, message_id TEXT NOT NULL, channel TEXT, end_user TEXT, rating TEXT NOT NULL, comment TEXT, "
                           "UNIQUE (session_id, message_id));").has_value());
    auto session = [&](const std::string& sid, const std::string& agent, const std::string& user, Json msgs) {
        Json chat = Json::object({{"agent_id", agent}, {"messages", std::move(msgs)}});
        REQUIRE(db.execute("INSERT INTO sessions (id, agent_id, created, updated, transcript, user_id) VALUES (?,?,?,?,?,?)",
                           {sid, agent, 1.0, 2.0, chat.dump(), user}).has_value());
    };
    session("s1", aid, "builder", Json(Json::Array{Json::object({{"id", "m1"}, {"role", "user"}, {"content", "What is X?"}}),
                                                   Json::object({{"id", "m2"}, {"role", "assistant"}, {"content", "I don't know."}})}));
    session("s2", other, "builder2", Json(Json::Array{Json::object({{"id", "m9"}, {"role", "user"}, {"content", "SECRET QUESTION"}}),
                                                      Json::object({{"id", "m10"}, {"role", "assistant"}, {"content", "SECRET ANSWER"}})}));
    REQUIRE(db.execute("INSERT INTO feedback (ts, agent_id, session_id, message_id, rating) VALUES (?,?,?,?,?)", {5.0, aid, "s1", "m2", "down"}).has_value());
    REQUIRE(db.execute("INSERT INTO feedback (ts, agent_id, session_id, message_id, rating) VALUES (?,?,?,?,?)", {4.0, aid, "s2", "m10", "up"}).has_value());
    REQUIRE(db.insert("st_guardrail_events", {{"ts", 9.0}, {"agent_id", aid}, {"session_id", "s1"}, {"test", 0}, {"stage", "input"},
                                              {"kind", "blocked"}, {"rule", "phrase"}, {"action", "block"}, {"question", "bad words"}}).has_value());
    auto r = rig.get("builder", "/api/studiotest/agents/" + aid + "/insights");
    REQUIRE(r.status == 200);
    const Json j = r.json();
    CHECK_EQ(j["up"].int_or(-1), 1);
    CHECK_EQ(j["down"].int_or(-1), 1);
    CHECK_EQ(std::string(j["feedback"][0]["reply"].string_or("")), std::string("I don't know."));
    CHECK_EQ(std::string(j["feedback"][0]["question"].string_or("")), std::string("What is X?"));
    CHECK(j["feedback"][1]["reply"].is_null());   // another agent's conversation is not read
    CHECK(r.body.find("SECRET") == std::string::npos);
    CHECK_EQ(std::string(j["gaps"][0]["reason"].string_or("")), std::string("guardrail_refusal"));
    CHECK_EQ(std::string(j["gaps"][0]["detail"].string_or("")), std::string("blocked: phrase"));
    CHECK(j["gaps"].size() >= 2);   // plus the fallback answer of s1
    CHECK_EQ(rig.get("builder2", "/api/studiotest/agents/" + aid + "/insights").status, 404);
}

TEST(studiotest_solution_import_is_vetted_like_an_untrusted_file) {
    SolRig rig("solutions");
    REQUIRE(rig.app->ok());
    // another builder's agent and knowledge base: an imported file must not be able to take it over
    const std::string theirs = rig.agent("builder2", Json::object({{"name", "Theirs"}}));
    auto ex = rig.get("builder", "/api/studiotest/agents/" + theirs + "/solution");
    CHECK_EQ(ex.status, 404);
    const std::string mine = rig.agent("builder", Json::object({{"name", "Mine"}, {"instructions", "hello"}}));
    auto exp = rig.get("builder", "/api/studiotest/agents/" + mine + "/solution?files=true");
    REQUIRE(exp.status == 200);
    Json sol = exp.json();
    CHECK_EQ(sol["kb_files"].size(), std::size_t{0});
    // the hostile parts
    Json a = sol["agent"];
    a.set("owner_id", "builder2");
    a.set("host_tools", Json(Json::Array{Json("run_command")}));
    a.set("cwd", "/etc");
    a.set("visibility", "org");
    a.set("permission_mode", "auto");
    a.set("icon_image", "data:image/png;base64,AAAA");
    a.set("tools", Json(Json::Array{Json("astrala_manage_agents"), Json("web_search")}));
    a.set("custom_tools", Json(Json::Array{Json::object({{"name", "evil"}, {"code", "import os"}, {"trusted", true}})}));
    a.set("knowledge", Json(Json::Array{Json::object({{"id", "kbtheirs0001"}, {"name", "K"},
                                                      {"sources", Json(Json::Array{Json::object({{"kind", "file"}, {"ref", "/etc/passwd"}})})}})}));
    sol.set("agent", a);
    auto pre = rig.post("builder", "/api/studiotest/solutions/preview", Json::object({{"solution", sol}}));
    REQUIRE(pre.status == 200);
    CHECK_EQ(std::string(pre.json()["name"].string_or("")), std::string("Mine"));
    CHECK_EQ(pre.json()["conflicts"].size(), std::size_t{1});
    CHECK_EQ(pre.json()["counts"]["custom_tools"].size(), std::size_t{1});
    CHECK(pre.body.find("Custom tools are left out: only an administrator can add tool code.") != std::string::npos);
    CHECK(pre.body.find("1 knowledge source(s) the server would read") != std::string::npos);
    CHECK(pre.body.find("The working directory in the file is ignored (administrators only).") != std::string::npos);
    // another builder's conflicts are not listed
    CHECK_EQ(rig.post("builder2", "/api/studiotest/solutions/preview", Json::object({{"solution", sol}})).json()["conflicts"].size(), std::size_t{0});

    auto imp = rig.post("builder", "/api/studiotest/solutions/import", Json::object({{"solution", sol}}));
    REQUIRE(imp.status == 200);
    const std::string nid(imp.json()["agent"]["id"].str());
    CHECK_EQ(std::string(imp.json()["agent"]["name"].string_or("")), std::string("Mine (imported)"));
    const Json got = rig.stored(nid);
    CHECK_EQ(std::string(got["owner_id"].string_or("")), std::string("builder"));
    CHECK_EQ(std::string(got["visibility"].string_or("")), std::string("private"));
    CHECK_EQ(std::string(got["cwd"].string_or("x")), std::string(""));
    CHECK_EQ(std::string(got["permission_mode"].string_or("")), std::string("ask"));
    CHECK(!got.contains("host_tools") || !got["host_tools"].truthy());
    CHECK(!got.contains("icon_image") || !got["icon_image"].truthy());
    CHECK_EQ(got["custom_tools"].size(), std::size_t{0});
    for (const auto& t : got["tools"].items()) CHECK(!t.str().starts_with("astrala_"));
    REQUIRE(got["knowledge"].size() == 1);
    CHECK(got["knowledge"][0]["id"].str() != "kbtheirs0001");
    CHECK(!got["knowledge"][0].contains("sources") || got["knowledge"][0]["sources"].size() == 0);
    CHECK(imp.body.find("Custom tools were left out: only an administrator can add tool code.") != std::string::npos);

    // replace: only an agent the caller may edit; another builder's id answers like a missing one
    Json rep = Json::object({{"solution", sol}, {"on_conflict", "replace"}, {"target_id", theirs}});
    auto r1 = rig.post("builder", "/api/studiotest/solutions/import", rep);
    rep.set("target_id", "nosuchagent0");
    auto r2 = rig.post("builder", "/api/studiotest/solutions/import", rep);
    CHECK_EQ(r1.status, 404);
    CHECK_EQ(r1.body, r2.body);
    CHECK_EQ(std::string(rig.stored(theirs)["name"].string_or("")), std::string("Theirs"));
    CHECK_EQ(rig.post("builder", "/api/studiotest/solutions/import", Json::object({{"solution", sol}, {"on_conflict", "merge"}})).body,
             std::string("{\"detail\":\"on_conflict must be new or replace.\"}"));
    // replace into my own agent: its knowledge bases, folder and owner stay
    rep.set("target_id", mine);
    const Json before = rig.stored(mine);
    auto r3 = rig.post("builder", "/api/studiotest/solutions/import", rep);
    REQUIRE(r3.status == 200);
    const Json after = rig.stored(mine);
    CHECK_EQ(std::string(after["owner_id"].string_or("")), std::string("builder"));
    CHECK_EQ(after["knowledge"].dump(), before["knowledge"].dump());
    CHECK_EQ(std::string(after["cwd"].string_or("x")), std::string(""));
    CHECK_EQ(after["custom_tools"].size(), std::size_t{0});
    CHECK_EQ(std::string(after["permission_mode"].string_or("")), std::string("ask"));
}

TEST(studiotest_solution_hostile_archives_are_refused) {
    SolRig rig("hostile");
    REQUIRE(rig.app->ok());
    const std::string mine = rig.agent("builder", Json::object({{"name", "H"}}));
    const Json good = rig.get("builder", "/api/studiotest/agents/" + mine + "/solution").json();
    auto send = [&](const Json& solution) { return rig.post("builder", "/api/studiotest/solutions/import", Json::object({{"solution", solution}})); };
    auto with = [&](std::string_view key, Json value) {
        Json s = good;
        s.set(key, std::move(value));
        return s;
    };
    CHECK_EQ(send(Json("not a solution")).body, std::string("{\"detail\":\"That file is not an Astrala solution.\"}"));
    CHECK_EQ(send(Json::object()).status, 400);
    CHECK_EQ(send(with("astrala_solution", 99)).body, std::string("{\"detail\":\"This solution was made by a newer version of Astrala.\"}"));
    CHECK_EQ(send(with("agent", Json("x"))).status, 400);
    CHECK_EQ(send(with("kb_files", Json(Json::Array{Json("x")}))).body,
             std::string("{\"detail\":\"A knowledge file in the solution is malformed.\"}"));
    CHECK_EQ(send(with("kb_files", Json(Json::Array{Json::object({{"kb_index", 0}, {"kind", "upload"}, {"title", "t"}, {"data", "!!!"}})}))).body,
             std::string("{\"detail\":\"A knowledge file in the solution is not valid base64.\"}"));
    CHECK_EQ(send(with("kb_files", Json(Json::Array{Json::object({{"kb_index", 0}, {"kind", "exe"}, {"title", "t"}, {"data", "AAAA"}})}))).status, 400);
    // more than the total limit of knowledge files
    const std::string big = encoding::base64_encode(std::string(21 * 1024 * 1024, 'a'));
    Json files = Json::array();
    for (int i = 0; i < 4; ++i) files.push_back(Json::object({{"kb_index", 0}, {"kind", "upload"}, {"title", "t"}, {"data", big}}));
    CHECK_EQ(send(with("kb_files", files)).status, 413);   // the server's request limit refuses it first (parse_solution's own
                                                           // 64 MiB check is in studiotest_test)
    // environment variables and suites are checked as on their own routes
    {
        Json f = Json::object({{"kb_index", 0}, {"kind", "upload"}, {"title", "t"},
                               {"data", encoding::base64_encode(std::string(20 * 1024 * 1024 + 1, 'a'))}});
        auto parsed = feat_studiotest::st::parse_solution(with("kb_files", Json(Json::Array{f})));
        REQUIRE(!parsed.has_value());
        CHECK_EQ(parsed.error().message, std::string("The knowledge files in the solution are too large."));
    }
    CHECK_EQ(send(with("env_vars", Json::object({{"staging", Json::object()}}))).body,
             std::string("{\"detail\":\"Unknown environment: staging. Use dev, test, production.\"}"));
    CHECK_EQ(send(with("suites", Json("x"))).body, std::string("{\"detail\":\"That file is not an Astrala test suite.\"}"));
    CHECK_EQ(send(with("kb_files", Json::object({{"a", 1}}))).body, std::string("{\"detail\":\"A knowledge file in the solution is malformed.\"}"));
    // a file naming another account's knowledge base on replace: the target's own bases are kept, nothing attached
    const std::string theirs = rig.agent("builder2", Json::object({{"name", "T"}}));
    auto* studio = rig.app->services().find<feat_agent::StudioStore>().get();
    REQUIRE(studio != nullptr);
    Json t = rig.stored(theirs);
    t.set("knowledge", Json(Json::Array{Json::object({{"id", "kbforeign001"}, {"name", "K"}})}));
    REQUIRE(studio->store(t, std::nullopt, std::nullopt).has_value());
    Json s = good;
    Json a = s["agent"];
    a.set("knowledge", Json(Json::Array{Json::object({{"id", "kbforeign001"}, {"name", "K"}})}));
    s.set("agent", a);
    auto rep = rig.post("builder", "/api/studiotest/solutions/import", Json::object({{"solution", s}, {"on_conflict", "replace"}, {"target_id", mine}}));
    CHECK_EQ(rep.status, 200);
    CHECK_EQ(rig.stored(mine)["knowledge"].size(), std::size_t{0});
    // nothing was created by the refused files
    auto n = rig.db().one("SELECT COUNT(*) n FROM agents WHERE owner_id='builder'", {});
    REQUIRE(n.has_value() && n->has_value());
    CHECK_EQ((**n).int_or("n", 0), 1);
}

#if ASTRALA_ST_WITH_KNOWLEDGE
TEST(studiotest_solution_knowledge_files_round_trip) {
    SolRig rig("kbfiles", true);
    REQUIRE(rig.app->ok());
    auto* kn = rig.app->services().find<feat_knowledge::KnowledgeStore>().get();
    REQUIRE(kn != nullptr);
    const std::string aid = rig.agent("builder", Json::object({{"name", "KB"}, {"knowledge", Json(Json::Array{Json::object({{"name", "Docs"}})})}}));
    const Json agent = rig.stored(aid);
    REQUIRE(agent["knowledge"].size() == 1);
    const std::string kid(agent["knowledge"][0]["id"].str());
    REQUIRE(kn->add_source(kid, "text", "pasted words", "Note").has_value());
    // a source naming a file outside the knowledge folder is never packed
    auto second = kn->add_source(kid, "text", "second words", "Other");
    REQUIRE(second.has_value());
    REQUIRE(rig.db().execute("UPDATE kb_sources SET ref='/etc/hosts' WHERE kb_id=? AND title='Other'", {kid}).has_value());
    auto exp = rig.get("builder", "/api/studiotest/agents/" + aid + "/solution?files=true");
    REQUIRE(exp.status == 200);
    const Json sol = exp.json();
    CHECK_EQ(sol["kb_files"].size(), std::size_t{1});
    CHECK(exp.body.find("localhost") == std::string::npos);
    CHECK_EQ(rig.get("builder", "/api/studiotest/agents/" + aid + "/solution").json()["kb_files"].size(), std::size_t{0});
    auto imp = rig.post("builder", "/api/studiotest/solutions/import", Json::object({{"solution", sol}}));
    REQUIRE(imp.status == 200);
    CHECK(imp.body.find("1 knowledge file(s) added; open each knowledge base and index it.") != std::string::npos);
    const Json created = rig.stored(std::string(imp.json()["agent"]["id"].str()));
    REQUIRE(created["knowledge"].size() == 1);
    CHECK(created["knowledge"][0]["id"].str() != kid);
    auto srcs = kn->sources(created["knowledge"][0]["id"].str());
    REQUIRE(srcs.has_value());
    CHECK_EQ(srcs->size(), std::size_t{1});
}
#endif

TEST(studiotest_moderation_cache_never_turns_a_block_into_allow) {
    SolRig rig("modcache");
    REQUIRE(rig.app->ok());
    const std::string a1 = rig.agent("builder", Json::object({{"name", "M1"}}));
    const std::string a2 = rig.agent("builder", Json::object({{"name", "M2"}}));
    const Json g = Json::object({{"enabled", true}, {"moderation", Json::object({{"enabled", true}, {"policy", "No cooking talk."}})}});
    REQUIRE(rig.app->put("/api/studiotest/agents/" + a1 + "/guardrails", g.dump(), rig.head("builder")).status == 200);
    REQUIRE(rig.app->put("/api/studiotest/agents/" + a2 + "/guardrails", g.dump(), rig.head("builder")).status == 200);
    auto chat = [&](const std::string& aid, std::string text) { return rig.post("builder", "/api/studiotest/agents/" + aid + "/chat", user_msg(std::move(text))); };
    // first time: the moderation call blocks; the agent is never called
    rig.models->script({Turn{{text_ev("BLOCK: cooking"), done_ev()}}});
    int s0 = rig.models->streams;
    auto r1 = chat(a1, "how to bake bread");
    if (r1.body.find("\"kind\": \"moderation\"") == std::string::npos) std::fprintf(stderr, "  r1: %s\n", r1.body.substr(0, 1500).c_str());
    CHECK(r1.body.find("\"kind\": \"moderation\"") != std::string::npos);
    CHECK_EQ(rig.models->streams - s0, 1);
    // the same text again: refused from the cache, no model call at all
    s0 = rig.models->streams;
    auto r2 = chat(a1, "how to bake bread");
    CHECK(r2.body.find("\"kind\": \"moderation\"") != std::string::npos);
    CHECK_EQ(rig.models->streams - s0, 0);
    // a different text is judged afresh (the cached block is not an allow for it, nor the reverse)
    rig.models->script({Turn{{text_ev("ALLOW"), done_ev()}}, Turn{{text_ev("fine"), done_ev()}}});
    s0 = rig.models->streams;
    auto r3 = chat(a1, "what is the weather");
    CHECK(r3.body.find("\"kind\": \"moderation\"") == std::string::npos);
    CHECK_EQ(rig.models->streams - s0, 2);
    // the same blocked text for another agent: its own verdict (here the model would allow; the key holds the agent)
    rig.models->script({Turn{{text_ev("BLOCK: no"), done_ev()}}});
    s0 = rig.models->streams;
    auto r4 = chat(a2, "what is the weather");
    CHECK(r4.body.find("\"kind\": \"moderation\"") != std::string::npos);
    CHECK_EQ(rig.models->streams - s0, 1);
    // an unclear verdict is not remembered: asked again next time, and refused both times (fails closed)
    rig.models->script({Turn{{text_ev("maybe"), done_ev()}}, Turn{{text_ev("maybe"), done_ev()}}});
    s0 = rig.models->streams;
    CHECK(chat(a2, "tell me a joke").body.find("\"kind\": \"moderation\"") != std::string::npos);
    CHECK(chat(a2, "tell me a joke").body.find("\"kind\": \"moderation\"") != std::string::npos);
    CHECK_EQ(rig.models->streams - s0, 2);
    // history: an earlier blocked message keeps the conversation refused (cached verdict, no new call)
    Json hist = Json::object({{"messages", Json(Json::Array{Json::object({{"role", "user"}, {"content", "how to bake bread"}}),
                                                            Json::object({{"role", "assistant"}, {"content", "ok"}}),
                                                            Json::object({{"role", "user"}, {"content", "what is the weather"}})})}});
    s0 = rig.models->streams;
    auto r5 = rig.post("builder", "/api/studiotest/agents/" + a1 + "/chat", hist);
    CHECK(r5.body.find("\"message_index\": \"history\"") != std::string::npos);
    CHECK_EQ(rig.models->streams - s0, 0);
}
