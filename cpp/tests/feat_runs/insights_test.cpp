// feat_runs insights: port of tests/unit/test_insights.py (fixed fixtures; every aggregation on an empty database)
// plus the WP-17 checks: per-account numbers in server mode with two accounts, admin-only host views, alert
// validation and ownership, report escaping.
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>

#include "astrala/app/feature.hpp"
#include "astrala/app/services.hpp"
#include "astrala/db/database.hpp"
#include "astrala/db/json.hpp"
#include "astrala/db/schema.hpp"
#include "insights.hpp"
#include "routes.hpp"
#include "support.hpp"
#include "astrala/feat_providers/scheduler.hpp"
#include "test.hpp"
#include "http/testenv.hpp"

using namespace astrala;
using namespace astrala::feat_runs;
namespace I = astrala::feat_runs::insights;
namespace stdfs = std::filesystem;

namespace {

constexpr double MON = 1796601600.0;   // Monday 2026-12-07 00:00:00 UTC

constexpr std::string_view kExtra = R"SQL(
  CREATE TABLE IF NOT EXISTS users (id TEXT PRIMARY KEY, email TEXT, name TEXT, role TEXT, quota_tokens_day INTEGER, disabled INTEGER DEFAULT 0);
  CREATE TABLE IF NOT EXISTS api_keys (id TEXT PRIMARY KEY, user_id TEXT, name TEXT, prefix TEXT);
  CREATE TABLE IF NOT EXISTS api_requests (id INTEGER PRIMARY KEY, ts REAL, user_id TEXT, key_id TEXT, status INTEGER,
    prompt_tokens INTEGER, output_tokens INTEGER, duration_ms INTEGER);
  CREATE TABLE IF NOT EXISTS web_keys (id TEXT PRIMARY KEY, agent_id TEXT, name TEXT, prefix TEXT);
  CREATE TABLE IF NOT EXISTS feedback (id INTEGER PRIMARY KEY, ts REAL, agent_id TEXT, session_id TEXT, message_id TEXT,
    channel TEXT, end_user TEXT, rating TEXT, comment TEXT);
)SQL";

#include "../../src/feat_runs/schema.sql.inc"

struct Db {
    std::string folder;
    std::optional<db::Database> d;
    Db() {
        folder = testing::scratch_base() + std::format("/insights-{}-{}", test_pid(), counter()++);
        std::error_code ec;
        stdfs::remove_all(folder, ec);
        stdfs::create_directories(folder, ec);
        auto o = db::Database::open(folder + "/a.db");
        REQUIRE(o.has_value());
        d.emplace(std::move(*o));
        REQUIRE(db::apply_core_schema(*d).has_value());
        REQUIRE(d->script(kInsightsSchema).has_value());
        REQUIRE(d->script(kExtra).has_value());
    }
    static int& counter() {
        static int n = 0;
        return n;
    }
    db::Database& operator*() { return *d; }
    std::int64_t reply(double ts, Json kw = Json::object()) {
        Json row = Json::object({{"ts", ts}, {"user_id", "alice"}, {"agent_id", "ag"}, {"agent_name", "Agent"}, {"model", "llamacpp::org/Foo-8B-GGUF:Q4_K_M"},
                                 {"provider", "llamacpp"}, {"session_id", "s1"}, {"prompt_tokens", 100}, {"cached_tokens", 0}, {"output_tokens", 50},
                                 {"tps", 25.0}, {"prompt_tps", 200.0}, {"ttft", 1.0}, {"elapsed", 3.0}, {"tool_calls", 0}});
        for (const auto& [k, v] : kw.members()) row.set(k, v);
        return insert("replies", row);
    }
    std::int64_t insert(std::string_view table, const Json& row) {
        db::NamedParams np;
        for (const auto& [k, v] : row.members()) np.emplace_back(k, db::to_value(v).value_or(db::Value()));
        auto r = d->insert(table, np);
        REQUIRE(r.has_value());
        return *r;
    }
};

I::Range rg(double s, double e) { return I::Range{s, e, e}; }
Json ok(Result<Json> r) {
    REQUIRE(r.has_value());
    return *r;
}

}   // namespace

TEST(insights_every_aggregation_handles_empty_data) {
    Db db;
    const auto r = rg(MON, MON + 86400);
    for (auto out : {ok(I::latency(*db, r, {}, {}, {}, 0)), ok(I::heatmap(*db, r, {}, 0)), ok(I::memory_timeline(*db, r)),
                     ok(I::context_growth(*db, r, {})), ok(I::quantization(*db, r, {})), ok(I::ratings(*db, r, {}, 0)),
                     ok(I::energy_cost(*db, Json(), r, {})), ok(I::admin_usage(*db, r, 0)), ok(I::report_data(*db, MON, MON + 86400))})
        CHECK(out.truthy());
    for (auto dim : I::kTokenDims) CHECK(ok(I::tokens_by(*db, dim, r, {})).truthy());
    const auto h = rg(MON, MON + 3600);
    CHECK_EQ(ok(I::latency(*db, h, {}, {}, {}, 0))["series"].size(), 0u);
    CHECK_EQ(ok(I::heatmap(*db, h, {}, 0))["total"].int_or(-1), 0);
    CHECK_EQ(ok(I::tokens_by(*db, "model", h, {}))["rows"].size(), 0u);
    CHECK_EQ(ok(I::energy_cost(*db, Json(), h, {}))["totals"]["wh"].double_or(-1), 0.0);
}

TEST(insights_bounds_are_capped_and_ordered) {
    auto [s, e] = I::bounds(MON - 400 * 86400, MON, MON);
    CHECK_EQ(e - s, I::kMaxSpanDays * 86400);
    auto [s2, e2] = I::bounds(MON + 10, MON, MON);
    CHECK(s2 < e2);
}

TEST(insights_latency_components_queue_and_scope) {
    Db db;
    const double t = MON + 3600;
    const auto r1 = db.reply(t, Json::object({{"prompt_tokens", 300}, {"cached_tokens", 100}, {"prompt_tps", 400.0}, {"ttft", 1.0}, {"elapsed", 5.0}, {"tool_calls", 1}}));
    db.insert("tool_events", Json::object({{"ts", t + 1}, {"user_id", "alice"}, {"session_id", "s1"}, {"name", "x"}, {"ok", 1}, {"duration", 2.5}}));
    db.insert("tool_events", Json::object({{"ts", t + 2}, {"user_id", "alice"}, {"session_id", "s1"}, {"name", "y"}, {"ok", 1}, {"duration", 0.5}}));
    db.reply(t + 10, Json::object({{"ttft", 0.2}, {"elapsed", 1.2}, {"prompt_tps", Json()}}));
    db.insert("tool_events", Json::object({{"ts", t + 11}, {"user_id", "alice"}, {"session_id", "s1"}, {"name", "z"}, {"ok", 1}, {"duration", 9}}));
    db.insert("insight_model_events", Json::object({{"ts", t - 5.5}, {"action", "load"}, {"model", "llamacpp::org/Foo-8B-GGUF:Q4_K_M"}, {"seconds", 7.0}}));
    Json out = ok(I::latency(*db, rg(MON, MON + 86400), {}, {}, {}, 0));
    Json a, b;
    for (const auto& r : out["replies"].items()) (r["id"].int_or(0) == r1 ? a : b) = r;
    CHECK_EQ(a["prompt"].double_or(-1), 0.5);
    CHECK_EQ(a["first_token"].double_or(-1), 0.5);
    CHECK_EQ(a["generation"].double_or(-1), 4.0);
    CHECK_EQ(a["tools"].double_or(-1), 3.0);
    CHECK_EQ(a["load"].double_or(-1), 7.0);
    CHECK(a["queue"].is_null() && out["missing"].size() == 1 && !out["measured"]["queue"].truthy());
    CHECK(b["prompt"].is_null() && b["first_token"].double_or(-1) == 0.2 && b["load"].double_or(-1) == 0 && b["tools"].double_or(-1) == 0);
    CHECK_EQ(out["range"]["bucket"].str(), std::string("hour"));
    CHECK_EQ(out["by_model"][std::size_t{0}]["n"].int_or(0), 2);
    CHECK_EQ(out["by_model"][std::size_t{0}]["load"].double_or(0), 3.5);
    db.reply(t + 20, Json::object({{"error", "boom"}}));
    CHECK_EQ(ok(I::latency(*db, rg(MON, MON + 86400), {}, {}, {}, 0))["replies"].size(), 2u);
    // queue column, when recorded
    Db q;
    q.reply(MON + 100, Json::object({{"queue_wait", 9.0}}));
    q.insert("insight_model_events", Json::object({{"ts", MON + 100 - 3.5}, {"action", "load"}, {"model", "llamacpp::org/Foo-8B-GGUF:Q4_K_M"}, {"seconds", 6.0}}));
    Json qo = ok(I::latency(*q, rg(MON, MON + 3600), {}, {}, {}, 0));
    CHECK(qo["measured"]["queue"].truthy() && qo["missing"].size() == 0);
    CHECK_EQ(qo["replies"][std::size_t{0}]["queue"].double_or(-1), 3.0);
    // scope
    Db s;
    s.reply(MON + 10);
    s.reply(MON + 20, Json::object({{"user_id", "bob"}}));
    CHECK_EQ(ok(I::latency(*s, rg(MON, MON + 3600), std::string("bob"), {}, {}, 0))["replies"].size(), 1u);
    CHECK_EQ(ok(I::latency(*s, rg(MON, MON + 3600), std::string("carol"), {}, {}, 0))["replies"].size(), 0u);
}

TEST(insights_heatmap_time_zone_boundaries) {
    Db db;
    db.reply(MON + 30 * 60);
    db.reply(MON - 30 * 60);
    auto cell = [](const Json& o, std::size_t d, std::size_t h) { return o["replies"][d][h].int_or(-1); };
    Json utc = ok(I::heatmap(*db, rg(MON - 86400, MON + 86400), {}, 0));
    CHECK(cell(utc, 0, 0) == 1 && cell(utc, 6, 23) == 1);
    Json p1 = ok(I::heatmap(*db, rg(MON - 86400, MON + 86400), {}, 60));
    CHECK(cell(p1, 0, 1) == 1 && cell(p1, 0, 0) == 1 && p1["total"].int_or(0) == 2);
    Json m5 = ok(I::heatmap(*db, rg(MON - 86400, MON + 86400), {}, -300));
    CHECK(cell(m5, 6, 19) == 1 && cell(m5, 6, 18) == 1 && m5["max"].int_or(0) == 1 && m5["tokens"][6][19].int_or(0) == 50);
}

TEST(insights_context_growth) {
    Db db;
    db.insert("sessions", Json::object({{"id", "s1"}, {"title", "Long chat"}, {"created", MON}, {"updated", MON}, {"user_id", "alice"}}));
    for (int i = 0; i < 5; ++i) db.reply(MON + i, Json::object({{"context_used", 1000 * (i + 1)}, {"context_size", 8192}}));
    db.reply(MON + 9, Json::object({{"session_id", "s2"}, {"context_used", 50}, {"context_size", 8192}}));
    db.reply(MON + 10, Json::object({{"session_id", "s1"}, {"subagent", "research"}, {"context_used", 99999}}));
    Json out = ok(I::context_growth(*db, rg(MON - 10, MON + 100), {}));
    REQUIRE(out["chats"].size() == 2);
    const Json& c = out["chats"][std::size_t{0}];
    CHECK_EQ(c["session_id"].str(), std::string("s1"));
    CHECK_EQ(c["title"].str(), std::string("Long chat"));
    CHECK_EQ(c["peak"].int_or(0), 5000);
    CHECK_EQ(c["points"].size(), 5u);
    CHECK_EQ(c["points"][4][1].int_or(0), 5000);
    CHECK_EQ(ok(I::context_growth(*db, rg(MON - 10, MON + 100), std::string("bob")))["chats"].size(), 0u);
}

TEST(insights_tokens_by_each_dimension_and_csv) {
    Db db;
    db.reply(MON + 1, Json::object({{"channel", "wk1"}}));
    db.reply(MON + 2, Json::object({{"model", "mlx::m/Bar-4bit"}, {"provider", "mlx"}, {"agent_id", "other"}, {"agent_name", "Other"}, {"output_tokens", 4}, {"tps", 99.0}}));
    db.insert("web_keys", Json::object({{"id", "wk1"}, {"agent_id", "ag"}, {"name", "Website"}, {"prefix", "ak_"}}));
    db.insert("api_keys", Json::object({{"id", "k1"}, {"user_id", "alice"}, {"name", "Laptop"}, {"prefix", "sk_"}}));
    db.insert("api_requests", Json::object({{"ts", MON + 3}, {"user_id", "alice"}, {"key_id", "k1"}, {"status", 200}, {"prompt_tokens", 7}, {"output_tokens", 3}, {"duration_ms", 1500}}));
    db.insert("api_requests", Json::object({{"ts", MON + 3}, {"user_id", "bob"}, {"key_id", "k2"}, {"status", 500}, {"prompt_tokens", 1}, {"output_tokens", 1}, {"duration_ms", 10}}));
    const auto r = rg(MON, MON + 60);
    Json m = ok(I::tokens_by(*db, "model", r, {}))["rows"];
    CHECK(m[std::size_t{0}]["key"].str().starts_with("llamacpp"));
    CHECK_EQ(m[std::size_t{0}]["total_tokens"].int_or(0), 150);
    CHECK_EQ(m[std::size_t{0}]["avg_tps"].double_or(0), 25.0);
    CHECK(m[std::size_t{1}]["avg_tps"].is_null());
    CHECK_EQ(ok(I::tokens_by(*db, "provider", r, {}))["rows"].size(), 2u);
    Json ag = ok(I::tokens_by(*db, "agent", r, {}))["rows"];
    CHECK((ag[std::size_t{0}]["label"].str() == "Agent" && ag[std::size_t{1}]["label"].str() == "Other") ||
          (ag[std::size_t{0}]["label"].str() == "Other" && ag[std::size_t{1}]["label"].str() == "Agent"));
    Json ch = ok(I::tokens_by(*db, "channel", r, {}))["rows"];
    CHECK(ch.size() == 1 && ch[std::size_t{0}]["label"].str() == "Website (ag)");
    Json keys = ok(I::tokens_by(*db, "apikey", r, std::string("alice")))["rows"];
    REQUIRE(keys.size() == 1);
    CHECK_EQ(keys[std::size_t{0}]["label"].str(), std::string("Laptop"));
    CHECK_EQ(keys[std::size_t{0}]["total_tokens"].int_or(0), 10);
    CHECK_EQ(keys[std::size_t{0}]["seconds"].double_or(0), 1.5);
    CHECK(!I::tokens_by(*db, "user_id; DROP TABLE replies", r, {}).has_value());
    const std::string text = I::to_csv(m, I::token_cols());
    CHECK(text.starts_with("key,label,replies,prompt_tokens,cached_tokens,output_tokens,total_tokens,seconds,avg_tps\r\n"));
    Json inj = Json::array();
    inj.push_back(Json::object({{"key", "=HYPERLINK(1)"}}));
    CHECK_EQ(I::to_csv(inj, {"key"}), std::string("key\r\n'=HYPERLINK(1)\r\n"));
}

TEST(insights_parse_quant_and_groups) {
    const std::tuple<std::string_view, std::string_view, std::string_view> cases[] = {
        {"llamacpp::ggml-org/LFM3-Omni-2B-GGUF:Q4_K_M", "lfm3-omni-2b", "Q4_K_M"}, {"llamacpp::ggml-org/LFM3-Omni-2B-GGUF:Q8_0", "lfm3-omni-2b", "Q8_0"},
        {"mlx::mlx-community/LFM3-Omni-2B-4bit", "lfm3-omni-2b", "4bit"},        {"mlx::mlx-community/Qwen3-8B-8bit", "qwen3-8b", "8bit"},
        {"ollama::qwen3:8b-q4_K_M", "qwen3-8b", "Q4_K_M"},                     {"ollama::qwen3:8b", "qwen3-8b", "default"},
        {"lmstudio::foo-7b-bf16", "foo-7b", "BF16"}};
    for (auto [mid, base, q] : cases) {
        auto [b, qq] = I::parse_quant(mid);
        CHECK_EQ(b, std::string(base));
        CHECK_EQ(qq, std::string(q));
    }
    Db db;
    db.reply(MON + 1, Json::object({{"model", "llamacpp::o/Foo-8B-GGUF:Q4_K_M"}, {"tps", 40.0}, {"memory_gb", 5.0}}));
    db.reply(MON + 2, Json::object({{"model", "llamacpp::o/Foo-8B-GGUF:Q8_0"}, {"tps", 25.0}, {"memory_gb", 9.0}}));
    db.reply(MON + 3, Json::object({{"model", "ollama::other:3b"}, {"tps", 60.0}}));
    Json g = ok(I::quantization(*db, rg(MON, MON + 60), {}))["groups"];
    REQUIRE(g.size() == 2);
    CHECK_EQ(g[std::size_t{0}]["base"].str(), std::string("foo-8b"));
    CHECK_EQ(g[std::size_t{0}]["variants"][std::size_t{0}]["quant"].str(), std::string("Q4_K_M"));
    CHECK_EQ(g[std::size_t{0}]["variants"][std::size_t{1}]["memory_gb"].double_or(0), 9.0);
}

TEST(insights_ratings_series_and_ownership) {
    Db db;
    (void)(*db).execute("INSERT INTO agents (id, owner_id, data) VALUES ('ag', 'alice', '{\"name\": \"Helper\"}')");
    (void)(*db).execute("INSERT INTO agents (id, owner_id, data) VALUES ('ag2', 'bob', '{}')");
    db.insert("sessions", Json::object({{"id", "c1"}, {"model", "m1"}, {"created", MON}, {"updated", MON}}));
    const std::pair<const char*, const char*> fb[] = {{"ag", "up"}, {"ag", "up"}, {"ag", "down"}, {"ag2", "down"}};
    for (int i = 0; i < 4; ++i)
        db.insert("feedback", Json::object({{"ts", MON + 3600 * 30 + i}, {"agent_id", fb[i].first}, {"session_id", "c1"}, {"message_id", std::format("m{}", i)}, {"rating", fb[i].second}}));
    const auto r = rg(MON, MON + 3 * 86400);
    Json out = ok(I::ratings(*db, r, {}, 0));
    CHECK(out["totals"]["up"].int_or(0) == 2 && out["totals"]["down"].int_or(0) == 2 && out["range"]["bucket"].str() == "day");
    CHECK_EQ(out["series"][std::size_t{0}]["t"].double_or(0), MON + 86400);
    Json alice = ok(I::ratings(*db, r, std::string("alice"), 0));
    CHECK(alice["totals"]["up"].int_or(0) == 2 && alice["totals"]["down"].int_or(0) == 1);
    CHECK_EQ(alice["by_agent"][std::size_t{0}]["label"].str(), std::string("Helper"));
    CHECK_EQ(alice["by_agent"][std::size_t{0}]["share_up"].double_or(0), 0.667);
    CHECK_EQ(alice["by_model"][std::size_t{0}]["key"].str(), std::string("m1"));
    CHECK_EQ(ok(I::ratings(*db, r, std::string("carol"), 0))["totals"]["up"].int_or(-1), 0);
}

TEST(insights_size_class_energy_and_prefs) {
    CHECK_EQ(I::size_class("ollama::qwen3:8b"), std::string("medium"));
    CHECK_EQ(I::size_class("mlx::x/Foo-2B-4bit"), std::string("small"));
    CHECK_EQ(I::size_class("x::llama-70b"), std::string("xl"));
    CHECK_EQ(I::size_class("x::mystery"), std::string("unknown"));
    Db db;
    db.reply(MON + 1, Json::object({{"model", "ollama::qwen3:8b"}, {"provider", "ollama"}, {"elapsed", 3600.0}, {"prompt_tokens", 1000000}, {"output_tokens", 1000000}}));
    db.reply(MON + 2, Json::object({{"model", "cloud::big"}, {"provider", "cloud"}, {"elapsed", 60.0}}));
    Json out = ok(I::energy_cost(*db, Json(), rg(MON, MON + 60), {}));
    CHECK(out["estimate"].truthy() && out["prefs"]["examples"].truthy());
    for (const auto& x : out["by_model"].items()) {
        if (x["model"].str() != "ollama::qwen3:8b") continue;
        CHECK_EQ(x["wh"].double_or(0), 30.0);
        CHECK_EQ(x["electricity"].double_or(0), 0.0045);
        CHECK_EQ(x["cloud"].double_or(0), 0.75);
    }
    Json ex = Json::array();
    ex.push_back("cloud");
    auto prefs = I::clean_prefs(Json::object({{"exclude_providers", ex}, {"compare", 1}}), Json());
    REQUIRE(prefs.has_value());
    out = ok(I::energy_cost(*db, *prefs, rg(MON, MON + 60), {}));
    for (const auto& x : out["by_model"].items()) {
        if (x["model"].str() == "cloud::big") CHECK(!x["counted"].truthy() && x["saved"].is_null());
    }
    CHECK_EQ(out["compare"]["output"].double_or(0), 15.0);
    CHECK(!out["prefs"]["examples"].truthy());
    Json bads[] = {Json::object({{"watts", Json::object({{"small", -1}})}}), Json::object({{"watts", "x"}}), Json::object({{"prices", Json::array()}}),
                   Json::object({{"prices", [] { Json a = Json::array(); a.push_back(Json::object({{"name", "a"}, {"input", "x"}})); return a; }()}}),
                   Json::object({{"electricity_per_kwh", 1e9}}), Json::object({{"exclude_providers", "x"}})};
    for (const auto& b : bads) CHECK(!I::clean_prefs(b, Json()).has_value());
    CHECK_EQ(I::clean_prefs(Json::object({{"electricity_per_kwh", "abc"}}), Json()).error().message, std::string("could not convert string to float: 'abc'"));
    CHECK_EQ(I::clean_prefs(Json::object({{"electricity_per_kwh", 101}}), Json()).error().message, std::string("101 is out of range (0–100)."));
}

TEST(insights_admin_usage) {
    Db db;
    db.insert("users", Json::object({{"id", "alice"}, {"email", "a@x"}, {"role", "user"}, {"quota_tokens_day", 300}}));
    db.insert("users", Json::object({{"id", "bob"}, {"email", "b@x"}, {"role", "user"}, {"quota_tokens_day", Json()}}));
    const double now = MON + 1000;
    db.reply(now - 10);
    db.reply(now - 20, Json::object({{"error", "bad"}}));
    db.reply(now - 30, Json::object({{"user_id", "bob"}, {"channel", "wk1"}}));
    db.insert("api_keys", Json::object({{"id", "k1"}, {"user_id", "alice"}, {"name", "Laptop"}, {"prefix", "sk_"}}));
    db.insert("api_requests", Json::object({{"ts", now - 5}, {"user_id", "alice"}, {"key_id", "k1"}, {"status", 500}, {"prompt_tokens", 1}, {"output_tokens", 1}}));
    db.insert("tool_events", Json::object({{"ts", now - 5}, {"user_id", "alice"}, {"name", "t"}, {"ok", 0}}));
    Json out = ok(I::admin_usage(*db, I::Range{MON, now, now}, 1000));
    Json pa;
    for (const auto& r : out["per_user"].items()) {
        if (r["key"].str() == "alice") pa = r;
    }
    CHECK(pa["label"].str() == "a@x" && pa["errors"].int_or(0) == 1 && pa["error_rate"].double_or(0) == 0.5);
    CHECK(out["per_api_key"][std::size_t{0}]["owner"].str() == "a@x" && out["per_api_key"][std::size_t{0}]["error_rate"].double_or(0) == 1.0);
    CHECK_EQ(out["per_published_key"][std::size_t{0}]["key"].str(), std::string("wk1"));
    for (const auto& q : out["quotas"].items()) {
        if (q["key"].str() == "alice") CHECK(q["quota"].int_or(0) == 300 && q["used_24h"].int_or(0) == 300 && q["share"].double_or(0) == 1.0);
        if (q["key"].str() == "bob") CHECK(q["quota"].int_or(0) == 1000 && q["used_24h"].int_or(0) == 150);
    }
    CHECK_EQ(out["error_rates"]["tools"].double_or(0), 1.0);
    CHECK_EQ(out["error_rates"]["replies"].double_or(0), 0.333);
}

TEST(insights_alert_validation_and_evaluation) {
    CHECK(I::clean_alert(Json::object({{"kind", "error_rate_above"}, {"threshold", 5}}))->at_path({"model"}).is_null());
    const Json bads[] = {Json::object({{"kind", "nope"}, {"threshold", 1}}), Json::object({{"kind", "tps_below"}, {"threshold", 1}}),
                         Json::object({{"kind", "error_rate_above"}, {"threshold", "x"}}), Json::object({{"kind", "error_rate_above"}, {"threshold", -1}}),
                         Json::object({{"kind", "error_rate_above"}, {"threshold", 1}, {"window_hours", 0}})};
    for (const auto& b : bads) CHECK(!I::clean_alert(b).has_value());
    CHECK_EQ(I::clean_alert(Json::object({{"kind", "error_rate_above"}, {"threshold", "x"}})).error().message, std::string("threshold must be a number."));
    CHECK_EQ(I::clean_alert(Json::object({{"kind", "error_rate_above"}})).error().message, std::string("threshold must be a number."));
    Db db;
    const double now = MON + 7200;
    db.reply(now - 60, Json::object({{"tps", 10.0}}));
    db.reply(now - 50, Json::object({{"tps", 20.0}, {"error", "x"}}));
    db.reply(now - 50, Json::object({{"tps", 1.0}, {"user_id", "bob"}}));
    const std::string m = "llamacpp::org/Foo-8B-GGUF:Q4_K_M";
    auto ev = [&](Json a, I::Scope s) { return ok(I::evaluate(*db, a, s, now, db.folder)); };
    Json r = ev(Json::object({{"kind", "tps_below"}, {"model", m}, {"threshold", 16}, {"window_hours", 1}}), std::string("alice"));
    CHECK(r["firing"].truthy() && r["value"].double_or(0) == 15.0);
    CHECK_EQ(r["message"].str(), m + ": 15.0 tok/s (alert below 16)");
    r = ev(Json::object({{"kind", "tps_below"}, {"model", m}, {"threshold", 16}, {"window_hours", 1}}), std::string("carol"));
    CHECK(!r["firing"].truthy() && r["value"].is_null());
    r = ev(Json::object({{"kind", "error_rate_above"}, {"threshold", 40}, {"window_hours", 1}}), std::string("alice"));
    CHECK(r["firing"].truthy() && r["value"].double_or(0) == 50.0);
    r = ev(Json::object({{"kind", "error_rate_above"}, {"threshold", 40}, {"window_hours", 1}}), {});
    CHECK(!r["firing"].truthy() && r["value"].double_or(0) == 33.3);
    r = ev(Json::object({{"kind", "queue_wait_above"}, {"threshold", 1}, {"window_hours", 1}}), {});
    CHECK(!r["firing"].truthy() && r["value"].is_null() && r["message"].str().find("not recorded") != std::string::npos);
    r = ev(Json::object({{"kind", "disk_free_below"}, {"threshold", 1e6}, {"window_hours", 1}}), {});
    CHECK(r["firing"].truthy() && r["value"].double_or(0) > 0);
}

TEST(insights_reports_write_list_prune_path_guard_and_escaping) {
    Db db;
    db.reply(MON + 10, Json::object({{"agent_name", "A|B"}}));
    const stdfs::path folder = db.folder + "/reports";
    std::vector<std::string> names;
    int i = 0;
    for (std::string_view fmt : {"md", "json", "csv"}) {
        auto r = I::write_report(*db, folder, "daily", fmt, 10, MON + 3600 + i++, std::nullopt);
        REQUIRE(r.has_value());
        names.push_back((*r)["name"].str());
    }
    auto read = [&](const std::string& n) {
        std::ifstream f(folder / n);
        return std::string(std::istreambuf_iterator<char>(f), {});
    };
    const std::string md = read(names[0]);
    CHECK(md.starts_with("# Astrala usage report"));
    CHECK(md.find("| A/B |") != std::string::npos && md.find("A|B") == std::string::npos);   // a table cell cannot be broken
    CHECK_EQ(Json::parse(read(names[1]))->at_path({"totals", "replies"}).int_or(0), 1);
    CHECK(read(names[2]).starts_with("section,key"));
    Json listed = I::list_reports(folder);
    REQUIRE(listed.size() == 3);
    CHECK_EQ(listed[std::size_t{0}]["name"].str(), names[2]);
    CHECK_EQ(I::prune_reports(folder, 1), 2);
    CHECK_EQ(I::list_reports(folder).size(), 1u);
    std::ofstream(folder / "notes.txt") << "x";
    CHECK(!I::report_path(folder, "notes.txt").has_value());
    CHECK(!I::report_path(folder, "../a.db").has_value());
    CHECK(I::report_path(folder, names[2]).has_value());
    // A symlink with a report name is never served.
    stdfs::create_symlink(db.folder + "/a.db", folder / "astrala-report-daily-20261207-000000.md");
    CHECK(!I::report_path(folder, "astrala-report-daily-20261207-000000.md").has_value());
    Json s = *I::clean_report_schedule(Json::object({{"frequency", "weekly"}, {"keep", 3}}), Json());
    CHECK(s == Json::object({{"frequency", "weekly"}, {"format", "md"}, {"keep", 3}}));
    for (const auto& b : {Json::object({{"frequency", "hourly"}}), Json::object({{"format", "exe"}}), Json::object({{"keep", 0}})})
        CHECK(!I::clean_report_schedule(b, Json()).has_value());
}

TEST(insights_memory_timeline_and_purge) {
    Db db;
    for (int i = 0; i < 10; ++i)
        db.insert("insight_memory", Json::object({{"ts", MON + 60 * i}, {"used_gb", 10 + i}, {"total_gb", 64}, {"swap_gb", 0}, {"models_gb", 4}}));
    db.insert("insight_model_events", Json::object({{"ts", MON + 120}, {"action", "unload"}, {"model", "m"}, {"reason", "idle"}}));
    Json out = ok(I::memory_timeline(*db, rg(MON, MON + 3600)));
    CHECK(out["samples"].size() == 10 && out["events"][std::size_t{0}]["reason"].str() == "idle");
    CHECK(I::purge(*db, MON + 30 * 86400) == Json::object({{"memory", 10}, {"model_events", 1}, {"alert_state", 0}}));
}

// ------------------------------------------------------------------------------------------------ routes, two accounts
namespace {

constexpr std::string_view kUsers =
    "CREATE TABLE IF NOT EXISTS users (id TEXT PRIMARY KEY, email TEXT, name TEXT NOT NULL DEFAULT '', role TEXT NOT NULL DEFAULT 'user', "
    "disabled INTEGER NOT NULL DEFAULT 0, quota_tokens_day INTEGER);"
    "INSERT OR IGNORE INTO users (id, email, role) VALUES ('alice', 'a@x', 'user'), ('bob', 'b@x', 'user'), ('root', 'r@x', 'admin');";
const app::SchemaStep kUsersStep[] = {{kUsers, {}, {}, {}}};

class HeaderAuth final : public app::AuthService {
public:
    explicit HeaderAuth(app::Services* s) : svc_(s) {}
    Result<std::optional<app::Principal>> authenticate(const app::Context& ctx) override {
        const auto who = ctx.header("x-user");
        if (!who) return std::optional<app::Principal>{};
        auto r = svc_->db().one("SELECT id, role FROM users WHERE id=?", {db::Value(std::string(*who))});
        if (!r || !*r) return std::optional<app::Principal>{};
        app::Principal p;
        p.id = std::string((*r)->text_or("id", ""));
        p.role = (*r)->text_or("role", "") == "admin" ? app::Role::admin : app::Role::user;
        p.via = app::Via::session;
        return p;
    }
    bool credential_checks_out(const app::Context&) override { return true; }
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

private:
    app::Services* svc_;
};

}   // namespace

TEST(insights_routes_numbers_are_per_account_two_accounts) {
    app::Feature f;
    f.name = "test_users";
    f.order = -1;
    f.schema = kUsersStep;
    f.install = [](app::Routes&, app::Services& svc) { return svc.provide<app::AuthService>(std::make_shared<HeaderAuth>(&svc)); };
    testing::TestAppOptions o;
    o.features = {&f, &astrala_feature_runs(), &astrala_feature_insights()};
    o.config = Json::object({{"mode", "server"}, {"server", Json::object({{"allow_insecure_http", true}})}});
    o.name = "insights";
    testing::TestApp app(std::move(o));
    REQUIRE(app.ok());
    auto& db = app.services().db();
    const double now = app.services().clock().now();
    auto add = [&](std::string_view user, std::string_view session, std::string_view model, int out) {
        REQUIRE(db.execute("INSERT INTO replies (ts, user_id, session_id, model, provider, agent_id, agent_name, prompt_tokens, output_tokens, tps, ttft, elapsed, "
                           "context_used, context_size) VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
                           {db::Value(now - 600), db::Value(std::string(user)), db::Value(std::string(session)), db::Value(std::string(model)),
                            db::Value(std::string("llamacpp")), db::Value(std::string(user) + "-agent"), db::Value(std::string(user) + " agent"),
                            db::Value(10), db::Value(out), db::Value(20.0), db::Value(0.5), db::Value(2.0), db::Value(100), db::Value(4096)}));
        REQUIRE(db.execute("INSERT OR IGNORE INTO sessions (id, title, created, updated, user_id) VALUES (?,?,?,?,?)",
                           {db::Value(std::string(session)), db::Value(std::string(user) + " secret chat"), db::Value(now), db::Value(now), db::Value(std::string(user))}));
    };
    add("alice", "sa", "llamacpp::alice-model-7b", 40);
    add("bob", "sb", "llamacpp::bob-model-7b", 70);
    const auto as = [](std::string_view who) { return std::format("X-User: {}\r\n", who); };
    const std::string q = std::format("start={}&end={}", now - 3600, now);
    for (std::string_view path : {"tokens?dim=model&", "tokens?dim=agent&", "tokens?dim=provider&", "latency?", "context?", "quantization?", "energy?", "heatmap?",
                                  "ratings?"}) {
        for (std::string_view scope : {"", "&scope=all"}) {
            const std::string target = std::format("/api/insights/{}{}{}", path, q, scope);
            auto a = app.get(target, as("alice"));
            REQUIRE(a.status == 200);
            CHECK(a.body.find("bob") == std::string::npos);   // no session, agent, model or number of the other account
            auto b = app.get(target, as("bob"));
            CHECK(b.body.find("alice") == std::string::npos);
        }
    }
    CHECK_EQ(app.get("/api/insights/heatmap?" + q, as("alice")).json()["total"].int_or(0), 1);
    CHECK_EQ(app.get("/api/insights/heatmap?" + q + "&scope=all", as("alice")).json()["total"].int_or(0), 1);   // not an admin
    CHECK_EQ(app.get("/api/insights/heatmap?" + q + "&scope=all", as("root")).json()["total"].int_or(0), 2);
    CHECK_EQ(app.get("/api/insights/heatmap?" + q, as("root")).json()["total"].int_or(0), 0);   // an admin's own numbers by default
    auto csv = app.get("/api/insights/tokens?dim=model&format=csv&scope=all&" + q, as("alice"));
    CHECK(csv.body.find("bob") == std::string::npos && csv.body.find("alice-model") != std::string::npos);
    // Host-level views: administrators only.
    for (std::string_view p : {"/api/insights/live", "/api/insights/memory", "/api/insights/admin/usage", "/api/insights/reports", "/api/insights/reports/schedule"}) {
        auto r = app.get(p, as("alice"));
        CHECK_EQ(r.status, 403);
        CHECK_EQ(app.get(p).status, 401);
    }
    CHECK_EQ(app.get("/api/insights/admin/usage", as("root")).status, 200);
    CHECK_EQ(app.get("/api/insights/live", as("root")).status, 200);
    CHECK_EQ(app.get("/api/insights/heatmap?tz=900", as("alice")).jstr("detail"), std::string("tz must be minutes from UTC."));
    // Alerts: validation text, ownership, host kinds for admins only.
    auto bad = app.post("/api/insights/alerts", R"({"kind":"error_rate_above","threshold":"lots"})", as("alice"));
    CHECK_EQ(bad.status, 400);
    CHECK_EQ(bad.jstr("detail"), std::string("threshold must be a number."));
    CHECK_EQ(app.post("/api/insights/alerts", R"({"kind":"disk_free_below","threshold":5})", as("alice")).status, 403);
    auto mine = app.post("/api/insights/alerts", R"({"kind":"error_rate_above","threshold":1,"window_hours":2})", as("alice"));
    REQUIRE(mine.status == 200);
    const std::string aid = mine.jstr("id");
    CHECK(aid.starts_with("al_") && aid.size() == 15);
    CHECK_EQ(app.put("/api/insights/alerts/" + aid, R"({"threshold":2})", as("bob")).jstr("detail"), std::string("No such alert."));
    CHECK_EQ(app.del("/api/insights/alerts/" + aid, as("bob")).status, 404);
    CHECK_EQ(app.get("/api/insights/alerts", as("bob")).json()["alerts"].size(), 0u);
    auto checked = app.post("/api/insights/alerts/check", "", as("alice")).json()["results"];
    REQUIRE(checked.size() == 1);
    CHECK_EQ(checked[std::size_t{0}]["value"].double_or(-1), 0.0);   // alice's own replies only (no errors)
    CHECK_EQ(app.get("/api/insights/alerts/active", as("bob")).json()["active"].size(), 0u);
    CHECK_EQ(app.put("/api/insights/alerts/" + aid, R"({"threshold":3})", as("alice")).json()["threshold"].double_or(0), 3.0);
    CHECK_EQ(app.del("/api/insights/alerts/" + aid, as("alice")).status, 200);
    // Preferences are per account.
    CHECK_EQ(app.put("/api/insights/prefs", R"({"currency":"EUR"})", as("alice")).jstr("currency"), std::string("EUR"));
    CHECK_EQ(app.get("/api/insights/prefs", as("bob")).jstr("currency"), std::string("$"));
    CHECK_EQ(app.put("/api/insights/prefs", R"({"watts":"x"})", as("alice")).jstr("detail"), std::string("watts must be an object."));
    // Reports: generate, download, path guard, delete.
    auto rep = app.post("/api/insights/reports", "", as("root"));
    REQUIRE(rep.status == 200);
    const std::string name = rep.jstr("name");
    auto dl = app.get("/api/insights/reports/" + name, as("root"));
    CHECK(dl.status == 200 && dl.body.starts_with("# Astrala usage report"));
    CHECK_EQ(app.get("/api/insights/reports/..%2Fastrala.db", as("root")).status, 404);
    CHECK_EQ(app.del("/api/insights/reports/" + name, as("root")).status, 200);
    CHECK_EQ(app.get("/api/insights/reports/" + name, as("root")).jstr("detail"), std::string("No such report."));
}

namespace {
class FakeScheduler final : public feat_providers::SchedulerView {
public:
    std::vector<feat_providers::SlotInfo> slots() const override { return {}; }
    feat_providers::SchedulerLimits limits() const override { return {}; }
    int generating() const override { return 3; }
    int queued() const override { return 2; }
    Json events() const override {
        std::lock_guard lock(mu);
        return log;
    }
    void log_event(std::string_view action, std::string_view model, const Json& extra) override {
        std::lock_guard lock(mu);
        Json e = Json::object({{"t", next_t}, {"action", std::string(action)}, {"model", std::string(model)}});
        next_t += 1;
        for (const auto& [k, v] : extra.members()) e.set(k, v);
        log.push_back(std::move(e));
    }
    void add_sweeper(std::function<void(double)>) override {}
    Result<std::vector<double>> rerank(std::string_view, std::string_view, const std::vector<std::string>&, std::stop_token) override {
        return fail("unavailable", "no", 502);
    }
    mutable std::mutex mu;
    Json log = Json::array();
    double next_t = 1000;
};
}   // namespace

TEST(insights_model_events_and_live_counts_from_the_scheduler_view) {
    auto sched = std::make_shared<FakeScheduler>();
    app::Feature f;
    f.name = "test_users";
    f.order = -1;
    f.schema = kUsersStep;
    f.install = [sched](app::Routes&, app::Services& svc) -> Status {
        if (auto st = svc.provide<feat_providers::SchedulerView>(sched); !st) return st;
        return svc.provide<app::AuthService>(std::make_shared<HeaderAuth>(&svc));
    };
    testing::TestAppOptions o;
    o.features = {&f, &astrala_feature_runs(), &astrala_feature_insights()};
    o.config = Json::object({{"mode", "server"}, {"server", Json::object({{"allow_insecure_http", true}})}});
    o.name = "insights-sched";
    testing::TestApp app(std::move(o));
    REQUIRE(app.ok());
    auto& db = app.services().db();
    const double t0 = app.services().clock().now() - 100;
    sched->next_t = t0;
    sched->log_event("load", "llamacpp::m", Json::object({{"seconds", 2.5}, {"context", 8192}}));
    sched->log_event("unload", "llamacpp::m", Json::object({{"reason", "idle"}, {"verified", true}, {"freed_bytes", 123456789}}));
    CHECK_EQ(insights_persist_events(app.services()), 2);
    CHECK_EQ(insights_persist_events(app.services()), 0);   // never copied twice
    sched->log_event("load_failed", "llamacpp::n", Json::object({{"error", "bad file"}}));
    CHECK_EQ(insights_persist_events(app.services()), 1);
    auto rows = db.query("SELECT ts, action, model, seconds, reason, freed_bytes, context FROM insight_model_events ORDER BY ts");
    REQUIRE(rows.has_value());
    if (rows->size() != 3) std::fprintf(stderr, "insight_model_events rows: %zu\n", rows->size());
    REQUIRE(rows->size() == 3);
    CHECK_EQ((*rows)[0].double_or("ts", 0), t0);
    CHECK_EQ(std::string((*rows)[0].text_or("action", "")), std::string("load"));
    CHECK_EQ((*rows)[0].double_or("seconds", 0), 2.5);
    CHECK_EQ((*rows)[0].int_or("context", 0), 8192);
    CHECK_EQ(std::string((*rows)[1].text_or("reason", "")), std::string("idle"));
    CHECK_EQ((*rows)[1].int_or("freed_bytes", 0), 123456789);
    CHECK((*rows)[2].is_null("seconds"));
    // The latency view reads the copied loads.
    auto live = app.get("/api/insights/live", "X-User: root\r\n");
    REQUIRE(live.status == 200);
    CHECK_EQ(live.json()["in_flight"].int_or(-1), 3);   // manager.generating: a count
    CHECK_EQ(live.json()["queue"].int_or(-1), 2);
    CHECK_EQ(app.get("/api/insights/live", "X-User: alice\r\n").status, 403);
}
