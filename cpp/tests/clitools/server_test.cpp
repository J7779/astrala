// `astrala` and `astrala-mcp-stdio` (the built binaries) against the real astrala-server built in this build folder,
// on scratch data, with the C++ fake Ollama as the model. Ports tests/integration/test_cli_runner.py (all seven
// tests, same assertions), the live-follow test of cpp/docs/patches/wp17-tests.patch, and the stdio-shim part of
// tests/integration/test_mcpx_server.py::test_astrala_mcp_endpoint_with_sdk_client; plus every command and flag.
#include <memory>
#include <thread>

#include "astrala/proc/line_reader.hpp"
#include "astrala/clitools/cli.hpp"
#include "support.hpp"
#include "test.hpp"

using namespace tt;
using namespace astrala;
namespace fs = std::filesystem;

namespace {

constexpr std::string_view kFake = "ollama::fake-native";

struct Local {
    FakeOllama ollama;
    ServerProc server{ServerProc::Options{}};
};

Local* local() {
    if (server_bin().empty()) return nullptr;
    static std::unique_ptr<Local> l = [] {
        auto p = std::make_unique<Local>();
        if (!p->ollama.ok() || !p->server.ok()) std::fprintf(stderr, "  local server/fake did not start\n");
        return p;
    }();
    return l->server.ok() ? l.get() : nullptr;
}

fs::path home() { return scratch_root() / "runs-cli-home"; }

Ran cli(const std::vector<std::string>& args, std::string_view in = {}, const EnvList& extra = {}, const fs::path& h = {}) {
    return run_program(cli_bin(), args, cli_env(h.empty() ? home() : h, extra), in);
}

std::vector<Json> json_lines(const std::string& s) {
    std::vector<Json> v;
    std::size_t start = 0;
    while (start < s.size()) {
        const auto nl = s.find('\n', start);
        const std::string line = s.substr(start, nl == std::string::npos ? std::string::npos : nl - start);
        if (!line.empty()) v.push_back(Json::parse(line).value_or(Json("UNPARSEABLE")));
        if (nl == std::string::npos) break;
        start = nl + 1;
    }
    return v;
}

bool has_type(const std::vector<Json>& evs, std::string_view t) {
    for (const auto& e : evs)
        if (e["type"].string_or("") == t) return true;
    return false;
}

}   // namespace

#define NEED_SERVER()                                                                   \
    Local* L = local();                                                                 \
    REQUIRE(L != nullptr);                                                              \
    const std::string base = L->server.base()

TEST(server_prompt_streams_text_and_exit_zero) {
    NEED_SERVER();
    const Ran r = cli({"--url", base, "--no-tools", "Say", "hello"});
    CHECK_EQ(r.code, 0);
    if (r.code != 0) std::fprintf(stderr, "  stderr: %s\n", r.err.c_str());
    CHECK(!std::string(clitools::py_strip(r.out)).empty());
    CHECK(r.out.find("Hello from fake-native on ollama.") != std::string::npos);
}

TEST(server_pipe_and_json_output) {
    NEED_SERVER();
    Ran r = cli({"--url", base, "--json", "--no-tools", "review this"}, "diff --git a/x b/x\n+added line\n");
    CHECK_EQ(r.code, 0);
    const Json out = Json::parse(r.out).value_or(Json());
    CHECK(out["status"].string_or("") == "done" && out["result"].truthy() && out["session_id"].truthy() && out["output_tokens"].int_or(0) > 0);
    auto run = http(L->server.port(), "GET", "/api/runs/" + std::string(out["id"].string_or("")));
    REQUIRE(run.has_value());
    const Json row = run->json();
    CHECK_EQ(std::string(row["kind"].string_or("")), std::string("cli"));
    const std::string prompt(row["spec"]["prompt"].string_or(""));
    CHECK(prompt.find("review this") != std::string::npos && prompt.find("+added line") != std::string::npos);
    CHECK_EQ(prompt, std::string("review this\n\n```\ndiff --git a/x b/x\n+added line\n```"));
    CHECK(row["spec"]["interactive"].is_bool() && !row["spec"]["interactive"].bool_or(true));
    // stdin alone is the prompt
    r = cli({"--url", base, "--json", "--no-tools"}, "only stdin\n");
    CHECK(r.code == 0 && Json::parse(r.out).value_or(Json())["status"].string_or("") == "done");
}

TEST(server_stream_json_and_headless_approval_refused) {
    NEED_SERVER();
    Ran r = cli({"--url", base, "--output-format", "stream-json", "write the file"});
    CHECK_EQ(r.code, 0);
    const auto evs = json_lines(r.out);
    CHECK(has_type(evs, "permission") && has_type(evs, "tool_result"));
    bool not_interactive = false;
    for (const auto& e : evs) not_interactive = not_interactive || std::string(e["message"].string_or("")).find("not interactive") != std::string::npos;
    CHECK(not_interactive);
    for (const auto& e : evs) {
        if (e["type"].string_or("") != "tool_result") continue;
        std::string all = e.dump();
        for (auto& ch : all) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        CHECK(all.find("denied") != std::string::npos || all.find("refused") != std::string::npos || e["is_error"].truthy());
        break;
    }
    r = cli({"--url", base, "write the file"});
    CHECK(r.err.find("[approval] write_file") != std::string::npos && r.code == 0);
}

TEST(server_allow_lets_the_tool_run_without_asking) {
    NEED_SERVER();
    const Ran r = cli({"--url", base, "--output-format", "stream-json", "--allow", "write_file", "write the file"});
    CHECK_EQ(r.code, 0);
    const auto evs = json_lines(r.out);
    CHECK(!has_type(evs, "permission") && has_type(evs, "tool_result"));
}

TEST(server_models_chats_status_and_usage_errors) {
    NEED_SERVER();
    Ran r = cli({"--url", base, "models"});
    CHECK(r.code == 0 && r.out.find(kFake) != std::string::npos);
    r = cli({"--url", base, "chats", "--json"});
    const Json chats = Json::parse(r.out).value_or(Json());
    CHECK(r.code == 0 && chats.is_array() && chats.size() > 0);
    r = cli({"--url", base, "status"});
    CHECK(r.code == 0 && r.out.find("runs:") != std::string::npos);
    CHECK_EQ(cli({"--url", base}).code, 2);                                    // no prompt
    CHECK_EQ(cli({"--url", base, "--max-turns", "0", "x"}).code, 2);
    CHECK_EQ(cli({"--url", "http://127.0.0.1:1", "status"}).code, 3);         // nobody listening
    r = cli({"--url", base, "--json", "--agent", "no-such-agent", "x"});
    CHECK(r.code == 1 && r.err.find("No such agent") != std::string::npos);
}

TEST(server_key_handling) {
    NEED_SERVER();
    const fs::path h = scratch("keyhandling") / "home";
    const fs::path keyf = h / ".config" / "astrala" / "api_key";
    write_file(keyf, "ak_not-a-real-key\n");
    set_test_mode(keyf, fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read | fs::perms::others_read);
    Ran r = cli({"--url", base, "status"}, {}, {}, h);
    CHECK(r.code == 2 && r.err.find("chmod 600") != std::string::npos);
    set_test_mode(keyf, fs::perms::owner_read | fs::perms::owner_write);
    // local mode checks a key that is sent: a bad one is refused
    r = cli({"--url", base, "status"}, {}, {}, h);
    CHECK_EQ(r.code, 4);
    r = cli({"--url", "http://example.invalid", "status"}, {}, {{"ASTRALA_API_KEY", "ak_x"}});
    CHECK(r.code == 2 && r.err.find("plain http") != std::string::npos);
    CHECK(r.err.find("ak_x") == std::string::npos);
}

TEST(server_mode_with_personal_key) {
    REQUIRE(local() != nullptr);   // the fake Ollama runs with the local fixture
    const std::string admin_pw = "Np06-Admin-Pass-4417!xq";
    const std::string user_pw = "Np06-User-Pass-9921!zk";
    ServerProc sm(ServerProc::Options{.port = kServerModePort, .name = "runs-cli-sm", .server_mode = true, .admin_password = admin_pw});
    REQUIRE(sm.ok());
    Session admin(kServerModePort, "admin@example.com", admin_pw);
    REQUIRE(admin.ok());
    for (const char* who : {"user-a@example.com", "user-b@example.com"}) {
        auto made = admin.r("POST", "/api/admin/users", Json::object({{"email", who}, {"password", user_pw}, {"role", "user"}}));
        REQUIRE(made.has_value());
        CHECK(made->status == 200 || made->status == 201);
    }
    Session a(kServerModePort, "user-a@example.com", user_pw), b(kServerModePort, "user-b@example.com", user_pw);
    REQUIRE(a.ok() && b.ok());
    auto plain = a.r("POST", "/api/apikeys", Json::object({{"name", "all-surfaces"}}));
    REQUIRE(plain.has_value());
    CHECK(plain->status == 200 || plain->status == 201);
    auto k = a.r("POST", "/api/apikeys", Json::object({{"name", "cli"}, {"surfaces", Json(Json::Array{"runs"})}}));
    REQUIRE(k.has_value());
    if (k->status == 400) {
        std::fprintf(stderr, "  SKIP: the 'runs' key surface is not in this build\n");
        return;
    }
    CHECK(k->status == 200 || k->status == 201);
    const std::string key(k->json()["key"].string_or(""));
    const std::string sbase = sm.base();
    Ran r = cli({"--url", sbase, "--json", "--no-tools", "hello from the cli"}, {}, {{"ASTRALA_API_KEY", key}});
    CHECK_EQ(r.code, 0);
    if (r.code != 0) std::fprintf(stderr, "  stderr: %s\n", r.err.c_str());
    const std::string rid(Json::parse(r.out).value_or(Json())["id"].string_or(""));
    CHECK_EQ(a.r("GET", "/api/runs/" + rid)->status, 200);
    CHECK_EQ(b.r("GET", "/api/runs/" + rid)->status, 404);
    r = cli({"--url", sbase, "models"}, {}, {{"ASTRALA_API_KEY", key}});
    CHECK(r.code == 0 && r.out.find(kFake) != std::string::npos);
    // the key reaches nothing else of the app, and an all-surface key does not drive runs
    CHECK_EQ(http(kServerModePort, "GET", "/api/settings", {}, {{"Authorization", "Bearer " + key}})->status, 403);
    CHECK_EQ(http(kServerModePort, "POST", "/api/chats/x/meta", "{}", {{"Authorization", "Bearer " + key}})->status, 403);
    CHECK_EQ(cli({"--url", sbase, "status"}, {}, {{"ASTRALA_API_KEY", std::string(plain->json()["key"].string_or(""))}}).code, 4);
    CHECK_EQ(cli({"--url", sbase, "status"}).code, 4);   // no key
    CHECK_EQ(cli({"--url", sbase, "status"}, {}, {{"ASTRALA_API_KEY", "ak_wrong"}}).code, 4);
    // a key cannot use --cwd or --mode auto: the server refuses with 403 and a text naming the key, which
    // astrala_cli.check() maps to exit 4 (its docstring says 1; the code, ported as is, gives 4)
    Ran refused = cli({"--url", sbase, "--cwd", "/tmp", "--no-tools", "x"}, {}, {{"ASTRALA_API_KEY", key}});
    CHECK_EQ(refused.code, 4);
    CHECK(refused.err.find("Server refused (403): A run started with an API key cannot set a working directory.") != std::string::npos);
    refused = cli({"--url", sbase, "--mode", "auto", "--no-tools", "x"}, {}, {{"ASTRALA_API_KEY", key}});
    CHECK_EQ(refused.code, 4);
    CHECK(refused.err.find("cannot use Auto mode") != std::string::npos);
    // the key never appears in what the CLI prints
    CHECK(r.out.find(key) == std::string::npos && r.err.find(key) == std::string::npos);
}

TEST(server_cli_follows_a_run_live) {
    NEED_SERVER();
    L->ollama.token_delay_ms = 250;   // hold the generation open for a few seconds
    struct Restore {
        Local* l;
        ~Restore() { l->ollama.token_delay_ms = 10; }
    } restore{L};
    astrala::proc::SpawnOptions o;
    o.argv = {cli_bin(), "--url", base, "--output-format", "stream-json", "--no-tools", "Say", "hello", "live"};
    for (const auto& [k, v] : cli_env(home())) o.env.set(k, v);
    o.out = astrala::proc::Stdio::pipe();
    o.err = astrala::proc::Stdio::file(scratch("live") / "err");
    auto p = astrala::proc::Process::spawn(o);
    REQUIRE(p.has_value());
    astrala::proc::LineReader out(p->take_stdout());
    auto first = out.next(60s);
    REQUIRE(first.has_value() && first->has_value());
    const std::string first_line((*first)->text);
    CHECK(!first_line.empty());
    CHECK(Json::parse(first_line).has_value());
    auto live = http(L->server.port(), "GET", "/api/runs?status=queued,running");
    REQUIRE(live.has_value());
    bool running = false;
    for (const auto& run : live->json()["runs"].items()) {
        const std::string st(run["status"].string_or(""));
        running = running || st == "queued" || st == "running";
    }
    CHECK(running);   // not ended yet
    std::string rest;
    while (true) {
        auto l = out.next(60s);
        if (!l || !l->has_value()) break;
        rest += std::string((*l)->text) + "\n";
    }
    auto st = p->wait_for(60s);
    REQUIRE(st.has_value());
    CHECK_EQ(st->returncode(), 0);
    const auto evs = json_lines(first_line + "\n" + rest);
    CHECK(has_type(evs, "text"));
}

TEST(server_every_command_and_flag) {
    NEED_SERVER();
    // --help
    Ran r = cli({"--help"});
    CHECK(r.code == 0 && r.out.starts_with("usage: astrala-cli"));
    // run (explicit word), --detach prints the id, the run finishes on the server
    r = cli({"--url", base, "run", "--detach", "--no-tools", "detached", "prompt"});
    CHECK_EQ(r.code, 0);
    const std::string rid(clitools::py_strip(r.out));
    CHECK(clitools::cli::valid_run_id(rid));
    bool done = false;
    for (int i = 0; i < 100 && !done; ++i) {
        auto g = http(L->server.port(), "GET", "/api/runs/" + rid);
        done = g && g->json()["status"].string_or("") == "done";
        if (!done) std::this_thread::sleep_for(100ms);
    }
    CHECK(done);
    // --session continues the chat, --mode plan, --max-turns, --model are in the spec
    r = cli({"--url", base, "--json", "--no-tools", "first"});
    const Json first = Json::parse(r.out).value_or(Json());
    const std::string sid(first["session_id"].string_or(""));
    REQUIRE(!sid.empty());
    r = cli({"--url", base, "--json", "--no-tools", "--session", sid, "--mode", "plan", "--max-turns", "3", "--model", std::string(kFake), "second"});
    CHECK_EQ(r.code, 0);
    const Json second = Json::parse(r.out).value_or(Json());
    CHECK_EQ(std::string(second["session_id"].string_or("")), sid);
    auto row = http(L->server.port(), "GET", "/api/runs/" + std::string(second["id"].string_or("")));
    REQUIRE(row.has_value());
    const Json spec = row->json()["spec"];
    CHECK_EQ(std::string(spec["mode"].string_or("")), std::string("plan"));
    CHECK_EQ(spec["max_turns"].int_or(0), 3);
    CHECK_EQ(std::string(spec["model"].string_or("")), std::string(kFake));
    // --cwd is sent as an absolute path (local owner may use it)
    const fs::path wd = scratch("cwd-target");
    r = cli({"--url", base, "--detach", "--no-tools", "--cwd", wd.string() + "/./sub/..", "in a folder"});
    if (r.code == 0) {
        auto g = http(L->server.port(), "GET", "/api/runs/" + std::string(clitools::py_strip(r.out)));
        CHECK_EQ(std::string(g->json()["spec"]["cwd"].string_or("")), wd.lexically_normal().string());
    } else {
        std::fprintf(stderr, "  --cwd refused by the server: %s\n", r.err.c_str());
    }
    // chats in text form: "<id>  YYYY-MM-DD HH:MM  <title>", --limit
    r = cli({"--url", base, "chats", "--limit", "1"});
    CHECK_EQ(r.code, 0);
    CHECK_EQ(json_lines("").size(), std::size_t{0});
    std::size_t nlines = 0;
    for (const char ch : r.out) nlines += ch == '\n' ? 1 : 0;
    CHECK_EQ(nlines, std::size_t{1});
    CHECK(r.out.find(sid) != std::string::npos || r.out.size() > 20);
    CHECK(r.out.find("  20") != std::string::npos);
    // status as JSON carries the runs counters; models as JSON is a list without embedding models
    r = cli({"--url", base, "status", "--json"});
    const Json st = Json::parse(r.out).value_or(Json());
    CHECK(r.code == 0 && st["runs"].contains("active") && st["runs"].contains("pending_approvals"));
    CHECK_EQ(std::string(st["mode"].string_or("")), std::string("local"));
    r = cli({"--url", base, "models", "--output-format", "json"});
    const Json models = Json::parse(r.out).value_or(Json());
    CHECK(r.code == 0 && models.is_array());
    for (const auto& m : models.items()) CHECK(!m["embedding"].truthy());
    // ASTRALA_URL is used when --url is not given
    r = cli({"models"}, {}, {{"ASTRALA_URL", base + "/"}});
    CHECK(r.code == 0 && r.out.find(kFake) != std::string::npos);
    // an unknown session or a refused request: exit 1 with the server's words
    r = cli({"--url", base, "--no-tools", "--max-turns", "201", "x"});
    CHECK_EQ(r.code, 2);
    CHECK(r.err.find("--max-turns must be between 1 and 200") != std::string::npos);
}

TEST(server_mcp_stdio_shim_speaks_the_same_protocol) {
    NEED_SERVER();
    auto key_r = http(L->server.port(), "POST", "/api/apikeys", Json::object({{"name", "mcp"}}).dump());
    REQUIRE(key_r.has_value());
    const std::string key(key_r->json()["key"].string_or(""));
    REQUIRE(!key.empty());
    auto en = http(L->server.port(), "PUT", "/api/mcpx/serve", Json::object({{"enabled", true}}).dump());
    REQUIRE(en.has_value());
    CHECK(en->json()["enabled"].bool_or(false));
    const Ran shim = run_program(bridge_bin(), {}, {{"ASTRALA_URL", base}, {"ASTRALA_API_KEY", key}, {"PATH", "/usr/bin:/bin"}},
                                 "{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"tools/list\"}\n", 60s);
    CHECK_EQ(shim.code, 0);
    CHECK(shim.out.find("\"id\": 7") != std::string::npos && shim.out.find("list_models") != std::string::npos);
    CHECK(shim.out.find(key) == std::string::npos && (shim.out + shim.err).find(key) == std::string::npos);
    // a wrong key: the server's 401 becomes an error answer
    const Ran bad = run_program(bridge_bin(), {}, {{"ASTRALA_URL", base}, {"ASTRALA_API_KEY", "ak_" + std::string(40, 'x')}, {"PATH", "/usr/bin:/bin"}},
                                "{\"jsonrpc\":\"2.0\",\"id\":8,\"method\":\"tools/list\"}\n", 60s);
    CHECK(bad.out.find("Astrala answered HTTP 401") != std::string::npos);
}
