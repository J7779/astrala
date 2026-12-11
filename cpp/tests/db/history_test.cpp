// DB.purge / DB.clear ports. Cases from tests/unit/test_retention.py plus per-agent windows and keep=1.
#include "astrala/db/database.hpp"
#include "astrala/db/history.hpp"
#include "astrala/db/schema.hpp"
#include "test_util.hpp"

using namespace astrala::db;
using astrala::db::testing::memory_db;

namespace {
constexpr double kDay = 86400;

Database core_db() {
    auto db = memory_db();
    if (!apply_core_schema(db)) throw astrala::test::Abort{};
    return db;
}

// tests/unit/test_retention.py chat(): put_session reduced to the columns retention reads.
void chat(Database& db, std::string_view sid, std::string_view user = "owner", std::string_view agent = "default",
          std::optional<double> updated = std::nullopt, bool keep = false) {
    const double t = updated.value_or(unix_now());
    auto r = db.execute("INSERT INTO sessions (id, title, agent_id, created, updated, user_id, keep) VALUES (?,?,?,?,?,?,?)",
                        {Value(sid), Value(sid), Value(agent), Value(t), Value(t), Value(user), Value(keep)});
    REQUIRE_OK(r);
}

void reply(Database& db, double ts, std::string_view user = "owner", std::string_view agent = "default",
           std::optional<std::string> sid = std::nullopt) {
    REQUIRE_OK(db.insert("replies", {{"ts", Value(ts)}, {"user_id", Value(user)}, {"agent_id", Value(agent)},
                                     {"session_id", sid ? Value(*sid) : Value()}, {"model", Value("m")}, {"output_tokens", Value(1)}}));
}

std::int64_t count(const Counts& c, std::string_view t) {
    for (const auto& [k, v] : c)
        if (k == t) return v;
    return -1;
}

bool has_session(Database& db, std::string_view sid) {
    auto r = db.one("SELECT id FROM sessions WHERE id=?", {Value(sid)});
    return r && r->has_value();
}
}   // namespace

TEST(purge_removes_only_old_rows) {
    auto db = core_db();
    const double now = unix_now() + 1000 * kDay;
    const double old = now - (kRetentionDays + 1) * kDay;
    const double recent = now - (kRetentionDays - 1) * kDay;
    chat(db, "old", "owner", "default", old);
    chat(db, "new", "owner", "default", recent);
    reply(db, old);
    reply(db, recent);
    REQUIRE_OK(db.insert("tool_events", {{"ts", Value(old)}, {"user_id", Value("owner")}, {"name", Value("x")}}));
    REQUIRE_OK(db.insert("approvals", {{"ts", Value(recent)}, {"user_id", Value("owner")}, {"tool", Value("x")}}));
    auto r = purge(db, PurgeOptions{.now = now});
    REQUIRE_OK(r);
    CHECK(count(r->counts, "sessions") == 1);
    CHECK(count(r->counts, "replies") == 1);
    CHECK(count(r->counts, "tool_events") == 1);
    CHECK(count(r->counts, "approvals") == 0);
    CHECK(r->counts.size() == 6);
    CHECK(r->counts[0].first == "sessions" && r->counts[5].first == "checkpoints");
    CHECK(!has_session(db, "old"));
    CHECK(has_session(db, "new"));
    auto ts = db.query("SELECT ts FROM replies");
    REQUIRE(ts->size() == 1);
    CHECK((*ts)[0].double_or("ts", 0) == recent);
    CHECK(r->cutoff && *r->cutoff == now - kRetentionDays * kDay);
    CHECK(count(purge(db, PurgeOptions{.now = now}).value().counts, "sessions") == 0);   // idempotent
}

TEST(purge_custom_days_keep_forever_and_keep_flag) {
    auto db = core_db();
    const double now = unix_now();
    chat(db, "two-days", "owner", "default", now - 2 * kDay);
    chat(db, "kept", "owner", "default", now - 50 * kDay, true);
    REQUIRE_OK(db.insert("checkpoints", {{"session_id", Value("two-days")}, {"ts", Value(now)}, {"path", Value("/x")}, {"existed", Value(1)}}));
    REQUIRE_OK(db.insert("checkpoints", {{"session_id", Value("kept")}, {"ts", Value(now - 50 * kDay)}, {"path", Value("/y")}, {"existed", Value(1)}}));
    REQUIRE_OK(db.insert("downloads", {{"ts", Value(now - 5 * kDay)}, {"repo", Value("r")}}));
    auto forever = purge(db, PurgeOptions{.days = 0, .now = now});
    REQUIRE_OK(forever);
    CHECK(!forever->cutoff);
    CHECK(count(forever->counts, "sessions") == 0);
    auto r = purge(db, PurgeOptions{.days = 1, .now = now});
    REQUIRE_OK(r);
    CHECK(count(r->counts, "sessions") == 1);
    CHECK(count(r->counts, "downloads") == 1);
    CHECK(count(r->counts, "checkpoints") == 1);   // the gone session's checkpoint; the kept session's stays
    CHECK(has_session(db, "kept"));
    CHECK(db.one("SELECT COUNT(*) n FROM checkpoints").value()->int_or("n", 0) == 1);
}

TEST(purge_per_agent_windows) {
    auto db = core_db();
    const double now = unix_now();
    chat(db, "a-old", "owner", "a", now - 10 * kDay);
    chat(db, "b-old", "owner", "b", now - 10 * kDay);
    chat(db, "g-old", "owner", "default", now - 10 * kDay);
    reply(db, now - 10 * kDay, "owner", "a");
    reply(db, now - 10 * kDay, "owner", "b");
    reply(db, now - 10 * kDay, "owner", "default");
    REQUIRE_OK(db.insert("replies", {{"ts", Value(now - 10 * kDay)}}));   // agent_id NULL: global window
    REQUIRE_OK(db.insert("checkpoints", {{"session_id", Value("b-old")}, {"ts", Value(now - 10 * kDay)}, {"path", Value("/b")}, {"existed", Value(0)}}));
    // global 5 days; agent a: 30 days; agent b: forever (duplicate key: the last value wins)
    auto r = purge(db, PurgeOptions{.days = 5, .now = now, .agent_days = {{"a", 30}, {"b", 1}, {"b", 0}}});
    REQUIRE_OK(r);
    CHECK(has_session(db, "a-old"));
    CHECK(has_session(db, "b-old"));
    CHECK(!has_session(db, "g-old"));
    CHECK(count(r->counts, "replies") == 2);       // "default" and the NULL agent
    CHECK(count(r->counts, "checkpoints") == 0);   // b's checkpoint is protected by its override
}

TEST(clear_is_per_user) {
    auto db = core_db();
    const double now = unix_now();
    for (std::string u : {"alice", "bob"}) {
        chat(db, u + "-1", u);
        chat(db, u + "-2", u, "ag");
        reply(db, now, u);
        reply(db, now, u, "ag");
    }
    REQUIRE_OK(db.insert("checkpoints", {{"session_id", Value("bob-1")}, {"ts", Value(now)}, {"path", Value("/p")}, {"existed", Value(1)}}));
    auto c = clear(db, std::nullopt, std::string("bob"));
    REQUIRE_OK(c);
    CHECK(count(*c, "sessions") == 2);
    CHECK(count(*c, "replies") == 2);
    CHECK(c->size() == 4);   // Python's user branch returns sessions + HISTORY_TABLES
    CHECK(has_session(db, "alice-1") && has_session(db, "alice-2") && !has_session(db, "bob-1"));
    CHECK(db.one("SELECT COUNT(*) n FROM checkpoints").value()->int_or("n", -1) == 0);
    CHECK(db.one("SELECT COUNT(*) n FROM replies WHERE user_id='alice'").value()->int_or("n", 0) == 2);
    auto c2 = clear(db, std::string("ag"), std::string("alice"));
    REQUIRE_OK(c2);
    CHECK(count(*c2, "sessions") == 1);
    CHECK(has_session(db, "alice-1") && !has_session(db, "alice-2"));
    auto c3 = clear(db, std::string("default"));
    REQUIRE_OK(c3);
    CHECK(count(*c3, "sessions") == 1);
    auto all = clear(db, std::nullopt);
    REQUIRE_OK(all);
    CHECK(all->size() == 6);
    CHECK(db.one("SELECT COUNT(*) n FROM sessions").value()->int_or("n", -1) == 0);
    CHECK(count(clear(db, std::string("")).value(), "downloads") == 0);   // "" agent = everything, as Python's `if agent:`
}
