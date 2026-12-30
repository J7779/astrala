// Port of tests/integration/test_codeenv_server.py: Code page environment on a real server-mode Astrala: every
// /api/codeenv route refuses users, builders and anonymous callers; admins browse folders (directories only),
// remember recent folders per account, create folders, read git info; protected paths (system folders, Astrala's
// data folder) are refused; POSTs need the CSRF token; a task run with a chosen folder is listed under that folder.
#include "i2_common.hpp"
#include "programs.hpp"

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
const std::vector<Route> ROUTES{
    {"GET", "/api/codeenv/browse", std::nullopt}, {"GET", "/api/codeenv/info?path=/tmp", std::nullopt},
    {"GET", "/api/codeenv/recent", std::nullopt}, {"POST", "/api/codeenv/recent", J(R"({"path": "/tmp"})")},
    {"POST", "/api/codeenv/mkdir", J(R"({"parent": "/tmp", "name": "x"})")}, {"GET", "/api/codeenv/tasks", std::nullopt},
};

struct World {
    Fakes fakes;
    std::unique_ptr<ServerMode> sm;
    stdfs::path work;
    ~World() {
        if (sm) sm->stop();
        fakes.shutdown();
        std::error_code ec;
        stdfs::remove_all(work, ec);
    }
};

World& W() {
    return fixture<World>("W", [] {
        auto w = std::make_shared<World>();
        w->fakes = start_fakes();
        w->sm = std::make_unique<ServerMode>("codetab-codeenv", w->fakes.ports,
                                             J(R"({"permission_mode": "ask", "tools_enabled": false})"));
        w->sm->start();
        w->work = stdfs::canonical(run_dir("codetab-int-" + random_hex(4)));
        stdfs::create_directories(w->work / "repo");
        stdfs::create_directories(w->work / "other");
        write_file(w->work / "repo" / "README.md", "hello");
        const std::vector<std::pair<std::string, std::string>> env{
            {"PATH", kGitPath}, {"HOME", w->work.string()}, {"GIT_CONFIG_NOSYSTEM", "1"}};
        auto r = run_command({"git", "init", "-q", "-b", "dev"}, env, w->work / "repo");
        if (r.returncode != 0) throw std::runtime_error("git init failed: " + r.output);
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
    REQUIRE(!path_exists(repo_root() / "x"));
}

TEST(test_admin_browse_recent_mkdir_info) {
    auto& w = W();
    auto& a = *w.sm->admin;
    auto r = a.r("GET", "/api/codeenv/browse", std::nullopt, {.params = {{"path", w.work.string()}}});
    ASSERT_MSG(r.status_code == 200, r.text);
    std::map<std::string, Json> entries;
    const Json rj = r.json();
    for (const auto& e : rj["entries"].items()) entries[e["name"].str()] = e;
    REQUIRE(entries.size() == 2 && entries.contains("repo") && entries.contains("other") && entries["repo"]["git"] == Json(true));
    REQUIRE(r.text.find("hello") == std::string::npos);
    REQUIRE(a.r("POST", "/api/codeenv/mkdir", obj({{"parent", w.work.string()}, {"name", "made"}})).status_code == 200);
    REQUIRE(stdfs::is_directory(w.work / "made"));
    REQUIRE(a.r("POST", "/api/codeenv/mkdir", obj({{"parent", w.work.string()}, {"name", "../escape"}})).status_code == 400);
    const Json info = a.r("GET", "/api/codeenv/info", std::nullopt, {.params = {{"path", (w.work / "repo").string()}}}).json();
    REQUIRE(info["git"]["branch"] == Json("dev") && info["git"]["dirty"] == Json(1));
    r = a.r("POST", "/api/codeenv/recent", obj({{"path", (w.work / "repo").string()}}));
    REQUIRE(r.status_code == 200 && r.json()["last"].str() == (w.work / "repo").string());
    // recent folders are per account: a second administrator starts empty
    const int st = a.r("POST", "/api/admin/users", obj({{"email", "admin2@example.com"}, {"password", USER_PW}, {"role", "admin"}})).status_code;
    REQUIRE(st == 200 || st == 201);
    auto a2 = w.sm->login("admin2@example.com", USER_PW);
    REQUIRE(a2->r("GET", "/api/codeenv/recent").json() == J(R"({"recent": [], "favourites": [], "last": ""})"));
}

TEST(test_protected_and_bad_paths_refused) {
    auto& w = W();
    auto& a = *w.sm->admin;
    REQUIRE(a.r("GET", "/api/codeenv/browse", std::nullopt, {.params = {{"path", astrala::testing::kSystemFolder}}}).status_code == 403);
    REQUIRE(a.r("POST", "/api/codeenv/recent", obj({{"path", astrala::testing::kSystemFolder}})).status_code == 403);
    REQUIRE(a.r("POST", "/api/codeenv/recent", obj({{"path", w.sm->data.string()}})).status_code == 403);   // Astrala's own data folder
    REQUIRE(a.r("POST", "/api/codeenv/recent", obj({{"path", (w.sm->data / "..").string()}})).status_code == 200);   // its parent is a normal folder
    REQUIRE(a.r("POST", "/api/codeenv/recent", obj({{"path", std::string(astrala::testing::kRootFolder)}})).status_code == 400);
    REQUIRE(a.r("POST", "/api/codeenv/recent", J(R"({"path": "relative"})")).status_code == 400);
    REQUIRE(a.r("GET", "/api/codeenv/info", std::nullopt, {.params = {{"path", (w.work / "missing").string()}}}).status_code == 404);
    REQUIRE(a.r("POST", "/api/codeenv/mkdir", obj({{"parent", astrala::testing::kSystemFolder}, {"name", "nope"}})).status_code == 403);
}

TEST(test_post_needs_csrf) {
    auto& w = W();
    auto bare = w.sm->without_csrf(*w.sm->admin);
    REQUIRE(bare->r("POST", "/api/codeenv/recent", obj({{"path", w.work.string()}})).status_code == 403);
    REQUIRE(bare->r("POST", "/api/codeenv/mkdir", obj({{"parent", w.work.string()}, {"name", "csrf"}})).status_code == 403);
    REQUIRE(!path_exists(w.work / "csrf"));
}

TEST(test_task_with_folder_is_listed_under_it) {
    auto& w = W();
    auto& a = *w.sm->admin;
    const std::string folder = (w.work / "repo").string();
    const std::string sid = "codetab-" + random_hex(4);
    auto out = a.chat(J(R"([{"role": "user", "content": "hi"}])"),
                      obj({{"model", FAKE}, {"session_id", sid}, {"cwd", folder},
                           {"chat", obj({{"title", "Task in repo"}, {"cwd", folder}})}}));
    ASSERT_MSG(!out.text.empty() && out.errors.empty(), join(out.errors));
    const Json tasks = a.r("GET", "/api/codeenv/tasks").json()["chats"];
    std::vector<Json> mine;
    for (const auto& t : tasks.items())
        if (t["id"].str() == sid) mine.push_back(t);
    ASSERT_MSG(!mine.empty() && mine[0]["cwd"].str() == folder, tasks.dump());
    // an ordinary user's chats are never part of an admin's task list, and the user cannot read the list at all
    REQUIRE(w.sm->user_a->r("GET", "/api/codeenv/tasks").status_code == 403);
}

KIT_MAIN
