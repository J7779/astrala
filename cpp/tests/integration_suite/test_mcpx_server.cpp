// Port of tests/integration/test_mcpx_server.py (slice I4).
// Since 2026-12-10 (builder "tools"): the agent tool python_run is javascript_run (JavaScript in JavaScriptCore); the
// assertions name the new tool and its refusal text ("Give the JavaScript code"), otherwise unchanged.
// mcpx end to end on harness servers with the fake model backend:
// * local mode: a stdio MCP server added through the API - lifecycle, log, secret in the environment never returned,
//   tools next to URL tools, a tool call through the agent (fake model calls it, Ask mode approval), resources and
//   prompts, Astrala's own MCP endpoint used by an MCP client with a personal API key;
// * server mode: /v1/mcp off by default, per-user enablement, cross-user isolation, wrong key / session refused, role
//   checks on admin routes, stdio servers refused without the config switch.
//
// Fakes written here (the kit has none yet; listed under "Requests" in cpp/docs/status/conformance_i4.md):
// * tests/fake_mcp_stdio.py -> this executable run as `<self> --fake-mcp-stdio`: the same tools, resource and prompt,
//   answers shaped as the mcp SDK's (cpp/tests/kit/fixtures/mcp_stdio_responses.jsonl).
// * the mcp SDK's streamable-HTTP client -> mcp_http_session() below (initialize, notifications/initialized,
//   tools/list, tools/call with the Mcp-Session-Id the server hands out; JSON or SSE answers).
// * tools/astrala_mcp_stdio.py -> the C++ bridge astrala-mcp-stdio (NP-06) of this build, or $ASTRALA_MCP_STDIO_BIN.

#include <climits>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <string>

#include "i4_util.hpp"

using namespace astrala::kit;
using namespace i4;

namespace {

std::string g_self;   // absolute path of this executable

// ------------------------------------------------------------------ the fake stdio MCP server (tests/fake_mcp_stdio.py)
Json tool_def(std::string_view name, std::string_view desc, Json props, Json required, std::string_view out_type) {
    Json in = obj({{"properties", std::move(props)}, {"type", Json("object")}, {"title", Json(std::string(name) + "Arguments")}});
    if (required.size()) in.set("required", std::move(required));
    return obj({{"description", Json(desc)},
                {"inputSchema", std::move(in)},
                {"name", Json(name)},
                {"outputSchema", obj({{"properties", obj({{"result", obj({{"title", Json("Result")}, {"type", Json(out_type)}})}})},
                                      {"required", arr({Json("result")})},
                                      {"type", Json("object")},
                                      {"title", Json(std::string(name) + "Output")}})}});
}

Json tools_list() {
    std::string desc = "A tool whose description can change.";
    if (const char* f = std::getenv("FAKE_MCP_DESC_FILE"); f && path_exists(f)) {
        std::string t = read_file(f);
        while (!t.empty() && std::isspace(static_cast<unsigned char>(t.back()))) t.pop_back();
        while (!t.empty() && std::isspace(static_cast<unsigned char>(t.front()))) t.erase(t.begin());
        if (!t.empty()) desc = t;
    }
    const Json str = J(R"({"type": "string"})");
    return arr({tool_def("echo", "Echo the text back.", J(R"({"text": {"title": "Text", "type": "string"}})"), arr({Json("text")}), "string"),
                tool_def("add", "Add two integers.", J(R"({"a": {"title": "A", "type": "integer"}, "b": {"title": "B", "type": "integer"}})"),
                         arr({Json("a"), Json("b")}), "integer"),
                tool_def("look", R"(Pretend to look at a path (the fake model backend calls tools with {"path": "."}).)",
                         J(R"({"path": {"title": "Path", "type": "string"}})"), arr({Json("path")}), "string"),
                tool_def("crash", "Exit the server process at once.", Json::object(), Json::array(), "string"),
                tool_def("env_value", "Return one environment variable of this process (tests only).",
                         J(R"({"name": {"title": "Name", "type": "string"}})"), arr({Json("name")}), "string"),
                tool_def("describe_me", desc, Json::object(), Json::array(), "string")});
}

Json text_result(const Json& value) {
    const std::string text = value.is_string() ? value.str() : value.dump();
    return obj({{"content", arr({obj({{"text", Json(text)}, {"type", Json("text")}})})},
                {"isError", Json(false)},
                {"structuredContent", obj({{"result", value}})}});
}
Json error_result(std::string_view text) {
    return obj({{"content", arr({obj({{"text", Json(text)}, {"type", Json("text")}})})}, {"isError", Json(true)}});
}

Json call_tool(const Json& p) {
    const std::string name = p["name"].str();
    const Json& a = p["arguments"];
    auto need = [&](std::string_view k, bool integer) -> const Json* {
        const Json* v = a.find(k);
        if (!v || (integer ? !v->is_int() : !v->is_string())) return nullptr;
        return v;
    };
    if (name == "echo") {
        if (auto t = need("text", false)) return text_result(Json("echo: " + t->str()));
    } else if (name == "add") {
        auto x = need("a", true), y = need("b", true);
        if (x && y) return text_result(Json(x->int_or(0) + y->int_or(0)));
    } else if (name == "look") {
        if (auto t = need("path", false)) return text_result(Json("looked at " + t->str()));
    } else if (name == "crash") {
        std::fprintf(stderr, "crashing on purpose\n");
        std::fflush(stderr);
        std::_Exit(3);
    } else if (name == "env_value") {
        if (auto t = need("name", false)) {
            const char* v = std::getenv(t->str().c_str());
            return text_result(Json(v ? v : "<unset>"));
        }
    } else if (name == "describe_me") {
        return text_result(Json("described"));
    } else {
        return error_result("Unknown tool: " + name);
    }
    return error_result("Error executing tool " + name + ": validation error for " + name + "Arguments");
}

int fake_mcp_stdio() {
    std::fprintf(stderr, "fake mcp stdio server starting\n");
    std::fflush(stderr);
    std::string line;
    while (std::getline(std::cin, line)) {
        auto parsed = Json::parse(line);
        if (!parsed || !parsed->is_object()) continue;
        const Json& m = *parsed;
        if (!m.contains("id")) continue;   // notifications
        const std::string method = m["method"].str();
        const Json& p = m["params"];
        Json result, error;
        if (method == "initialize") {
            result = obj({{"capabilities", J(R"({"prompts": {"listChanged": false}, "resources": {"listChanged": false, "subscribe": false},
                                                "tools": {"listChanged": false}})")},
                          {"protocolVersion", p["protocolVersion"].is_string() ? p["protocolVersion"] : Json("2025-06-18")},
                          {"serverInfo", J(R"({"name": "fake-stdio", "version": ""})")}});
        } else if (method == "tools/list") {
            result = obj({{"tools", tools_list()}});
        } else if (method == "tools/call") {
            result = call_tool(p);
        } else if (method == "resources/list") {
            result = J(R"({"resources": [{"description": "A short note.", "mimeType": "text/plain", "name": "hello", "uri": "note://hello"}]})");
        } else if (method == "resources/read") {
            if (p["uri"] == Json("note://hello"))
                result = J(R"({"contents": [{"mimeType": "text/plain", "text": "Hello from a resource.", "uri": "note://hello"}]})");
            else
                error = obj({{"code", Json(-32602)}, {"message", Json("Unknown resource: " + p["uri"].str())}, {"data", obj({{"uri", p["uri"]}})}});
        } else if (method == "prompts/list") {
            result = J(R"({"prompts": [{"arguments": [{"name": "topic", "required": true}], "description": "Ask for a review of a topic.", "name": "review"}]})");
        } else if (method == "prompts/get" && p["name"] == Json("review")) {
            result = obj({{"description", Json("Ask for a review of a topic.")},
                          {"messages", arr({obj({{"content", obj({{"text", Json("Please review " + p["arguments"]["topic"].str() + " carefully.")},
                                                                  {"type", Json("text")}})},
                                                 {"role", Json("user")}})})}});
        } else if (method == "ping") {
            result = Json::object();
        } else {
            error = obj({{"code", Json(-32601)}, {"message", Json("Method not found")}, {"data", Json(method)}});
        }
        Json out = obj({{"jsonrpc", Json("2.0")}, {"id", m["id"]}});
        if (!error.is_null()) out.set("error", error);
        else out.set("result", result);
        std::cout << out.dump() << "\n" << std::flush;
    }
    return 0;
}

// ------------------------------------------------------------------ helpers of the Python module
const std::string FAKE_MODEL = "ollama::fake-native";

bool children_alive() {
    auto r = run_command({"/usr/bin/pgrep", "-f", "fake-mcp-stdio"}, environ_pairs());
    std::string out = r.output;
    while (!out.empty() && std::isspace(static_cast<unsigned char>(out.back()))) out.pop_back();
    return !out.empty();
}

Json status_of(Api& api, std::string_view name) {
    for (const auto& s : api.r("GET", "/api/mcpx/state").json()["stdio"].items())
        if (s["name"] == Json(name)) return s;
    return Json::object();
}

Json fake_stdio_spec(std::string_view name) {
    return obj({{"name", Json(name)}, {"command", Json(g_self)}, {"args", arr({Json("--fake-mcp-stdio")})}});
}

struct Local {
    std::unique_ptr<FakeHttpServer> backend;
    std::unique_ptr<Server> srv;
    std::unique_ptr<Api> api;
    ~Local() {
        if (srv) srv->stop();   // the stdio child must stop with the app (checked in the last test below)
        if (backend) backend->shutdown();
    }
};

Local& local() {
    return fixture<Local>("local", [] {
        auto l = std::make_shared<Local>();
        const auto port = free_port();
        l->backend = fake::start("ollama", port);
        const auto data = make_data("mcpx-local", {.settings = obj({{"default_model", Json(FAKE_MODEL)}, {"preload_on_open", Json(false)}}),
                                                   .providers = fake_provider_config({{"ollama", port}}),
                                                   .lfm = false});
        l->srv = std::make_unique<Server>(data);
        l->srv->start();
        l->api = std::make_unique<Api>(Http(l->srv->base(), {.timeout = 60}));
        return l;
    });
}

Json chat_body(const std::string& agent_id, bool ask) {
    Json b = obj({{"agent_id", Json(agent_id)}, {"model", Json(FAKE_MODEL)}});
    if (ask) b.set("settings", J(R"({"permission_mode": "ask"})"));
    return b;
}

std::map<std::string, Json> tools_by_name(Api& api) {
    std::map<std::string, Json> out;
    for (const auto& t : key(api.r("GET", "/api/tools").json(), "tools").items()) out[t["name"].str()] = t;
    return out;
}

TEST(test_stdio_server_lifecycle_and_agent_call) {
    auto& l = local();
    auto& api = *l.api;
    Json spec = fake_stdio_spec("fake");
    spec.set("env", J(R"({"PLAIN": "1"})"));
    spec.set("secret_env", J(R"({"SECRET_VAR": "top-secret-123"})"));
    auto r = api.r("POST", "/api/mcpx/stdio", spec);
    ASSERT_MSG(r.status_code == 200, r.text);
    PY_ASSERT(!has(r.text, "top-secret-123") && key(key(r.json(), "env"), "SECRET_VAR").str().starts_with("{{secret:"));
    PY_ASSERT(api.r("POST", "/api/mcpx/stdio", J(R"({"name": "bad", "command": "sh -c 'id'"})")).status_code == 400);
    (void)wait_for([&] { return status_of(api, "fake")["status"] == Json("connected"); }, 30);
    auto tools = tools_by_name(api);
    PY_ASSERT(tools.contains("mcp__fake__look") && tools["mcp__fake__look"]["needs_approval"] == Json(true));
    PY_ASSERT(key(tools["mcp__fake__look"], "description").str().starts_with("[Tool 'look' from MCP server 'fake'"));
    PY_ASSERT(!has(api.r("GET", "/api/mcpx/state").text, "top-secret-123"));
    // the fake model calls the first tool it is given; the agent allows only our MCP tool; Ask mode asks first
    const Json ag = api.r("POST", "/api/agents", obj({{"name", Json("MCP user")}, {"model", Json(FAKE_MODEL)},
                                                      {"tools", arr({Json("mcp__fake__look")})}, {"permission_mode", Json("ask")}}))
                        .json();
    auto out = api.chat(user_msg("look around"), chat_body(key(ag, "id").str(), true));
    std::vector<std::string> perms;
    for (const auto& p : out.permissions) perms.push_back(p["name"].str());
    PY_ASSERT((perms == std::vector<std::string>{"mcp__fake__look"}));
    PY_ASSERT(!out.results.empty() && nth(out.results, 0)["content"] == Json("looked at ."));
    // denied -> not run
    out = api.chat(user_msg("look again"), chat_body(key(ag, "id").str(), true), {.decide = always("deny")});
    PY_ASSERT(!out.results.empty() && !has(to_text(nth(out.results, 0)["content"]), "looked at"));
    // resources, prompts
    const Json res = key(api.r("GET", "/api/mcpx/resources").json(), "resources");
    bool found = false;
    for (const auto& x : res.items()) found = found || (x["uri"] == Json("note://hello") && x["server"] == Json("fake"));
    PY_ASSERT(found);
    PY_ASSERT(key(api.r("POST", "/api/mcpx/resources/read", J(R"({"server": "fake", "uri": "note://hello"})")).json(), "text") ==
              Json("Hello from a resource."));
    const Json pr = key(api.r("GET", "/api/mcpx/prompts").json(), "prompts");
    found = false;
    for (const auto& p : pr.items()) found = found || p["command"] == Json("fake:review");
    PY_ASSERT(found);
    const Json got =
        api.r("POST", "/api/mcpx/prompts/get", J(R"({"server": "fake", "name": "review", "arguments": {"topic": "X"}})")).json();
    PY_ASSERT(key(nth(key(got, "messages"), 0), "text") == Json("Please review X carefully."));
    // log, restart, stop, start
    PY_ASSERT(has(key(api.r("GET", "/api/mcpx/stdio/fake/log").json(), "log").str(), "fake mcp stdio server starting"));
    PY_ASSERT(api.r("POST", "/api/mcpx/stdio/fake/restart").status_code == 200);
    (void)wait_for([&] { return status_of(api, "fake")["status"] == Json("connected"); }, 30);
    PY_ASSERT(key(api.r("POST", "/api/mcpx/stdio/fake/stop").json(), "status") == Json("stopped"));
    PY_ASSERT(!tools_by_name(api).contains("mcp__fake__look"));
    (void)api.r("POST", "/api/mcpx/stdio/fake/start");
    (void)wait_for([&] { return status_of(api, "fake")["status"] == Json("connected"); }, 30);
    const Json opts = api.r("PUT", "/api/mcpx/servers/fake/options", J(R"({"timeout": 5, "max_output": 2000})")).json();
    ASSERT_MSG(opts == J(R"({"timeout": 5, "max_output": 2000})"), dumps(opts));
}

TEST(test_interpreter_and_browser_tools_are_wired) {
    auto& api = *local().api;
    auto tools = tools_by_name(api);
    PY_ASSERT(tools["javascript_run"]["needs_approval"].truthy() && tools["javascript_run"]["host"].truthy());
    PY_ASSERT(tools["screen_capture"]["needs_approval"].truthy() && tools["clipboard_read"]["needs_approval"].truthy());
#if defined(__APPLE__)
    const Json ag = api.r("POST", "/api/agents", obj({{"name", Json("Analyst")}, {"model", Json(FAKE_MODEL)},
                                                      {"tools", arr({Json("javascript_run")})}}))
                        .json();
    auto out = api.chat(user_msg("analyse"), chat_body(key(ag, "id").str(), true));
    std::vector<std::string> perms;
    for (const auto& p : out.permissions) perms.push_back(p["name"].str());
    PY_ASSERT((perms == std::vector<std::string>{"javascript_run"}));                          // Ask mode asks before running code
    PY_ASSERT(has(to_text(nth(out.results, 0)["content"]), "Give the JavaScript code"));   // the fake model sends {"path": "."}
#else
    // JavaScript runs on JavaScriptCore, a macOS framework: elsewhere javascript_run is listed but unavailable.
    std::fputs("NOTE test_interpreter_and_browser_tools_are_wired: javascript_run needs JavaScriptCore (macOS only), not run\n", stderr);
    decltype(api.chat(user_msg("hi"), chat_body("", false))) out;   // unevaluated: only the type
#endif
    // the browser is off by default: an agent without it in its list does not get it; one that lists it does
    const Json ag2 = api.r("POST", "/api/agents", obj({{"name", Json("Plain")}, {"model", Json(FAKE_MODEL)},
                                                       {"tools", arr({Json("web_fetch")})}}))
                         .json();
    out = api.chat(user_msg("hi"), chat_body(key(ag2, "id").str(), false));
    for (const auto& c : out.calls) PY_ASSERT(c["name"] != Json("browser_open"));
    const Json ag3 = api.r("POST", "/api/agents", obj({{"name", Json("Browser")}, {"model", Json(FAKE_MODEL)},
                                                       {"tools", arr({Json("browser_open")})}}))
                         .json();
    out = api.chat(user_msg("open it"), chat_body(key(ag3, "id").str(), false));
    // Round 5 (EXEC-2 / NET5-02): the browser asks before it opens anything, on the call's own card.
    PY_ASSERT(!out.calls.empty() && nth(out.calls, 0)["name"] == Json("browser_open"));
    std::vector<Json> pids;
    for (const auto& p : out.permissions) pids.push_back(p["id"]);
    PY_ASSERT(pids.size() == 1 && pids[0] == nth(out.calls, 0)["id"] && nth(out.permissions, 0)["name"] == Json("browser_open"));
}

// ------------------------------------------------------------------ an MCP streamable-HTTP client (mcp SDK stand-in)
struct McpHttp {
    std::string url, key, session;
    int next = 1;
    // One request; returns the JSON-RPC answer (JSON body or the matching SSE data event). Throws on HTTP errors.
    Json call(std::string_view method, const Json& params, bool notify = false) {
        Json msg = obj({{"jsonrpc", Json("2.0")}, {"method", Json(method)}});
        const int id = next++;
        if (!notify) msg.set("id", Json(id));
        if (!params.is_null()) msg.set("params", params);
        RequestOptions o{.json = msg,
                         .headers = {{"Authorization", "Bearer " + key},
                                     {"Accept", "application/json, text/event-stream"},
                                     {"MCP-Protocol-Version", "2025-06-18"}},
                         .timeout = 60};
        if (!session.empty()) o.headers.push_back({"Mcp-Session-Id", session});
        const Response r = http_post(url, o);
        if (r.status_code >= 400) throw std::runtime_error(std::format("MCP {} -> {} {}", method, r.status_code, r.text));
        if (auto s = r.header("mcp-session-id")) session = *s;
        if (notify) return Json();
        if (has(r.headers.value("content-type"), "text/event-stream")) {
            for (const auto& f : sse_frames(r.text)) {
                auto j = Json::parse(f.data);
                if (j && (*j)["id"] == Json(id)) return *j;
            }
            throw std::runtime_error("MCP " + std::string(method) + ": no answer in the event stream");
        }
        return r.json();
    }
    Json tool(std::string_view name, const Json& args) {
        const Json a = call("tools/call", obj({{"name", Json(name)}, {"arguments", args}}));
        if (a.contains("error")) throw std::runtime_error("MCP error " + a["error"].dump());   // McpError in the SDK
        return a["result"];
    }
};

std::string bridge_bin() {
    if (auto e = getenv_str("ASTRALA_MCP_STDIO_BIN"); e && !e->empty()) return *e;
    // the bridge of this build: cpp/src/clitools/CMakeLists.txt builds it into <build>/src/clitools/
    const stdfs::path own = stdfs::path(ASTRALA_KIT_TOOLS).parent_path() / "clitools" / "astrala-mcp-stdio";
    if (path_exists(own)) return own.string();
    return "astrala-mcp-stdio (not built: set ASTRALA_MCP_STDIO_BIN)";
}

TEST(test_astrala_mcp_endpoint_with_sdk_client) {
    auto& l = local();
    auto& api = *l.api;
    const std::string k = key(api.r("POST", "/api/apikeys", J(R"({"name": "mcp"})")).json(), "key").str();
    const std::string url = l.srv->base() + "/v1/mcp";
    const Json init = J(R"({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {"protocolVersion": "2025-06-18",
                          "capabilities": {}, "clientInfo": {"name": "t", "version": "1"}}})");
    // off by default
    PY_ASSERT(http_post(url, {.json = init, .headers = {{"Authorization", "Bearer " + k}}}).status_code == 403);
    PY_ASSERT(key(api.r("PUT", "/api/mcpx/serve", J(R"({"enabled": true})")).json(), "enabled") == Json(true));
    // no key (local owner without credentials), wrong key, foreign Origin
    PY_ASSERT(http_post(url, {.json = init}).status_code == 401);
    PY_ASSERT(http_post(url, {.json = init, .headers = {{"Authorization", "Bearer ak_" + std::string(40, 'x')}}}).status_code == 401);
    PY_ASSERT(http_post(url, {.json = init, .headers = {{"Authorization", "Bearer " + k}, {"Origin", "http://evil.example"}}})
                  .status_code == 403);
    PY_ASSERT(http_get(url, {.headers = {{"Authorization", "Bearer " + k}}}).status_code == 405);

    McpHttp c{.url = url, .key = k};
    const Json ini = c.call("initialize", J(R"({"protocolVersion": "2025-06-18", "capabilities": {}, "clientInfo": {"name": "t", "version": "1"}})"));
    ASSERT_MSG(ini.contains("result"), dumps(ini));
    (void)c.call("notifications/initialized", Json(), true);
    const Json listed = c.call("tools/list", Json::object());
    const auto names = name_set(listed["result"]["tools"]);
    const Json models = c.tool("list_models", Json::object());
    const Json chat = c.tool("chat", obj({{"message", Json("hello")}, {"model", Json(FAKE_MODEL)}}));
    const Json bad = c.tool("ask_agent", J(R"({"agent": "no-such-agent", "message": "hi"})"));
    for (const char* n : {"list_models", "chat", "ask_agent", "search_knowledge", "list_agents"}) ASSERT_MSG(names.contains(n), n);
    PY_ASSERT(has(nth(models["content"], 0)["text"].str(), FAKE_MODEL));
    PY_ASSERT(!chat["isError"].truthy() && nth(chat["content"], 0)["text"].truthy());
    PY_ASSERT(bad["isError"].truthy());
    const Json audit = key(api.r("GET", "/api/mcpx/serve").json(), "audit");
    bool ok = false;
    for (const auto& a : audit.items()) ok = ok || (a["tool"] == Json("chat") && a["ok"].truthy());
    PY_ASSERT(ok);
    PY_ASSERT(!has(audit.dump(), "hello"));   // arguments are not stored
    // the stdio shim speaks the same protocol
    const auto shim = run_command({bridge_bin()}, {{"ASTRALA_URL", l.srv->base()}, {"ASTRALA_API_KEY", k}, {"PATH", "/usr/bin:/bin"}},
                                  repo_root(), "{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"tools/list\"}\n", std::chrono::seconds(60));
    // run_command interleaves stdout and stderr: the key must be in neither, the answer in the output.
    ASSERT_MSG(has(shim.output, "\"id\": 7") && has(shim.output, "list_models") && !has(shim.output, k), shim.output);
}

// ------------------------------------------------------------------ server mode
struct Sm {
    Fakes fakes;
    std::unique_ptr<ServerMode> server;
    ~Sm() {
        if (server) server->stop();
        fakes.shutdown();
    }
};

ServerMode& sm() {
    return *fixture<Sm>("sm", [] {
               auto s = std::make_shared<Sm>();
               s->fakes = start_fakes();
               s->server = std::make_unique<ServerMode>("mcpx-srv", s->fakes.ports);
               s->server->start();
               return s;
           }).server;
}

Response rpc(const std::string& base, std::string_view k, std::string_view method, const Json& params = Json::object(), int mid = 1) {
    return http_post(base + "/v1/mcp", {.json = obj({{"jsonrpc", Json("2.0")}, {"id", Json(mid)}, {"method", Json(method)},
                                                     {"params", params.truthy() ? params : Json::object()}}),
                                        .headers = {{"Authorization", "Bearer " + std::string(k)}},
                                        .timeout = 60});
}

TEST(test_server_mode_isolation_and_roles) {
    auto& s = sm();
    const std::string ka = key(s.user_a->r("POST", "/api/apikeys", J(R"({"name": "a"})")).json(), "key").str();
    const std::string kb = key(s.user_b->r("POST", "/api/apikeys", J(R"({"name": "b"})")).json(), "key").str();
    // off by default, per user
    PY_ASSERT(rpc(s.base(), ka, "tools/list").status_code == 403);
    PY_ASSERT(s.user_a->r("PUT", "/api/mcpx/serve", J(R"({"enabled": true, "tools": ["list_agents", "ask_agent", "chat"]})")).status_code ==
              200);
    auto r = rpc(s.base(), ka, "tools/list");
    PY_ASSERT(r.status_code == 200 && name_set(r.json()["result"]["tools"]) == str_set({"list_agents", "ask_agent", "chat"}));
    PY_ASSERT(rpc(s.base(), kb, "tools/list").status_code == 403);   // B did not turn it on
    // a disabled tool is refused
    PY_ASSERT(key(key(rpc(s.base(), ka, "tools/call", J(R"({"name": "list_models", "arguments": {}})")).json(), "error"), "code") ==
              Json(-32602));
    // B's private agent is invisible to A
    const Json b_agent = s.builder_b->r("POST", "/api/agents", J(R"({"name": "B private", "instructions": "secret instructions"})")).json();
    const std::string listed =
        key(nth(key(key(rpc(s.base(), ka, "tools/call", J(R"({"name": "list_agents", "arguments": {}})")).json(), "result"), "content"), 0), "text")
            .str();
    PY_ASSERT(!has(listed, key(b_agent, "id").str()) && !has(listed, "B private"));
    const Json asked =
        rpc(s.base(), ka, "tools/call", obj({{"name", Json("ask_agent")}, {"arguments", obj({{"agent", b_agent["id"]}, {"message", Json("hi")}})}}))
            .json();
    PY_ASSERT(key(key(asked, "result"), "isError") == Json(true) &&
              has(key(nth(key(asked["result"], "content"), 0), "text").str(), "No agent"));
    // a browser session cannot use the endpoint; a wrong key cannot either
    PY_ASSERT(s.user_a->r("POST", "/v1/mcp", J(R"({"jsonrpc": "2.0", "id": 1, "method": "tools/list"})")).status_code == 401);
    PY_ASSERT(rpc(s.base(), "ak_" + std::string(40, 'y'), "tools/list").status_code == 401);
    // an API key never reaches the app's own API (middleware rule)
    PY_ASSERT(http_get(s.base() + "/api/mcpx/serve", {.headers = {{"Authorization", "Bearer " + ka}}}).status_code == 403);
    // audit is per user
    const Json b_audit = key(s.user_b->r("GET", "/api/mcpx/serve").json(), "audit");
    bool all = true;
    for (const auto& a : b_audit.items()) all = all && a["detail"] == Json("disabled") && !a["tool"].truthy();
    ASSERT_MSG(b_audit.truthy() && all, dumps(b_audit));   // only B's own refused call
    // roles: admin routes refused to non-admins; stdio refused even to the admin without the config switch
    for (auto* who : {s.user_a.get(), s.builder.get()}) {
        PY_ASSERT(who->r("POST", "/api/mcpx/stdio", obj({{"name", Json("x")}, {"command", Json(g_self)}})).status_code == 403);
        PY_ASSERT(who->r("PUT", "/api/mcpx/admin/settings", J(R"({"interpreter_server": true})")).status_code == 403);
        PY_ASSERT(who->r("POST", "/api/mcpx/pins/approve", J(R"({"server": "x", "tool": "y"})")).status_code == 403);
    }
    PY_ASSERT(s.admin->r("POST", "/api/mcpx/stdio", fake_stdio_spec("x")).status_code == 403);
    const Json st = s.user_a->r("GET", "/api/mcpx/state").json();
    PY_ASSERT(!st.contains("stdio") && key(st, "mode") == Json("server"));
    // users without MCP rights cannot list resources/prompts
    PY_ASSERT(s.user_a->r("GET", "/api/mcpx/resources").status_code == 403);
    // tool files are per user
    PY_ASSERT(s.user_a->r("GET", "/api/mcpx/files/" + std::string(32, '0')).status_code == 404);
    // interpreter / screen tools are not offered to a plain user in server mode
    const auto tools = name_set(key(s.admin->r("GET", "/api/tools").json(), "tools"));
    PY_ASSERT(tools.contains("javascript_run"));   // listed for the admin's tool switches; availability is decided per run
}

TEST(test_stdio_child_stops_with_the_app) {
    const auto port = free_port();
    auto backend = fake::start("ollama", port);
    const auto data = make_data("mcpx-shutdown", {.providers = fake_provider_config({{"ollama", port}}), .lfm = false});
    Server srv(data);
    srv.start();
    try {
        Api api(Http(srv.base(), {.timeout = 60}));
        PY_ASSERT(api.r("POST", "/api/mcpx/stdio", fake_stdio_spec("fake2")).status_code == 200);
        (void)wait_for([&] { return status_of(api, "fake2")["status"] == Json("connected"); }, 30);
        PY_ASSERT(children_alive());
    } catch (...) {
        srv.stop();
        backend->shutdown();
        throw;
    }
    srv.stop();
    backend->shutdown();
    // As in Python, the result is not asserted: the module's `local` server (and its child) is still running here.
    // Server::stop() itself fails the run if any descendant of this server outlives it ("LEFT BEHIND").
    (void)wait_for([] { return !children_alive(); }, 15);
}

}   // namespace

int main(int argc, char** argv) {
    if (argc > 1 && std::string_view(argv[1]) == "--fake-mcp-stdio") return fake_mcp_stdio();
    if (const std::string self = astrala::kit::self_executable(); !self.empty()) {
        std::error_code ec;
        auto p = stdfs::canonical(self, ec);
        g_self = ec ? self : p.string();
    }
    return astrala::kit::run_main(argc, argv);
}
