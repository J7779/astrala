// Port of tests/integration/test_cli_runner.py: the command-line runner against harness servers with the fake model:
// a prompt streams to stdout; piping attaches stdin; --json and stream-json output; headless approvals are refused
// unless --allow names the tool; models / chats / status; exit codes; key handling (env, 0600 key file, never over
// plain http to a remote host); server mode with a personal API key, and a wrong key -> exit 4.
//
// The runner is the C++ `astrala` program of NP-06 (the Python original ran ./astrala-cli -> tools/astrala_cli.py):
// $ASTRALA_CLI_BIN, else the build's own (I2_CLI_BIN), else cpp/build-lead-all/src/tools/astrala; skipped when
// none is built.
#if !ASTRALA_WINDOWS
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "astrala/base/fs.hpp"
#include "i2_common.hpp"

#if !ASTRALA_WINDOWS
extern char** environ;
#endif

using namespace i2;

namespace {

std::string cli_bin() {
    if (auto v = getenv_str("ASTRALA_CLI_BIN"); v && !v->empty()) return *v;
#ifdef I2_CLI_BIN
    if (path_exists(I2_CLI_BIN)) return I2_CLI_BIN;   // the astrala program of this build
#endif
    for (const char* rel : {"cpp/build-lead-all/src/tools/astrala", "cpp/build-np06/src/tools/astrala"}) {
        const auto p = repo_root() / rel;
        if (path_exists(p)) return p.string();
    }
    return {};
}

struct Run {
    int returncode = -1;
    std::string out, err;   // r.stdout, r.stderr
};

struct CliOptions {
    std::string stdin_text;
    std::vector<std::pair<std::string, std::string>> env;
    std::optional<stdfs::path> home;
    double timeout = 60;
};

// subprocess.run([CLI, *args], input=..., capture_output=True, text=True, env=e, timeout=timeout)
Run cli(const std::vector<std::string>& args, const CliOptions& o = {}) {
    const std::string bin = cli_bin();
    if (bin.empty()) skip("the C++ astrala CLI is not built (set ASTRALA_CLI_BIN)");
    std::vector<std::pair<std::string, std::string>> e;
    for (auto& [k, v] : environ_pairs())
        if (!starts_with(k, "ASTRALA_")) e.emplace_back(k, v);
    const stdfs::path home = o.home.value_or(scratch_owner_dir() / "runs-cli-home");
    stdfs::create_directories(home);
    env_set(e, "HOME", home.string());
#if ASTRALA_WINDOWS
    env_set(e, "USERPROFILE", home.string());   // the home folder on Windows
#endif
    for (auto& [k, v] : o.env) env_set(e, k, v);

#if ASTRALA_WINDOWS
    // No posix_spawn: the kit's runner (CreateProcessW, exactly this environment, never through a shell).
    std::vector<std::string> argv_s{bin};
    argv_s.insert(argv_s.end(), args.begin(), args.end());
    const auto res = run_command_split(argv_s, e, {}, o.stdin_text,
                                       std::chrono::milliseconds(static_cast<long long>(o.timeout * 1000)));
    if (res.timed_out) throw std::runtime_error("TimeoutExpired: " + join(argv_s, " "));
    Run r;
    r.returncode = res.returncode;
    r.out = res.out;
    r.err = res.err;
    return r;
#else
    const stdfs::path dir = tmp_path();
    const auto in_p = dir / "stdin", out_p = dir / "stdout", err_p = dir / "stderr";
    write_file(in_p, o.stdin_text);
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 0, in_p.c_str(), O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&fa, 1, out_p.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    posix_spawn_file_actions_addopen(&fa, 2, err_p.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    std::vector<std::string> argv_s{bin};
    argv_s.insert(argv_s.end(), args.begin(), args.end());
    std::vector<char*> argv;
    for (auto& s : argv_s) argv.push_back(s.data());
    argv.push_back(nullptr);
    std::vector<std::string> env_s;
    for (auto& [k, v] : e) env_s.push_back(k + "=" + v);
    std::vector<char*> envp;
    for (auto& s : env_s) envp.push_back(s.data());
    envp.push_back(nullptr);
    pid_t pid = 0;
    const int rc = posix_spawn(&pid, bin.c_str(), &fa, nullptr, argv.data(), envp.data());
    posix_spawn_file_actions_destroy(&fa);
    if (rc != 0) throw std::runtime_error("posix_spawn failed for " + bin);
    int status = 0;
    const double t0 = now_s();
    for (;;) {
        const pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid) break;
        if (now_s() - t0 > o.timeout) {
            kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
            throw std::runtime_error("TimeoutExpired: " + join(argv_s, " "));
        }
        sleep_s(0.02);
    }
    Run r;
    r.returncode = WIFEXITED(status) ? WEXITSTATUS(status) : -WTERMSIG(status);
    r.out = read_file(out_p);
    r.err = read_file(err_p);
    return r;
#endif
}

std::vector<Json> json_lines(const std::string& out) {
    std::vector<Json> v;
    std::size_t p = 0;
    while (p < out.size()) {
        auto e = out.find('\n', p);
        if (e == std::string::npos) e = out.size();
        const std::string line = out.substr(p, e - p);
        if (line.find_first_not_of(" \t\r") != std::string::npos) v.push_back(J(line));
        p = e + 1;
    }
    return v;
}

std::map<std::string, std::uint16_t>& fakes() {
    struct F {
        Fakes f;
        ~F() { f.shutdown(); }
    };
    return fixture<F>("fakes", [] {
               auto x = std::make_shared<F>();
               x->f = start_fakes();
               return x;
           }).f.ports;
}

Server& srv() {
    auto& ports = fakes();
    return fixture<Server>("srv", [&ports] {
        auto data = make_data("runs-cli", {.settings = obj({{"default_model", FAKE}, {"disabled_tools", arr({"read_file"})}}),
                                           .providers = fake_provider_config(ports),
                                           .lfm = false});
        auto s = std::make_shared<Server>(data);
        s->start();
        // the runs start a moment after the server answers (503 until then), later on a busy machine
        Http c(s->base());
        (void)wait_for([&] { return c.get("/api/runs").status_code == 200; }, 60);
        return s;
    });
}

std::string strip(const std::string& s) {
    const auto a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return {};
    return s.substr(a, s.find_last_not_of(" \t\r\n") - a + 1);
}

}   // namespace

TEST(test_prompt_streams_text_and_exit_zero) {
    auto& s = srv();
    auto r = cli({"--url", s.base(), "--no-tools", "Say", "hello"});
    ASSERT_MSG(r.returncode == 0, r.err);
    REQUIRE(!strip(r.out).empty());
}

TEST(test_pipe_and_json_output) {
    auto& s = srv();
    auto r = cli({"--url", s.base(), "--json", "--no-tools", "review this"}, {.stdin_text = "diff --git a/x b/x\n+added line\n"});
    ASSERT_MSG(r.returncode == 0, r.err);
    const Json out = J(r.out);
    REQUIRE(out["status"] == Json("done") && out["result"].truthy() && out["session_id"].truthy() && out["output_tokens"].int_or(0) > 0);
    const Json run = http_get(s.base() + "/api/runs/" + to_text(out["id"]), {.timeout = 10.0}).json();
    const auto prompt = run["spec"]["prompt"].str();
    REQUIRE(run["kind"] == Json("cli") && prompt.find("review this") != std::string::npos && prompt.find("+added line") != std::string::npos);
    REQUIRE(run["spec"]["interactive"] == Json(false));
    // stdin alone is the prompt
    r = cli({"--url", s.base(), "--json", "--no-tools"}, {.stdin_text = "only stdin\n"});
    REQUIRE(r.returncode == 0 && J(r.out)["status"] == Json("done"));
}

TEST(test_stream_json_and_headless_approval_refused) {
    auto& s = srv();
    auto r = cli({"--url", s.base(), "--output-format", "stream-json", "write the file"});
    ASSERT_MSG(r.returncode == 0, r.err);
    const auto evs = json_lines(r.out);
    std::vector<std::string> types;
    for (const auto& e : evs) types.push_back(e["type"].str());
    REQUIRE(has(types, "permission") && has(types, "tool_result"));
    bool not_interactive = false;
    for (const auto& e : evs)
        if (e["message"].str().find("not interactive") != std::string::npos) not_interactive = true;
    REQUIRE(not_interactive);
    const Json* res = nullptr;
    for (const auto& e : evs)
        if (e["type"].str() == "tool_result") { res = &e; break; }
    REQUIRE(res);
    const auto dumped = dumps(*res);
    REQUIRE(icontains(dumped, "denied") || icontains(dumped, "refused") || (*res)["is_error"].truthy());
    r = cli({"--url", s.base(), "write the file"});
    REQUIRE(r.err.find("[approval] write_file") != std::string::npos && r.returncode == 0);
}

TEST(test_allow_lets_the_tool_run_without_asking) {
    auto& s = srv();
    auto r = cli({"--url", s.base(), "--output-format", "stream-json", "--allow", "write_file", "write the file"});
    ASSERT_MSG(r.returncode == 0, r.err);
    std::vector<std::string> types;
    for (const auto& e : json_lines(r.out)) types.push_back(e["type"].str());
    REQUIRE(!has(types, "permission") && has(types, "tool_result"));
}

TEST(test_models_chats_status_and_usage_errors) {
    auto& s = srv();
    auto r = cli({"--url", s.base(), "models"});
    REQUIRE(r.returncode == 0 && r.out.find(FAKE) != std::string::npos);
    r = cli({"--url", s.base(), "chats", "--json"});
    REQUIRE(r.returncode == 0 && J(r.out).is_array() && J(r.out).truthy());
    r = cli({"--url", s.base(), "status"});
    REQUIRE(r.returncode == 0 && r.out.find("runs:") != std::string::npos);
    REQUIRE(cli({"--url", s.base()}).returncode == 2);                               // no prompt
    REQUIRE(cli({"--url", s.base(), "--max-turns", "0", "x"}).returncode == 2);
    REQUIRE(cli({"--url", "http://127.0.0.1:1", "status"}).returncode == 3);        // nobody listening
    r = cli({"--url", s.base(), "--json", "--agent", "no-such-agent", "x"});
    REQUIRE(r.returncode == 1 && r.err.find("No such agent") != std::string::npos);
}

TEST(test_key_handling) {
    auto& s = srv();
    const auto home = tmp_path() / "home";
    const auto keyf = home / ".config" / "astrala" / "api_key";
    stdfs::create_directories(keyf.parent_path());
    write_file(keyf, "ak_not-a-real-key\n");
    REQUIRE(astrala::fs::set_mode(keyf, 0644).has_value());   // on Windows too, where std::filesystem changes no access list
    auto r = cli({"--url", s.base(), "status"}, {.home = home});
    REQUIRE(r.returncode == 2 && r.err.find("chmod 600") != std::string::npos);
    REQUIRE(astrala::fs::set_mode(keyf, 0600).has_value());
    // local mode checks a key that is sent: a bad one is refused
    r = cli({"--url", s.base(), "status"}, {.home = home});
    ASSERT_MSG(r.returncode == 4, std::format("{} {}", r.returncode, r.err));
    r = cli({"--url", "http://example.invalid", "status"}, {.env = {{"ASTRALA_API_KEY", "ak_x"}}});
    REQUIRE(r.returncode == 2 && r.err.find("plain http") != std::string::npos);
    REQUIRE(r.err.find("ak_x") == std::string::npos);
}

TEST(test_server_mode_with_personal_key) {
    // Needs the lead's guard change (a key whose surfaces name "runs" may use /api/runs): skipped without it.
    if (cli_bin().empty()) skip("the C++ astrala CLI is not built (set ASTRALA_CLI_BIN)");
    ServerMode sm("runs-cli-sm", fakes());
    sm.start();
    (void)wait_for([&] { return sm.user_a->r("GET", "/api/runs").status_code == 200; }, 60);
    auto plain = sm.user_a->r("POST", "/api/apikeys", J(R"({"name": "all-surfaces"})"));
    ASSERT_MSG(plain.status_code == 200 || plain.status_code == 201, plain.text);
    auto k = sm.user_a->r("POST", "/api/apikeys", J(R"({"name": "cli", "surfaces": ["runs"]})"));
    if (k.status_code == 400) skip("the 'runs' key surface is not in this tree yet (Requests for the lead in docs/status/runs.md)");
    ASSERT_MSG(k.status_code == 200 || k.status_code == 201, k.text);
    const std::string key = k.json()["key"].str();
    auto r = cli({"--url", sm.base(), "--json", "--no-tools", "hello from the cli"}, {.env = {{"ASTRALA_API_KEY", key}}});
    ASSERT_MSG(r.returncode == 0, r.err);
    const std::string rid = to_text(J(r.out)["id"]);
    REQUIRE(sm.user_a->r("GET", "/api/runs/" + rid).status_code == 200);
    REQUIRE(sm.user_b->r("GET", "/api/runs/" + rid).status_code == 404);
    r = cli({"--url", sm.base(), "models"}, {.env = {{"ASTRALA_API_KEY", key}}});
    REQUIRE(r.returncode == 0 && r.out.find(FAKE) != std::string::npos);
    // the key reaches nothing else of the app, and an all-surface key does not drive runs
    const Header auth{"Authorization", "Bearer " + key};
    REQUIRE(http_get(sm.base() + "/api/settings", {.headers = {auth}}).status_code == 403);
    REQUIRE(http_post(sm.base() + "/api/chats/x/meta", {.json = Json::object(), .headers = {auth}}).status_code == 403);
    REQUIRE(cli({"--url", sm.base(), "status"}, {.env = {{"ASTRALA_API_KEY", plain.json()["key"].str()}}}).returncode == 4);
    REQUIRE(cli({"--url", sm.base(), "status"}).returncode == 4);                         // no key
    REQUIRE(cli({"--url", sm.base(), "status"}, {.env = {{"ASTRALA_API_KEY", "ak_wrong"}}}).returncode == 4);
    sm.stop();
}

KIT_MAIN
