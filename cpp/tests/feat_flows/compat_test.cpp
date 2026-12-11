// Data compatibility both ways with the Python server's flow_state rows (astrala.flows.StateStore; goldens in
// fixtures/state_python.json), including a conversation Python started that C++ continues, and a hostile row.
#include <filesystem>
#include <format>
#include <fstream>

#include "astrala/db/database.hpp"
#include "astrala/feat_flows/flows.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::feat_flows;
namespace fs = std::filesystem;

namespace {

// fixtures/state_python.json: flow_state rows astrala.flows.StateStore wrote, and what Python's load and
// clean_state(load, runnable(clean_flows(order_flows()))) printed for the first one (made once on 2026-12-10 by the
// removed state_interop.py; see docs/status/cleanup2.md).
const Json& golden() {
    static const Json g = [] {
        std::ifstream f(fs::path(ASTRALA_FLOWS_FIXTURES) / "state_python.json", std::ios::binary);
        const std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        return Json::parse(text).value_or(Json());
    }();
    return g;
}

// Stores a golden row as Python left it (the table made by the C++ schema, which equals StateStore.SCHEMA).
bool insert_golden(db::Database& d, const Json& row) {
    if (!d.script(state_schema())) return false;
    const std::vector<db::Value> args{db::Value(row["user_id"].str()), db::Value(row["session_id"].str()), db::Value(row["agent_id"].str()),
                                      db::Value(row["data"].str()), db::Value(row["updated"].double_or(0))};
    return d.execute("INSERT OR REPLACE INTO flow_state (user_id, session_id, agent_id, data, updated) VALUES (?,?,?,?,?)", args).has_value();
}

Json order_flows() {
    auto j = Json::parse(R"J([{"id": "order", "name": "Order", "trigger": {"phrases": ["order status"]}, "start": "q",
      "nodes": [{"id": "q", "type": "question", "text": "Number?", "var": "num", "entity": "number", "next": "m"},
                {"id": "m", "type": "message", "text": "Got {num} (é {global.tier})", "next": "e"},
                {"id": "e", "type": "end"}],
      "variables": [{"name": "tier", "scope": "global", "default": ""}]}])J");
    return *j;
}

}   // namespace

TEST(flows_state_rows_compatible_both_ways) {
    const fs::path dir = fs::path(ASTRALA_APP_SCRATCH) / "compat";
    fs::create_directories(dir);
    const fs::path file = dir / "state.db";
    fs::remove(file);
    const std::string flows = order_flows().dump();
    // Python wrote (non-ASCII text stored as-is, ensure_ascii=False), C++ reads
    const Json& py_row = golden()["written"];
    const std::string py_state = R"({"flow": "order", "awaiting": "q", "vars": {"x": "Zoë ✓"}, "globals": {"tier": "gold"}, "agent": null, "retries": 1, "updated": 1700000000.5})";
    {
        auto db = db::Database::open(file);
        REQUIRE(db.has_value());
        REQUIRE(insert_golden(*db, py_row));
        StateStore store(&*db);
        const Json got = store.load(*state_key("alice", "s1", false, "ag1"));
        CHECK(got == *Json::parse(py_state));
        // C++ writes the same bytes Python wrote
        REQUIRE(store.save(*state_key("bob", "s2", false, "ag1"), got, 1700000001.0).has_value());
        auto mine = db->one("SELECT data FROM flow_state WHERE user_id='bob'");
        REQUIRE(mine && *mine);
        CHECK_EQ(std::string((*mine)->text_or("data", "")), py_row["data"].str());
    }
    // So Python reads the C++ row as it read its own: load and clean_state as Python printed them
    const auto& out = golden()["read"];
    REQUIRE(out.size() >= 2);
    CHECK(*Json::parse(out[0].str()) == *Json::parse(py_state));
    const Json runnable_flows = runnable(*clean_flows(order_flows()));
    CHECK(*Json::parse(out[1].str()) == clean_state(*Json::parse(py_state), runnable_flows));
    CHECK_EQ(out[1].str(), python_json_dumps(clean_state(*Json::parse(py_state), runnable_flows)));
    CHECK(runnable_flows.contains("order"));
    CHECK(Json::parse(out[1].str())->operator[]("awaiting") == Json("q"));   // the waiting point survives both ways
}

namespace {
class TinyHost final : public FlowHost {
public:
    TinyHost() = default;
    void send(Json e) override { events.push_back(std::move(e)); }
    const Json& agent() const override { return agent_; }
    std::string agent_id() const override { return "ag1"; }
    std::string agent_name() const override { return "Shop"; }
    std::string user() const override { return "alice"; }
    std::string session_id() const override { return "s1"; }
    bool temporary() const override { return false; }
    Json channel() const override { return Json(); }
    int depth() const override { return 0; }
    std::string parent() const override { return {}; }
    bool prefix_mode() const override { return false; }
    std::string model_id() const override { return "fake::a"; }
    Json policy() const override { return Json(); }
    std::string mode() const override { return "ask"; }
    bool tools_enabled() const override { return false; }
    std::stop_token stop() const override { return {}; }
    std::vector<std::string> tool_names() override { return {}; }
    CallResult run_call(const Json&) override { return {"", true, Json()}; }
    std::optional<Json> generate(const Json&, std::int64_t, std::string_view) override { return std::nullopt; }
    Json knowledge(std::string_view) override { return Json(); }
    std::string quiet(const Json&) override { return {}; }
    Json resolve_agent(std::string_view) override { return Json(); }
    bool switch_agent(const Json&, const Json&, std::string_view, bool) override { return false; }
    void forget_topic_state() override {}
    std::string text() const {
        std::string s;
        for (const auto& e : events)
            if (e["type"] == Json("text")) s += e["text"].str();
        return s;
    }
    Json agent_;
    std::vector<Json> events;
};
}   // namespace

TEST(flows_conversation_started_in_python_continues_in_cpp) {
    const fs::path dir = fs::path(ASTRALA_APP_SCRATCH) / "compat";
    fs::create_directories(dir);
    const fs::path file = dir / "continue.db";
    fs::remove(file);
    // Python's server stopped while waiting at question q (the golden row it left)
    auto db = db::Database::open(file);
    REQUIRE(db.has_value());
    REQUIRE(insert_golden(*db, golden()["written_continue"]));
    StateStore store(&*db);
    TinyHost host;
    host.agent_ = Json::object({{"id", "ag1"}, {"name", "Shop"}, {"flows", *clean_flows(order_flows())}});
    const Json msgs = Json(Json::Array{Json::object({{"role", "user"}, {"content", "order status"}}),
                                       Json::object({{"role", "assistant"}, {"content", "Number?"}}),
                                       Json::object({{"role", "user"}, {"content", "77"}})});
    FlowRun run(host, Json::object({{"messages", msgs}, {"session_id", "s1"}}), FlowStorage{&store}, Date{2027, 3, 10});
    const bool handled = run.turn(msgs);
    if (!handled) for (const auto& e : host.events) std::fprintf(stderr, "event %s\n", e.dump().c_str());
    CHECK(handled);
    CHECK_EQ(host.text(), std::string("Got 77 (\xC3\xA9 gold)"));
    // the row C++ left (flow ended, globals kept) is stored in Python's form (json.dumps, ensure_ascii=False) and
    // reads back as Python's load + clean_state would
    auto left = db->one("SELECT data FROM flow_state WHERE user_id='alice' AND session_id='s1' AND agent_id='ag1'");
    REQUIRE(left && *left);
    const std::string data((*left)->text_or("data", ""));
    const auto parsed = Json::parse(data);
    REQUIRE(parsed.has_value());
    CHECK_EQ(data, python_json_dumps(*parsed, {.ensure_ascii = false}));
    const Json st = clean_state(store.load(*state_key("alice", "s1", false, "ag1")), runnable(*clean_flows(order_flows())));
    CHECK(st["flow"].is_null() && st["globals"] == Json::object({{"tier", "gold"}}));
}

TEST(flows_hostile_stored_state_is_cleaned) {
    const fs::path dir = fs::path(ASTRALA_APP_SCRATCH) / "compat";
    fs::create_directories(dir);
    auto db = db::Database::open(dir / "hostile.db");
    REQUIRE(db.has_value());
    (void)db->script(state_schema());
    (void)db->execute("DELETE FROM flow_state");
    StateStore store(&*db);
    for (const char* data : {"not json", "[]", "{\"flow\": 5}", "{\"flow\": \"order\", \"awaiting\": \"m\"}", "{\"vars\": 7}", "null"}) {
        (void)db->execute("INSERT OR REPLACE INTO flow_state VALUES ('alice', 's1', 'ag1', ?, 1.0)", {db::Value(std::string(data))});
        const Json raw = store.load(*state_key("alice", "s1", false, "ag1"));
        const Json st = clean_state(raw, runnable(*clean_flows(order_flows())));
        CHECK(st["flow"].is_null());
        CHECK(st["vars"].is_object());
    }
    // keys Python refuses are not stored
    CHECK(!state_key("alice", "../x", false, "ag1").has_value());
    CHECK(!state_key("alice", std::string(65, 'a'), false, "ag1").has_value());
    CHECK(!state_key("alice", "s1", true, "ag1").has_value());
    CHECK_EQ(state_key("", "s1", false, "")->user, std::string("owner"));
}
