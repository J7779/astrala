// Port of tests/integration/test_devtools_server.py: coding workbench on a real server-mode Astrala: every
// /api/devtools route refuses users and builders (403) and anonymous callers, admins own their working directories
// (another admin gets 404 for them), the git panel and command runner work end to end, review is limited to the
// caller's own conversations, and "write the commit message for me" streams from the (fake) model.
#include "i2_common.hpp"

using namespace i2;

namespace {
#if ASTRALA_WINDOWS
const std::string kGitPath = getenv_str("PATH").value_or("");
#else
const std::string kGitPath = "/usr/bin:/bin:/usr/local/bin:/opt/homebrew/bin";
#endif

struct Route {
    std::string method, path;
    std::optional<Json> body;
};
const std::optional<Json> NONE = std::nullopt;
const std::vector<Route> ROUTES{
    {"GET", "/api/devtools/settings", NONE}, {"PUT", "/api/devtools/settings", Json::object()}, {"GET", "/api/devtools/roots", NONE},
    {"POST", "/api/devtools/roots", J(R"({"path": "/tmp"})")}, {"DELETE", "/api/devtools/roots/1", NONE},
    {"GET", "/api/devtools/tree?root=1", NONE}, {"GET", "/api/devtools/file?root=1&path=a", NONE},
    {"GET", "/api/devtools/search?root=1&q=x", NONE}, {"GET", "/api/devtools/outline?root=1&path=a", NONE},
    {"GET", "/api/devtools/git/status?root=1", NONE}, {"GET", "/api/devtools/git/diff?root=1", NONE},
    {"POST", "/api/devtools/git/hunk", J(R"({"root": 1})")}, {"POST", "/api/devtools/git/file", J(R"({"root": 1})")},
    {"POST", "/api/devtools/git/commit", J(R"({"root": 1})")}, {"GET", "/api/devtools/git/branches?root=1", NONE},
    {"POST", "/api/devtools/git/branch", J(R"({"root": 1})")}, {"GET", "/api/devtools/git/log?root=1", NONE},
    {"GET", "/api/devtools/git/show?root=1&rev=abcd", NONE}, {"GET", "/api/devtools/git/stash?root=1", NONE},
    {"POST", "/api/devtools/git/stash", J(R"({"root": 1})")}, {"GET", "/api/devtools/review/sessions", NONE},
    {"GET", "/api/devtools/review?session=x", NONE}, {"POST", "/api/devtools/review", J(R"({"session": "x"})")},
    {"POST", "/api/devtools/ask", J(R"({"kind": "explain", "diff": "x"})")}, {"POST", "/api/devtools/term", J(R"({"root": 1})")},
    {"GET", "/api/devtools/term", NONE}, {"GET", "/api/devtools/term/abc", NONE}, {"POST", "/api/devtools/term/abc/stop", NONE},
    {"GET", "/api/devtools/project?root=1", NONE}, {"GET", "/api/devtools/todos?root=1", NONE},
    {"POST", "/api/devtools/project/run", J(R"({"root": 1})")},
};

struct World {
    Fakes fakes;
    std::unique_ptr<ServerMode> sm;
    stdfs::path repo;
    Json rid;
    ~World() {
        if (sm) sm->stop();
        fakes.shutdown();
        std::error_code ec;
        stdfs::remove_all(repo, ec);
    }
};

World& W() {
    return fixture<World>("W", [] {
        auto w = std::make_shared<World>();
        w->fakes = start_fakes();
        w->sm = std::make_unique<ServerMode>("devtools-server", w->fakes.ports, J(R"({"permission_mode": "ask"})"));
        w->sm->start();
        const auto repo = run_dir("devtools-int-" + random_hex(4));
        const std::vector<std::pair<std::string, std::string>> env{
            {"PATH", kGitPath}, {"HOME", repo.string()}, {"GIT_CONFIG_NOSYSTEM", "1"}};
        auto g = [&](std::vector<std::string> args) {
            std::vector<std::string> argv{"git", "-c", "core.hooksPath=/dev/null"};
            argv.insert(argv.end(), args.begin(), args.end());
            auto r = run_command(argv, env, repo);
            if (r.returncode != 0) throw std::runtime_error("git failed: " + r.output);
        };
        g({"init", "-q", "-b", "main"});
        g({"config", "user.name", "T"});
        g({"config", "user.email", "t@example.com"});
        std::string src;
        for (int i = 0; i < 30; ++i) src += std::format("v{} = {}\n", i, i);
        write_file(repo / "app.py", src);
        g({"add", "-A"});
        g({"commit", "-q", "-m", "init"});
        w->repo = stdfs::canonical(repo);
        return w;
    });
}

}   // namespace

TEST(test_non_admins_get_403_everywhere) {
    auto& w = W();
    for (auto* who : {w.sm->user_a.get(), w.sm->builder.get()})
        for (const auto& rt : ROUTES) {
            auto r = who->r(rt.method, rt.path, rt.body);
            ASSERT_MSG(r.status_code == 403, std::format("{} {} {} {}", rt.method, rt.path, r.status_code, r.text));
        }
    for (const auto& rt : ROUTES) {
        const int st = w.sm->anon->r(rt.method, rt.path, rt.body).status_code;
        ASSERT_MSG(st == 401 || st == 403, rt.method + " " + rt.path);
    }
}

TEST(test_admin_flow_and_root_ownership) {
    auto& w = W();
    auto& a = *w.sm->admin;
    auto r = a.r("POST", "/api/devtools/roots", obj({{"path", w.repo.string()}}));
    ASSERT_MSG(r.status_code == 200, r.text);
    const Json rid = r.json()["id"];
    w.rid = rid;
    const std::string rs = to_text(rid);
    REQUIRE(a.r("GET", "/api/devtools/tree", std::nullopt, {.params = {{"root", rs}}}).json()["entries"][0]["name"] == Json("app.py"));
    // a second administrator cannot use the first one's working directory id
    const int st = a.r("POST", "/api/admin/users", obj({{"email", "admin2@example.com"}, {"password", USER_PW}, {"role", "admin"}})).status_code;
    REQUIRE(st == 200 || st == 201);
    auto a2 = w.sm->login("admin2@example.com", USER_PW);
    const std::vector<Route> foreign{{"GET", "/api/devtools/tree?root=" + rs, NONE},
                                     {"GET", "/api/devtools/git/status?root=" + rs, NONE},
                                     {"POST", "/api/devtools/term", obj({{"root", rid}, {"command", "echo hi"}, {"confirmed", true}})},
                                     {"DELETE", "/api/devtools/roots/" + rs, NONE}};
    for (const auto& rt : foreign) ASSERT_MSG(a2->r(rt.method, rt.path, rt.body).status_code == 404, rt.method + " " + rt.path);
    // git: edit, see a diff, stage a hunk, commit
    std::string src;
    for (int i = 0; i < 30; ++i) src += std::format("v{} = {}\n", i, i * (i == 2 ? 3 : 1));
    write_file(w.repo / "app.py", src);
    const Json d = a.r("GET", "/api/devtools/git/diff", std::nullopt, {.params = {{"root", rs}}}).json()["files"][0];
    REQUIRE(a.r("POST", "/api/devtools/git/hunk",
                obj({{"root", rid}, {"path", "app.py"}, {"hunk", 0}, {"action", "stage"}, {"hash", d["hash"]}})).status_code == 200);
    REQUIRE(a.r("GET", "/api/devtools/git/status", std::nullopt, {.params = {{"root", rs}}}).json()["files"][0]["staged"].truthy());
    // write the commit message: streams text from the fake model
    auto resp = a.http().post("/api/devtools/ask", {.json = obj({{"kind", "commit"}, {"root", rid}, {"model", FAKE}})});
    REQUIRE(resp.status_code == 200);
    const auto evs = sse_events(resp.text);
    bool text = false;
    for (const auto& e : evs) text = text || e["type"].str() == "text";
    ASSERT_MSG(text && !evs.empty() && evs.back()["type"] == Json("done"), dump_events(evs));
    REQUIRE(a.r("POST", "/api/devtools/git/commit", obj({{"root", rid}, {"message", "triple v2"}})).status_code == 200);
    // terminal: Ask mode needs a confirmation, then runs; the audit log has it
    REQUIRE(a.r("POST", "/api/devtools/term", obj({{"root", rid}, {"command", "echo hello"}})).json()["needs_confirm"].truthy());
    const Json j = a.r("POST", "/api/devtools/term", obj({{"root", rid}, {"command", "echo hello"}, {"confirmed", true}})).json()["job"];
    const std::string js = to_text(j);
    Json v;
    for (int i = 0; i < 100; ++i) {
        v = a.r("GET", "/api/devtools/term/" + js).json();
        if (v["done"].truthy()) break;
        sleep_s(0.05);
    }
    std::string out = v["out"].str();
    while (!out.empty() && std::isspace(static_cast<unsigned char>(out.back()))) out.pop_back();
    while (!out.empty() && std::isspace(static_cast<unsigned char>(out.front()))) out.erase(0, 1);
    REQUIRE(out == "hello");
    REQUIRE(a2->r("GET", "/api/devtools/term/" + js).status_code == 404);
    const Json rows = a.r("GET", "/api/audit", std::nullopt, {.params = {{"tool", "devtools.terminal"}}}).json()["rows"];
    REQUIRE(rows.size() > 0 && rows[0]["ok"] == Json(1));
    REQUIRE(a.r("GET", "/api/devtools/review", std::nullopt, {.params = {{"session", "not-mine-or-anyones"}}}).status_code == 404);
    r = a.r("POST", "/api/devtools/roots", obj({{"path", w.sm->data.string()}}));
    REQUIRE(r.status_code == 400 && r.text.find("data folder") != std::string::npos);
}

KIT_MAIN
