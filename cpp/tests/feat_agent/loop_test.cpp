// The agent loop with a scripted model: event order, tool calls (malformed / duplicate / unknown / oversized),
// approvals per mode, the step limit and the repeat guard, subagents, stop at every wait, sessions.
#include <algorithm>
#include <set>
#include <thread>

#include "astrala/db/database.hpp"
#include "astrala/feat_agent/agent.hpp"
#include "fakes.hpp"
#include "astrala/feat_audio3d/audio3d.hpp"
#include "service.hpp"
#include "test.hpp"

const astrala::app::Feature& astrala_feature_agent();

using namespace astrala;
using namespace astrala::feat_agent;
using namespace astrala::agent_test;

namespace {

struct Rig {
    Plumbing plumbing;
    testing::TestApp app;
    explicit Rig(std::string mode = "local", Json config = Json::object())
        : plumbing(mode == "server"),
          app({.features = {&astrala_feature_agent(), &plumbing.feature}, .mode = mode, .config = std::move(config),
               .scratch = std::string(ASTRALA_APP_SCRATCH), .name = "loop"}) {
        if (!app.ok()) std::fprintf(stderr, "TestApp: %s\n", app.error().c_str());
    }
    app::Services& svc() { return app.services(); }
    AgentService& agent() { return *svc().find<AgentService>(); }
    FakeModels& models() { return *plumbing.models; }
};

app::Principal owner() {
    app::Principal p;
    p.id = "owner";
    p.role = app::Role::admin;
    p.via = app::Via::local;
    return p;
}

Json user_msg(std::string text) {
    return Json(Json::Array{Json::object({{"role", "user"}, {"content", std::move(text)}})});
}

// Drains a run; `on` sees each event and may act (answer approvals, stop).
std::vector<Json> drain(app::RunHandle& h, const std::function<void(const Json&)>& on = {}) {
    std::vector<Json> out;
    for (int i = 0; i < 1200; ++i) {
        auto ev = h.events().pop(std::chrono::milliseconds(50), {});
        if (!ev) continue;
        out.push_back(*ev);
        if (on) on(*ev);
        if ((*ev)["type"] == Json("done")) break;
    }
    return out;
}

std::vector<Json> run(Rig& rig, Json body, RunOptions o = {}, const std::function<void(const Json&)>& on = {},
                      std::optional<app::Principal> who = std::nullopt) {
    auto h = start_run(rig.svc(), who ? *who : owner(), std::move(body), std::move(o));
    REQUIRE(h.has_value());
    return drain(**h, on);
}

std::vector<std::string> types(const std::vector<Json>& evs) {
    std::vector<std::string> t;
    for (const auto& e : evs) t.emplace_back(e["type"].string_or(""));
    return t;
}

}   // namespace

TEST(plain_reply_event_order_and_reply_row) {
    Rig rig;
    REQUIRE(rig.app.ok());
    rig.models().script({Turn{{text_ev("  Hello"), text_ev(" there"), done_ev()}}});
    auto evs = run(rig, Json::object({{"messages", user_msg("hi")}, {"session_id", "s1"}}));
    const auto t = types(evs);
    const std::vector<std::string> want = {"start", "context", "assistant_start", "text", "text", "stats", "done"};
    CHECK(t == want);
    CHECK_EQ(evs[3]["text"].str(), std::string("Hello"));   // leading whitespace of the reply is dropped
    CHECK_EQ(evs[5]["model"].str(), std::string("fake::m"));
    CHECK_EQ(evs[5]["context_size"].int_or(0), std::int64_t{4096});
    auto row = rig.svc().db().one("SELECT COUNT(*) AS n FROM replies WHERE session_id='s1'");
    CHECK_EQ((**row)["n"].as_int().value_or(0), std::int64_t{1});
}

TEST(tool_call_in_auto_mode_runs_and_records) {
    Rig rig;
    REQUIRE(rig.app.ok());
    rig.models().script({Turn{{call_ev("c1", "list_directory", Json::object({{"path", "."}, {"api_key", "sk-123"}})), done_ev("tool_calls")}},
                         Turn{{text_ev("done"), done_ev()}}});
    auto evs = run(rig, Json::object({{"messages", user_msg("ls")}, {"settings", Json::object({{"permission_mode", "auto"}})}}));
    auto res = of_type(evs, "tool_result");
    REQUIRE(res.size() == 1);
    CHECK(!res[0]["is_error"].truthy());
    CHECK_EQ(of_type(evs, "tool_running").size(), std::size_t{1});
    // The second request carries the tool result.
    auto reqs = rig.models().requests();
    REQUIRE(reqs.size() == 2);
    const Json& msgs = reqs[1].messages;
    CHECK_EQ(msgs[msgs.size() - 1]["role"].str(), std::string("tool"));
    CHECK_EQ(msgs[msgs.size() - 1]["tool_call_id"].str(), std::string("c1"));
    auto ev = rig.svc().db().one("SELECT COUNT(*) AS n FROM tool_events WHERE name='list_directory'");
    CHECK_EQ((**ev)["n"].as_int().value_or(0), std::int64_t{1});
    // One audit_log row per tool action, secret-looking argument values redacted (rules.summarize_args).
    auto au = rig.svc().db().one("SELECT tool, decision, how, arguments FROM audit_log");
    REQUIRE(au.has_value() && au->has_value());
    CHECK_EQ(*(**au)["how"].as_text(), std::string("auto"));
    CHECK_EQ(*(**au)["arguments"].as_text(), std::string("{\"path\": \".\", \"api_key\": \"[redacted]\"}"));
}

TEST(hostile_tool_calls) {
    Rig rig;
    REQUIRE(rig.app.ok());
    rig.models().script({Turn{{call_ev("dup", "read_file", Json("{not json")), call_ev("dup", "nope_tool", Json::object()),
                               call_ev("", "read_file", Json::object({{"path", 5}})),
                               call_ev("x", "read_file", Json::object({{"path", std::string(5u << 20, 'a')}})),
                               call_ev("../../etc", "glob", Json::object({{"pattern", "*"}, {"path", Json::array()}})), done_ev()}},
                         Turn{{text_ev("ok"), done_ev()}}});
    auto evs = run(rig, Json::object({{"messages", user_msg("go")}, {"settings", Json::object({{"permission_mode", "auto"}})}}));
    auto calls = of_type(evs, "tool_call");
    REQUIRE(calls.size() == 5);
    std::set<std::string> ids;
    for (const auto& c : calls) ids.insert(c["id"].str());
    CHECK_EQ(ids.size(), std::size_t{5});                       // duplicate / empty / odd ids replaced
    CHECK(calls[0]["arguments"]["_raw"].is_string());           // unparsable arguments kept as _raw
    CHECK(calls[3]["arguments"].contains("_oversized"));
    auto res = of_type(evs, "tool_result");
    REQUIRE(res.size() == 5);
    for (const auto& r : res) CHECK(r["is_error"].truthy());
    CHECK(res[0]["content"].str().find("Missing required parameter(s): path") != std::string::npos);
    CHECK(res[1]["content"].str().starts_with("Unknown tool: nope_tool"));
    CHECK(res[3]["content"].str().find("too large") != std::string::npos);
}

// Found by the real-model suite (test_real_agent_tools, test_real_agent_malformed_tool_call_in_history): a history
// with an OpenAI-shaped tool call ({function: {name}}), a call without an id, a result without an id or an object as
// content reached llama.cpp as null names / ids and was refused ("500 ... type must be string, but is null"), so the
// chat could never be continued. The model now gets string ids and names only, and string (or part list) content.
TEST(history_with_odd_tool_calls_reaches_the_model_well_formed) {
    Rig rig;
    REQUIRE(rig.app.ok());
    rig.models().script({Turn{{text_ev("OK"), done_ev()}}});
    const Json history = Json::parse(R"([
      {"role": "user", "content": "Read a file."},
      {"role": "assistant", "content": "", "tool_calls": [
         {"id": "c1", "type": "function", "function": {"name": "read_file", "arguments": "{}"}},
         {"name": "glob", "arguments": {"pattern": "*"}},
         {"id": "c3", "arguments": {"x": 1}}]},
      {"role": "tool", "tool_call_id": "c1", "content": "one"},
      {"role": "tool", "content": "two"},
      {"role": "tool", "content": "nothing asked for this"},
      {"role": "assistant", "content": {"a": 1}},
      {"role": "user", "content": "Say OK."}])").value();
    auto evs = run(rig, Json::object({{"messages", history}}));
    CHECK(of_type(evs, "error").empty());
    auto reqs = rig.models().requests();
    REQUIRE(reqs.size() == 1);
    std::vector<std::string> call_ids, result_ids;
    for (const auto& m : reqs[0].messages.items()) {
        CHECK(m["content"].is_string() || m["content"].is_array());
        for (const auto& c : m["tool_calls"].items()) {
            CHECK(c["id"].is_string() && !c["id"].str().empty());
            CHECK(c["function"]["name"].is_string());
            call_ids.push_back(c["id"].str());
        }
        if (m["role"] == Json("tool")) {
            CHECK(m["tool_call_id"].is_string());
            result_ids.push_back(m["tool_call_id"].str());
        }
    }
    CHECK_EQ(call_ids.size(), std::size_t{2});   // read_file (OpenAI shape) and glob (no id); the nameless call is left out
    CHECK_EQ(call_ids[0], std::string("c1"));
    CHECK(result_ids == call_ids);               // "two" answers the id-less glob call; the orphan without an id is left out
}

TEST(ask_mode_waits_for_the_owner_and_denies_others) {
    Rig rig;
    REQUIRE(rig.app.ok());
    rig.models().script({Turn{{call_ev("w1", "write_file", Json::object({{"path", "x.txt"}, {"content", "hi"}})), done_ev()}},
                         Turn{{call_ev("w2", "write_file", Json::object({{"path", "y.txt"}, {"content", "hi"}})), done_ev()}},
                         Turn{{text_ev("end"), done_ev()}}});
    auto& agent = rig.agent();
    app::Principal bob;
    bob.id = "bob";
    int asked = 0;
    auto evs = run(rig, Json::object({{"messages", user_msg("write")}}), {}, [&](const Json& e) {
        if (e["type"] != Json("permission")) return;
        ++asked;
        const std::string id = e["id"].str();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        CHECK(!agent.resolve_permission(id, "allow", bob, Json()));          // another account
        CHECK(agent.resolve_permission(id, asked == 1 ? "allow" : "deny", owner(), Json()));
    });
    CHECK_EQ(asked, 2);
    auto res = of_type(evs, "tool_result");
    REQUIRE(res.size() == 2);
    CHECK(!res[0]["is_error"].truthy());
    CHECK(res[1]["content"].str().starts_with("The user declined this tool call."));
    auto ap = rig.svc().db().query("SELECT decision FROM approvals ORDER BY id");
    REQUIRE(ap->size() == 2);
    CHECK_EQ(*(*ap)[0]["decision"].as_text(), std::string("allow"));
    CHECK_EQ(*(*ap)[1]["decision"].as_text(), std::string("deny"));
}

TEST(always_allow_is_remembered_for_the_run) {
    Rig rig;
    REQUIRE(rig.app.ok());
    rig.models().script({Turn{{call_ev("a1", "write_file", Json::object({{"path", "a.txt"}, {"content", "1"}})), done_ev()}},
                         Turn{{call_ev("a2", "write_file", Json::object({{"path", "b.txt"}, {"content", "2"}})), done_ev()}},
                         Turn{{text_ev("end"), done_ev()}}});
    int asked = 0;
    auto evs = run(rig, Json::object({{"messages", user_msg("w")}}), {}, [&](const Json& e) {
        if (e["type"] != Json("permission")) return;
        ++asked;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        (void)rig.agent().resolve_permission(e["id"].str(), "always", owner(), Json());
    });
    CHECK_EQ(asked, 1);
    CHECK_EQ(of_type(evs, "auto_allow").size(), std::size_t{1});
}

TEST(plan_mode_hides_writing_tools) {
    Rig rig;
    REQUIRE(rig.app.ok());
    rig.models().script({Turn{{call_ev("p1", "write_file", Json::object({{"path", "a.txt"}, {"content", "1"}})), done_ev()}},
                         Turn{{text_ev("plan"), done_ev()}}});
    auto evs = run(rig, Json::object({{"messages", user_msg("w")}, {"settings", Json::object({{"permission_mode", "plan"}})}}));
    auto res = of_type(evs, "tool_result");
    REQUIRE(res.size() == 1);
    CHECK(res[0]["content"].str().find("not available in Plan mode") != std::string::npos);
    for (const auto& t : rig.models().requests()[0].tools.items()) CHECK(t["function"]["name"].str() != "write_file");
    CHECK(rig.models().requests()[0].messages[0]["content"].str().find("# Plan mode") != std::string::npos);
}

TEST(step_limit_and_repeat_guard) {
    Rig rig;
    REQUIRE(rig.app.ok());
    std::vector<Turn> turns;
    for (int i = 0; i < 10; ++i) turns.push_back(Turn{{call_ev(std::format("r{}", i), "list_directory", Json::object({{"path", "."}})), done_ev()}});
    rig.models().script(turns);
    auto evs = run(rig, Json::object({{"messages", user_msg("loop")}, {"settings", Json::object({{"permission_mode", "auto"}})}}));
    auto notices = of_type(evs, "notice");
    REQUIRE(!notices.empty());
    CHECK_EQ(notices.back()["message"].str(), std::string("Stopped because the model kept repeating the same tool call."));
    auto res = of_type(evs, "tool_result");
    CHECK(res[2]["content"].str().starts_with("You already made this exact call"));
    Rig rig2;
    REQUIRE(rig2.app.ok());
    std::vector<Turn> t2;
    for (int i = 0; i < 5; ++i) t2.push_back(Turn{{call_ev(std::format("s{}", i), "list_directory", Json::object({{"path", std::format("d{}", i)}})), done_ev()}});
    rig2.models().script(t2);
    evs = run(rig2, Json::object({{"messages", user_msg("loop")}, {"settings", Json::object({{"permission_mode", "auto"}, {"max_steps", 2}})}}));
    notices = of_type(evs, "notice");
    REQUIRE(!notices.empty());
    CHECK_EQ(notices.back()["message"].str(), std::string("Stopped after 2 steps (raise the step limit in Settings)."));
    CHECK_EQ(rig2.models().streams.load(), 2);
}

TEST(stop_while_generating_and_while_waiting_for_approval) {
    Rig rig;
    REQUIRE(rig.app.ok());
    rig.models().script({Turn{{text_ev("partial")}, true}});
    auto h = start_run(rig.svc(), owner(), Json::object({{"messages", user_msg("x")}}), {});
    REQUIRE(h.has_value());
    const std::string rid = (*h)->request_id();
    bool stopped = false;
    auto evs = drain(**h, [&](const Json& e) {
        if (e["type"] == Json("text") && !stopped) stopped = rig.svc().runs().stop(rid, owner());
    });
    CHECK(stopped);
    REQUIRE(!evs.empty());
    CHECK(evs.back()["cancelled"].truthy());
    // Waiting for an approval: stopped by /api/stop (registry) -> the card is withdrawn, the tool never runs.
    rig.models().script({Turn{{call_ev("q1", "write_file", Json::object({{"path", "never.txt"}, {"content", "1"}})), done_ev()}}});
    auto h2 = start_run(rig.svc(), owner(), Json::object({{"messages", user_msg("x")}}), {});
    REQUIRE(h2.has_value());
    const std::string rid2 = (*h2)->request_id();
    evs = drain(**h2, [&](const Json& e) {
        if (e["type"] == Json("permission")) (void)rig.svc().runs().stop(rid2, owner());
    });
    CHECK(evs.back()["cancelled"].truthy());
    CHECK_EQ(rig.agent().broker().pending(), std::size_t{0});
    CHECK(!std::filesystem::exists(std::filesystem::path(rig.svc().settings().settings()["cwd"].string_or("")) / "never.txt"));
}

TEST(client_leaving_stops_the_run) {
    Rig rig;
    REQUIRE(rig.app.ok());
    rig.models().script({Turn{{text_ev("partial")}, true}});
    {
        auto h = start_run(rig.svc(), owner(), Json::object({{"messages", user_msg("x")}}), {});
        REQUIRE(h.has_value());
        auto first = (*h)->events().pop(std::chrono::seconds(2), {});
        CHECK(first.has_value());
    }   // the browser went away
    for (int i = 0; i < 200 && rig.svc().runs().active() > 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK_EQ(rig.svc().runs().active(), std::size_t{0});
}

TEST(shutdown_stops_every_run) {
    Rig rig;
    REQUIRE(rig.app.ok());
    rig.models().script({Turn{{text_ev("a")}, true}, Turn{{text_ev("b")}, true}});
    auto h1 = start_run(rig.svc(), owner(), Json::object({{"messages", user_msg("x")}}), {});
    auto h2 = start_run(rig.svc(), owner(), Json::object({{"messages", user_msg("y")}}), {});
    REQUIRE(h1.has_value());
    REQUIRE(h2.has_value());
    for (int i = 0; i < 200 && rig.models().streams.load() < 2; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    rig.svc().runs().stop_all(std::chrono::seconds(5));
    CHECK_EQ(rig.svc().runs().active(), std::size_t{0});
}

TEST(subagent_events_nest_and_tools_narrow) {
    Rig rig;
    REQUIRE(rig.app.ok());
    rig.models().script({Turn{{call_ev("d1", "delegate", Json::object({{"agent", "explorer"}, {"task", "look"}})), done_ev()}},
                         Turn{{call_ev("e1", "write_file", Json::object({{"path", "z.txt"}, {"content", "1"}})), done_ev()}},
                         Turn{{text_ev("report"), done_ev()}},
                         Turn{{text_ev("final"), done_ev()}}});
    auto evs = run(rig, Json::object({{"messages", user_msg("go")}, {"session_id", "sub1"}, {"settings", Json::object({{"permission_mode", "auto"}})}}));
    auto starts = of_type(evs, "subagent_start");
    REQUIRE(starts.size() == 1);
    CHECK_EQ(starts[0]["parent"].str(), std::string("d1"));
    auto res = of_type(evs, "tool_result");
    REQUIRE(res.size() == 2);
    CHECK_EQ(res[0]["parent"].str(), std::string("d1"));
    CHECK(res[0]["content"].str().starts_with("Unknown tool: write_file"));   // the explorer has read tools only
    CHECK_EQ(res[1]["content"].str(), std::string("report"));
    for (const auto& t : rig.models().requests()[1].tools.items()) CHECK(t["function"]["name"].str() != "delegate");
}

TEST(options_validation_and_stop_strings) {
    Rig rig;
    REQUIRE(rig.app.ok());
    auto evs = run(rig, Json::object({{"messages", user_msg("x")}, {"options", Json::object({{"stop", Json(Json::Array{"", "b"})}})}}));
    auto errs = of_type(evs, "error");
    REQUIRE(errs.size() == 1);
    CHECK_EQ(errs[0]["message"].str(), std::string("options.stop takes up to 4 non-empty strings."));
    rig.models().script({Turn{{text_ev("abc EN"), text_ev("D tail"), done_ev()}}});
    evs = run(rig, Json::object({{"messages", user_msg("x")}, {"options", Json::object({{"stop", "END"}, {"seed", 4}})}}));
    std::string text;
    for (const auto& t : of_type(evs, "text")) text += t["text"].str();
    CHECK_EQ(text, std::string("abc "));
    CHECK_EQ(of_type(evs, "stats")[0]["finish_reason"].str(), std::string("stop"));
    CHECK_EQ(rig.models().requests().back().params["seed"].int_or(0), std::int64_t{4});
}

TEST(working_folder_rules) {
    Rig rig("server", Json::object());
    REQUIRE(rig.app.ok());
    app::Principal alice = HeaderAuth::person("alice");
    auto evs = run(rig, Json::object({{"messages", user_msg("x")}, {"cwd", "/tmp"}}), {}, {}, alice);
    auto errs = of_type(evs, "error");
    REQUIRE(errs.size() == 1);
    CHECK_EQ(errs[0]["message"].str(), std::string("Only accounts that may use tools on the server can set a working directory."));
    app::Principal admin = HeaderAuth::person("admin");
    evs = run(rig, Json::object({{"messages", user_msg("x")}, {"cwd", rig.svc().paths().data}}), {}, {}, admin);
    errs = of_type(evs, "error");
    REQUIRE(errs.size() == 1);
    CHECK(errs[0]["message"].str().starts_with("This folder cannot be used as a working directory"));
}

TEST(auto_mode_only_where_the_policy_allows) {
    Rig rig("server", Json::object());
    REQUIRE(rig.app.ok());
    rig.models().script({Turn{{call_ev("w1", "web_fetch", Json::object({{"url", "http://example.invalid/"}})), done_ev()}},
                         Turn{{text_ev("x"), done_ev()}}});
    app::Principal alice = HeaderAuth::person("alice");
    int asked = 0;
    auto evs = run(rig, Json::object({{"messages", user_msg("x")}, {"settings", Json::object({{"permission_mode", "auto"}})}}), {},
                   [&](const Json& e) {
                       if (e["type"] != Json("permission")) return;
                       ++asked;
                       std::this_thread::sleep_for(std::chrono::milliseconds(10));
                       (void)rig.agent().resolve_permission(e["id"].str(), "deny", alice, Json());
                   },
                   alice);
    auto ctx = of_type(evs, "context");
    REQUIRE(ctx.size() == 1);
    // A plain user may not use Auto (tools.auto_mode default): the run is in Ask mode, and run_command is not offered.
    CHECK_EQ(ctx[0]["mode"].str(), std::string("ask"));
    for (const auto& t : rig.models().requests()[0].tools.items()) {
        CHECK(t["function"]["name"].str() != "run_command");
        CHECK(t["function"]["name"].str() != "write_file");
    }
    (void)asked;
}

TEST(unattended_runs_never_ask_and_have_no_host_tools) {
    Rig rig;
    REQUIRE(rig.app.ok());
    rig.models().script({Turn{{call_ev("u1", "run_command", Json::object({{"command", "echo pwned > /tmp/astrala-wp06-pwned"}})), done_ev()}},
                         Turn{{text_ev("x"), done_ev()}}});
    RunOptions o;
    o.unattended = true;
    auto evs = run(rig, Json::object({{"messages", user_msg("x")}, {"settings", Json::object({{"permission_mode", "auto"}})}}), std::move(o));
    CHECK(of_type(evs, "permission").empty());
    auto res = of_type(evs, "tool_result");
    REQUIRE(res.size() == 1);
    CHECK(res[0]["is_error"].truthy());
    CHECK(!std::filesystem::exists("/tmp/astrala-wp06-pwned"));
    for (const auto& t : rig.models().requests()[0].tools.items()) CHECK(t["function"]["name"].str() != "run_command");
}

TEST(session_saved_and_never_another_accounts) {
    Rig rig;
    REQUIRE(rig.app.ok());
    class Sink final : public SessionSink {
    public:
        std::map<std::string, Json> chats;
        Result<std::optional<Json>> get(std::string_view id) override {
            auto it = chats.find(std::string(id));
            return it == chats.end() ? std::optional<Json>() : std::optional<Json>(it->second);
        }
        Result<std::optional<std::string>> owner(std::string_view id) override {
            auto it = chats.find(std::string(id));
            return it == chats.end() ? std::optional<std::string>() : std::optional<std::string>(std::string(it->second["user_id"].string_or("owner")));
        }
        Status put(std::string_view id, const Json& chat) override {
            chats[std::string(id)] = chat;
            return {};
        }
    };
    auto sink = std::make_shared<Sink>();
    REQUIRE(rig.svc().provide<SessionSink>(sink).has_value());
    rig.models().script({Turn{{text_ev("answer"), done_ev()}}});
    (void)run(rig, Json::object({{"messages", user_msg("What is the meaning of everything in the whole wide universe, really?")}, {"session_id", "c1"}}));
    REQUIRE(sink->chats.contains("c1"));
    const Json& c = sink->chats["c1"];
    CHECK_EQ(c["title"].str(), std::string("What is the meaning of everything in the whole wide universe"));
    CHECK_EQ(c["messages"].size(), std::size_t{2});
    CHECK_EQ(c["user_id"].str(), std::string("owner"));
    sink->chats["c2"] = Json::object({{"user_id", "mallory"}, {"title", "theirs"}, {"messages", Json::array()}});
    rig.models().script({Turn{{text_ev("x"), done_ev()}}});
    (void)run(rig, Json::object({{"messages", user_msg("overwrite")}, {"session_id", "c2"}}));
    CHECK_EQ(sink->chats["c2"]["messages"].size(), std::size_t{0});
    CHECK_EQ(sink->chats["c2"]["title"].str(), std::string("theirs"));
}

TEST(concurrent_runs_with_stops) {
    // Also the ThreadSanitizer scenario: many runs, approvals and stops at once.
    Rig rig;
    REQUIRE(rig.app.ok());
    std::vector<Turn> turns;
    for (int i = 0; i < 24; ++i) {
        if (i % 3 == 0) turns.push_back(Turn{{text_ev("held")}, true});
        else if (i % 3 == 1) turns.push_back(Turn{{call_ev(std::format("k{}", i), "write_file", Json::object({{"path", std::format("f{}.txt", i)}, {"content", "x"}})), done_ev()}});
        else turns.push_back(Turn{{text_ev("fine"), done_ev()}});
    }
    rig.models().script(turns);
    std::vector<std::jthread> threads;
    std::atomic<int> finished{0};
    for (int i = 0; i < 8; ++i) {
        threads.emplace_back([&rig, &finished, i] {
            auto h = start_run(rig.svc(), owner(), Json::object({{"messages", user_msg("x")}}), {});
            if (!h) return;
            const std::string rid = (*h)->request_id();
            auto evs = drain(**h, [&](const Json& e) {
                if (e["type"] == Json("permission")) {
                    if (i % 2 == 0) (void)rig.agent().resolve_permission(e["id"].str(), "deny", owner(), Json());
                    else (void)rig.svc().runs().stop(rid, owner());
                } else if (e["type"] == Json("text") && e["text"] == Json("held")) {
                    (void)rig.svc().runs().stop(rid, owner());
                }
            });
            if (!evs.empty() && evs.back()["type"] == Json("done")) ++finished;
        });
    }
    threads.clear();
    CHECK_EQ(finished.load(), 8);
    CHECK_EQ(rig.agent().broker().pending(), std::size_t{0});
}

TEST(licence_gates_refuse_before_anything_starts) {
    for (int which = 0; which < 2; ++which) {
        Rig rig;
        REQUIRE(rig.app.ok());
        Json seen;
        if (which == 0) {
            rig.svc().add_before_start([&seen](std::string_view kind, const Json& info) -> std::optional<app::Refusal> {
                seen = Json::object({{"kind", std::string(kind)}, {"info", info}});
                return app::Refusal{403, "Licence: no runs."};
            });
        } else {
            rig.agent().add_before_run([](const Json&) -> Status { return fail("license", "Licence: no runs.", 403); });
        }
        rig.models().script({Turn{{text_ev("never"), done_ev()}}});
        auto evs = run(rig, Json::object({{"messages", user_msg("hi")}, {"model", "fake::m"}}));
        const auto t = types(evs);
        const std::vector<std::string> want = {"start", "error", "done"};
        CHECK(t == want);
        CHECK_EQ(std::string(evs[1]["message"].string_or("")), std::string("Licence: no runs."));
        CHECK(rig.models().requests().empty());   // no generation, no model touched
        if (which == 0) {
            CHECK_EQ(std::string(seen["kind"].string_or("")), std::string("run"));
            CHECK_EQ(std::string(seen["info"]["model"].string_or("")), std::string("fake::m"));
        }
    }
}

namespace {
struct FakeAudio final : feat_audio3d::AudioInput {
    std::vector<Json> calls;
    void attach(Json& message, const Json& ui_message, std::string_view user, bool audio_ok, bool mark_used, Json& info) override {
        calls.push_back(Json::object({{"user", std::string(user)}, {"audio_ok", audio_ok}, {"mark_used", mark_used},
                                      {"refs", ui_message["audio"]}}));
        message.set("content", "[transcript] " + std::string(message["content"].string_or("")));
        Json report = Json::array();
        report.push_back(Json::object({{"id", "c1"}, {"via", "transcript"}}));
        info.set("audio", report);
    }
    Json turn_event(const Json& info) const override {
        if (!info["audio"].truthy()) return Json();
        return Json::object({{"type", "audio_input"}, {"clips", info["audio"]}, {"tokens", 0}});
    }
};
}   // namespace

TEST(audio_input_is_attached_when_the_package_is_present) {
    Rig rig;
    REQUIRE(rig.app.ok());
    auto audio = std::make_shared<FakeAudio>();
    REQUIRE(rig.svc().provide<feat_audio3d::AudioInput>(audio).has_value());
    rig.models().script({Turn{{text_ev("ok"), done_ev()}}});
    Json msgs = Json::array();
    msgs.push_back(Json::object({{"role", "user"}, {"content", "listen"},
                                 {"audio", Json(Json::Array{Json::object({{"id", "c1"}})})}}));
    auto evs = run(rig, Json::object({{"messages", msgs}, {"session_id", "s-audio"}}));
    REQUIRE(audio->calls.size() == 1);
    CHECK_EQ(std::string(audio->calls[0]["user"].string_or("")), std::string("owner"));
    CHECK(!audio->calls[0]["audio_ok"].truthy());   // the fake provider does not hear audio
    CHECK(audio->calls[0]["mark_used"].truthy());   // a saved chat marks the clip used
    const auto t = types(evs);
    CHECK(std::ranges::find(t, std::string("audio_input")) != t.end());
    const auto reqs = rig.models().requests();
    REQUIRE(!reqs.empty());
    const Json& sent = reqs[0].messages;
    CHECK_EQ(std::string(sent[sent.size() - 1]["content"].string_or("")), std::string("[transcript] listen"));
}

TEST(package_tools_get_arguments_unchecked_and_share_run_sources) {
    Rig rig;
    REQUIRE(rig.app.ok());
    std::vector<Json> seen;
    std::vector<std::size_t> offsets;
    app::ToolDef t;
    t.schema = function_schema("pkg_tool", "A package tool.", Json::object({{"path", Json::object({{"type", "string"}})}}), {"path"});
    t.label = "Package tool";
    t.read_only = true;
    t.needs_approval = false;
    t.handler = [&](const Json& args, app::RunContext& run) -> Result<app::ToolResult> {
        seen.push_back(args);
        // The tool copes with whatever it gets (Python: package tools validate their own input).
        const std::string path = args["path"].is_string() ? args["path"].str() : std::string("?");
        offsets.push_back(run.add_sources(Json(Json::Array{Json::object({{"title", "excerpt for " + path}})})));
        return app::ToolResult{"seen " + path + " after " + std::to_string(run.sources().size() - 1) + " excerpt(s)", Json(), false};
    };
    REQUIRE(rig.svc().tools().add(std::move(t)).has_value());
    rig.models().script({Turn{{call_ev("c1", "pkg_tool", Json::object()),                                       // missing
                               call_ev("c2", "pkg_tool", Json::object({{"path", 5}, {"extra", true}})),       // wrong type + extra
                               call_ev("c3", "pkg_tool", Json::object({{"path", "."}})), done_ev("tool_calls")}},
                         Turn{{text_ev("done"), done_ev()}}});
    auto evs = run(rig, Json::object({{"messages", user_msg("go")}, {"settings", Json::object({{"permission_mode", "auto"}})}}));
    REQUIRE(seen.size() == 3);
    CHECK(!seen[0].contains("path"));
    CHECK_EQ(seen[1]["path"].int_or(0), std::int64_t{5});   // not coerced, not refused
    CHECK(seen[1]["extra"].truthy());
    const std::vector<std::size_t> want = {0, 1, 2};       // numbering continues across calls of the run
    CHECK(offsets == want);
    auto res = of_type(evs, "tool_result");
    REQUIRE(res.size() == 3);
    for (const auto& r : res) CHECK(!r["is_error"].truthy());
    // Built-ins keep the strict check: a missing required parameter is an error for the model.
    Rig rig2;
    REQUIRE(rig2.app.ok());
    rig2.models().script({Turn{{call_ev("c1", "read_file", Json::object()), done_ev("tool_calls")}}, Turn{{text_ev("ok"), done_ev()}}});
    auto evs2 = run(rig2, Json::object({{"messages", user_msg("go")}, {"settings", Json::object({{"permission_mode", "auto"}})}}));
    auto res2 = of_type(evs2, "tool_result");
    REQUIRE(res2.size() == 1);
    CHECK(res2[0]["is_error"].truthy());
}

namespace {
app::Principal person(std::string id, app::Role role) {
    app::Principal p;
    p.id = std::move(id);
    p.role = role;
    p.via = app::Via::session;
    return p;
}
std::set<std::string> offered(const app::ChatRequest& r) {
    std::set<std::string> out;
    for (const auto& t : r.tools.items()) out.insert(std::string(t["function"]["name"].string_or("")));
    return out;
}
// publish.run_policy's shape: safe names + what an admin opted in; nobody to ask.
Json pub_policy(std::vector<std::string> names, std::vector<std::string> pre) {
    Json n = Json::array(), p = Json::array();
    for (auto& x : names) n.push_back(x);
    for (auto& x : pre) p.push_back(x);
    return Json::object({{"all", false}, {"names", n}, {"mcp", false}, {"custom", false}, {"auto_mode", false},
                         {"ssrf_guard", true}, {"no_approval", true}, {"preapproved", p}});
}
const Json kSnapshot = Json::object({{"id", "pubagent"}, {"name", "Pub"}, {"permission_mode", "auto"},
                                     {"tools", Json(Json::Array{"read_file", "run_command", "write_file", "web_fetch", "pkg_probe"})}});
std::vector<Json> pub_run(Rig& rig, const app::Principal& owner_p, Json policy, std::vector<Turn> turns) {
    rig.models().script(std::move(turns));
    RunOptions o;
    o.kind = "pub";
    o.unattended = true;
    o.policy_override = std::move(policy);
    o.agent_snapshot = kSnapshot;
    o.channel = Json::object({{"key_id", "k1"}, {"end_user", "visitor"}});
    return run(rig, Json::object({{"messages", user_msg("hi")}}), std::move(o), {}, owner_p);
}
}   // namespace

TEST(published_runs_use_the_publish_policy_as_given) {
    std::set<std::string> host;
    for (auto h : app::host_tools()) host.emplace(h);
    // 1. No opt-in: never a host tool, whatever the owner's role or the agent's own tool list.
    for (auto role : {app::Role::admin, app::Role::builder}) {
        Rig rig("server");
        REQUIRE(rig.app.ok());
        (void)pub_run(rig, person("own", role), pub_policy({"web_fetch", "knowledge_search"}, {"web_fetch"}),
                      {Turn{{text_ev("ok"), done_ev()}}});
        const auto reqs = rig.models().requests();
        REQUIRE(!reqs.empty());
        for (const auto& n : offered(reqs[0])) {
            CHECK(!host.contains(n));
            CHECK(n == "web_fetch" || n == "knowledge_search");
        }
    }
    // 2. An admin's opt-in for a builder's agent: exactly the opted-in host tool, no other.
    {
        Rig rig("server");
        REQUIRE(rig.app.ok());
        (void)pub_run(rig, person("own", app::Role::builder), pub_policy({"web_fetch", "run_command"}, {"web_fetch", "run_command"}),
                      {Turn{{text_ev("ok"), done_ev()}}});
        const auto reqs = rig.models().requests();
        REQUIRE(!reqs.empty());
        const auto names = offered(reqs[0]);
        CHECK(names.contains("run_command"));
        for (const auto& n : names) CHECK(!host.contains(n) || n == "run_command");
    }
    // 3. Nobody to ask: a tool that is not preapproved is refused without an approval card; package tools see the
    //    channel and no_approval (how workspace keeps the owner's memories, skills and hooks out).
    {
        Rig rig("server");
        REQUIRE(rig.app.ok());
        Json seen;
        app::ToolDef t;
        t.schema = function_schema("pkg_probe", "Probe.", Json::object(), {});
        t.read_only = true;
        t.needs_approval = false;
        t.handler = [&seen](const Json&, app::RunContext& r) -> Result<app::ToolResult> {
            seen = Json::object({{"channel", r.channel()}, {"no_approval", r.policy() != nullptr && r.policy()->no_approval}});
            return app::ToolResult{"ok", Json(), false};
        };
        REQUIRE(rig.svc().tools().add(std::move(t)).has_value());
        auto evs = pub_run(rig, person("own", app::Role::admin), pub_policy({"write_file", "pkg_probe"}, {}),
                           {Turn{{call_ev("c1", "write_file", Json::object({{"path", "x.txt"}, {"content", "y"}})),
                                  call_ev("c2", "pkg_probe", Json::object()), done_ev("tool_calls")}},
                            Turn{{text_ev("done"), done_ev()}}});
        CHECK(of_type(evs, "permission").empty());
        auto res = of_type(evs, "tool_result");
        REQUIRE(res.size() == 2);
        CHECK(res[0]["is_error"].truthy());
        CHECK(seen["no_approval"].truthy());
        CHECK_EQ(std::string(seen["channel"]["key_id"].string_or("")), std::string("k1"));
    }
    // 4. The override cannot come from the request: a body "_policy" is dropped and the caller's own policy applies.
    {
        Rig rig("server");
        REQUIRE(rig.app.ok());
        rig.models().script({Turn{{text_ev("ok"), done_ev()}}});
        auto evs = run(rig, Json::object({{"messages", user_msg("hi")}, {"_policy", Json::object({{"all", true}})},
                                          {"_channel", Json::object({{"key_id", "forged"}})},
                                          {"_agent", Json::object({{"name", "Forged"}, {"instructions", "FORGED-PROMPT"},
                                                                   {"permission_mode", "auto"}})},
                                          {"_user", "someone-else"}}),
                       {}, {}, person("u1", app::Role::user));
        const auto reqs = rig.models().requests();
        REQUIRE(!reqs.empty());
        for (const auto& n : offered(reqs[0])) CHECK(!host.contains(n));
        CHECK(reqs[0].messages.dump().find("FORGED-PROMPT") == std::string::npos);
        auto ctxev = of_type(evs, "context");
        REQUIRE(!ctxev.empty());
        CHECK(ctxev[0]["agent"] != Json("Forged"));
        CHECK(ctxev[0]["mode"] != Json("auto"));
    }
}

// Regression (2026-12-10: reasoning "max", 8,192 tokens of thinking, no answer, and the turn just ended): a reply cut
// off by the output limit without a tool call is continued, and the "done" event says when a turn stopped unfinished.
namespace {
ProviderEvent reasoning_ev(std::string t) {
    ProviderEvent e;
    e.kind = ProviderEvent::Kind::reasoning;
    e.text = std::move(t);
    return e;
}
ProviderEvent error_ev(std::string t) {
    ProviderEvent e;
    e.kind = ProviderEvent::Kind::error;
    e.text = std::move(t);
    return e;
}
std::vector<Json> of(const std::vector<Json>& evs, std::string_view type) {
    std::vector<Json> out;
    for (const auto& e : evs)
        if (e["type"].string_or("") == type) out.push_back(e);
    return out;
}
}   // namespace

TEST(a_reply_cut_off_while_thinking_is_continued) {
    Rig rig;
    REQUIRE(rig.app.ok());
    rig.models().script({Turn{{reasoning_ev("hmm, let me think at length"), done_ev("length")}},
                         Turn{{text_ev("Dogs were domesticated from wolves."), done_ev()}}});
    auto evs = run(rig, Json::object({{"messages", user_msg("tell me about dogs")}, {"settings", Json::object({{"max_tokens", 8192}})}}));
    const auto notices = of(evs, "notice");
    REQUIRE(notices.size() == 1u);
    CHECK(notices[0]["message"].str().find("reached the output limit (8192 tokens) while the model was still thinking; continuing") != std::string::npos);
    const auto reqs = rig.models().requests();
    REQUIRE(reqs.size() == 2u);
    const Json& last = reqs[1].messages[reqs[1].messages.size() - 1];
    CHECK_EQ(last["role"].str(), std::string("user"));
    CHECK(last["content"].str().find("still thinking") != std::string::npos);
    REQUIRE(!evs.empty());
    CHECK(evs.back()["type"] == Json("done"));
    CHECK(!evs.back().contains("unfinished"));   // it finished
}

TEST(a_reply_cut_off_mid_text_continues_where_it_stopped) {
    Rig rig;
    REQUIRE(rig.app.ok());
    rig.models().script({Turn{{text_ev("Part one,"), done_ev("length")}}, Turn{{text_ev(" part two."), done_ev()}}});
    auto evs = run(rig, Json::object({{"messages", user_msg("write")}}));
    const auto reqs = rig.models().requests();
    REQUIRE(reqs.size() == 2u);
    const Json& msgs = reqs[1].messages;
    CHECK(msgs[msgs.size() - 2]["content"].str() == "Part one,");   // the cut-off text stays in the conversation
    CHECK(msgs[msgs.size() - 1]["content"].str().starts_with("Your reply was cut off by the output length limit. Continue exactly"));
    CHECK(!evs.back().contains("unfinished"));
}

TEST(a_reply_that_keeps_hitting_the_output_limit_stops_with_a_reason) {
    Rig rig;
    REQUIRE(rig.app.ok());
    std::vector<Turn> turns;
    for (int i = 0; i < 6; ++i) turns.push_back(Turn{{reasoning_ev("thinking"), done_ev("length")}});
    rig.models().script(turns);
    auto evs = run(rig, Json::object({{"messages", user_msg("hard")}, {"settings", Json::object({{"max_tokens", 8192}})}}));
    CHECK_EQ(rig.models().requests().size(), 4u);   // the reply and three continuations
    const auto notices = of(evs, "notice");
    REQUIRE(!notices.empty());
    CHECK(notices.back()["message"].str().starts_with("Stopped: the reply kept reaching the output limit (8192 tokens). Raise \"Max output tokens\""));
    CHECK_EQ(evs.back()["unfinished"].string_or(""), std::string_view("length"));
}

TEST(the_done_event_says_why_a_turn_stopped_unfinished) {
    {   // the step limit
        Rig rig;
        REQUIRE(rig.app.ok());
        std::vector<Turn> turns;
        for (int i = 0; i < 4; ++i)
            turns.push_back(Turn{{call_ev("c" + std::to_string(i), "list_dir", Json::object({{"path", std::string(".") + std::string(static_cast<std::size_t>(i), '/')}})), done_ev("tool_calls")}});
        rig.models().script(turns);
        auto evs = run(rig, Json::object({{"messages", user_msg("go")}, {"settings", Json::object({{"permission_mode", "auto"}, {"max_steps", 2}})}}));
        CHECK_EQ(evs.back()["unfinished"].string_or(""), std::string_view("steps"));
    }
    {   // the conversation no longer fits the context window
        Rig rig;
        REQUIRE(rig.app.ok());
        rig.models().script({Turn{{error_ev("the request exceeds the available context size, try increasing it")}}});
        auto evs = run(rig, Json::object({{"messages", user_msg("go")}}));
        CHECK_EQ(evs.back()["unfinished"].string_or(""), std::string_view("context"));
    }
    {   // other failures are not "unfinished": compaction would not help
        Rig rig;
        REQUIRE(rig.app.ok());
        rig.models().script({Turn{{error_ev("connection refused")}}});
        auto evs = run(rig, Json::object({{"messages", user_msg("go")}}));
        CHECK(!evs.back().contains("unfinished"));
    }
}
