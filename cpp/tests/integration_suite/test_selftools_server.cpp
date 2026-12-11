// Port of tests/integration/test_selftools_server.py (slice I5).
// Management tools end to end on harness servers.
// * local mode: a scripted fake model (OpenAI-compatible, below) calls `astrala_agent_create` then `astrala_agent_update`
//   in a chat run of an agent whose owner switched those two tools on; each change shows an approval card; approving
//   creates and changes the agent, denying creates nothing; audit rows exist. Over Astrala's MCP server (/v1/mcp with a
//   personal API key): tools/list follows the switches, a change is refused until the account turns the area to "write",
//   always-ask tools need "allow destructive tools over MCP".
// * server mode: the per-role caps on the switches, MCP isolation between builders, destructive switch admin-only.
// Re-specified 2026-12-10 (NOPY.md): the Python tests generated SPEECH (astrala_image_generate), which was removed with
// the MLX audio engine. The "create" tests now generate an IMAGE (astrala_image_generate) with the fake stable-diffusion.cpp
// i5_fake_sdcli, installed as `astrala-engine` in $ASTRALA_ENGINES_DIR (the engine is `astrala-engine sd-cli ...`), and
// a fake Hugging Face cache with the Qwen-Image 2.1 Turbo bundle in <data>/models/hub (as test_imagegen_server does).
// The assertions are the same: ask first, the job finishes, per-account isolation, a published agent gets nothing.
#include <memory>
#include <mutex>
#include <regex>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "i5_util.hpp"

#ifndef I5_FAKE_SDCLI
#error "I5_FAKE_SDCLI is set by tests/integration_suite/i5.cmake"
#endif

using namespace astrala::kit;
using namespace i5;

namespace {

constexpr std::string_view MODEL = "custom-fake::scripted";
constexpr std::string_view SCRIPT = "SELFTOOLS-SCRIPT";
constexpr std::string_view CREATE_SCRIPT = "SELFTOOLS-CREATE";

std::mutex seen_mu;
std::vector<std::set<std::string>> SEEN;   // the tool names the model was offered on CREATE_SCRIPT turns

// The image engine and model for a server whose data folder is `data`: the fake sd-cli as <scratch>/engines/astrala-engine
// (a regular, non-symlink executable: platform::engine_command) and the Qwen-Image 2.1 Turbo bundle in a fake Hugging
// Face cache (blobs + snapshot symlinks + refs). Returns the environment for the server.
std::vector<std::pair<std::string, std::string>> image_fake(const stdfs::path& data) {
    const auto engines = data.parent_path() / (data.filename().string() + "-engines");
    stdfs::create_directories(engines);
    const auto exe = engines / "astrala-engine";
    std::error_code ec;
    stdfs::remove(exe, ec);
    stdfs::copy_file(I5_FAKE_SDCLI, exe);
    stdfs::permissions(exe, stdfs::perms::owner_all);
    const std::vector<std::pair<std::string, std::string>> bundle{
        {"unsloth/Qwen-Image-2.1-Turbo-GGUF", "qwen-image-2.1-turbo-Q8_0.gguf"},
        {"Comfy-Org/Qwen-Image-2.1", "vae/qwen_image_2.1_vae_bf16.safetensors"},
        {"Qwen/Qwen3-VL-8B-Instruct-GGUF", "Qwen3VL-8B-Instruct-Q8_0.gguf"},
        {"Qwen/Qwen3-VL-8B-Instruct-GGUF", "mmproj-Qwen3VL-8B-Instruct-F16.gguf"}};
    const std::string snapid(40, 'a');
    for (std::size_t i = 0; i < bundle.size(); ++i) {
        const auto& [repo, rel] = bundle[i];
        std::string dashed = repo;
        for (std::size_t p; (p = dashed.find('/')) != std::string::npos;) dashed.replace(p, 1, "--");
        const auto base = data / "models" / "hub" / ("models--" + dashed);
        const auto blob = base / "blobs" / std::format("{:040d}", i);
        stdfs::create_directories(blob.parent_path());
        write_file(blob, "fake weights " + rel);
        const auto target = base / "snapshots" / snapid / rel;
        stdfs::create_directories(target.parent_path());
        if (!stdfs::exists(stdfs::symlink_status(target))) stdfs::create_symlink(stdfs::relative(blob, target.parent_path()), target);
        stdfs::create_directories(base / "refs");
        write_file(base / "refs" / "main", snapid);
    }
    return {{"ASTRALA_ENGINES_DIR", engines.string()}};
}

std::string py_content(const Json& m) {   // str(m.get("content") or "")
    const Json& c = m["content"];
    if (!c.truthy()) return "";
    return c.is_string() ? c.str() : py_str(c);
}

astrala::http::Response scripted(astrala::http::Request& q) {
    const std::string path = path_of(q);
    if (q.method() == "GET") {
        if (path == "/v1/models") return json_reply(J(R"({"object": "list", "data": [{"id": "scripted", "object": "model"}]})"));
        return json_reply(J(R"({"error": "not found"})"), 404);
    }
    const std::string raw = body_of(q);
    auto parsed = Json::parse(raw.empty() ? std::string("{}") : raw);
    const Json body = parsed ? *parsed : Json::object();
    const Json msgs = body["messages"].truthy() ? body["messages"] : Json::array();
    long last_user = -1;
    for (std::size_t i = 0; i < msgs.size(); ++i)
        if (msgs[i]["role"] == Json("user")) last_user = static_cast<long>(i);
    std::vector<std::string> results;
    for (std::size_t i = static_cast<std::size_t>(last_user + 1); i < msgs.size(); ++i)
        if (msgs[i]["role"] == Json("tool")) results.push_back(py_content(msgs[i]));
    std::set<std::string> names;
    for (const auto& t : body["tools"].items()) names.insert(t["function"]["name"].str());
    const std::string last_text = last_user >= 0 ? py_content(msgs[static_cast<std::size_t>(last_user)]) : "";
    std::optional<std::pair<std::string, Json>> call;
    if (has(last_text, CREATE_SCRIPT)) {
        {
            std::scoped_lock l(seen_mu);
            SEEN.push_back(names);
        }
        if (results.empty() && names.contains("astrala_image_generate"))
            call = {"astrala_image_generate", J(R"({"prompt": "Hello from a tool.", "size": "256x256"})")};
    }
    if (has(last_text, SCRIPT)) {
        if (results.empty() && names.contains("astrala_agent_create")) {
            call = {"astrala_agent_create", J(R"({"name": "Made by a tool", "instructions": "Answer briefly."})")};
        } else if (results.size() == 1 && names.contains("astrala_agent_update")) {
            static const std::regex re(R"re("created":"([0-9a-f]+)")re");
            std::smatch m;
            if (std::regex_search(results[0], m, re))
                call = {"astrala_agent_update",
                        obj({{"agent", Json(m[1].str())}, {"changes", J(R"({"description": "Updated by a tool"})")}})};
        }
    }
    std::string out;
    auto send = [&](const Json& o) { out += "data: " + python_json_dumps(o) + "\n\n"; };
    auto delta = [&](const Json& d, const Json& finish) {
        send(obj({{"id", Json("x")}, {"object", Json("chat.completion.chunk")}, {"model", Json("scripted")},
                  {"choices", arr({obj({{"index", Json(0)}, {"delta", d}, {"finish_reason", finish}})})}}));
    };
    if (call) {
        delta(obj({{"tool_calls", arr({obj({{"index", Json(0)}, {"id", Json(std::format("call_{}", results.size()))}, {"type", Json("function")},
                                             {"function", obj({{"name", Json(call->first)}, {"arguments", Json(python_json_dumps(call->second))}})}})})}}),
              Json());
        delta(Json::object(), Json("tool_calls"));
    } else {
        delta(obj({{"content", Json(results.empty() ? "Hello." : "All done.")}}), Json());
        delta(Json::object(), Json("stop"));
    }
    out += "data: [DONE]\n\n";
    return raw_reply(out, "text/event-stream");
}

std::unique_ptr<FakeHttpServer> start_scripted(std::uint16_t port) {
    return std::make_unique<FakeHttpServer>("scripted", scripted, port);
}

Response mcp(const std::string& url, std::string_view k, std::string_view method, const Json& params = Json::object()) {
    return http_post(url, {.json = obj({{"jsonrpc", Json("2.0")}, {"id", Json(1)}, {"method", Json(method)}, {"params", params}}),
                           .headers = bearer(k), .timeout = 60.0});
}

std::set<std::string> tool_names(const std::string& url, std::string_view k) {
    return str_set(key(key(mcp(url, k, "tools/list").json(), "result"), "tools"), "name");
}

Json call_result(const std::string& url, std::string_view k, std::string_view name, const Json& args) {
    return key(mcp(url, k, "tools/call", obj({{"name", Json(name)}, {"arguments", args}})).json(), "result");
}
std::string first_text(const Json& r) { return key(nth(key(r, "content"), 0), "text").str(); }

struct Local {
    std::unique_ptr<FakeHttpServer> fake;
    std::unique_ptr<Server> srv;
    std::unique_ptr<Api> api;
    ~Local() {
        api.reset();
        if (srv) srv->stop();
        if (fake) fake->shutdown();
    }
};

Local& local() {
    return fixture<Local>("local", [] {
        auto l = std::make_shared<Local>();
        const auto port = free_port();
        l->fake = start_scripted(port);
        const auto data = make_data("selftools-local", {.settings = obj({{"default_model", Json(MODEL)}, {"preload_on_open", Json(false)}}),
                                                        .providers = fake_provider_config({{"custom", port}}),
                                                        .lfm = false});
        l->srv = std::make_unique<Server>(data, ServerOptions{.env = image_fake(data)});
        l->srv->start();
        l->api = std::make_unique<Api>(Http(l->srv->base(), {.timeout = 60}));
        return l;
    });
}

Json agents(Api& api) { return key(api.r("GET", "/api/agents").json(), "agents"); }

std::vector<std::string> names_of(const std::vector<Json>& list) {
    std::vector<std::string> v;
    for (const auto& p : list) v.push_back(key(p, "name").str());
    return v;
}

Json chat_body(const Json& agent_id, bool ask = true) {
    Json b = obj({{"agent_id", agent_id}, {"model", Json(MODEL)}});
    if (ask) b.set("settings", J(R"({"permission_mode": "ask"})"));
    return b;
}

TEST(test_chat_run_creates_and_updates_an_agent_after_approval) {
    auto& l = local();
    auto& api = *l.api;
    const Json boss = api.r("POST", "/api/agents", obj({{"name", Json("Manager")}, {"model", Json(MODEL)}, {"permission_mode", Json("ask")},
                                                        {"tools", J(R"(["astrala_agent_create", "astrala_agent_update"])")}}))
                          .json();
    // denied: nothing is created, and the model is told so
    auto out = api.chat(user_msg(SCRIPT), chat_body(boss["id"]), {.decide = always("deny")});
    PY_ASSERT(names_of(out.permissions) == std::vector<std::string>{"astrala_agent_create"});
    PY_ASSERT(has(key(out.permissions.at(0), "summary").str(), "create agent 'Made by a tool'"));
    PY_ASSERT(key(out.permissions.at(0), "id") == key(out.calls.at(0), "id"));   // on the call's own card
    PY_ASSERT(has(content_of(out.results.at(0)), "declined"));
    bool made_any = false;
    for (const auto& a : agents(api).items())
        if (a["name"] == Json("Made by a tool")) made_any = true;
    PY_ASSERT(!made_any);
    // approved: created, then changed (a second card, showing the change)
    out = api.chat(user_msg(SCRIPT), chat_body(boss["id"]), {.decide = always("allow")});
    PY_ASSERT(names_of(out.permissions) == (std::vector<std::string>{"astrala_agent_create", "astrala_agent_update"}));
    PY_ASSERT(key(out.permissions.at(1), "summary") == Json("change agent 'Made by a tool': description: \"\" -> \"Updated by a tool\""));
    std::vector<Json> made;
    for (const auto& a : agents(api).items())
        if (a["name"] == Json("Made by a tool")) made.push_back(a);
    PY_ASSERT(made.size() == 1);
    const Json full = api.r("GET", "/api/agents/" + to_text(key(made[0], "id"))).json();
    PY_ASSERT(key(full, "description") == Json("Updated by a tool") && key(full, "permission_mode") == Json("ask"));
    bool mgmt = false;   // management tools stay off
    for (const auto& t : full["tools"].items())
        if (py_str(t).starts_with("astrala_")) mgmt = true;
    PY_ASSERT(!mgmt);
    const Json rows = key(api.r("GET", "/api/selftools/audit").json(), "rows");
    std::set<std::tuple<std::string, std::string, std::string>> got;
    for (const auto& r : rows.items()) got.emplace(key(r, "tool").str(), key(r, "outcome").str(), key(r, "via").str());
    PY_ASSERT(got.contains({"astrala_agent_create", "denied", "tool"}) && got.contains({"astrala_agent_create", "ok", "tool"}));
    PY_ASSERT(got.contains({"astrala_agent_update", "ok", "tool"}));
    bool all_boss = true;
    for (const auto& r : rows.items())
        if (r["via"] == Json("tool") && key(r, "agent_id") != boss["id"]) all_boss = false;
    PY_ASSERT(all_boss);
    PY_ASSERT(!has(python_json_dumps(rows), "Answer briefly"));
    // an agent with "all tools" never gets management tools
    const Json plain = api.r("POST", "/api/agents", obj({{"name", Json("Plain")}, {"model", Json(MODEL)}})).json();
    out = api.chat(user_msg(SCRIPT), chat_body(plain["id"], false));
    PY_ASSERT(out.calls.empty() && out.permissions.empty());
}

TEST(test_mcp_switches) {
    auto& l = local();
    auto& api = *l.api;
    const std::string k = key(api.r("POST", "/api/apikeys", J(R"({"name": "selftools"})")).json(), "key").str();
    const std::string url = l.srv->base() + "/v1/mcp";
    PY_ASSERT(api.r("PUT", "/api/mcpx/serve", J(R"({"enabled": true})")).status_code == 200);
    auto names = tool_names(url, k);
    PY_ASSERT(names.contains("astrala_agent_list") && names.contains("astrala_agent_get") && names.contains("astrala_model_list") &&
              names.contains("astrala_kb_search"));
    PY_ASSERT(!names.contains("astrala_agent_create") && !names.contains("astrala_chat_list") && names.contains("list_agents"));
    Json r = call_result(url, k, "astrala_agent_create", J(R"({"name": "Via MCP"})"));
    PY_ASSERT(key(r, "isError").truthy() && has(first_text(r), "switched off"));
    PY_ASSERT(api.r("PUT", "/api/selftools/prefs", J(R"({"mcp": {"agents": "write"}})")).status_code == 200);
    names = tool_names(url, k);
    PY_ASSERT(names.contains("astrala_agent_create") && !names.contains("astrala_agent_delete"));
    r = call_result(url, k, "astrala_agent_create", J(R"({"name": "Via MCP"})"));
    ASSERT_MSG(!key(r, "isError").truthy(), r.dump());
    const Json aid = key(J(first_text(r)), "created");
    r = call_result(url, k, "astrala_agent_delete", obj({{"agent", aid}}));
    PY_ASSERT(key(r, "isError").truthy() && has(first_text(r), "destructive"));
    (void)api.r("PUT", "/api/selftools/prefs", J(R"({"mcp_destructive": true})"));
    PY_ASSERT(tool_names(url, k).contains("astrala_agent_delete"));
    r = call_result(url, k, "astrala_agent_delete", obj({{"agent", aid}}));
    ASSERT_MSG(!key(r, "isError").truthy(), r.dump());
    const Json rows = key(api.r("GET", "/api/selftools/audit", std::nullopt, {.params = {{"via", "mcp"}}}).json(), "rows");
    const auto outcomes = str_set(rows, "outcome");
    PY_ASSERT(outcomes.contains("ok") && outcomes.contains("refused"));
    (void)api.r("PUT", "/api/selftools/prefs", J(R"({"mcp": {"agents": "read"}, "mcp_destructive": false})"));
    // a browser session is not an MCP caller
    PY_ASSERT(http_post(url, {.json = J(R"({"jsonrpc": "2.0", "id": 1, "method": "tools/list"})")}).status_code == 401);
}

struct Sm {
    std::unique_ptr<FakeHttpServer> fake;
    std::unique_ptr<ServerMode> s;
    ~Sm() {
        if (s) s->stop();
        if (fake) fake->shutdown();
    }
};

ServerMode& sm() {
    return *fixture<Sm>("sm", [] {
                auto x = std::make_shared<Sm>();
                const auto port = free_port();
                x->fake = start_scripted(port);
                x->s = std::make_unique<ServerMode>("selftools-sm", std::map<std::string, std::uint16_t>{{"custom", port}});
                for (const auto& [k, v] : image_fake(x->s->data)) env_set(x->s->server.env(), k, v);
                x->s->start();
                return x;
            }).s;
}

std::string key_for(Api& api) {
    (void)api.r("PUT", "/api/mcpx/serve", J(R"({"enabled": true})"));
    return key(api.r("POST", "/api/apikeys", J(R"({"name": "st"})")).json(), "key").str();
}

TEST(test_server_mode_roles_and_isolation) {
    auto& s = sm();
    const std::string url = s.base() + "/v1/mcp";
    // users: management areas capped by the role matrix
    auto r = s.user_a->r("PUT", "/api/selftools/prefs", J(R"({"mcp": {"agents": "read"}})"));
    PY_ASSERT(r.status_code == 403);
    PY_ASSERT(s.user_a->r("PUT", "/api/selftools/prefs", J(R"({"mcp": {"chats": "read"}})")).status_code == 200);
    PY_ASSERT(s.builder->r("PUT", "/api/selftools/prefs", J(R"({"mcp_destructive": true})")).status_code == 403);
    PY_ASSERT(s.builder->r("PUT", "/api/selftools/admin", J(R"({"limits": {"per_run": 3}})")).status_code == 403);
    PY_ASSERT(s.admin->r("PUT", "/api/selftools/admin", J(R"({"limits": {"per_run": 3}})")).status_code == 200);
    const std::string ku = key_for(*s.user_a);
    const auto names = tool_names(url, ku);
    bool agent_tools = false;
    for (const auto& n : names)
        if (n.starts_with("astrala_agent")) agent_tools = true;
    PY_ASSERT(names.contains("astrala_chat_list") && !agent_tools);
    // builders: their own agents only
    const Json a_agent = s.builder->r("POST", "/api/agents", J(R"({"name": "A only"})")).json();
    const std::string kb = key_for(*s.builder_b);
    (void)s.builder_b->r("PUT", "/api/selftools/prefs", J(R"({"mcp": {"agents": "write"}})"));
    Json res = call_result(url, kb, "astrala_agent_get", obj({{"agent", a_agent["id"]}}));
    PY_ASSERT(key(res, "isError").truthy());
    res = call_result(url, kb, "astrala_agent_update", obj({{"agent", a_agent["id"]}, {"changes", J(R"({"name": "Taken"})")}}));
    PY_ASSERT(key(res, "isError").truthy() &&
              key(s.builder->r("GET", "/api/agents/" + to_text(a_agent["id"])).json(), "name") == Json("A only"));
    res = call_result(url, kb, "astrala_agent_create", J(R"({"name": "B's", "tools": ["run_command"]})"));
    PY_ASSERT(key(res, "isError").truthy() && has(first_text(res), "may not give"));
    // audit: own rows for a builder, every account for the admin
    const Json mine = s.builder_b->r("GET", "/api/selftools/audit").json();
    bool own = true;
    for (const auto& row : key(mine, "rows").items())
        if (to_text(key(row, "user_id")) != s.builder_b->id) own = false;
    PY_ASSERT(key(mine, "rows").truthy() && own);
    const Json every = s.admin->r("GET", "/api/selftools/audit").json();
    PY_ASSERT(key(every, "all_accounts") == Json(true) && str_set(key(every, "rows"), "user_id").contains(s.builder_b->id));
    PY_ASSERT(status_in(s.anon->r("GET", "/api/selftools/state").status_code, {401, 403}));
}

// ---- the "create" area (generation tools)

Json wait_image(Api& api, const std::string& jid, double timeout = 30) {
    const double t0 = now_s();
    while (now_s() - t0 < timeout) {
        Json j = api.r("GET", "/api/imagegen/jobs/" + jid).json();
        const Json& st = key(j, "status");
        if (st == Json("done") || st == Json("error") || st == Json("cancelled")) return j;
        sleep_s(0.1);
    }
    fail("AssertionError: job did not finish");
}

TEST(test_chat_run_generation_asks_first) {
    auto& l = local();
    auto& api = *l.api;
    const Json speaker = api.r("POST", "/api/agents", obj({{"name", Json("Painter")}, {"model", Json(MODEL)}, {"permission_mode", Json("ask")},
                                                           {"tools", J(R"(["astrala_image_generate"])")}}))
                             .json();
    const auto before = key(api.r("GET", "/api/imagegen/images").json(), "total").int_or(-1);
    auto out = api.chat(user_msg(CREATE_SCRIPT), chat_body(speaker["id"]), {.decide = always("deny")});
    PY_ASSERT(names_of(out.permissions) == std::vector<std::string>{"astrala_image_generate"});
    PY_ASSERT(has(key(out.permissions.at(0), "summary").str(), "generate an image: Hello from a tool."));
    PY_ASSERT(has(content_of(out.results.at(0)), "declined") && key(api.r("GET", "/api/imagegen/jobs").json(), "jobs") == J("[]"));
    out = api.chat(user_msg(CREATE_SCRIPT), chat_body(speaker["id"]), {.decide = always("allow")});
    PY_ASSERT(names_of(out.permissions) == std::vector<std::string>{"astrala_image_generate"});
    static const std::regex re(R"re("job":"([A-Za-z0-9_-]+)")re");
    std::smatch m;
    const std::string res0 = content_of(out.results.at(0));
    if (!std::regex_search(res0, m, re)) fail("AttributeError: no job id in " + res0);
    const Json j = wait_image(api, m[1].str());
    ASSERT_MSG(key(j, "status") == Json("done") && key(api.r("GET", "/api/imagegen/images").json(), "total") == Json(before + 1), j.dump());
    PY_ASSERT(!has(res0, "base64") && py_len(res0) < 2000);
    const Json rows = key(api.r("GET", "/api/selftools/audit", std::nullopt, {.params = {{"tool", "astrala_image_generate"}}}).json(), "rows");
    PY_ASSERT(str_set(rows, "outcome") == (std::set<std::string>{"denied", "ok"}) && !has(python_json_dumps(rows), "Hello from a tool"));
}

TEST(test_server_mode_generation_isolation_web_keys_and_published) {
    auto& s = sm();
    const std::string url = s.base() + "/v1/mcp";
    const std::string ka = key_for(*s.user_a), kb = key_for(*s.user_b);
    bool gen = false;   // off by default
    for (const auto& n : tool_names(url, ka))
        if (n.starts_with("astrala_create") || n.ends_with("_generate")) gen = true;
    PY_ASSERT(!gen);
    PY_ASSERT(s.user_a->r("PUT", "/api/selftools/prefs", J(R"({"mcp": {"create": "write"}})")).status_code == 200);   // role user may
    const auto names = tool_names(url, ka);
    PY_ASSERT(names.contains("astrala_image_generate") && names.contains("astrala_create_job_status") && names.contains("astrala_create_models"));
    Json r = call_result(url, ka, "astrala_image_generate", J(R"({"prompt": "Only for A.", "size": "256x256"})"));
    ASSERT_MSG(!key(r, "isError").truthy(), r.dump());
    const Json jid = key(J(first_text(r)), "job");
    Json v;
    for (int i = 0; i < 300; ++i) {
        r = call_result(url, ka, "astrala_create_job_status", obj({{"kind", Json("image")}, {"job", jid}}));
        v = J(first_text(r));
        const Json& st = key(v, "status");
        if (st == Json("done") || st == Json("error") || st == Json("cancelled")) break;
        sleep_s(0.1);
    }
    ASSERT_MSG(key(v, "status") == Json("done"), v.dump());
    const Json item = nth(key(v, "results"), 0);
    const std::string item_url = key(item, "url").str();
    const std::string item_id = to_text(key(item, "id"));
    PY_ASSERT(s.user_a->r("GET", item_url).status_code == 200);
    PY_ASSERT(s.user_b->r("GET", item_url).status_code == 404 && s.user_b->r("GET", "/api/imagegen/images/" + item_id).status_code == 404);
    // B (area switched on too) cannot read, cancel or list A's job or result
    (void)s.user_b->r("PUT", "/api/selftools/prefs", J(R"({"mcp": {"create": "write"}})"));
    for (const char* name : {"astrala_create_job_status", "astrala_create_job_cancel"}) {
        r = call_result(url, kb, name, obj({{"kind", Json("image")}, {"job", jid}}));
        ASSERT_MSG(key(r, "isError").truthy() && has(first_text(r), "No such"), r.dump());
    }
    r = call_result(url, kb, "astrala_create_list", J(R"({"kind": "image"})"));
    PY_ASSERT(!key(r, "isError").truthy() && !has(first_text(r), item_id));
    r = call_result(url, ka, "astrala_create_list", J(R"({"kind": "image"})"));
    PY_ASSERT(has(first_text(r), item_id));
    // a published agent's web key is no MCP caller, and a published agent never gets the tools
    const Json agent = s.builder->r("POST", "/api/agents", obj({{"name", Json("Pub painter")}, {"model", Json(MODEL)},
                                                                {"tools", J(R"(["astrala_image_generate"])")}}))
                           .json();
    const std::string aid = to_text(key(agent, "id"));
    PY_ASSERT(s.builder->r("POST", "/api/publish/" + aid + "/publish", J(R"({"note": "v1"})")).status_code == 200);
    const std::string secret = key(s.builder->r("POST", "/api/publish/" + aid + "/keys", J(R"({"name": "site"})")).json(), "secret").str();
    auto resp = http_post(url, {.json = J(R"({"jsonrpc": "2.0", "id": 1, "method": "tools/call",
                                              "params": {"name": "astrala_image_generate", "arguments": {"prompt": "x"}}})"),
                                .headers = bearer(secret), .timeout = 30.0});
    ASSERT_MSG(status_in(resp.status_code, {401, 403}), resp.text);
    {
        std::scoped_lock lk(seen_mu);
        SEEN.clear();
    }
    const Json jobs_before = key(s.builder->r("GET", "/api/imagegen/jobs").json(), "jobs");
    resp = http_post(s.base() + "/api/pub/chat", {.json = obj({{"message", Json(CREATE_SCRIPT)}, {"stream", Json(false)}, {"user", Json("eu-1")}}),
                                                  .headers = bearer(secret), .timeout = 60.0});
    ASSERT_MSG(resp.status_code == 200, resp.text);
    {
        std::scoped_lock lk(seen_mu);
        bool any = false;
        for (const auto& ns : SEEN)
            for (const auto& n : ns)
                if (n.starts_with("astrala_")) any = true;
        PY_ASSERT(!SEEN.empty() && !any);
    }
    PY_ASSERT(key(s.builder->r("GET", "/api/imagegen/jobs").json(), "jobs") == jobs_before);
}

}   // namespace

KIT_MAIN
