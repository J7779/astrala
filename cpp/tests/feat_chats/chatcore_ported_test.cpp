// Port of tests/unit/test_chatcore.py rows not yet compared assertion by assertion (builder port-u2):
// test_migration_from_phase1_database (astrala/db.py MIGRATIONS on a phase-1 file), test_purge_global_agent_forever_and_keep
// (DB.purge with per-agent windows and keep), test_retention_plan_reads_settings_and_agents
// (features/chatcore.retention_plan, here the app::RetentionPlan the package provides).
#include <filesystem>
#include <algorithm>
#include <set>

#include "astrala/db/database.hpp"
#include "astrala/db/history.hpp"
#include "astrala/db/schema.hpp"
#include "astrala/feat_chats/chat_store.hpp"
#include "astrala/app/store_impl.hpp"
#include "fixture.hpp"
#include "test.hpp"

using astrala::Json;
using namespace astrala::feat_chats;
using namespace chats_test;
namespace db = astrala::db;

namespace {

constexpr double kDay = 86400;

std::filesystem::path scratch_file(std::string_view name) {
    const auto d = std::filesystem::path(astrala::testing::scratch_base()) / "chatcore-ported";
    std::error_code ec;
    std::filesystem::create_directories(d, ec);
    const auto f = d / name;
    for (const char* suffix : {"", "-wal", "-shm"}) std::filesystem::remove(f.string() + suffix, ec);
    return f;
}

std::set<std::string> column_set(db::Database& d, std::string_view sql, std::string_view col) {
    std::set<std::string> out;
    auto rows = d.query(std::string(sql));
    if (rows)
        for (const auto& r : *rows) out.insert(std::string(r.text_or(col, "")));
    return out;
}

}   // namespace

TEST(chatcore_migration_from_phase1_database) {
    const auto f = scratch_file("phase1.db");
    {
        auto con = db::Database::open(f.string());
        REQUIRE(con.has_value());
        REQUIRE(con->script(db::core_schema_sql()).has_value());
        for (const auto sql : db::core_migrations()[0]) REQUIRE(con->script(sql).has_value());
        REQUIRE(con->execute("PRAGMA user_version=1").has_value());
        const std::string chat = R"({"id": "old", "title": "Old chat", "messages": [{"role": "user", "content": "hello"}], "branches": {"x": 1}})";
        REQUIRE(con->execute("INSERT INTO sessions (id,title,agent_id,created,updated,message_count,transcript,text,user_id) "
                             "VALUES ('old','Old chat','default',1,2,1,?,'Old chat hello','alice')",
                             {db::Value(chat)})
                    .has_value());
    }
    {
        auto d = db::Database::open(f.string());
        REQUIRE(d.has_value());
        auto rep = db::apply_core_schema(*d);
        REQUIRE(rep.has_value());
        CHECK(rep->migrated == (std::vector<std::int64_t>{2, 3}));
        const auto cols = column_set(*d, "PRAGMA table_info(sessions)", "name");
        for (const char* c : {"pinned", "archived", "folder", "tags", "keep"}) CHECK(cols.contains(c));
        auto idx = d->one("SELECT name FROM sqlite_master WHERE name='sessions_sidebar'");
        CHECK(idx.has_value() && idx->has_value());
        ChatStore store(*d);
        auto got = store.get("old");
        REQUIRE(got.has_value() && got->has_value());
        CHECK((**got)["title"] == Json("Old chat"));
        CHECK((**got)["branches"] == Json::object({{"x", 1}}));
        CHECK((**got)["user_id"] == Json("alice"));
        ListQuery q;
        q.user = "alice";
        auto rows = store.list(q);
        REQUIRE(rows.has_value() && rows->size() == 1U);
        const Json& row = (*rows)[0];
        CHECK(row["pinned"] == Json(false));
        CHECK(row["archived"] == Json(false));
        CHECK(row["folder"].is_null());
        CHECK(row["tags"] == Json::array());
        CHECK(row["keep"] == Json(false));
    }
    {
        auto d2 = db::Database::open(f.string());   // idempotent: nothing left to do
        REQUIRE(d2.has_value());
        auto rep = db::apply_core_schema(*d2);
        REQUIRE(rep.has_value());
        CHECK(rep->migrated.empty());
        ChatStore store(*d2);
        auto got = store.get("old");
        REQUIRE(got.has_value() && got->has_value());
        CHECK((**got)["title"] == Json("Old chat"));
    }
}

TEST(chatcore_purge_global_agent_forever_and_keep) {
    auto opened = db::Database::open(":memory:");
    REQUIRE(opened.has_value());
    db::Database& d = *opened;
    REQUIRE(db::apply_core_schema(d).has_value());
    ChatStore store(d);
    const double now = db::unix_now() + 1000 * kDay;
    auto put = [&](const std::string& sid, const std::string& agent, double updated, bool keep) {
        Json msgs = Json::array();
        msgs.push_back(Json::object({{"role", "user"}, {"content", "hi " + sid}}));
        Json chat = Json::object({{"title", sid}, {"messages", msgs}, {"agent_id", agent}, {"user_id", "owner"}});
        if (keep) chat.set("keep", 1);
        REQUIRE(store.put(sid, chat).has_value());
        REQUIRE(d.execute("UPDATE sessions SET updated=?, created=? WHERE id=?", {db::Value(updated), db::Value(updated), db::Value(sid)}).has_value());
    };
    struct Row {
        const char* sid;
        const char* agent;
        double age;
        bool keep;
    };
    for (const Row& r : {Row{"g-old", "default", 30, false}, Row{"g-new", "default", 10, false}, Row{"g-kept", "default", 400, true},
                         Row{"short-old", "short", 10, false}, Row{"short-new", "short", 3, false}, Row{"ever", "forever", 500, false}}) {
        put(r.sid, r.agent, now - r.age * kDay, r.keep);
        REQUIRE(d.insert("replies", {{"ts", db::Value(now - r.age * kDay)}, {"user_id", db::Value("owner")}, {"agent_id", db::Value(r.agent)},
                                     {"session_id", db::Value(r.sid)}})
                    .has_value());
        REQUIRE(d.insert("checkpoints", {{"session_id", db::Value(r.sid)}, {"ts", db::Value(now - r.age * kDay)}, {"path", db::Value("/x")},
                                         {"existed", db::Value(0)}})
                    .has_value());
    }
    auto counts = db::purge(d, db::PurgeOptions{.days = 28, .now = now, .agent_days = {{"short", 7}, {"forever", 0}}});
    REQUIRE(counts.has_value());
    CHECK(column_set(d, "SELECT id FROM sessions", "id") == (std::set<std::string>{"g-new", "g-kept", "short-new", "ever"}));
    std::int64_t sessions = -1;
    for (const auto& [k, v] : counts->counts)
        if (k == "sessions") sessions = v;
    CHECK_EQ(sessions, std::int64_t{2});
    CHECK(column_set(d, "SELECT session_id FROM replies", "session_id") == (std::set<std::string>{"g-new", "short-new", "ever"}));
    CHECK(column_set(d, "SELECT session_id FROM checkpoints", "session_id") ==
          (std::set<std::string>{"g-new", "g-kept", "short-new", "ever"}));
    // keep forever globally
    put("ancient", "default", now - 5000 * kDay, false);
    auto forever = db::purge(d, db::PurgeOptions{.days = 0, .now = now});
    REQUIRE(forever.has_value());
    CHECK_EQ(forever->counts[0].second, std::int64_t{0});
    auto still = store.get("ancient");
    CHECK(still.has_value() && still->has_value());
    // days=None is the built-in default window
    auto dflt = db::purge(d, db::PurgeOptions{.now = now});
    REQUIRE(dflt.has_value());
    CHECK_EQ(dflt->counts[0].second, std::int64_t{2});   // "ancient", and "ever" without its override
}

TEST(chatcore_retention_plan_reads_settings_and_agents) {
    TestApp app(options(false, "retention-ported"));
    REQUIRE(app.ok());
    auto& svc = app.services();
    auto plan = svc.find<astrala::app::RetentionPlan>();
    REQUIRE(plan != nullptr);
    REQUIRE(svc.settings().update_settings(Json::object({{"retention_days", 90}})).has_value());
    REQUIRE(svc.db().execute("INSERT INTO agents (id, owner_id, data) VALUES ('a1','owner','{\"id\": \"a1\", \"retention_days\": 7}'), "
                             "('a2','owner','{\"id\": \"a2\"}'), ('a3','owner','{\"id\": \"a3\", \"retention_days\": 0}'), "
                             "('a4','owner','{\"id\": \"a4\", \"retention_days\": 13}')")
                .has_value());
    auto p = plan->plan();
    CHECK_EQ(p.first, 90.0);
    std::sort(p.second.begin(), p.second.end());
    CHECK(p.second == (std::vector<std::pair<std::string, double>>{{"a1", 7.0}, {"a3", 0.0}}));
    // Python sets Store.settings = {"retention_days": 5} directly and expects the default 28. The C++ settings store
    // does not keep a value outside the allowed list (update_settings drops it), so 5 can only reach the plan if the
    // store holds it; whichever value the store holds, the plan must follow retention_plan's rule.
    (void)svc.settings().update_settings(Json::object({{"retention_days", 5}}));
    const Json held = svc.settings().settings()["retention_days"];
    if (held == Json(5)) CHECK_EQ(plan->plan().first, 28.0);   // not an allowed value: the default
    else CHECK_EQ(plan->plan().first, held.double_or(-1));     // 5 was not stored: the stored value stands
}
