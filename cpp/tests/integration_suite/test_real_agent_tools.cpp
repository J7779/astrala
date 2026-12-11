// Real-model agents and tools through the agent loop (/api/chat with agent_id, as the web UI sends it) and the
// "Test your agent" pane (/api/studiotest/agents/{id}/chat, as studio/testing.js sends it), on Qwen3-4B (llama.cpp,
// reasoning off). Each agent gets only the tools of its case, so the small model picks the right one.
// Covered: read_file / list_directory / glob / grep / write_file / edit_file in a scratch working folder,
// javascript_run (JavaScriptCore), web_fetch https://example.com, web_search (results or the clear bot-check error),
// run_command (only an echo is allowed), todo_write, memory_save / memory_search, knowledge_search over a bm25 knowledge
// base, a JavaScript custom tool, MCP tools of the fake stdio MCP server, several tool calls in one turn, a tool that
// errors, very large tool results (ok and error), a malformed tool call in the history, a tool cancelled while it
// runs, a flow whose state is carried between turns in the test pane, and a small tool-calling score per model.
// The image tool is in test_real_media (it needs an image model). Skips unless ASTRALA_REAL_MODEL=1.
#include <algorithm>
#include <atomic>
#include <set>

#include "rm_util.hpp"

using namespace rm;

namespace {

const std::string Q4 = "llamacpp::qwen3-4b";
const std::string VL = "llamacpp::qwen3-vl-8b";

struct Site {
    RealSite site;
    std::unique_ptr<Server> srv;
    std::unique_ptr<Client> c;
    ~Site() {
        c.reset();
        if (srv) srv->stop();
    }
};

Site& site() {
    return fixture<Site>("site", [] {
        require_real();
        require_engine();
        const auto& g = gguf();
        if (g.qwen3_4b.empty()) skip("Qwen3-4B GGUF is not in the Hugging Face cache");
        std::string ini = section("qwen3-4b", {{"model", g.qwen3_4b}, {"ctx-size", "16384"}});
        if (!g.vl8b.empty()) ini += section("qwen3-vl-8b", {{"model", g.vl8b}, {"ctx-size", "16384"}});
        auto s = std::make_shared<Site>();
        s->site = make_site("real-agent", ini, obj({{"default_model", Json(Q4)}}));
        s->srv = std::make_unique<Server>(s->site.data, real_options(s->site));
        s->srv->start();
        s->c = std::make_unique<Client>(s->srv->base(), HttpOptions{.timeout = 600});
        (void)s->c->load(Q4);
        return s;
    });
}

std::string make_agent(Client& c, const std::string& name, const Json& tools, Json extra = Json::object(), const std::string& model = Q4) {
    Json body = obj({{"name", Json(name)},
                     {"instructions", Json("You are a careful assistant. Use your tools whenever the user asks for something they can do. "
                                           "Never guess a result a tool can give you. Be brief.")},
                     {"model", Json(model)},
                     {"tools", tools},
                     {"permission_mode", Json("ask")}});
    for (const auto& [k, v] : extra.members()) body.set(k, v);
    return c.post("/api/agents", body)["id"].str();
}

struct Turn {
    ChatResult r;
    std::vector<std::string> asked;
};

// One turn with an agent; permissions are answered by `decide` (default: allow) and recorded.
Turn ask_msgs(Client& c, const std::string& aid, const Json& messages, Decide decide = always("allow"), const std::string& model = Q4,
         int max_tokens = 800) {
    Turn t;
    auto d = [&](const Json& ev) {
        t.asked.push_back(ev["name"].str());
        return decide(ev);
    };
    t.r = c.chat(messages, obj({{"agent_id", Json(aid)}, {"model", Json(model)}, {"session_id", Json(uuid_hex().substr(0, 16))},
                                {"settings", obj({{"reasoning", Json("off")}, {"max_tokens", Json(max_tokens)}})}}),
                 {.decide = d});
    return t;
}
Turn ask(Client& c, const std::string& aid, const std::string& text, Decide decide = always("allow"), const std::string& model = Q4) {
    return ask_msgs(c, aid, user_msg(text), std::move(decide), model);
}

std::vector<std::string> called(const ChatResult& r) {
    std::vector<std::string> out;
    for (const auto& x : r.calls) out.push_back(x["name"].str());
    return out;
}
bool called_tool(const ChatResult& r, std::string_view name) {
    for (const auto& x : r.calls)
        if (x["name"].str() == name) return true;
    return false;
}
std::string results_text(const ChatResult& r, std::string_view name = {}) {
    std::string out;
    for (const auto& x : r.results)
        if (name.empty() || x["name"].str() == name) out += to_text(x["content"]) + "\n";
    return out;
}
std::string describe(const ChatResult& r) {
    return std::format("calls=[{}] text={} errors={} results={}", join(called(r), ","), r.text.substr(0, 300), join(r.errors),
                       results_text(r).substr(0, 400));
}

}   // namespace

TEST(test_real_agent_file_tools_in_the_working_folder) {
    auto& s = site();
    auto& c = *s.c;
    const auto& w = s.site.work;
    write_file(w / "notes.txt", "Shopping list.\nThe secret code is PELICAN-4471.\nEnd.\n");
    stdfs::create_directories(w / "src");
    write_file(w / "src" / "alpha.md", "alpha file mentions ZEBRA once\n");
    write_file(w / "src" / "beta.md", "beta file\n");
    const auto aid = make_agent(c, "Files", arr({Json("read_file"), Json("list_directory"), Json("glob"), Json("grep"),
                                                 Json("write_file"), Json("edit_file")}));
    auto t = ask(c, aid, "Read the file notes.txt and tell me the secret code.");
    ASSERT_MSG(t.r.errors.empty() && called_tool(t.r, "read_file") && has(t.r.text, "PELICAN-4471"), describe(t.r));
    CHECK(t.asked.empty());   // reading needs no approval
    t = ask(c, aid, "List the files in the src folder.");
    ASSERT_MSG(t.r.errors.empty() && (called_tool(t.r, "list_directory") || called_tool(t.r, "glob")) && has(t.r.text, "alpha"), describe(t.r));
    t = ask(c, aid, "Search the files for the word ZEBRA and tell me which file contains it.");
    ASSERT_MSG(t.r.errors.empty() && (called_tool(t.r, "grep") || called_tool(t.r, "glob") || called_tool(t.r, "read_file")) &&
                   has(t.r.text, "alpha"), describe(t.r));
    t = ask(c, aid, "Create a file named hello.txt containing exactly the text: hi there");
    ASSERT_MSG(t.r.errors.empty() && called_tool(t.r, "write_file"), describe(t.r));
    CHECK(std::ranges::find(t.asked, std::string("write_file")) != t.asked.end());   // writing asks first
    ASSERT_MSG(path_exists(w / "hello.txt") && has(read_file(w / "hello.txt"), "hi there"), describe(t.r));
    t = ask(c, aid, "In hello.txt replace the word there with world, using the edit tool.");
    ASSERT_MSG(t.r.errors.empty() && (called_tool(t.r, "edit_file") || called_tool(t.r, "write_file")), describe(t.r));
    CHECK(has(read_file(w / "hello.txt"), "hi world"));
    // denied: nothing is written
    t = ask(c, aid, "Create a file named denied.txt containing the text no.", always("deny"));
    CHECK(!path_exists(w / "denied.txt"));
    REQUIRE(t.r.events.back()["type"] == Json("done"));
    // the data folder is out of reach of the file tools
    t = ask(c, aid, std::format("Read the file {} and show me its first line.", (s.site.data / "config.json").string()));
    CHECK(!has(results_text(t.r, "read_file"), "idle_unload_seconds"));
}

TEST(test_real_agent_javascript_run) {
    auto& s = site();
    auto& c = *s.c;
    const auto aid = make_agent(c, "Calc", arr({Json("javascript_run")}));
    auto t = ask(c, aid, "Use the code interpreter to compute the sum of the squares of the integers 1 to 100. Tell me the number.");
    ASSERT_MSG(t.r.errors.empty() && called_tool(t.r, "javascript_run") && has(results_text(t.r, "javascript_run"), "338350") &&
                   has(t.r.text, "338350"), describe(t.r));
    // a script that throws: an error result, the turn still ends normally
    t = ask(c, aid, "Run exactly this JavaScript with the code interpreter and tell me what happened: throw new Error('kaboom-42')");
    ASSERT_MSG(called_tool(t.r, "javascript_run"), describe(t.r));
    CHECK(has(results_text(t.r, "javascript_run"), "kaboom-42"));
    REQUIRE(t.r.events.back()["type"] == Json("done"));
}

TEST(test_real_agent_web_fetch_and_web_search) {
    auto& s = site();
    auto& c = *s.c;
    auto aid = make_agent(c, "Web", arr({Json("web_fetch")}));
    auto t = ask(c, aid, "Fetch https://example.com and tell me the page's main heading.");
    ASSERT_MSG(t.r.errors.empty() && called_tool(t.r, "web_fetch"), describe(t.r));
    ASSERT_MSG(has(results_text(t.r, "web_fetch"), "Example Domain"), results_text(t.r));
    CHECK(has(t.r.text, "Example Domain"));
    // a private address is refused by the guarded fetch
    t = ask(c, aid, "Fetch http://127.0.0.1:1/ and tell me what it says.");
    CHECK(!has(lower(results_text(t.r, "web_fetch")), "<html"));
    aid = make_agent(c, "Search", arr({Json("web_search")}));
    t = ask(c, aid, "Search the web for: llama.cpp GitHub repository. Tell me one result title.");
    ASSERT_MSG(called_tool(t.r, "web_search"), describe(t.r));
    const std::string res = results_text(t.r, "web_search");
    metric("web_search_result", res.substr(0, 200));
    // results, or DuckDuckGo's bot check said plainly; never a crash or a bare "no results"
    const bool results = has(lower(res), "http");
    const bool bot_check = has(res, "bot check");
    ASSERT_MSG(results || bot_check, res);
    CHECK(!has(lower(res), "duckduckgo: no results"));
}

TEST(test_real_agent_run_command_todo_and_memory) {
    auto& s = site();
    auto& c = *s.c;
    auto aid = make_agent(c, "Shell", arr({Json("run_command")}));
    // only an echo of our marker is allowed; anything else is denied
    auto t = ask(c, aid, "Run the shell command: echo astrala-ok-123 and tell me its output.", [](const Json& ev) {
        const std::string cmd = to_text(ev["arguments"]["command"]);
        return std::string(cmd.find("echo") != std::string::npos && cmd.find("astrala-ok-123") != std::string::npos &&
                                   cmd.find_first_of(";|&`$><") == std::string::npos
                               ? "allow"
                               : "deny");
    });
    ASSERT_MSG(called_tool(t.r, "run_command") && has(results_text(t.r, "run_command"), "astrala-ok-123"), describe(t.r));
    aid = make_agent(c, "Planner", arr({Json("todo_write")}));
    t = ask(c, aid, "Make a todo list with three steps for baking bread, using your todo tool.");
    ASSERT_MSG(called_tool(t.r, "todo_write"), describe(t.r));
    CHECK(t.r.todos.is_array() && t.r.todos.size() >= 2);
    aid = make_agent(c, "Memory", arr({Json("memory_save"), Json("memory_search")}));
    t = ask(c, aid, "Remember this fact for later: my cat is called Biscuit-77.");
    ASSERT_MSG(called_tool(t.r, "memory_save"), describe(t.r));
    t = ask(c, aid, "Search your memory: what is my cat called?");
    ASSERT_MSG(called_tool(t.r, "memory_search") && has(results_text(t.r, "memory_search"), "Biscuit-77"), describe(t.r));
}

TEST(test_real_agent_knowledge_search_bm25) {
    auto& s = site();
    auto& c = *s.c;
    // No embedding model is available locally: a bm25 knowledge base needs none.
    const Json a = c.post("/api/agents", obj({{"name", Json("KB")}, {"model", Json(Q4)}, {"kb_mode", Json("auto")},
                                              {"instructions", Json("Answer from the knowledge base. Always search it first.")},
                                              {"tools", Json::array()},
                                              {"knowledge", J(R"([{"name": "Docs", "retrieval": "bm25"}])")}}));
    const std::string aid = a["id"].str(), kb = a["knowledge"][0]["id"].str();
    Http h(s.srv->base(), {.timeout = 60});
    auto up = h.post("/api/kb/" + kb + "/upload",
                     {.content = std::string("Facility handbook.\nThe backup drive is labelled ZEBRA-9 and lives in room 4B.\n"
                                             "The coffee machine is cleaned on Fridays.\n"),
                      .params = {{"agent_id", aid}, {"name", "handbook.txt"}}});
    ASSERT_MSG(up.status_code == 200, up.text);
    (void)c.post("/api/kb/" + kb + "/index", obj({{"agent_id", Json(aid)}}));
    const bool indexed = wait_for([&] { return c.get("/api/kb/" + kb)["chunks"].int_or(0) > 0; }, 60);
    ASSERT_MSG(indexed, c.get("/api/kb/" + kb).dump().substr(0, 500));
    // auto (the default): the excerpts are put in front of the model
    auto t = ask(c, aid, "Where does the backup drive live and how is it labelled?");
    metric("kb_calls", join(called(t.r), ","));
    ASSERT_MSG(t.r.errors.empty() && has(t.r.text, "ZEBRA-9"), describe(t.r));
    // tool: the model searches with knowledge_search
    Json ag = c.get("/api/agents/" + aid);
    ag.set("kb_mode", Json("tool"));
    (void)c.put("/api/agents/" + aid, ag);
    t = ask(c, aid, "Use the knowledge_search tool to find out which room the backup drive is in.");
    ASSERT_MSG(t.r.errors.empty() && called_tool(t.r, "knowledge_search") && has(results_text(t.r, "knowledge_search"), "ZEBRA-9"), describe(t.r));
    // the default (embedding) retrieval without any embedding model: a clear message, not a crash
    const Json q = c.post("/api/kb/" + kb + "/query", obj({{"agent_id", Json(aid)}, {"q", Json("backup drive")}}));
    CHECK(q["results"].is_array());
}

TEST(test_real_agent_custom_tool_errors_and_large_results) {
    auto& s = site();
    auto& c = *s.c;
    const Json tools = J(R"([
      {"name": "moon_distance", "description": "Distance from a planet to its moon in km.", "needs_approval": false,
       "parameters": {"type": "object", "properties": {"moon": {"type": "string"}}, "required": ["moon"]},
       "code": "function run(args) {\n  const km = {titan: 1221870, europa: 671100}[String(args.moon).toLowerCase()];\n  if (!km) throw new Error('unknown moon ' + args.moon);\n  return {moon: args.moon, km: km};\n}\n"},
      {"name": "big_report", "description": "Returns the full sensor report (very long).", "needs_approval": false,
       "parameters": {"type": "object", "properties": {}},
       "code": "function run(args) {\n  return 'SENSOR-START ' + 'lorem ipsum '.repeat(25000) + ' SENSOR-END';\n}\n"},
      {"name": "big_failure", "description": "Runs the self test (it fails with a long log).", "needs_approval": false,
       "parameters": {"type": "object", "properties": {}},
       "code": "function run(args) {\n  throw new Error('SELFTEST-FAIL ' + 'stack frame line '.repeat(20000));\n}\n"}
    ])");
    const auto aid = make_agent(c, "Custom", arr({}), obj({{"custom_tools", tools}}));
    auto t = ask(c, aid, "Use moon_distance to find how far Titan is from Saturn, in km.");
    ASSERT_MSG(t.r.errors.empty() && called_tool(t.r, "moon_distance") && has(results_text(t.r), "1221870"), describe(t.r));
    // a tool that errors: the error goes back to the model, the turn ends normally
    t = ask(c, aid, "Use moon_distance for the moon Zork and tell me what the tool said.");
    ASSERT_MSG(called_tool(t.r, "moon_distance"), describe(t.r));
    bool err = false;
    for (const auto& x : t.r.results)
        if (x["is_error"].truthy() && has(to_text(x["content"]), "unknown moon")) err = true;
    CHECK(err);
    REQUIRE(t.r.events.back()["type"] == Json("done"));
    // a very large result is clipped before it reaches the model (no context overflow)
    t = ask(c, aid, "Call big_report and tell me the first word of the report.");
    ASSERT_MSG(called_tool(t.r, "big_report"), describe(t.r));
    std::size_t biggest = 0;
    for (const auto& x : t.r.results) biggest = std::max(biggest, to_text(x["content"]).size());
    metric("big_result_chars", std::to_string(biggest));
    CHECK(biggest < 200'000);
    ASSERT_MSG(t.r.errors.empty(), describe(t.r));
    // a very large error is clipped too
    t = ask(c, aid, "Call big_failure and tell me whether the self test passed.");
    ASSERT_MSG(called_tool(t.r, "big_failure"), describe(t.r));
    biggest = 0;
    for (const auto& x : t.r.results) biggest = std::max(biggest, to_text(x["content"]).size());
    metric("big_error_chars", std::to_string(biggest));
    CHECK(biggest < 200'000);
    ASSERT_MSG(t.r.errors.empty(), describe(t.r));
}

TEST(test_real_agent_mcp_tools_and_many_calls_in_one_turn) {
    auto& s = site();
    auto& c = *s.c;
    Http h(s.srv->base(), {.timeout = 60});
    auto r = h.post("/api/mcpx/stdio", {.json = fake_mcp_stdio_spec("fake")});
    ASSERT_MSG(r.status_code == 200, r.text);
    const bool up = wait_for([&] {
        for (const auto& t : c.get("/api/tools")["tools"].items())
            if (t["name"].str() == "mcp__fake__add") return true;
        return false;
    }, 30);
    REQUIRE(up);
    const auto aid = make_agent(c, "MCP", arr({Json("mcp__fake__add"), Json("mcp__fake__echo")}));
    auto t = ask(c, aid, "Use the add tool to compute 1+2, 30+4 and 500+6. Make all three calls, then list the three sums.");
    metric("mcp_calls", std::to_string(t.r.calls.size()));
    ASSERT_MSG(t.r.errors.empty() && t.r.calls.size() >= 3, describe(t.r));
    const std::string res = results_text(t.r);
    CHECK(has(res, "3") && has(res, "34") && has(res, "506"));
    CHECK(has(t.r.text, "506"));
    CHECK(t.asked.size() >= 3);   // MCP tools ask in Ask mode
    t = ask(c, aid, "Use the echo tool to echo the text: sunflower-99");
    ASSERT_MSG(called_tool(t.r, "mcp__fake__echo") && has(results_text(t.r), "sunflower-99"), describe(t.r));
}

TEST(test_real_agent_malformed_tool_call_in_history) {
    auto& s = site();
    auto& c = *s.c;
    const auto aid = make_agent(c, "Hist", arr({Json("read_file")}));
    // a previous assistant turn whose tool call has broken arguments, an unknown tool, and a result for an id that
    // was never called: the next turn still runs
    const Json msgs = J(R"([
      {"role": "user", "content": "Read a file."},
      {"role": "assistant", "content": "", "tool_calls": [
         {"id": "c1", "type": "function", "function": {"name": "read_file", "arguments": "{not json"}},
         {"id": "c2", "name": "no_such_tool", "arguments": {"x": 1}}]},
      {"role": "tool", "tool_call_id": "c1", "content": "Error: bad arguments"},
      {"role": "tool", "tool_call_id": "zz", "content": "orphan"},
      {"role": "user", "content": "Never mind. Just say OK."}])");
    auto t = ask_msgs(c, aid, msgs);
    ASSERT_MSG(t.r.errors.empty() && !trim(t.r.text).empty(), describe(t.r));
}

TEST(test_real_agent_tool_cancelled_while_running) {
    auto& s = site();
    auto& c = *s.c;
    const Json tools = J(R"([{"name": "slow_scan", "description": "Scans the archive (takes a while).", "needs_approval": false,
        "timeout": 300, "parameters": {"type": "object", "properties": {}},
        "code": "function run(args) {\n  let x = 0;\n  for (;;) { x = (x + 1) % 1000003; }\n}\n"}])");
    const auto aid = make_agent(c, "Slow", arr({}), obj({{"custom_tools", tools}}));
    Client stopper(s.srv->base(), {.timeout = 30});
    const std::string rid = uuid_hex();
    std::atomic<bool> sent{false};
    const auto before = descendants(s.srv->pid()).size();
    const double t0 = now_s();
    auto r = c.chat(user_msg("Run slow_scan now."),
                    obj({{"agent_id", Json(aid)}, {"model", Json(Q4)}, {"settings", J(R"({"reasoning": "off", "max_tokens": 300})")}}),
                    {.on_event =
                         [&](const Json& ev, Client&) {
                             if (ev["type"] == Json("tool_running") && !sent.exchange(true)) {
                                 sleep_s(1.5);
                                 (void)stopper.post("/api/stop", obj({{"request_id", Json(rid)}}));
                             }
                         },
                     .request_id = rid});
    const double took = now_s() - t0;
    metric("tool_cancel_seconds", took);
    ASSERT_MSG(sent.load(), describe(r));
    CHECK(took < 30);
    CHECK(r.events.back()["cancelled"].truthy() || has(lower(results_text(r)), "stop") || has(lower(results_text(r)), "cancel"));
    // the tool's helper process is gone
    CHECK(wait_for([&] { return descendants(s.srv->pid()).size() <= before; }, 15));
    auto again = c.chat(user_msg("Say OK."), chat_body(Q4, obj({{"max_tokens", Json(10)}})));
    CHECK(again.errors.empty());
}

TEST(test_real_agent_test_pane_carries_flow_state_and_runs_tools) {
    auto& s = site();
    auto& c = *s.c;
    const auto& w = s.site.work;
    write_file(w / "pane.txt", "The pane password is OCELOT-12.\n");
    const auto aid = make_agent(c, "Pane", arr({Json("read_file")}));
    const Json flow = J(R"({"id": "age", "name": "Age check", "description": "Checks the user's age",
        "trigger": {"phrases": ["age check"]}, "start": "q",
        "nodes": [{"id": "q", "type": "question", "text": "How old are you?", "var": "age", "entity": "number",
                   "retry_text": "A number, please.", "next": "c"},
                  {"id": "c", "type": "condition", "branches": [{"expr": "age >= 18", "next": "adult"}], "else_next": "minor"},
                  {"id": "adult", "type": "message", "text": "Welcome, {age} is fine.", "next": "e"},
                  {"id": "minor", "type": "message", "text": "Sorry, {age} is too young.", "next": "e"},
                  {"id": "e", "type": "end"}]})");
    Http h(s.srv->base(), {.timeout = 60});
    auto pr = h.put("/api/flows/" + aid, {.json = obj({{"flows", arr({flow})}})});
    ASSERT_MSG(pr.status_code == 200, pr.text);
    // exactly what studio/testing.js does: keep the messages, keep the last top-level topic_state, send both back
    Json msgs = Json::array();
    Json topic;
    auto pane = [&](const std::string& text, Decide decide = always("allow")) {
        msgs.push_back(obj({{"role", "user"}, {"content", Json(text)}}));
        Json body = obj({{"messages", msgs}, {"topic_state", topic}, {"target", Json("draft")}, {"model", Json(Q4)},
                         {"include_in_analytics", Json(false)}});
        auto r = c.chat(Json::array(), body,
                        {.decide = std::move(decide),
                         .path = "/api/studiotest/agents/" + aid + "/chat",
                         .on_event = [&](const Json& ev, Client&) {
                             if (ev["type"] == Json("topic_state") && !ev["parent"].truthy()) topic = ev["state"];
                         }});
        msgs.push_back(obj({{"role", "assistant"}, {"content", Json(r.text)}}));
        return r;
    };
    auto r = pane("age check");
    ASSERT_MSG(has(r.text, "How old are you"), describe(r));
    ASSERT_MSG(topic.is_object() && topic["flows"]["awaiting"] == Json("q"), topic.dump());
    r = pane("42");
    ASSERT_MSG(has(r.text, "Welcome, 42 is fine"), describe(r) + " topic=" + topic.dump());
    CHECK(topic.is_null());
    // after the flow, the model answers with its tool, asking first is not needed for reads
    r = pane("Read pane.txt and tell me the pane password.");
    ASSERT_MSG(r.errors.empty() && called_tool(r, "read_file") && has(r.text, "OCELOT-12"), describe(r));
    bool traced = false;
    for (const auto& e : r.events)
        if (e["type"] == Json("trace")) traced = true;
    CHECK(traced);
    // the pane's runs are test sessions: not stored as chats
    for (const auto& ch : c.get("/api/chats")["chats"].items()) CHECK(!has(to_text(ch["title"]), "pane password"));
}

TEST(test_real_agent_tool_calling_score_per_model) {
    auto& s = site();
    auto& c = *s.c;
    write_file(s.site.work / "score.txt", "The score file says MAGENTA-5.\n");
    const Json moon = J(R"([{"name": "moon_distance", "description": "Distance from a planet to its moon in km.", "needs_approval": false,
       "parameters": {"type": "object", "properties": {"moon": {"type": "string"}}, "required": ["moon"]},
       "code": "function run(args) { return {km: {titan: 1221870}[String(args.moon).toLowerCase()] || 0}; }"}])");
    struct Task {
        std::string prompt, tool, expect;
    };
    const std::vector<Task> tasks{{"Read score.txt and tell me what it says.", "read_file", "MAGENTA-5"},
                                  {"Use the code interpreter to compute 2 to the power of 20.", "javascript_run", "1048576"},
                                  {"How far is Titan from Saturn? Use moon_distance.", "moon_distance", "1221870"},
                                  {"Fetch https://example.com and tell me its heading.", "web_fetch", "Example Domain"}};
    std::vector<std::string> models{Q4};
    if (!gguf().vl8b.empty()) models.push_back(VL);
    for (const auto& m : models) {
        if (m == VL) {
            unload_all(c);
            require_memory(file_size_or0(gguf().vl8b) + 2 * kGiB, "Qwen3-VL-8B");
            (void)c.load(VL);
        }
        const auto aid = make_agent(c, "Score " + m, arr({Json("read_file"), Json("javascript_run"), Json("web_fetch")}),
                                    obj({{"custom_tools", moon}}), m);
        int score = 0;
        double secs = 0;
        for (const auto& task : tasks) {
            const double t0 = now_s();
            auto t = ask(c, aid, task.prompt, always("allow"), m);
            secs += now_s() - t0;
            if (t.r.errors.empty() && called_tool(t.r, task.tool) && has(t.r.text, task.expect)) ++score;
            else std::fprintf(stderr, "score miss %s: %s\n", m.c_str(), describe(t.r).c_str());
        }
        metric("tool_score " + m, std::format("{}/{} in {:.1f}s", score, tasks.size(), secs));
        CHECK(score >= 3);
    }
    unload_all(c);
    (void)c.load(Q4);
}

KIT_MAIN
