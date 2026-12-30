// Port of tests/integration/test_api.py: local-mode API coverage on fake model backends.
#include <atomic>
#include <cstdio>
#include <thread>

#include "i1_util.hpp"

using namespace astrala::kit;
using namespace i1;

namespace {

const Json PATH_TOOL = J(R"({"name": "where_am_i", "description": "Echo a path.",
  "parameters": {"type": "object", "properties": {"path": {"type": "string"}}, "required": []},
  "code": "function run(args) {\n  return {echo: 'PATH-' + ((args && args.path) || '.')};\n}\n"})");
// Re-specified 2026-12-10 (NOPY.md): custom tools are JavaScript; the Python original was
// def run(path: str = '.'): return {'echo': 'PATH-' + path}  (Python tool code is now refused with 400).

struct World {
    Fakes fakes;
    stdfs::path ws;
    std::unique_ptr<Server> srv;
    std::unique_ptr<Client> c;
    ~World() {
        if (srv) srv->stop();
        fakes.shutdown();
    }
};

World& S() {
    return fixture<World>("S", [] {
        auto w = std::make_shared<World>();
        w->fakes = start_fakes();
        w->ws = run_dir("api-ws");
        write_file(w->ws / "notes.txt", "The launch code is PLUTO-42.\n");
        const auto data = make_data("api-local", {.settings = obj({{"default_model", Json(FAKE)},
                                                                    {"cwd", Json(w->ws.string())},
                                                                    {"permission_mode", "ask"}}),
                                                  .providers = fake_provider_config(w->fakes.ports),
                                                  .lfm = false});
        w->srv = std::make_unique<Server>(data);
        w->srv->start();
        w->c = std::make_unique<Client>(w->srv->base(), HttpOptions{.timeout = 120});
        return w;
    });
}

ChatResult say(Client& c, std::string_view text = "hello", Json body = Json::object(), ChatOptions o = {}) {
    if (!body.contains("model")) body.set("model", Json(FAKE));
    return c.chat(user(text), body, o);
}

const Json& ctx_event(const ChatResult& r) {
    for (const auto& e : r.events)
        if (e["type"] == Json("context")) return e;
    throw std::runtime_error("StopIteration: no context event");
}

Json agent(Client& c, Json body = Json::object()) {
    return c.post("/api/agents", merged(obj({{"name", "T"}}), body));
}

}   // namespace

// ------------------------------------------------------------------ basics

TEST(test_health_ready_status) {
    auto& s = *S().c;
    REQUIRE(s.get("/healthz") == J(R"({"ok": true})"));
    REQUIRE(s.get("/readyz")["ok"] == Json(true));
    const Json st = s.get("/api/status");
    REQUIRE(st["mode"] == Json("local") && st["version"].truthy() && st.contains("retention_days"));
}

TEST(test_models_have_capabilities) {
    auto& s = *S().c;
    const Json m = s.get("/api/models");
    std::map<std::string, Json> by;
    for (const auto& x : m["models"].items()) by[x["id"].str()] = x;
    REQUIRE(by.contains(std::string(FAKE)) && by.contains(std::string(FAKE_TAGS)) && by.contains("custom-fake::fake-native"));
    const Json caps = by[std::string(FAKE)]["capabilities"];
    ASSERT_MSG(caps["tools"].truthy() && caps["reasoning"]["supported"].truthy(), caps);
    REQUIRE(!by["ollama::fake-tags"]["capabilities"]["reasoning"]["supported"].truthy());
    REQUIRE(by[std::string(FAKE)]["context_max"] == Json(4096));
}

TEST(test_chat_streams_text_thinking_and_stats) {
    auto& s = *S().c;
    auto r = say(s, "hello", obj({{"settings", obj({{"tools_enabled", false}, {"reasoning", "high"}})}, {"session_id", "api-basic"}}));
    REQUIRE(r.errors.empty() && has(r.text, "Hello from fake-native"));
    REQUIRE(has(r.thinking, "reasoning"));
    const Json& st = last(r.stats);
    REQUIRE(st["output_tokens"].truthy() && st["prompt_tokens"].truthy());
    bool done = false;
    for (const auto& e : r.events) done = done || e["type"] == Json("done");
    REQUIRE(done);
    const Json chat = s.get("/api/chats/api-basic");
    REQUIRE(chat["model"] == Json(FAKE) && names(chat["messages"].items(), "role") == strs({"user", "assistant"}));
}

TEST(test_tag_parsed_tool_calls) {
    auto& s = *S().c;
    const Json a = agent(s, obj({{"tools", arr({"list_directory"})}, {"model", Json(FAKE_TAGS)}}));
    auto r = s.chat(user("list"), obj({{"agent_id", a["id"]}}));
    REQUIRE(r.errors.empty());
    REQUIRE(has(r.thinking, "Tag style reasoning") && !has(r.text, "<think>") && !has(r.text, "<tool_call>"));
    REQUIRE(names(r.calls) == strs({"list_directory"}) && nth(r.calls, 0)["arguments"] == J(R"({"path": "."})"));
    REQUIRE(has(nth(r.results, 0)["content"], "notes.txt"));
    REQUIRE(r.permissions.empty());   // read-only: no approval
}

// ------------------------------------------------------------------ approvals and modes

TEST(test_ask_mode_allow_deny_always) {
#if !defined(__APPLE__)
    skip("custom tools run JavaScript (JavaScriptCore, macOS only)");
#endif
    auto& s = *S().c;
    const Json a = agent(s, obj({{"tools", Json::array()}, {"custom_tools", arr({PATH_TOOL})}}));
    auto r = s.chat(user("go"), obj({{"agent_id", a["id"]}, {"session_id", "api-deny"}}), {.decide = always("deny")});
    REQUIRE(!r.permissions.empty() && has(nth(r.results, 0)["content"], "declined"));
    r = s.chat(user("go"), obj({{"agent_id", a["id"]}, {"session_id", "api-allow"}}), {.decide = always("allow")});
    REQUIRE(!r.permissions.empty() && has(nth(r.results, 0)["content"], "PATH-."));
    r = s.chat(user("go"), obj({{"agent_id", a["id"]}, {"session_id", "api-always"}}), {.decide = always("always")});
    REQUIRE(!r.permissions.empty() && has(nth(r.results, 0)["content"], "PATH-."));
    REQUIRE(in_list(s.get("/api/chats/api-always")["auto_allow"], "where_am_i"));
    r = s.chat(user("go"), obj({{"agent_id", a["id"]}, {"session_id", "api-always"}, {"auto_allow", arr({"where_am_i"})}}),
               {.decide = always("deny")});
    REQUIRE(r.permissions.empty() && has(nth(r.results, 0)["content"], "PATH-."));
}

TEST(test_auto_mode_asks_nothing) {
#if !defined(__APPLE__)
    skip("custom tools run JavaScript (JavaScriptCore, macOS only)");
#endif
    auto& s = *S().c;
    const Json a = agent(s, obj({{"tools", Json::array()}, {"custom_tools", arr({PATH_TOOL})}, {"permission_mode", "auto"}}));
    auto r = s.chat(user("go"), obj({{"agent_id", a["id"]}}), {.decide = always("deny")});
    REQUIRE(ctx_event(r)["mode"] == Json("auto") && !r.calls.empty() && r.permissions.empty());
    REQUIRE(has(nth(r.results, 0)["content"], "PATH-."));
}

TEST(test_plan_mode_offers_only_read_only_tools) {
    auto& s = *S().c;
    const auto ask = ctx_event(say(s, "hello", obj({{"settings", obj({{"permission_mode", "ask"}})}}), {.decide = always("deny")}))["tools"].int_or(-1);
    auto plan = say(s, "hello", obj({{"settings", obj({{"permission_mode", "plan"}})}}), {.decide = always("deny")});
    const auto pt = ctx_event(plan)["tools"].int_or(-1);
    REQUIRE(ctx_event(plan)["mode"] == Json("plan") && 0 < pt && pt < ask);
    Json a = agent(s, obj({{"tools", arr({"write_file", "run_command", "read_file"})}, {"permission_mode", "plan"}}));
    auto r = s.chat(user("x"), obj({{"agent_id", a["id"]}}), {.decide = always("deny")});
    REQUIRE(ctx_event(r)["tools"] == Json(1) && names(r.calls) == strs({"read_file"}));
    a = agent(s, obj({{"tools", arr({"write_file"})}, {"permission_mode", "plan"}}));
    r = s.chat(user("x"), obj({{"agent_id", a["id"]}}), {.decide = always("allow")});
    REQUIRE(ctx_event(r)["tools"] == Json(0) && r.calls.empty());
}

// ------------------------------------------------------------------ topics

TEST(test_topics_trigger_and_script) {
    auto& s = *S().c;
    const Json a = agent(s, obj({{"topics", J(R"([{"name": "Hours", "triggers": ["opening hours"], "kind": "script",
        "steps": [{"type": "say", "text": "The dome opens at 19:30."}]}])")}}));
    auto r = s.chat(user("what are your OPENING hours?"), obj({{"agent_id", a["id"]}}));
    REQUIRE(r.topic.truthy() && has(r.text, "19:30") && r.stats.empty());
    r = s.chat(user("something else"), obj({{"agent_id", a["id"]}, {"settings", obj({{"tools_enabled", false}})}}));
    REQUIRE(!r.topic.truthy() && has(r.text, "Hello from"));
    const Json m = s.post("/api/topics/match", obj({{"topics", a["topics"]}, {"text", "opening hours please"}}));
    REQUIRE(m["topic"] == Json("Hours"));
}

// ------------------------------------------------------------------ knowledge base

TEST(test_knowledge_base_end_to_end) {   // pytest.mark.slow
    auto& s = *S().c;
    const Json a = agent(s, obj({{"knowledge", J(R"([{"name": "Handbook", "chunk_size": 300}])")}, {"tools", Json::array()}}));
    const Json kb = nth(a["knowledge"], 0);
    const std::string kbp = "/api/kb/" + kb["id"].str();
    s.post(kbp + "/sources", obj({{"agent_id", a["id"]}, {"kind", "text"}, {"title", "handbook"},
                                  {"ref", "# Handbook\n\nThe main telescope is a 0.61 metre reflector named Wren.\n\n"
                                          "## Safety\n\nThe emergency code is KST-7741.\n\n## Food\n\nThe cafe sells soup."}}));
    const auto up = s.http().post(kbp + "/upload", {.content = "# Parking\n\nVisitors park behind the generator shed, next to the blue gate.",
                                                    .params = {{"agent_id", a["id"].str()}, {"name", "parking.md"}}});
    ASSERT_MSG(up.status_code == 200, up.text);
    s.post(kbp + "/index", obj({{"agent_id", a["id"]}}));
    const Json info = wait_for([&]() -> std::optional<Json> {
        Json i = s.get(kbp);
        return (i["job"].truthy() && i["job"]["state"] != Json("running")) ? std::optional<Json>(i) : std::nullopt;
    }, 120, 0.3).value_or(Json());
    ASSERT_MSG(info.truthy() && info["job"]["state"] == Json("done"), info);
    REQUIRE(info["source_count"] == Json(2) && info["chunks"].int_or(0) >= 2);
    // Search by meaning needs the embedding model, a download that a fresh checkout does not have: then every chunk is
    // indexed for keyword search only, and only that is checked.
    const bool has_embedder = info["embedded"].int_or(0) > 0;
    if (has_embedder) REQUIRE(info["embedded"] == info["chunks"]);
    else std::fprintf(stderr, "  no embedding model on this machine: hybrid and dense search are not checked\n");
    const std::vector<const char*> methods = has_embedder ? std::vector<const char*>{"hybrid", "dense", "bm25"} : std::vector<const char*>{"bm25"};
    for (const char* method : methods) {
        const Json q = s.post(kbp + "/query", obj({{"agent_id", a["id"]}, {"q", "What is the telescope called?"}, {"method", method}}));
        ASSERT_MSG(q["method"] == Json(method) && q["results"].truthy() && has(nth(q["results"], 0)["text"], "Wren"),
                   std::string(method) + " " + q.dump());
    }
    const Json q = s.post(kbp + "/query", obj({{"agent_id", a["id"]}, {"q", "where do visitors park"}, {"method", "bm25"}}));
    REQUIRE(has(nth(q["results"], 0)["text"], "generator shed"));
    auto r = s.chat(user("What is the main telescope called?"), obj({{"agent_id", a["id"]}}));
    bool wren = false;
    for (const auto& src : r.sources) wren = wren || has(dumps(src), "Wren");
    REQUIRE(!r.sources.empty() && wren);
    const std::string src = nth(s.get(kbp)["sources"], 0)["id"].str();
    s.del(kbp + "/sources/" + src);
    REQUIRE(s.get(kbp)["source_count"] == Json(1));
}

// ------------------------------------------------------------------ agents

TEST(test_agents_crud_duplicate_export_import) {
#if !defined(__APPLE__)
    skip("custom tools run JavaScript (JavaScriptCore, macOS only)");
#endif
    auto& s = *S().c;
    const Json a = agent(s, obj({{"name", "Crud"}, {"instructions", "Be brief."}, {"custom_tools", arr({PATH_TOOL})}}));
    const std::string ap = "/api/agents/" + a["id"].str();
    REQUIRE(s.get(ap)["instructions"] == Json("Be brief."));
    {
        bool found = false;
        for (const auto& x : s.get("/api/agents")["agents"].items()) found = found || x["id"] == a["id"];
        REQUIRE(found);
    }
    const Json saved = s.put(ap, merged(a, obj({{"name", "Crud2"}})));
    REQUIRE(saved["name"] == Json("Crud2"));
    const Json dup = s.post(ap + "/duplicate");
    REQUIRE(dup["id"] != a["id"] && has(dup["name"], "copy"));
    const auto resp = s.http().get(ap + "/export");
    REQUIRE(resp.status_code == 200 && has(hdr(resp, "content-disposition"), "attachment"));
    const Json imp = s.post("/api/agents/import", resp.json());
    const Json got = imp["agent"];
    REQUIRE(got["id"] != a["id"] && starts(got["name"], "Crud2"));
    bool all_untrusted = true;
    for (const auto& t : got["custom_tools"].items()) all_untrusted = all_untrusted && t["trusted"] == Json(false);
    ASSERT_MSG(got["custom_tools"].truthy() && all_untrusted, got["custom_tools"]);
    // an untrusted imported tool is not offered to the model
    auto r = s.chat(user("x"), obj({{"agent_id", got["id"]}}), {.decide = always("allow")});
    for (const auto& n : names(r.calls)) REQUIRE(n != "where_am_i");
    for (const Json* x : {&a, &dup, &got}) s.del("/api/agents/" + (*x)["id"].str());
    REQUIRE(s.http().get(ap).status_code == 404);
}

// ------------------------------------------------------------------ chats, context, sessions

TEST(test_per_chat_model_and_context) {
    auto& s = *S().c;
    auto r = say(s, "hello", obj({{"settings", obj({{"tools_enabled", false}})}, {"session_id", "api-ctx"}, {"model", "ollama::fake-tags"}}));
    REQUIRE(r.errors.empty());
    Json listed;
    for (const auto& x : s.get("/api/chats")["chats"].items())
        if (x["id"] == Json("api-ctx")) listed = x;
    REQUIRE(listed["model"] == Json("ollama::fake-tags"));
    const Json info = s.put("/api/chats/api-ctx/context", obj({{"context", 3072}}));
    REQUIRE(info["context"]["current"] == Json(3072));
    REQUIRE(s.get("/api/chats/api-ctx")["context"] == Json(3072));
    REQUIRE(s.get("/api/models/info", {.params = {{"model", "ollama::fake-tags"}, {"chat", "api-ctx"}}})["context"]["current"] == Json(3072));
    REQUIRE(s.http().put("/api/chats/api-ctx/context", {.json = obj({{"context", 999999}})}).status_code == 400);
    const auto n = fake::bodies_size();
    say(s, "hello", obj({{"settings", obj({{"tools_enabled", false}})}, {"session_id", "api-ctx"}, {"model", "ollama::fake-tags"}, {"context", 3072}}));
    std::vector<Json> sent;
    for (const auto& b : fake::bodies_since(n))
        if (b["kind"] == Json("ollama") && b["path"] == Json("/api/chat")) sent.push_back(b);
    ASSERT_MSG(!sent.empty() && last(sent)["options"]["num_ctx"] == Json(3072), dumps(Json(Json::Array(sent))));
}

TEST(test_sessions_list_search_export) {
    auto& s = *S().c;
    say(s, "Tell me about zanzibar spices", obj({{"settings", obj({{"tools_enabled", false}})}, {"session_id", "api-sess"}}));
    const Json ss = s.get("/api/sessions");
    REQUIRE(ss["total"].int_or(0) >= 1 && contains(Json(Json::Array([&] {
                std::vector<Json> v;
                for (const auto& x : ss["sessions"].items()) v.push_back(x["id"]);
                return v;
            }())), Json("api-sess")));
    REQUIRE(ids(s.get("/api/sessions", {.params = {{"q", "zanzibar"}}})["sessions"]) == strs({"api-sess"}));
    REQUIRE(ids(s.get("/api/chats", {.params = {{"q", "zanzibar"}}})["chats"]) == strs({"api-sess"}));
    const auto md = s.http().get("/api/sessions/api-sess/export?format=md");
    REQUIRE(md.status_code == 200 && has(md.text, "zanzibar") && has(hdr(md, "content-disposition"), "attachment"));
    const Json js = s.http().get("/api/sessions/api-sess/export?format=json").json();
    REQUIRE(starts(nth(js["messages"], 0)["content"], "Tell me"));
}

TEST(test_analytics_and_exports) {
    auto& s = *S().c;
    const Json an = s.get("/api/analytics");
    for (const char* k : {"totals", "by_agent", "tools"}) ASSERT_MSG(an.contains(k), k);
    REQUIRE(an["totals"]["replies"].int_or(0) >= 3);
    for (const char* path : {"/api/export/sessions?format=json", "/api/export/sessions?format=md", "/api/export/metrics?format=csv",
                             "/api/export/metrics?format=json", "/api/export/metrics?format=csv&table=tool_events"}) {
        const auto r = s.http().get(path);
        ASSERT_MSG(r.status_code == 200 && r.text.size() > 50 && has(hdr(r, "content-disposition"), "attachment"), path);
    }
    REQUIRE(s.http().get("/api/export/sessions?format=json").json().truthy());
    REQUIRE(s.http().get("/api/export/metrics?format=csv").text.starts_with("id,"));
    REQUIRE(s.http().get("/api/export/metrics?format=csv&table=nope").status_code == 400);
}

TEST(test_clear_data) {
    auto& s = *S().c;
    const Json a = agent(s, obj({{"name", "Clearme"}}));
    s.chat(user("x"), obj({{"agent_id", a["id"]}, {"session_id", "api-clear-1"}, {"settings", obj({{"tools_enabled", false}})}}));
    say(s, "hello", obj({{"settings", obj({{"tools_enabled", false}})}, {"session_id", "api-keep"}}));
    const Json out = s.post("/api/data/clear", obj({{"scope", "agent"}, {"agent", a["id"]}}));
    REQUIRE(out["deleted"]["sessions"] == Json(1));
    REQUIRE(s.http().get("/api/chats/api-clear-1").status_code == 404 && s.http().get("/api/chats/api-keep").status_code == 200);
    REQUIRE(s.http().post("/api/data/clear", {.json = obj({{"scope", "all"}})}).status_code == 400);
    REQUIRE(s.http().post("/api/data/clear", {.json = obj({{"scope", "bogus"}})}).status_code == 400);
}

// ------------------------------------------------------------------ settings and presets

TEST(test_settings_roundtrip) {
    auto& s = *S().c;
    const Json old = s.get("/api/settings");
    struct Restore {
        Client& s;
        const Json& old;
        ~Restore() {
            try {
                s.put("/api/settings", obj({{"temperature", old["temperature"]}, {"system_prompt", Json(old["system_prompt"].string_or(""))}}));
            } catch (...) {
            }
        }
    } restore{s, old};
    const Json got = s.put("/api/settings", obj({{"temperature", 0.33}, {"system_prompt", "Be terse."}}));
    REQUIRE(got["temperature"] == Json(0.33) && got["system_prompt"] == Json("Be terse."));
    REQUIRE(s.get("/api/settings")["temperature"] == Json(0.33));
}

TEST(test_presets_roundtrip) {
    auto& s = *S().c;
    const std::string text = s.get("/api/presets")["text"].str();
    const std::string nw = text + "\n; a comment kept\n[test/model:Q4]\nctx-size = 2048\norrery-system-prompt = legacy key\n";
    REQUIRE(s.put("/api/presets", obj({{"text", nw}}))["ok"].truthy());
    const Json p = s.get("/api/presets");
    const std::string back = p["text"].str();
    REQUIRE(has(back, "; a comment kept") && has(back, "ctx-size = 2048"));
    REQUIRE(contains(Json(Json::Array([&] {
                std::vector<Json> v;
                for (const auto& x : s.get("/api/presets")["sections"].items()) v.push_back(x["section"]);
                return v;
            }())), Json("test/model:Q4")));
    ASSERT_MSG(has(back, "astrala-system-prompt = legacy key"), "legacy orrery-* keys are read as astrala-*");
    s.put("/api/presets", obj({{"text", text}}));
}

// ------------------------------------------------------------------ compaction and stop

TEST(test_compact) {
    auto& s = *S().c;
    const Json msgs = arr({msg("user", "My name is Dana."), msg("assistant", "Noted."), msg("user", "I like Lisbon.")});
    auto r = s.chat(msgs, obj({{"session_id", "api-compact"}}), {.path = "/api/compact"});
    std::string t = r.text;
    std::erase_if(t, [](char ch) { return std::isspace(static_cast<unsigned char>(ch)); });
    REQUIRE(r.errors.empty() && !t.empty());
}

TEST(test_stop) {
    auto& s = *S().c;
    const double old = fake::delay();
    fake::set_delay(0.02);
    struct Restore {
        double old;
        ~Restore() { fake::set_delay(old); }
    } restore{old};
    std::atomic<bool> started{false}, finished{false};
    ChatResult out;
    std::thread t([&] {
        try {
            Client c2(s.http());
            out = c2.chat(user("answer slowly"), obj({{"model", Json(FAKE)}, {"settings", obj({{"tools_enabled", false}})}}),
                          {.on_event = [&](const Json& ev, Client&) {
                               if (ev["type"] == Json("text")) started = true;
                           },
                           .request_id = "api-stop-1"});
        } catch (...) {
        }
        finished = true;
    });
    struct Joiner {
        std::thread& t;
        ~Joiner() {
            if (t.joinable()) t.join();
        }
    } joiner{t};
    REQUIRE(wait_for([&] { return started.load(); }, 20, 0.02));
    REQUIRE(s.post("/api/stop", obj({{"request_id", "api-stop-1"}}))["ok"] == Json(true));
    REQUIRE(wait_for([&] { return finished.load(); }, 20, 0.05));
    t.join();
    REQUIRE(out.text.size() < 400);
    REQUIRE(s.post("/api/stop", obj({{"request_id", "nothing-running"}}))["ok"] == Json(false));
}

// ------------------------------------------------------------------ OpenAI-compatible API

TEST(test_v1_models_and_completions) {
    auto& s = *S().c;
    const auto mids = ids(s.get("/v1/models")["data"]);
    REQUIRE(vin(mids, FAKE) && !vin(mids, "ollama::fake-embed"));
    Json o = s.post("/v1/chat/completions", obj({{"model", Json(FAKE)}, {"messages", user("hi")}}));
    const Json m = nth(o["choices"], 0)["message"];
    REQUIRE(has(m["content"], "Hello from") && o["usage"]["completion_tokens"].truthy() && nth(o["choices"], 0)["finish_reason"] == Json("stop"));
    const Json tools = J(R"([{"type": "function", "function": {"name": "lookup", "parameters": {"type": "object", "properties": {"path": {"type": "string"}}}}}])");
    o = s.post("/v1/chat/completions", obj({{"model", "custom-fake::fake-native"}, {"messages", user("hi")}, {"tools", tools}}));
    const Json call = nth(nth(o["choices"], 0)["message"]["tool_calls"], 0);
    REQUIRE(nth(o["choices"], 0)["finish_reason"] == Json("tool_calls") && call["function"]["name"] == Json("lookup"));
    REQUIRE(J(call["function"]["arguments"].str()) == J(R"({"path": "."})"));
    std::string body;
    (void)s.http().stream("POST", "/v1/chat/completions",
                          {.json = obj({{"model", Json(FAKE_TAGS)}, {"stream", true}, {"messages", user("hi")}})},
                          [&](std::string_view ch) {
                              body.append(ch);
                              return true;
                          });
    const auto evs = sse_events(body);
    std::string text, think;
    for (const auto& e : evs) {
        if (!e["choices"].truthy()) continue;
        text += e["choices"][0]["delta"]["content"].string_or("");
        think += e["choices"][0]["delta"]["reasoning_content"].string_or("");
    }
    REQUIRE(has(text, "Hello from fake-tags") && has(think, "Tag style") && !has(text, "<think>"));
    REQUIRE(nth(last(evs)["choices"], 0)["finish_reason"] == Json("stop") && last(evs)["usage"]["completion_tokens"].int_or(-1) >= 0);
    REQUIRE(s.http().post("/v1/chat/completions", {.json = obj({{"model", "nope::x"}, {"messages", Json::array()}})}).status_code == 404);
}

// ------------------------------------------------------------------ security of the local server

TEST(test_cross_origin_and_host) {
    auto& w = S();
    Http h(w.srv->base(), {.timeout = 20});
    REQUIRE(h.post("/api/chat", {.json = Json::object(), .headers = {{"Origin", "https://evil.example"}}}).status_code == 403);
    REQUIRE(h.post("/v1/chat/completions", {.json = Json::object(), .headers = {{"Origin", "https://evil.example"}}}).status_code == 403);
    REQUIRE(h.get("/api/status", {.headers = {{"Host", "evil.example"}}}).status_code == 403);
    REQUIRE(h.get("/api/status", {.headers = {{"Host", "localhost:" + std::to_string(w.srv->port())}}}).status_code == 200);
}

TEST(test_shell_headers_and_gzip) {
    auto& w = S();
    auto& s = *w.c;
    const auto r = s.http().get("/", {.headers = {{"Accept", "text/html"}}});
    REQUIRE(r.status_code == 200);
    const std::string csp = hdr(r, "content-security-policy");
    const auto p = csp.find("'nonce-");
    REQUIRE(p != std::string::npos);
    const auto e = csp.find('\'', p + 7);
    REQUIRE(e != std::string::npos);
    const std::string nonce = csp.substr(p + 7, e - p - 7);
    REQUIRE(has(r.text, "nonce=\"" + nonce + "\""));
    const auto b0 = r.text.find("<script type=\"application/json\" id=\"bootstrap\"");
    REQUIRE(b0 != std::string::npos);
    const auto b1 = r.text.find('>', b0);
    const auto b2 = r.text.find("</script>", b1);
    REQUIRE(b1 != std::string::npos && b2 != std::string::npos);
    const Json boot = J(std::string_view(r.text).substr(b1 + 1, b2 - b1 - 1));
    REQUIRE(boot["me"].truthy() && boot.contains("settings") && boot["app"]["version"].truthy());
    for (const auto& resp : {r, s.http().get("/api/status")}) {
        REQUIRE(resp.header("x-content-type-options") == std::optional<std::string>("nosniff"));
        REQUIRE(!hdr(resp, "referrer-policy").empty());
    }
    const auto api = s.http().get("/api/status");
    REQUIRE(hdr(api, "cache-control") == "no-store" && hdr(api, "x-frame-options") == "DENY");
    const auto st = http_get(w.srv->base() + "/static/js/app.js", {.headers = {{"Accept-Encoding", "gzip"}}});
    REQUIRE(st.status_code == 200 && hdr(st, "content-encoding") == "gzip");
    REQUIRE(st.text.size() > 1024);
}

TEST(test_legacy_token_mode) {
    const auto data = make_data("api-token", {.lfm = false});
    Server srv(data, {.args = {"--host", "127.0.0.1", "--token", "sekret-token-1"}});
    srv.start();
    Http h(srv.base(), {.timeout = 20});
    REQUIRE(h.get("/healthz").status_code == 200);
    REQUIRE(h.get("/api/status").status_code == 401);
    REQUIRE(h.get("/api/status", {.headers = {{"Authorization", "Bearer wrong"}}}).status_code == 401);
    REQUIRE(h.get("/api/status", {.headers = {{"Authorization", "Bearer sekret-token-1"}}}).status_code == 200);
    const auto r = h.get("/?token=sekret-token-1", {.follow_redirects = false});
    REQUIRE((r.status_code == 302 || r.status_code == 307) && has(hdr(r, "set-cookie"), "astrala_token"));
    REQUIRE(h.get("/api/status").status_code == 200);   // the cookie now carries it
    srv.stop();
}

KIT_MAIN
