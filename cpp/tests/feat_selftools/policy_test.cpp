// execute(): validation, gate, approval (Ask / Plan / Auto, no approver, always), mutation limits, audit rows and
// their redaction, "try" confirmation, check_before_start, key model restrictions (AG-8), unattended test messages
// (AG-3), the marker-secret sweep over every tool, and a fixed-seed mutation loop over every tool's argument parser.
// The app's routes are a recording FakeRouteCaller here; isolation_test.cpp drives the real route handlers.
#include <random>
#include <thread>

#include "astrala/db/database.hpp"
#include "astrala/db/json.hpp"
#include "astrala/feat_runs/runs.hpp"
#include "astrala/feat_studiotest/api.hpp"
#include "st_support.hpp"
#include "test.hpp"

using namespace astrala;
namespace st = astrala::feat_selftools;
using sttest::FakeRouteCaller;
using sttest::FakeRun;

namespace {

constexpr std::string_view kMarker = "sk-SELFTOOLS-MARKER-7f3a9c";

struct Env {
    sttest::AppSet set;
    FakeRouteCaller* routes = nullptr;
    app::Services& svc() { return set.app->services(); }
};
Env make(bool server, std::string name) {
    {   // the stand-in limiter has no window: every test starts with empty buckets
        std::lock_guard l(sttest::accounts().mu);
        sttest::accounts().hits.clear();
    }
    Env e{sttest::make_app(server, {}, std::move(name), false)};
    e.routes = dynamic_cast<FakeRouteCaller*>(e.set.caller.get());
    if (auto s = st::state_of(e.svc())) s->feature_loaded = [](std::string_view) { return true; };
    return e;
}
void all_on(app::Services& svc, std::string_view uid, bool destructive = false) {
    Json lv = Json::object();
    for (const auto& a : st::kAreas) lv.set(a.key, "write");
    (void)st::save_prefs(svc.db(), uid, &lv, &lv, destructive, svc.clock().now());
}
std::pair<bool, std::string> run_tool(app::Services& svc, const app::Principal& p, std::string_view via, std::string_view name,
                                      const Json& args, app::RunContext* ctx = nullptr, bool confirmed = true) {
    st::Caller c{.svc = &svc, .p = p, .via = std::string(via), .ctx = ctx, .confirmed = confirmed};
    return st::execute(c, name, args);
}
Json audit_all(app::Services& svc) {
    auto rows = svc.db().query("SELECT * FROM selftools_audit ORDER BY id", {});
    return rows ? db::to_json(*rows).value_or(Json::array()) : Json::array();
}
FakeRouteCaller::Reply ok(Json v) { return {true, std::move(v), {}}; }
void mark(app::Services& svc, FakeRun& run, std::string_view tool) {
    st::state_of(svc)->with_run(&run, [&](st::RunState& r) { r.pending.emplace_back(std::string(tool), std::string()); });
}

// A StudioTest that records how it was called and answers with a short scripted run.
class FakeQueue final : public app::EventQueue {
public:
    std::deque<Json> q;
    bool push(app::Event e) override {
        q.push_back(std::move(e));
        return true;
    }
    std::optional<app::Event> pop(std::chrono::milliseconds, std::stop_token) override {
        if (q.empty()) return std::nullopt;
        Json e = std::move(q.front());
        q.pop_front();
        return e;
    }
    void close() noexcept override {}
};
class FakeHandle final : public app::RunHandle {
public:
    std::string id = "r1";
    FakeQueue queue;
    const std::string& request_id() const noexcept override { return id; }
    app::EventQueue& events() noexcept override { return queue; }
    void request_stop() noexcept override {}
};
class FakeStudioTest final : public feat_studiotest::StudioTest {
public:
    std::mutex mu;
    std::vector<std::tuple<std::string, std::string, bool>> calls;   // principal, agent, unattended
    std::expected<std::unique_ptr<app::RunHandle>, app::HttpError> test_chat(const app::Principal& p, std::string_view agent_id, Json,
                                                                            bool unattended) override {
        {
            std::lock_guard l(mu);
            calls.emplace_back(p.id, std::string(agent_id), unattended);
        }
        auto h = std::make_unique<FakeHandle>();
        (void)h->queue.push(Json::object({{"type", "text"}, {"text", "hello " + std::string(kMarker)}}));
        (void)h->queue.push(Json::object({{"type", "trace"}, {"trace", Json::object({{"model", "m1"}})}}));
        (void)h->queue.push(Json::object({{"type", "done"}}));
        return h;
    }
    std::optional<Json> guardrails(std::string_view) override { return std::nullopt; }
};

Json agent_row(std::string id, std::string owner, std::string model = "m1") {
    return Json::object({{"id", id}, {"name", "Agent " + id}, {"owner_id", owner}, {"model", model}, {"tools", Json::array()},
                         {"topics", Json::array()}, {"knowledge", Json::array()}, {"instructions", "secret " + std::string(kMarker)}});
}

}   // namespace

TEST(settings_validate_exactly_as_python) {
    auto e = make(false, "settings");
    REQUIRE(e.set.app->ok());
    auto& db = e.svc().db();
    const Json bad = Json::object({{"agents", "everything"}});
    auto r = st::save_prefs(db, "owner", &bad, nullptr, std::nullopt, 1.0);
    REQUIRE(!r);
    CHECK_EQ(r.error().message, "'app' must map areas (agents, knowledge, testing, versions, automation, models, chats, memory, app, "
                                "create) to off, read or write.");
    auto caps = st::save_role_caps(db, Json::object({{"user", Json::object({{"nope", "write"}})}}));
    REQUIRE(!caps);
    CHECK_EQ(caps.error().message, "Unknown role, area or level.");
    auto caps2 = st::save_role_caps(db, Json("x"));
    REQUIRE(!caps2);
    CHECK_EQ(caps2.error().message, "Send {role: {area: level}}.");
    auto l1 = st::save_limits(db, Json::object({{"per_run", 0}}));
    REQUIRE(!l1);
    CHECK_EQ(l1.error().message, "per_run: a whole number from 1 to 100.");
    auto l2 = st::save_limits(db, Json::object({{"bogus", 3}}));
    REQUIRE(!l2);
    CHECK_EQ(l2.error().message, "Unknown limit bogus.");
    auto l3 = st::save_limits(db, Json::object({{"per_run", true}}));
    CHECK(!l3);   // bool is not a whole number here
    // stored values: Python's JSON text
    const Json good = Json::object({{"memory", "write"}});
    REQUIRE(st::save_prefs(db, "owner", &good, nullptr, true, 5.0).has_value());
    auto row = db.one("SELECT app, mcp_destructive FROM selftools_prefs WHERE user_id='owner'", {});
    REQUIRE(row && *row);
    CHECK(st::prefs(db, "owner")["app"]["memory"] == Json("write"));
    CHECK(st::prefs(db, "owner")["mcp_destructive"].truthy());
}

TEST(execute_validates_gates_confirms_and_audits_argument_names_only) {
    auto e = make(true, "exec-server");
    REQUIRE(e.set.app->ok());
    auto& svc = e.svc();
    const auto user = sttest::person("x_user", app::Role::user);
    const auto builder = sttest::person("x_builder", app::Role::builder);
    // unknown tool: not audited
    CHECK_EQ(run_tool(svc, builder, "try", "astrala_nope", Json::object()).second, "Unknown management tool: astrala_nope");
    // validation (Python's text), audited as refused with the argument NAMES only
    auto v = run_tool(svc, builder, "try", "astrala_agent_get", Json::object({{"agent", 5}, {"token", std::string(kMarker)}}));
    CHECK(!v.first);
    CHECK_EQ(v.second, "arguments.agent must be text.");
    // role refusal (user may not create agents)
    auto r = run_tool(svc, user, "try", "astrala_agent_create", Json::object({{"name", "x"}}));
    CHECK(!r.first);
    CHECK_EQ(r.second, "Your role may not use this management tool.");
    CHECK(e.routes->calls.empty());
    // try without confirmation
    e.routes->script["GET /api/agents/ag_1"] = ok(agent_row("ag_1", "x_builder"));
    auto c = run_tool(svc, builder, "try", "astrala_agent_update", Json::object({{"agent", "ag_1"}, {"changes", Json::object({{"name", "n"}})}}),
                      nullptr, false);
    CHECK_EQ(c.second, "Confirm the change first.");
    const Json rows = audit_all(svc);
    CHECK_EQ(rows.size(), std::size_t{3});
    const std::string dumped = rows.dump();
    CHECK(dumped.find(kMarker) == std::string::npos);
    CHECK_EQ(rows[0]["outcome"].str(), "refused");
    CHECK_EQ(rows[1]["outcome"].str(), "refused");   // gate refusals raise Refused
    CHECK_EQ(rows[2]["outcome"].str(), "refused");
    CHECK_EQ(rows[2]["target"].str(), "ag_1");
    CHECK_EQ(rows[2]["summary"].str(), "Change an agent (agent; changes: name) - Confirm the change first.");
}

TEST(approval_in_ask_plan_auto_and_without_an_approver) {
    auto e = make(false, "approval");
    REQUIRE(e.set.app->ok());
    auto& svc = e.svc();
    const auto& owner = app::local_owner();
    all_on(svc, "owner");
    e.routes->script["POST /api/workspace/memory"] = ok(Json::object({{"id", 7}}));
    e.routes->script["GET /api/agents/ag_2"] = ok(agent_row("ag_2", "owner"));
    e.routes->script["DELETE /api/agents/ag_2"] = ok(Json::object({{"ok", true}}));
    const Json mem = Json::object({{"text", "remember"}});
    {   // Ask, no card possible (not inside a loop call): refused, the route never called
        FakeRun run;
        run.p = owner;
        auto r = run_tool(svc, owner, "tool", "astrala_memory_add", mem, &run);
        CHECK_EQ(r.second, "Nobody can approve this change here.");
        CHECK(e.routes->calls.empty());
        st::state_of(svc)->end_run(&run);
    }
    {   // Ask with a card: allowed once, the notice and the card carry Python's texts; denied -> declined
        FakeRun run;
        run.p = owner;
        mark(svc, run, "astrala_memory_add");
        auto r = run_tool(svc, owner, "tool", "astrala_memory_add", mem, &run);
        CHECK(r.first);
        CHECK_EQ(r.second, R"({"memory":7})");
        REQUIRE(run.asked.size() == 1);
        CHECK_EQ(run.asked[0]["summary"].str(), "remember \"remember\"");
        CHECK_EQ(run.sent[0]["message"].str(), "Approval needed - Remember something: remember \"remember\"");
        run.answer = "deny";
        mark(svc, run, "astrala_memory_add");
        auto d = run_tool(svc, owner, "tool", "astrala_memory_add", mem, &run);
        CHECK_EQ(d.second, "The user declined this change.");
        // "always": the next call needs no card, but an always-ask tool still asks every time
        run.answer = "always";
        mark(svc, run, "astrala_memory_add");
        CHECK(run_tool(svc, owner, "tool", "astrala_memory_add", mem, &run).first);
        CHECK(run_tool(svc, owner, "tool", "astrala_memory_add", mem, &run).first);
        CHECK_EQ(run.asked.size(), std::size_t{3});
        auto del = run_tool(svc, owner, "tool", "astrala_agent_delete", Json::object({{"agent", "ag_2"}}), &run);
        CHECK_EQ(del.second, "Nobody can approve this change here.");
        st::state_of(svc)->end_run(&run);
    }
    {   // Plan: read-only
        FakeRun run;
        run.p = owner;
        run.mode_ = "plan";
        mark(svc, run, "astrala_memory_add");
        CHECK_EQ(run_tool(svc, owner, "tool", "astrala_memory_add", mem, &run).second,
                 "Plan mode is read-only: describe this change in the plan instead.");
        st::state_of(svc)->end_run(&run);
    }
    {   // Auto: plain changes run without a card; always-ask tools still need one
        FakeRun run;
        run.p = owner;
        run.mode_ = "auto";
        CHECK(run_tool(svc, owner, "tool", "astrala_memory_add", mem, &run).first);
        CHECK(run.asked.empty());
        CHECK_EQ(run_tool(svc, owner, "tool", "astrala_agent_delete", Json::object({{"agent", "ag_2"}}), &run).second,
                 "Nobody can approve this change here.");
        mark(svc, run, "astrala_agent_delete");
        CHECK(run_tool(svc, owner, "tool", "astrala_agent_delete", Json::object({{"agent", "ag_2"}}), &run).first);
        CHECK_EQ(run.asked.size(), std::size_t{1});
        CHECK(run.asked[0]["every_time"].truthy());
        st::state_of(svc)->end_run(&run);
    }
    {   // an agent cannot delete itself
        FakeRun run;
        run.p = owner;
        run.mode_ = "auto";
        run.aid = "ag_2";
        mark(svc, run, "astrala_agent_delete");
        CHECK_EQ(run_tool(svc, owner, "tool", "astrala_agent_delete", Json::object({{"agent", "ag_2"}}), &run).second,
                 "An agent cannot delete itself.");
        st::state_of(svc)->end_run(&run);
    }
    auto ap = svc.db().query("SELECT decision FROM approvals ORDER BY rowid", {});
    REQUIRE(ap.has_value());
    CHECK(db::to_json(*ap).value_or(Json::array()).size() >= 5);
}

TEST(mutation_limits_per_run_per_minute_and_creates_per_day) {
    auto e = make(false, "limits");
    REQUIRE(e.set.app->ok());
    auto& svc = e.svc();
    const auto& owner = app::local_owner();
    all_on(svc, "owner");
    e.routes->script["POST /api/workspace/memory"] = ok(Json::object({{"id", 1}}));
    e.routes->script["POST /api/agents"] = ok(Json::object({{"id", "new1"}, {"name", "n"}, {"permission_mode", "ask"}}));
    e.routes->script["GET /api/models"] = ok(Json::array());
    REQUIRE(st::save_limits(svc.db(), Json::object({{"per_run", 2}, {"per_minute", 200}, {"creates_per_day", 2}})).has_value());
    FakeRun run;
    run.p = owner;
    run.mode_ = "auto";
    const Json mem = Json::object({{"text", "x"}});
    CHECK(run_tool(svc, owner, "tool", "astrala_memory_add", mem, &run).first);
    CHECK(run_tool(svc, owner, "tool", "astrala_memory_add", mem, &run).first);
    CHECK_EQ(run_tool(svc, owner, "tool", "astrala_memory_add", mem, &run).second,
             "At most 2 changes per run. Ask the person to continue in a new message.");
    st::state_of(svc)->end_run(&run);
    // creates per day, counted from the audit
    CHECK(run_tool(svc, owner, "try", "astrala_agent_create", Json::object({{"name", "a"}})).first);
    CHECK(run_tool(svc, owner, "try", "astrala_agent_create", Json::object({{"name", "b"}})).first);
    CHECK_EQ(run_tool(svc, owner, "try", "astrala_agent_create", Json::object({{"name", "c"}})).second,
             "At most 2 agents / knowledge bases created by tools per day.");
    // per minute through the auth limiter bucket "selftools:<id>"
    REQUIRE(st::save_limits(svc.db(), Json::object({{"per_minute", 1}})).has_value());
    {
        std::lock_guard l(sttest::accounts().mu);
        sttest::accounts().hits["selftools:owner"] = 1;
    }
    CHECK_EQ(run_tool(svc, owner, "try", "astrala_memory_add", mem).second, "At most 1 changes per minute. Wait a moment.");
    {
        std::lock_guard l(sttest::accounts().mu);
        sttest::accounts().hits.erase("selftools:owner");
    }
}

TEST(check_before_start_is_consulted_before_runs_generations_and_loads) {
    auto e = make(false, "before-start");
    REQUIRE(e.set.app->ok());
    auto& svc = e.svc();
    std::vector<std::string> kinds;
    std::mutex mu;
    svc.add_before_start([&](std::string_view kind, const Json&) -> std::optional<app::Refusal> {
        std::lock_guard l(mu);
        kinds.emplace_back(kind);
        return app::Refusal{403, "Licence: no more today."};
    });
    const auto& owner = app::local_owner();
    e.routes->script["GET /api/agents/ag_3"] = ok(agent_row("ag_3", "owner"));
    auto st = std::make_shared<FakeStudioTest>();
    REQUIRE(svc.provide<feat_studiotest::StudioTest>(st).has_value());
    for (auto [tool, args] : std::initializer_list<std::pair<std::string_view, Json>>{
             {"astrala_model_load", Json::object({{"model", "m1"}})},
             {"astrala_image_generate", Json::object({{"prompt", "cat"}})},
             {"astrala_music_generate", Json::object({{"caption", "hi"}})},
             {"astrala_video_generate", Json::object({{"prompt", "hi"}})},
             {"astrala_test_suite_run", Json::object({{"suite", "s1"}})},
             {"astrala_schedule_run", Json::object({{"schedule_id", "s1"}})},
             {"astrala_trigger_run", Json::object({{"trigger", "t1"}})},
             {"astrala_test_message", Json::object({{"agent", "ag_3"}, {"message", "hi"}})}}) {
        auto r = run_tool(svc, owner, "try", tool, args);
        CHECK(!r.first);
        CHECK_EQ(r.second, "Licence: no more today.");
    }
    CHECK_EQ(kinds.size(), std::size_t{8});
    for (const auto& c : e.routes->calls) CHECK(c.method == "GET");   // nothing was started
    CHECK(st->calls.empty());
}

TEST(test_message_is_unattended_and_api_keys_are_held_to_their_models) {
    auto e = make(true, "ag3-ag8");
    REQUIRE(e.set.app->ok());
    auto& svc = e.svc();
    auto studio = std::make_shared<FakeStudioTest>();
    REQUIRE(svc.provide<feat_studiotest::StudioTest>(studio).has_value());
    const auto b = sttest::person("k_builder", app::Role::builder);
    all_on(svc, b.id, false);
    e.routes->script["GET /api/agents/ag_m1"] = ok(agent_row("ag_m1", b.id, "m1"));
    e.routes->script["GET /api/agents/ag_m2"] = ok(agent_row("ag_m2", b.id, "m2"));
    e.routes->script["POST /api/models/load"] = ok(Json::object({{"model", "m2"}}));
    {
        std::lock_guard l(sttest::accounts().mu);
        sttest::accounts().keys["key1"] = Json::object({{"id", "key1"}, {"models", Json(Json::Array{Json("m1")})}});
    }
    // In the app ("try"): the nested run is unattended (AG-3)
    auto r = run_tool(svc, b, "try", "astrala_test_message", Json::object({{"agent", "ag_m1"}, {"message", "hi"}}));
    CHECK(r.first);
    REQUIRE(studio->calls.size() == 1);
    CHECK(std::get<2>(studio->calls[0]));
    CHECK(r.second.find(kMarker) == std::string::npos);   // the reply is redacted
    // Over MCP with a key limited to m1: m1 runs (unattended), m2 is refused before anything starts (AG-8)
    app::Principal k = b;
    k.via = app::Via::api_key;
    k.key = app::KeyScope{};
    k.key->key_id = "key1";
    st::Caller mc{.svc = &svc, .p = k, .via = "mcp", .key_id = "key1", .key_models = {"m1"}};
    CHECK(st::execute(mc, "astrala_test_message", Json::object({{"agent", "ag_m1"}, {"message", "hi"}})).first);
    CHECK(std::get<2>(studio->calls.back()));
    auto m2 = st::execute(mc, "astrala_test_message", Json::object({{"agent", "ag_m2"}, {"message", "hi"}}));
    CHECK_EQ(m2.second, "This API key may not use that model.");
    CHECK_EQ(studio->calls.size(), std::size_t{2});
    // model routes through any tool: the load route checks the key's models before the handler
    auto load = st::execute(mc, "astrala_model_load", Json::object({{"model", "m2"}}));
    CHECK(!load.first);
    // a key with no readable row is held to nothing
    st::Caller lost{.svc = &svc, .p = k, .via = "mcp", .key_id = "gone"};
    CHECK_EQ(st::execute(lost, "astrala_test_message", Json::object({{"agent", "ag_m1"}, {"message", "hi"}})).second,
             "This API key may not use that model.");
    for (const auto& c : e.routes->calls) CHECK(!(c.method == "POST" && c.path == "/api/models/load"));
}

TEST(marker_secret_never_appears_in_any_tool_result_or_audit_row) {
    auto e = make(false, "marker");
    REQUIRE(e.set.app->ok());
    auto& svc = e.svc();
    all_on(svc, "owner", true);
    auto studio = std::make_shared<FakeStudioTest>();
    REQUIRE(svc.provide<feat_studiotest::StudioTest>(studio).has_value());
    // Every route answers with the marker in every field a tool reads.
    const std::string m(kMarker);
    Json everything = Json::object();
    for (std::string_view k : {"id", "name", "title", "description", "text", "content", "model", "url", "status", "detail", "reply",
                               "prompt", "schedule", "instructions", "theme", "default_model", "version", "app", "mode", "error"})
        everything.set(k, m);
    Json list = Json(Json::Array{everything});
    for (std::string_view k : {"agents", "chats", "messages", "memories", "prompts", "projects", "schedules", "triggers", "tools", "servers",
                               "suites", "results", "sources", "topics", "knowledge", "images", "items", "videos", "models", "loaded",
                               "flows", "versions"})
        everything.set(k, list);
    everything.set("id", "ag_mark");
    everything.set("owner_id", "owner");
    std::size_t runs = 0;
    for (const auto& t : st::catalogue()) {
        Json args = Json::object();
        for (const auto& r : t.required) {
            const Json& sch = t.props[r];
            if (sch["type"] == Json("integer")) args.set(r, sch["minimum"].truthy() ? sch["minimum"] : Json(1));
            else if (sch["type"] == Json("array")) args.set(r, Json::array());
            else if (sch["type"] == Json("object")) args.set(r, Json::object({{"name", "x"}}));
            else if (sch.contains("enum")) args.set(r, sch["enum"][0]);
            else args.set(r, r == "url" ? Json("https://example.com/") : Json("ag_mark"));
        }
        // Answer every call this tool makes with the marker-laden body.
        e.routes->script.clear();
        e.routes->calls.clear();
        for (int pass = 0; pass < 6; ++pass) {
            (void)run_tool(svc, app::local_owner(), "try", t.name, args);
            bool added = false;
            for (const auto& c : e.routes->calls) {
                const std::string key = c.method + " " + c.path;
                if (!e.routes->script.contains(key)) {
                    e.routes->script[key] = ok(everything);
                    added = true;
                }
            }
            e.routes->calls.clear();
            if (!added) break;
        }
        auto [okv, text] = run_tool(svc, app::local_owner(), "try", t.name, args);
        ++runs;
        if (text.find(kMarker) != std::string::npos) std::fprintf(stderr, "  leak: %s: %s\n", t.name.c_str(), text.substr(0, 300).c_str());
        CHECK(text.find(kMarker) == std::string::npos);
    }
    CHECK_EQ(runs, std::size_t{72});
    CHECK(audit_all(svc).dump().find(kMarker) == std::string::npos);
}

TEST(hostile_arguments_fixed_seed_mutation_loop_over_every_tool) {
    auto e = make(false, "fuzz");
    REQUIRE(e.set.app->ok());
    auto& svc = e.svc();
    all_on(svc, "owner", true);
    std::mt19937_64 rng(0x5e1f7001);
    auto pick = [&](std::size_t n) { return static_cast<std::size_t>(rng() % n); };
    const std::vector<Json> atoms{Json(), Json(true), Json(0), Json(-1), Json(1e308), Json(std::int64_t{1} << 62), Json(""), Json("../../etc"),
                                  Json(std::string(70000, 'a')), Json("a\x01b"), Json("é😀"), Json("ag_1"), Json::array(), Json::object(),
                                  Json(std::string("\0nul", 4)), Json("%2e%2e"), Json("/api/auth/keys"), Json(0.5), Json(-0.0)};
    auto rand_value = [&](auto& self, int depth) -> Json {
        const std::size_t k = pick(depth > 3 ? 1 : 4);
        if (k == 0 || depth > 3) return atoms[pick(atoms.size())];
        if (k == 1) {
            Json a = Json::array();
            for (std::size_t i = 0, n = pick(5); i < n; ++i) a.push_back(self(self, depth + 1));
            return a;
        }
        Json o = Json::object();
        for (std::size_t i = 0, n = pick(5); i < n; ++i) o.set(std::format("k{}", pick(6)), self(self, depth + 1));
        return o;
    };
    std::size_t n = 0, accepted = 0;
    for (int iter = 0; iter < 3000; ++iter) {
        const auto& t = st::catalogue()[pick(st::catalogue().size())];
        Json args = Json::object();
        std::vector<std::string> keys;
        for (const auto& [k, v] : t.props.members()) keys.push_back(k);
        for (const auto& k : keys)
            if (pick(2) == 0) args.set(k, rand_value(rand_value, 0));
        if (pick(4) == 0) args.set("extra", rand_value(rand_value, 0));
        const Json input = pick(20) == 0 ? rand_value(rand_value, 0) : args;
        auto v = st::validate(t.input_schema(), input);
        if (v) {
            ++accepted;
            CHECK(v->is_object());
        } else {
            CHECK(!v.error().message.empty());
        }
        auto [okv, text] = run_tool(svc, app::local_owner(), "try", t.name, input);
        CHECK(text.size() <= 8000 * 4 + 64);
        ++n;
    }
    CHECK_EQ(n, std::size_t{3000});
    CHECK(accepted > 50);
    // whatever a route answered, no path left the id rules
    for (const auto& c : e.routes->calls) {
        CHECK(c.path.find("..") == std::string::npos);
        CHECK(c.path.find('%') == std::string::npos);
        CHECK(c.path.size() <= 500);
    }
}

TEST(concurrent_tool_calls_from_several_accounts) {
    auto e = make(true, "concurrent");
    REQUIRE(e.set.app->ok());
    auto& svc = e.svc();
    REQUIRE(st::save_limits(svc.db(), Json::object({{"per_minute", 200}, {"per_run", 100}})).has_value());
    std::vector<app::Principal> people;
    for (int i = 0; i < 4; ++i) {
        people.push_back(sttest::person(std::format("cc_{}", i), app::Role::admin));   // the fake app has no workspace POLICY rule: admin-only
        all_on(svc, people.back().id);
    }
    e.routes->script["POST /api/workspace/memory"] = ok(Json::object({{"id", 1}}));
    e.routes->script["GET /api/agents"] = ok(Json::object({{"agents", Json::array()}}));
    std::atomic<int> oks{0};
    {
        std::vector<std::jthread> threads;
        for (std::size_t i = 0; i < people.size(); ++i) {
            threads.emplace_back([&, i] {
                FakeRun run;
                run.p = people[i];
                run.mode_ = "auto";
                for (int k = 0; k < 25; ++k) {
                    auto r = run_tool(svc, people[i], "tool", "astrala_memory_add", Json::object({{"text", "x"}}), &run);
                    if (r.first) ++oks;
                    else if (k == 0) std::fprintf(stderr, "  %s: %s\n", people[i].id.c_str(), r.second.c_str());
                    if (run_tool(svc, people[i], "try", "astrala_agent_list", Json::object()).first) ++oks;
                    (void)st::mcp_tools(svc, people[i]);
                    (void)st::in_app_block(svc, &run, *st::find_tool("astrala_agent_get"));
                }
                st::state_of(svc)->end_run(&run);
            });
        }
    }
    CHECK_EQ(oks.load(), 200);
    auto n = svc.db().one("SELECT COUNT(*) n FROM selftools_audit", {});
    REQUIRE(n && *n);
    CHECK_EQ((*n)->find("n")->as_int().value_or(0), std::int64_t{200});
}

TEST(background_runs_never_get_management_tools) {
    auto e = make(false, "background");
    REQUIRE(e.set.app->ok());
    auto& svc = e.svc();
    all_on(svc, "owner");
    struct Runs final : public feat_runs::RunsApi {
        Result<std::string> start_api(std::string_view, const Json&) override { return fail("unavailable", "no", 503); }
        bool session_busy(std::string_view sid) override { return sid == "chat_busy"; }
        Result<Json> status(std::string_view, std::string_view) override { return fail("not_found", "No such run", 404); }
        Result<bool> cancel(std::string_view, std::string_view) override { return false; }
        Result<Json> schedule_list(std::string_view) override { return Json::object(); }
        Result<Json> schedule_create(std::string_view, const Json&) override { return Json::object(); }
        Result<Json> schedule_update(std::string_view, std::string_view, const Json&) override { return Json::object(); }
        Status schedule_delete(std::string_view, std::string_view) override { return {}; }
        Result<std::string> schedule_run(std::string_view, std::string_view) override { return std::string("r"); }
    };
    REQUIRE(svc.provide<feat_runs::RunsApi>(std::make_shared<Runs>()).has_value());
    const st::Tool& t = *st::find_tool("astrala_agent_list");
    FakeRun idle, busy;
    idle.p = busy.p = app::local_owner();
    idle.sid = "chat_idle";
    busy.sid = "chat_busy";
    CHECK(!st::in_app_block(svc, &idle, t).has_value());
    auto why = st::in_app_block(svc, &busy, t);
    REQUIRE(why.has_value());
    CHECK_EQ(*why, "background runs do not get management tools");
    st::state_of(svc)->end_run(&idle);
    st::state_of(svc)->end_run(&busy);
}

TEST(only_signed_in_people_get_management_tools_in_the_app) {
    auto e = make(false, "via-rule");
    REQUIRE(e.set.app->ok());
    auto& svc = e.svc();
    all_on(svc, "owner");
    const st::Tool& t = *st::find_tool("astrala_agent_list");
    auto block = [&](app::Via via) {
        FakeRun run;
        run.p = app::local_owner();
        run.p->via = via;
        auto why = st::in_app_block(svc, &run, t);
        st::state_of(svc)->end_run(&run);
        return why.value_or("");
    };
    CHECK_EQ(block(app::Via::local), "");
    CHECK_EQ(block(app::Via::session), "");
    CHECK_EQ(block(app::Via::api_key), "only interactive runs get management tools");
    CHECK_EQ(block(app::Via::web_key), "only interactive runs get management tools");
    CHECK_EQ(block(app::Via::run), "only interactive runs get management tools");   // Python: via "run" (core Item 31)
    for (auto v : {app::Via::api_key, app::Via::web_key, app::Via::run}) {
        app::Principal p = app::local_owner();
        p.via = v;
        CHECK(!st::management_allowed(p));
    }
}

TEST(api_keys_cannot_touch_schedules_or_triggers_over_mcp) {   // test_round6_agents AG-8, in C++
    auto e = make(false, "ag8-runs");
    REQUIRE(e.set.app->ok());
    auto& svc = e.svc();
    Json on = Json::object({{"automation", "write"}, {"testing", "write"}});
    REQUIRE(st::save_prefs(svc.db(), "owner", nullptr, &on, std::nullopt, 1.0).has_value());
    {
        std::lock_guard l(sttest::accounts().mu);
        sttest::accounts().keys["k_runs"] = Json::object({{"id", "k_runs"}, {"surfaces", Json(Json::Array{Json("mcp"), Json("runs")})}});
    }
    app::Principal k = app::local_owner();
    k.via = app::Via::api_key;
    k.key = app::KeyScope{};
    k.key->key_id = "k_runs";
    st::Caller c{.svc = &svc, .p = k, .via = "mcp", .key_id = "k_runs"};
    auto made = st::execute(c, "astrala_schedule_create", Json::object({{"name", "s"}, {"prompt", "hi"}, {"schedule", "every day at 09:00"}}));
    CHECK(!made.first);
    CHECK_EQ(made.second, "Not with an API key: sign in to Astrala to change or run schedules and triggers.");
    auto ran = st::execute(c, "astrala_trigger_run", Json::object({{"trigger", "abc123"}}));
    CHECK(!ran.first);
    CHECK_EQ(ran.second, "Not with an API key: sign in to Astrala to change or run schedules and triggers.");
    for (const auto& call : e.routes->calls) CHECK(call.method == "GET");
}


// Core item 34: the dispatch opt-in "a key may use the app routes" is asked for only by an API key calling over
// /v1/mcp whose call passed call_route's key rules; never for the local owner, a session, a run or a web key, and
// never for a key's call from anywhere but MCP.
TEST(only_an_api_key_over_mcp_asks_dispatch_for_the_app_routes) {
    auto e = make(false, "keyopt");
    REQUIRE(e.set.app->ok());
    auto& svc = e.svc();
    {
        std::lock_guard l(sttest::accounts().mu);
        sttest::accounts().keys["k_opt"] = Json::object({{"id", "k_opt"}, {"surfaces", Json(Json::Array{Json("mcp")})}});
    }
    e.routes->script["GET /api/agents"] = ok(Json::array());
    e.routes->script["POST /api/agents"] = ok(Json::object({{"id", "a1"}}));
    auto flag_of = [&](const app::Principal& p, std::string_view via, std::string_view method, std::string key_id = {}) {
        st::Caller c{.svc = &svc, .p = p, .via = std::string(via), .key_id = std::move(key_id)};
        const std::size_t before = e.routes->calls.size();
        auto r = st::call_route(c, method, "/api/agents", method == "POST" ? Json::object({{"name", "n"}}) : Json());
        CHECK(r.has_value());
        REQUIRE(e.routes->calls.size() == before + 1);
        return e.routes->calls.back().key_app_routes;
    };
    app::Principal key = app::local_owner();
    key.via = app::Via::api_key;
    key.key = app::KeyScope{};
    key.key->key_id = "k_opt";
    app::Principal web = sttest::person("opt_web", app::Role::builder, app::Via::web_key);
    app::Principal run = sttest::person("opt_run", app::Role::builder, app::Via::run);
    const app::Principal session = sttest::person("opt_session", app::Role::builder);
    for (std::string_view via : {"tool", "try", "mcp"}) {
        for (std::string_view m : {"GET", "POST"}) {
            CHECK(!flag_of(app::local_owner(), via, m));
            CHECK(!flag_of(session, via, m));
            CHECK(!flag_of(run, via, m));
            CHECK(!flag_of(web, via, m, "k_opt"));
            // a key's call from inside the app (refused earlier by the gate) never asks either
            if (via != "mcp") CHECK(!flag_of(key, via, m, "k_opt"));
        }
    }
    CHECK(flag_of(key, "mcp", "GET", "k_opt"));
    CHECK(flag_of(key, "mcp", "POST", "k_opt"));
    // what the production caller then passes to Services::dispatch: only an API-key principal gets the option
    for (auto v : {app::Via::local, app::Via::session, app::Via::api_key, app::Via::web_key, app::Via::run}) {
        app::Principal p = app::local_owner();
        p.via = v;
        CHECK(!st::dispatch_options_for(p, {.key_app_routes = false}).key_may_use_app_routes);
        CHECK_EQ(st::dispatch_options_for(p, {.key_app_routes = true}).key_may_use_app_routes, v == app::Via::api_key);
    }
}

// A key's management call to a route outside the set Python lets a key reach is refused by call_route itself:
// nothing reaches dispatch (so the item 34 opt-in never applies to it).
TEST(a_keys_call_outside_pythons_allowed_routes_never_reaches_dispatch) {
    auto e = make(false, "keyrefuse");
    REQUIRE(e.set.app->ok());
    auto& svc = e.svc();
    {
        std::lock_guard l(sttest::accounts().mu);
        sttest::accounts().keys["k_ref"] = Json::object({{"id", "k_ref"}, {"models", Json(Json::Array{Json("allowed-*")})},
                                                         {"surfaces", Json(Json::Array{Json("mcp")})}});
    }
    app::Principal key = app::local_owner();
    key.via = app::Via::api_key;
    key.key = app::KeyScope{};
    key.key->key_id = "k_ref";
    st::Caller c{.svc = &svc, .p = key, .via = "mcp", .key_id = "k_ref"};
    const std::string sched = "Not with an API key: sign in to Astrala to change or run schedules and triggers.";
    struct Case { std::string method, path; Json body; std::string want; };
    const std::vector<Case> cases{
        {"POST", "/api/runs/schedules", Json::object({{"name", "s"}}), sched},
        {"PUT", "/api/runs/schedules/s1", Json::object(), sched},
        {"DELETE", "/api/runs/schedules/s1", Json(), sched},
        {"POST", "/api/runs/r1/approve", Json::object(), sched},
        {"POST", "/api/actions/triggers", Json::object(), sched},
        {"POST", "/api/actions/triggers/t1/run", Json::object(), sched},
        {"POST", "/api/models/load", Json::object({{"model", "other-model"}}), "This API key may not use that model."},
        {"POST", "/api/imagegen/jobs", Json::object({{"model", "other-model"}}), "This API key may not use that model."},
        {"POST", "/api/imagegen/jobs", Json::object(), "This API key may not use that model."},
        {"POST", "/api/agents/../x", Json::object(), "Not a valid id."},
    };
    for (const auto& k : cases) {
        auto r = st::call_route(c, k.method, k.path, k.body);
        CHECK(!r.has_value());
        if (!r) CHECK_EQ(r.error().message, k.want);
    }
    CHECK(e.routes->calls.empty());
    // the same key may load a model its list allows: that call reaches dispatch, with the opt-in
    e.routes->script["POST /api/models/load"] = ok(Json::object({{"ok", true}}));
    CHECK(st::call_route(c, "POST", "/api/models/load", Json::object({{"model", "allowed-1"}})).has_value());
    REQUIRE(e.routes->calls.size() == 1);
    CHECK(e.routes->calls.back().key_app_routes);
}

// Server mode: a key whose account role may not reach the route is refused by the route-role check, before dispatch.
TEST(a_keys_route_role_refusal_never_reaches_dispatch) {
    auto e = make(true, "keyrole");
    REQUIRE(e.set.app->ok());
    auto& svc = e.svc();
    {
        std::lock_guard l(sttest::accounts().mu);
        sttest::accounts().keys["k_user"] = Json::object({{"id", "k_user"}, {"surfaces", Json(Json::Array{Json("mcp")})}});
    }
    app::Principal key = sttest::person("keyrole_user", app::Role::user);
    key.via = app::Via::api_key;
    key.key = app::KeyScope{};
    key.key->key_id = "k_user";
    st::Caller c{.svc = &svc, .p = key, .via = "mcp", .key_id = "k_user"};
    auto r = st::call_route(c, "PUT", "/api/selftools/admin", Json::object());
    CHECK(!r.has_value());
    if (!r) CHECK_EQ(r.error().message, "Your role may not do this.");
    CHECK(e.routes->calls.empty());
}
