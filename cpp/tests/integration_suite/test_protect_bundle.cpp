// Port of tests/integration/test_protect_bundle.py (slice I4).
// The packaged Astrala.app, run for real from a read-only copy.
//
// The Python file tested the protected PYTHON build (tools/build_macapp.py --protect: own code as Cython .so modules,
// bundled python3.14 starting <app>/app/server.py). With no Python left the app is the C++ one (build_macapp --cpp,
// ARCHITECTURE.md section 13): Contents/MacOS/astrala-server started with --host 127.0.0.1 --port <p> [--no-load] and
// ASTRALA_ROOT=Contents/Resources/app. Every test keeps its purpose and its assertions where they still mean
// something; Python-only checks (bytecode, .so count, launchers run by the bundled interpreter) are replaced by their
// C++ counterparts. The table in cpp/docs/status/conformance_i4.md lists each change.
//
// Skipped unless <app>/Contents/MacOS/astrala-server exists (app: $ASTRALA_PROTECT_APP or
// .test-data/protect-out/Astrala.app) or ASTRALA_PROTECT_TESTS=1 (then a missing app is a failure). The server gets a
// scratch data folder and fake model backends; no model is loaded; port 8080 is never used.
#if ASTRALA_WINDOWS
#include "kit/kit.hpp"

TEST(test_protect_bundle_windows) { ::astrala::kit::skip("macOS only: the packaged Astrala.app bundle"); }

KIT_MAIN
#else
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <fcntl.h>

#include <algorithm>
#include <fstream>
#include <memory>
#include <regex>
#include <set>
#include <string>
#include <vector>

#include "i4_util.hpp"

extern char** environ;

using namespace astrala::kit;
using namespace i4;

namespace {

stdfs::path built() {
    if (auto e = getenv_str("ASTRALA_PROTECT_APP"); e && !e->empty()) return *e;
    return repo_root() / ".test-data" / "protect-out" / "Astrala.app";
}
stdfs::path run_root() { return scratch_owner_dir() / "protect-run"; }
stdfs::path res(const stdfs::path& app) { return app / "Contents" / "Resources"; }
stdfs::path server_exe(const stdfs::path& app) { return app / "Contents" / "MacOS" / "astrala-server"; }

void module_skip() {
    if (!path_exists(server_exe(built())) && getenv_str("ASTRALA_PROTECT_TESTS").value_or("") != "1")
        skip("C++ app not built (tools/build_macapp.py --cpp --out .test-data/protect-out)");
}

std::vector<std::pair<std::string, std::string>> env_pairs() { return environ_pairs(); }

CommandResult sh(const std::vector<std::string>& argv, std::chrono::milliseconds timeout = std::chrono::seconds(120)) {
    return run_command(argv, env_pairs(), {}, {}, timeout);
}

// The app copied out of the build folder and made read-only, like an app in /Applications.
struct App {
    stdfs::path path;
    ~App() { (void)sh({"/bin/chmod", "-R", "u+w", path.string()}); }
};

const stdfs::path& app() {
    module_skip();
    return fixture<App>("app", [] {
               if (!path_exists(built())) fail(built().string() + " does not exist");
               const auto apps = run_root() / "Applications";
               if (path_exists(apps)) {
                   (void)sh({"/bin/chmod", "-R", "u+w", apps.string()});
                   stdfs::remove_all(apps);
               }
               stdfs::create_directories(apps);
               auto a = std::make_shared<App>();
               a->path = apps / "Astrala.app";
               if (sh({"/usr/bin/ditto", built().string(), a->path.string()}).returncode != 0) fail("ditto failed");
               if (sh({"/bin/chmod", "-R", "a-w", a->path.string()}).returncode != 0) fail("chmod failed");
               return a;
           }).path;
}

std::vector<std::pair<std::string, std::string>> clean_env(const stdfs::path& data, const stdfs::path& app_path,
                                                           std::vector<std::pair<std::string, std::string>> extra = {}) {
    const auto models = run_root() / "models";   // empty: nothing can be loaded, not even an embedding model
    stdfs::create_directories(models);
    std::vector<std::pair<std::string, std::string>> env{
        {"HOME", getenv_str("HOME").value_or("/tmp")}, {"PATH", "/usr/bin:/bin"},
        {"TMPDIR", getenv_str("TMPDIR").value_or("/tmp")}, {"LANG", "en_US.UTF-8"},
        {"ASTRALA_DATA", data.string()}, {"ASTRALA_MODELS", models.string()},
        {"ASTRALA_WORKSPACE", (run_root() / "workspace").string()},
        {"ASTRALA_ROOT", (res(app_path) / "app").string()}};
    for (auto& [k, v] : extra) env_set(env, k, v);
    return env;
}

// harness.Server, but started the way the menu bar app starts it: <app>/Contents/MacOS/astrala-server.
class BundleServer {
public:
    BundleServer(stdfs::path app_path, stdfs::path data, std::vector<std::string> args = {}, std::uint16_t port = 0,
                 std::vector<std::pair<std::string, std::string>> env = {})
        : app_(std::move(app_path)), data_(std::move(data)), args_(std::move(args)), port_(port ? port : free_port()),
          env_(std::move(env)) {}
    ~BundleServer() { stop(); }
    BundleServer& start(double wait = 60) {
        std::vector<std::string> cmd{server_exe(app_).string(), "--host", "127.0.0.1", "--no-load", "--port", std::to_string(port_)};
        cmd.insert(cmd.end(), args_.begin(), args_.end());
        std::vector<std::string> envs;
        for (const auto& [k, v] : clean_env(data_, app_, env_)) envs.push_back(k + "=" + v);
        std::vector<char*> argv, envp;
        for (auto& s : cmd) argv.push_back(s.data());
        argv.push_back(nullptr);
        for (auto& s : envs) envp.push_back(s.data());
        envp.push_back(nullptr);
        posix_spawn_file_actions_t fa;
        posix_spawn_file_actions_init(&fa);
        posix_spawn_file_actions_addopen(&fa, 1, log().c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
        posix_spawn_file_actions_adddup2(&fa, 1, 2);
        posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
#if ASTRALA_MACOS
        posix_spawn_file_actions_addchdir(&fa, "/");
#else
        posix_spawn_file_actions_addchdir_np(&fa, "/");
#endif
        posix_spawnattr_t at;
        posix_spawnattr_init(&at);
        posix_spawnattr_setflags(&at, POSIX_SPAWN_SETSID);
        const int rc = posix_spawn(&pid_, argv[0], &fa, &at, argv.data(), envp.data());
        posix_spawn_file_actions_destroy(&fa);
        posix_spawnattr_destroy(&at);
        if (rc != 0) throw std::runtime_error("cannot start " + cmd[0]);
        const double t0 = now_s();
        while (now_s() - t0 < wait) {
            int st = 0;
            if (waitpid(pid_, &st, WNOHANG) == pid_) {
                pid_ = -1;
                throw std::runtime_error("server exited:\n" + tail());
            }
            try {
                if (http_get(base() + "/healthz", {.timeout = 1}).status_code == 200) return *this;
            } catch (const std::exception&) {
            }
            sleep_s(0.2);
        }
        throw std::runtime_error("server did not start:\n" + tail());
    }
    void stop() {
        if (pid_ <= 0) return;
        ::kill(pid_, SIGTERM);
        const double t0 = now_s();
        int st = 0;
        while (now_s() - t0 < kStopWait) {
            if (waitpid(pid_, &st, WNOHANG) == pid_) {
                pid_ = -1;
                return;
            }
            sleep_s(0.1);
        }
        ::kill(-pid_, SIGKILL);
        ::kill(pid_, SIGKILL);
        (void)waitpid(pid_, &st, 0);
        pid_ = -1;
    }
    // True once the process has exited (reaps it).
    bool exited() {
        if (pid_ <= 0) return true;
        int st = 0;
        if (waitpid(pid_, &st, WNOHANG) == pid_) pid_ = -1;
        return pid_ <= 0;
    }
    [[nodiscard]] std::string base() const { return "http://127.0.0.1:" + std::to_string(port_); }
    [[nodiscard]] stdfs::path log() const { return data_ / "server.log"; }
    [[nodiscard]] int pid() const { return pid_; }
    [[nodiscard]] std::string tail() const {
        std::string t = path_exists(log()) ? read_file(log()) : "";
        return t.size() > 3000 ? t.substr(t.size() - 3000) : t;
    }

private:
    stdfs::path app_, data_;
    std::vector<std::string> args_;
    std::uint16_t port_;
    std::vector<std::pair<std::string, std::string>> env_;
    pid_t pid_ = -1;
};

struct S {
    Fakes fakes;
    std::unique_ptr<BundleServer> srv;
    std::unique_ptr<Client> c;
    stdfs::path app;
    ~S() {
        if (srv) srv->stop();
        fakes.shutdown();
    }
};

S& s_fixture() {
    const auto& a = app();
    return fixture<S>("S", [&a] {
        auto s = std::make_shared<S>();
        s->app = a;
        s->fakes = start_fakes();
        const auto data = make_data("protect-local", {.settings = obj({{"default_model", Json(FAKE)}, {"permission_mode", Json("ask")}}),
                                                      .providers = fake_provider_config(s->fakes.ports),
                                                      .lfm = false});
        s->srv = std::make_unique<BundleServer>(a, data);
        s->srv->start();
        s->c = std::make_unique<Client>(Http(s->srv->base(), {.timeout = 120}));
        return s;
    });
}

bool is_macho(const stdfs::path& p) {
    std::ifstream f(p, std::ios::binary);
    unsigned char m[4]{};
    f.read(reinterpret_cast<char*>(m), 4);
    const std::uint32_t v = std::uint32_t{m[0]} | (std::uint32_t{m[1]} << 8) | (std::uint32_t{m[2]} << 16) | (std::uint32_t{m[3]} << 24);
    return f && (v == 0xfeedfacf || v == 0xcffaedfe || v == 0xcafebabe || v == 0xbebafeca);
}

std::vector<stdfs::path> files_under(const stdfs::path& root) {
    std::vector<stdfs::path> out;
    std::error_code ec;
    for (auto it = stdfs::recursive_directory_iterator(root, ec); it != stdfs::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) break;
        out.push_back(it->path());
    }
    return out;
}

// ------------------------------------------------------------------ what is in the bundle

TEST(test_no_own_source_in_bundle) {
    const auto& a = app();
    const auto code = res(a) / "app";
    // C++: the server is one native program; no own source code (C++ or Python), bytecode or build tool is shipped.
    PY_ASSERT(is_macho(server_exe(a)));
    std::vector<std::string> left;
    for (const auto& p : files_under(code)) {
        const auto ext = p.extension().string();
        const auto name = p.filename().string();
        if (ext == ".cpp" || ext == ".hpp" || ext == ".mm" || ext == ".h" || ext == ".pyc" || name == "__pycache__" ||
            name == "CMakeLists.txt")
            left.push_back(p.string());
    }
    ASSERT_MSG(left.empty(), left.empty() ? std::string() : left[0]);
    PY_ASSERT(!path_exists(code / "tools" / "build_macapp.py") && !path_exists(code / "tools" / "protect_build.py"));
    PY_ASSERT(!path_exists(code / "server.py") && !path_exists(code / "astrala" / "server.py"));
}

TEST(test_docstrings_and_comments_are_not_in_the_binaries) {
    const auto& a = app();
    const auto code = res(a) / "app";
    // C++: a comment of the server's own source is not in the shipped binary.
    const std::string src = read_file(repo_root() / "cpp" / "src" / "server" / "main.cpp");
    std::smatch m;
    PY_ASSERT(std::regex_search(src, m, std::regex(R"(// ([A-Za-z][^\n]{20,60}))")));
    const std::string doc = m[1].str();
    const std::string blob = read_file(server_exe(a));
    ASSERT_MSG(!has(blob, doc), doc);
    // minified web UI: same files, no comments/indentation, same exports (checked by the build); vendor untouched
    for (const char* rel : {"static/js/core.js", "static/js/app.js", "static/css/tokens.css"}) {
        const std::string text = read_file(code / rel);
        ASSERT_MSG(std::ranges::count(text, '\n') < 20 && !has(text, "\n  "), rel);
    }
    std::vector<stdfs::path> vend;
    for (const auto& p : files_under(repo_root() / "static" / "vendor"))
        if (stdfs::is_regular_file(p)) vend.push_back(p);
    if (vend.size() > 20) vend.resize(20);
    for (const auto& p : vend)
        ASSERT_MSG(read_file(code / stdfs::relative(p, repo_root())) == read_file(p), p.string());
}

TEST(test_signature_still_verifies) {
    const auto& a = app();
    auto r = sh({"/usr/bin/codesign", "--verify", "--deep", "--strict", a.string()});
    ASSERT_MSG(r.returncode == 0, r.output);
}

// ------------------------------------------------------------------ the server from the bundle

const std::vector<std::pair<std::string, std::string>> FEATURE_ROUTES{
    {"actions", "/api/actions/audit"}, {"apicompat", "/ollama/api/version"}, {"appupdate", "/api/appupdate"}, {"appx", "/sw.js"},
    {"audiogen", "/api/audiogen/status"}, {"audioin", "/api/audioin/status"}, {"chatcore", "/api/chatlist"},
    {"chatx", "/api/prompts"}, {"codeenv", "/api/codeenv/recent"}, {"dataops", "/api/dataops/backups"},
    {"devtools", "/api/devtools/settings"}, {"engines", "/api/engines"}, {"imagegen", "/api/imagegen/status"},
    {"insights", "/api/insights/latency"}, {"lanserve", "/api/lanserve"}, {"mcpx", "/api/mcpx/state"},
    {"media", "/api/media/status"}, {"modelsx", "/api/modelsx/fit"}, {"rules", "/api/audit"}, {"runs", "/api/runs"},
    {"selftools", "/api/selftools/state"}, {"studiotest", "/api/studiotest/status"}, {"threed", "/api/threed/status"},
    {"videogen", "/api/videogen/status"}, {"workspace", "/api/workspace/status"},
    {"knowledgex", "/api/kbx/chatfile"}, {"flows", "/api/flows/no-such-agent"},
    // C++: the core packages are listed as features too (the Python app loaded them without listing them)
    {"agent", "/api/agents"}, {"apicompat_v1", "/api/apikeys"}, {"auth", "/api/me"}, {"authx", "/api/admin/security"},
    {"chats", "/api/chats"}, {"helpers", "/api/appupdate"}, {"knowledge", "/api/kb/no-such-kb"},
    {"license", "/api/license"}, {"localmodels", "/api/models"}, {"mcp", "/api/mcp"}, {"presets", "/api/presets"},
    {"providers", "/api/providers"}, {"publish", "/api/publish/no-such-agent"},
};
// The feature modules of the Python app (astrala/features/*.py): each must be loaded by the C++ server.
const std::vector<std::string> PY_FEATURES{
    "actions", "apicompat", "appupdate", "appx", "audiogen", "audioin", "chatcore", "chatx", "codeenv", "dataops",
    "devtools", "engines", "imagegen", "insights", "lanserve", "mcpx", "media", "modelsx", "rules", "runs",
    "selftools", "studiotest", "threed", "videogen", "workspace", "knowledgex", "flows"};

TEST(test_health_page_static_and_features) {
    auto& S = s_fixture();
    auto& c = *S.c;
    PY_ASSERT(c.get("/healthz") == J(R"({"ok": true})"));
    auto page = c.http().get("/");
    PY_ASSERT(page.status_code == 200 && has(page.text, "Astrala"));
    auto js = c.http().get("/static/js/core.js");
    PY_ASSERT(js.status_code == 200 && js.text == read_file(res(S.app) / "app" / "static" / "js" / "core.js"));
    PY_ASSERT(c.http().get("/static/brand/icon.svg").status_code == 200);
    const Json feats = key(c.get("/api/status"), "features");
    ASSERT_MSG(key(feats, "errors") == Json::object(), dumps(feats["errors"]));
    // C++: features are compiled into the server; every feature module of the Python app is loaded.
    std::set<std::string> loaded;
    for (const auto& f : key(feats, "loaded").items()) loaded.insert(f.str());
    for (const auto& name : PY_FEATURES) ASSERT_MSG(loaded.contains(name), name);
    const std::string log = read_file(S.srv->log());
    ASSERT_MSG(!has(log, "Traceback"), log.size() > 3000 ? log.substr(log.size() - 3000) : log);
}

TEST(test_chat_run_streams_to_the_end) {
    auto& c = *s_fixture().c;
    auto r = c.chat(user_msg("hello from the protected build"), obj({{"model", Json(FAKE)}}));
    std::string tail_events;
    for (std::size_t i = r.events.size() > 5 ? r.events.size() - 5 : 0; i < r.events.size(); ++i) tail_events += r.events[i].dump();
    std::string t = r.text;
    t.erase(std::remove_if(t.begin(), t.end(), [](unsigned char ch) { return std::isspace(ch); }), t.end());
    ASSERT_MSG(!t.empty(), tail_events);
    ASSERT_MSG(r.errors.empty(), r.errors.empty() ? std::string() : r.errors[0]);
    const Json last_type = last(r.events)["type"];
    bool any_done = false;
    for (const auto& e : r.events) any_done = any_done || e["type"] == Json("done");
    PY_ASSERT(last_type == Json("done") || last_type == Json("end") || last_type == Json("stats") || last_type == Json("finish") ||
              any_done);
    PY_ASSERT(c.get("/api/chatlist").truthy());
}

TEST(test_agent_knowledge_upload_and_search) {
    auto& c = *s_fixture().c;
    const Json a = c.post("/api/agents", J(R"({"name": "Protected", "instructions": "Be brief.",
                                              "knowledge": [{"name": "Docs", "retrieval": "bm25"}], "tools": []})"));
    const std::string kb = key(nth(key(a, "knowledge"), 0), "id").str();
    const std::string aid = key(a, "id").str();
    auto up = c.http().post("/api/kb/" + kb + "/upload",
                            {.content = "# Parking\n\nVisitors park behind the generator shed, next to the blue gate.\n",
                             .params = {{"agent_id", aid}, {"name", "parking.md"}}});
    ASSERT_MSG(up.status_code == 200, up.text);
    (void)c.post("/api/kb/" + kb + "/index", obj({{"agent_id", Json(aid)}}));
    Json info;
    (void)wait_for([&] {
        const Json i = c.get("/api/kb/" + kb);
        if (i["job"].truthy() && i["job"]["state"] != Json("running")) {
            info = i;
            return true;
        }
        return false;
    }, 120, 0.3);
    ASSERT_MSG(info.truthy() && info["job"]["state"] == Json("done"), dumps(info));
    Json q = c.post("/api/kb/" + kb + "/query", obj({{"agent_id", Json(aid)}, {"q", Json("where do visitors park")}, {"method", Json("bm25")}}));
    ASSERT_MSG(key(q, "results").truthy() && has(key(nth(q["results"], 0), "text").str(), "generator shed"), dumps(q));
    q = c.post("/api/kbx/" + kb + "/query", obj({{"agent_id", Json(aid)}, {"q", Json("blue gate")}}));
    ASSERT_MSG(key(q, "results").truthy(), dumps(q));
    PY_ASSERT(!c.get("/api/flows/" + aid).is_null());
    (void)c.del("/api/agents/" + aid);
}

TEST(test_one_route_per_feature_module_and_settings_data) {
    auto& S = s_fixture();
    auto& c = *S.c;
    const Json loaded = key(key(c.get("/api/status"), "features"), "loaded");
    Json bad = Json::object();
    for (const auto& n : loaded.items()) {
        const std::string name = n.str();
        auto it = std::ranges::find_if(FEATURE_ROUTES, [&](const auto& p) { return p.first == name; });
        if (it == FEATURE_ROUTES.end()) {
            bad.set(name, Json("no route listed in this test"));
            continue;
        }
        auto r = c.http().get(it->second);
        // 4xx for a missing parameter or object is fine: the route exists and its handler ran
        bool not_found = false;
        if (r.status_code == 404) {
            auto j = Json::parse(r.text);
            not_found = j && (*j)["detail"] == Json("Not Found") && name != "flows" && name != "knowledge" && name != "publish";
        }
        if (r.status_code >= 500 || not_found)
            bad.set(name, Json(std::format("{} -> {} {}", it->second, r.status_code, r.text.substr(0, 200))));
    }
    ASSERT_MSG(bad.size() == 0, dumps(bad));
    for (const char* path : {"/api/settings", "/api/export/sessions", "/api/export/metrics", "/api/dataops/backups", "/api/me"}) {
        auto r = c.http().get(path);
        ASSERT_MSG(r.status_code == 200, std::format("{} {} {}", path, r.status_code, r.text.substr(0, 200)));
    }
    PY_ASSERT(!has(read_file(S.srv->log()), "Traceback"));
}

TEST(test_in_place_restart_reexecs_the_launcher) {
    auto& S = s_fixture();
    auto& c = *S.c;
    const int pid = S.srv->pid();
    const Json boot = c.get("/api/engines/boot");
    auto r = c.http().post("/api/engines/restart");
    ASSERT_MSG(r.status_code == 200, r.text);
    auto back = [&]() -> bool {
        try {
            auto b = c.http().get("/api/engines/boot", {.timeout = 2});
            auto j = Json::parse(b.text);
            return j && *j != boot;
        } catch (const std::exception&) {
            return false;
        }
    };
    ASSERT_MSG(wait_for(back, 60, 0.3), "server did not come back with a new boot id");
    const auto cmd = sh({"/bin/ps", "-ww", "-o", "command=", "-p", std::to_string(pid)}).output;
    // same process, re-executed as the bundle's server program
    ASSERT_MSG(has(cmd, "Contents/MacOS/astrala-server") && has(cmd, "--host 127.0.0.1"), cmd);
    PY_ASSERT(c.get("/healthz") == J(R"({"ok": true})"));
}

// ------------------------------------------------------------------ the other programs in the bundle

TEST(test_launchers_run_native_programs) {
    const auto& a = app();
    const auto data = run_dir("protect-launcher") / "data";
    stdfs::create_directories(data);
    write_file(data / "config.json", R"({"llama_app_imported": true})");
    // the guardian: the server stops itself when the process named by ASTRALA_PARENT_PID is gone (the menu bar app
    // dying), as the Python guardian stopped its child when the parent died
    pid_t parent = -1;
    {
        char a0[] = "/bin/sleep", a1[] = "2";
        char* argv[] = {a0, a1, nullptr};
        PY_ASSERT(posix_spawn(&parent, "/bin/sleep", nullptr, nullptr, argv, environ) == 0);
    }
    BundleServer srv(a, data, {}, 0, {{"ASTRALA_PARENT_PID", std::to_string(parent)}});
    srv.start();
    int st = 0;
    (void)waitpid(parent, &st, 0);
    ASSERT_MSG(wait_for([&] { return srv.exited(); }, 30),
               "the server outlived its parent");
    PY_ASSERT(!has(read_file(srv.log()), "Error"));
    // every other native program in the bundle starts (no missing library, no crash on --help)
    for (const auto& p : files_under(a / "Contents" / "MacOS")) {
        if (!stdfs::is_regular_file(p) || p.filename() == "astrala-server" || p.filename() == "Astrala" || !is_macho(p)) continue;
        auto r = run_command({p.string(), "--help"}, clean_env(data, a), tmp_path(), {}, std::chrono::seconds(60));
        ASSERT_MSG(!has(r.output, "Library not loaded") && !has(r.output, "dyld"), p.string() + "\n" + r.output);
        ASSERT_MSG(r.returncode >= 0 && !r.timed_out, p.string() + "\n" + r.output);
    }
}

// ------------------------------------------------------------------ server mode

TEST(test_server_mode_login_and_roles) {
    const auto& a = app();
    auto fakes = start_fakes();
    const auto port = free_port();
    const auto data = make_data("protect-server", {.settings = obj({{"default_model", Json(FAKE)}}),
                                                   .providers = fake_provider_config(fakes.ports),
                                                   .lfm = false});
    const auto toml = data / "astrala.toml";
    write_file(toml, std::format("mode = \"server\"\n[server]\nhost = \"127.0.0.1\"\nport = {}\n[scheduler]\nrequests_per_minute = 0\n", port));
    auto r = run_command({server_exe(a).string(), "--config", toml.string(), "--create-admin", "admin@example.com"},
                         clean_env(data, a, {{"ASTRALA_ADMIN_PASSWORD", std::string(ADMIN_PW)}}), "/", {}, std::chrono::seconds(120));
    ASSERT_MSG(r.returncode == 0, r.output);
    BundleServer srv(a, data, {"--config", toml.string()}, port);
    try {
        srv.start();
        auto login = [&](std::string_view email, std::string_view pw) {
            Http h(srv.base(), {.timeout = 60});
            auto resp = h.post("/auth/login", {.json = obj({{"email", Json(email)}, {"password", Json(pw)}})});
            ASSERT_MSG(resp.status_code == 200, resp.text);
            h.headers().set("X-CSRF-Token", h.get("/api/me").json()["csrf"].str());
            return std::make_unique<Api>(std::move(h));
        };
        PY_ASSERT(status_in(http_get(srv.base() + "/api/agents").status_code, {401, 403}));
        auto admin = login("admin@example.com", ADMIN_PW);
        PY_ASSERT(status_in(admin->r("POST", "/api/admin/users",
                                     obj({{"email", Json("u@example.com")}, {"password", Json(USER_PW)}, {"role", Json("user")}}))
                                .status_code,
                            {200, 201}));
        auto user = login("u@example.com", USER_PW);
        PY_ASSERT(user->r("GET", "/api/admin/users").status_code == 403);
        PY_ASSERT(user->r("GET", "/api/chatlist").status_code == 200);
        auto bad = http_post(srv.base() + "/auth/login", {.json = J(R"({"email": "u@example.com", "password": "wrong-password-1"})")});
        PY_ASSERT(status_in(bad.status_code, {400, 401, 403}));
    } catch (...) {
        srv.stop();
        fakes.shutdown();
        throw;
    }
    srv.stop();
    fakes.shutdown();
}

// ------------------------------------------------------------------ browser (@pytest.mark.ui)

TEST(test_browser_pages_without_console_errors) {
    (void)s_fixture();
    skip("waits for the kit's browser driver (NP-08 UI driver not published yet)");
}

}   // namespace

KIT_MAIN
#endif   // !ASTRALA_WINDOWS
