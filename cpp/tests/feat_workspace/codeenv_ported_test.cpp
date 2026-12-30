// Port of tests/unit/test_codeenv.py (astrala/features/codeenv.py -> feat_workspace codeenv + routes_codeenv.cpp),
// builder port-u3, see cpp/tests/PORTED_UNIT_UI.md (ledger of port-u3). The Python test runs local mode with the owner as admin; so does
// this one (World(false)), over the real routes. MAX_ENTRIES cannot be monkeypatched: kMaxEntries + 2 folders are made.
#include <unistd.h>

#include <ctime>
#include <format>
#include <fstream>
#include <map>
#include <set>

#include "astrala/db/database.hpp"
#include "astrala/db/json.hpp"
#include "astrala/feat_workspace/codeenv.hpp"
#include "astrala/proc/process.hpp"
#include "ws_support.hpp"

astrala::app::FeatureSet astrala_features_chats();

using namespace astrala;
using wstest::World;
namespace fs = std::filesystem;
namespace ce = astrala::feat_workspace::codeenv;

namespace {

Json body_of(const astrala::testing::HttpReply& r) { return Json::parse(r.body).value_or(Json()); }

std::string enc(std::string_view s) {
    std::string out;
    for (const char ch : s) {
        const auto c = static_cast<unsigned char>(ch);
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '/' || c == '-' || c == '_' || c == '.')
            out += static_cast<char>(c);
        else out += std::format("%{:02X}", c);
    }
    return out;
}

void git(const fs::path& repo, std::vector<std::string> args) {
    proc::SpawnOptions o;
    o.argv = {astrala::testing::git_program(), "-c", "core.hooksPath=/dev/null", "-C", repo.string()};
    for (auto& a : args) o.argv.push_back(std::move(a));
    o.env = proc::Environment::scrubbed_parent();
    auto g = proc::Process::spawn(o);
    if (g) (void)g->wait();
}

// The fixture of test_codeenv.py: proj/{src,notes.txt,.hidden,linked-repo -> repo}, plain/, repo/ (git, branch trunk,
// pyproject.toml and a.txt untracked).
struct Env {
    World w{false, false, "codeenv-ported"};
    fs::path tmp, repo;
    Env() {
        tmp = w.scratch() / "codeenv";
        std::error_code ec;
        fs::remove_all(tmp, ec);
        fs::create_directories(tmp / "proj" / "src");
        std::ofstream(tmp / "proj" / "notes.txt") << "secret contents";
        fs::create_directories(tmp / "proj" / ".hidden");
        fs::create_directories(tmp / "plain");
        repo = tmp / "repo";
        fs::create_directories(repo);
        git(repo, {"init", "-q", "-b", "trunk"});
        std::ofstream(repo / "pyproject.toml") << "[project]\nname='x'\n";
        std::ofstream(repo / "a.txt") << "a";
        fs::create_directory_symlink(repo, tmp / "proj" / "linked-repo");
        tmp = fs::canonical(tmp);
        repo = fs::canonical(repo);
        std::ofstream(tmp / "t.db") << "x";
    }
    astrala::testing::HttpReply get(std::string_view path, std::string_view query = {}) {
        return w.req("GET", "", std::string(path) + (query.empty() ? "" : "?" + std::string(query)));
    }
    astrala::testing::HttpReply post(std::string_view path, const Json& body) { return w.req("POST", "", path, body.dump()); }
};

std::map<std::string, Json> by_name(const Json& d) {
    std::map<std::string, Json> out;
    for (const auto& e : d["entries"].items()) out[e["name"].str()] = e;
    return out;
}

}   // namespace

TEST(codeenv_ported_browse_lists_directories_only_with_git_probe) {
    Env e;
    REQUIRE(e.w.app->ok());
    auto r = e.get("/api/codeenv/browse", "path=" + enc(e.tmp.string()));
    REQUIRE(r.status == 200);
    const Json d = body_of(r);
    auto names = by_name(d);
    CHECK((std::set<std::string>{"proj", "plain", "repo"} == [&] {
        std::set<std::string> s;
        for (const auto& [k, v] : names) s.insert(k);
        return s;
    }()));
    CHECK(names["repo"]["git"] == Json(true));
    CHECK(names["plain"]["git"] == Json(false));
    CHECK_EQ(d["crumbs"][d["crumbs"].size() - 1]["path"].str(), e.tmp.string());
    CHECK(d["usable"] == Json(true));
    const Json inner = body_of(e.get("/api/codeenv/browse", "path=" + enc((e.tmp / "proj").string())));
    names = by_name(inner);
    CHECK(!names.contains("notes.txt"));
    CHECK(!names.contains(".hidden"));
    CHECK(names["linked-repo"]["link"] == Json(true));
    CHECK(names["linked-repo"]["git"] == Json(false));   // no probe through a symlink
    CHECK(inner.dump().find("secret contents") == std::string::npos);
    const Json shown = body_of(e.get("/api/codeenv/browse", "path=" + enc((e.tmp / "proj").string()) + "&hidden=1"));
    CHECK(by_name(shown).contains(".hidden"));
}

TEST(codeenv_ported_browse_refuses_bad_and_protected_paths) {
    Env e;
    REQUIRE(e.w.app->ok());
    CHECK_EQ(e.get("/api/codeenv/browse", "path=relative/path").status, 400);
    CHECK_EQ(e.get("/api/codeenv/browse", "path=" + enc((e.tmp / "nope").string())).status, 404);
    CHECK_EQ(e.get("/api/codeenv/browse", "path=" + enc((e.tmp / "proj" / "notes.txt").string())).status, 400);
    CHECK_EQ(e.get("/api/codeenv/browse", std::string("path=") + astrala::testing::kSystemFolder).status, 403);
    const int data = e.get("/api/codeenv/browse", "path=" + enc(e.w.data().string())).status;
    CHECK(data == 403 || data == 404);
    CHECK_EQ(e.get("/api/codeenv/browse", "path=" + enc((e.tmp / "proj" / ".." / ".." / "..").string())).status, 200);
    const char* home = std::getenv("HOME");
    REQUIRE(home != nullptr);
    CHECK(!ce::resolve_dir(Json((fs::weakly_canonical(home) / ".ssh").string()), false, e.w.data()).has_value());
    CHECK(body_of(e.get("/api/codeenv/browse", std::string("path=") + astrala::testing::kRootFolder))["usable"] == Json(false));   // browsable, not choosable
    CHECK_EQ(e.post("/api/codeenv/recent", Json::object({{"path", astrala::testing::kRootFolder}})).status, 400);
    CHECK_EQ(e.post("/api/codeenv/recent", Json::object({{"path", astrala::testing::kSystemFolder}})).status, 403);
}

TEST(codeenv_ported_browse_caps_entries) {
    Env e;
    REQUIRE(e.w.app->ok());
    const fs::path many = e.tmp / "many";
    for (std::size_t i = 0; i < ce::kMaxEntries + 2; ++i) fs::create_directories(many / std::format("d{:04}", i));
    const Json d = body_of(e.get("/api/codeenv/browse", "path=" + enc(many.string())));
    CHECK_EQ(d["entries"].size(), ce::kMaxEntries);
    CHECK(d["truncated"] == Json(true));
}

TEST(codeenv_ported_recent_favourites_and_last) {
    Env e;
    REQUIRE(e.w.app->ok());
    CHECK_EQ(body_of(e.get("/api/codeenv/recent")).dump(), Json::object({{"recent", Json::array()}, {"favourites", Json::array()}, {"last", ""}}).dump());
    (void)e.post("/api/codeenv/recent", Json::object({{"path", (e.tmp / "plain").string()}}));
    Json r = body_of(e.post("/api/codeenv/recent", Json::object({{"path", e.repo.string() + "/./"}})));
    REQUIRE(r["recent"].size() == 2u);
    CHECK_EQ(r["recent"][0]["path"].str(), e.repo.string());
    CHECK_EQ(r["recent"][1]["path"].str(), (e.tmp / "plain").string());
    CHECK_EQ(r["last"].str(), e.repo.string());
    CHECK(r["recent"][0]["git"] == Json(true));
    r = body_of(e.post("/api/codeenv/recent", Json::object({{"path", (e.tmp / "plain").string()}, {"action", "favourite"}})));
    REQUIRE(r["favourites"].size() == 1u);
    CHECK_EQ(r["favourites"][0]["name"].str(), std::string("plain"));
    r = body_of(e.post("/api/codeenv/recent", Json::object({{"path", (e.tmp / "plain").string()}, {"action", "unfavourite"}})));
    CHECK_EQ(r["favourites"].size(), 0u);
    r = body_of(e.post("/api/codeenv/recent", Json::object({{"path", e.repo.string()}, {"action", "forget"}})));
    CHECK_EQ(r["last"].str(), std::string());
    REQUIRE(r["recent"].size() == 1u);
    CHECK_EQ(r["recent"][0]["name"].str(), std::string("plain"));
    CHECK_EQ(ce::view(e.w.svc().db(), "other", e.w.data())["recent"].size(), 0u);   // another account sees nothing
}

TEST(codeenv_ported_mkdir) {
    Env e;
    REQUIRE(e.w.app->ok());
    auto r = e.post("/api/codeenv/mkdir", Json::object({{"parent", e.tmp.string()}, {"name", "fresh"}}));
    CHECK_EQ(r.status, 200);
    CHECK(fs::is_directory(e.tmp / "fresh"));
    CHECK_EQ(e.post("/api/codeenv/mkdir", Json::object({{"parent", e.tmp.string()}, {"name", "fresh"}})).status, 409);
    for (auto bad : {"../escape", "a/b", "..", ""}) {
        const int st = e.post("/api/codeenv/mkdir", Json::object({{"parent", e.tmp.string()}, {"name", bad}})).status;
        CHECK_EQ(st, 400);
    }
    CHECK(!fs::exists(e.tmp.parent_path() / "escape"));
    CHECK_EQ(e.post("/api/codeenv/mkdir", Json::object({{"parent", astrala::testing::kSystemFolder}, {"name", "x"}})).status, 403);
}

TEST(codeenv_ported_info_git_and_project) {
    Env e;
    REQUIRE(e.w.app->ok());
    Json d = body_of(e.get("/api/codeenv/info", "path=" + enc(e.repo.string())));
    CHECK_EQ(d["git"]["branch"].str(), std::string("trunk"));
    CHECK_EQ(d["git"]["dirty"].int_or(-1), std::int64_t{2});
    CHECK(d["project"].dump().find("Python") != std::string::npos);
    d = body_of(e.get("/api/codeenv/info", "path=" + enc((e.tmp / "plain").string())));
    CHECK(d["git"].is_null() || d["git"]["root"].str() != (e.tmp / "plain").string());
    CHECK_EQ(d["project"].dump(), std::string("[]"));
}

TEST(codeenv_ported_tasks_list_only_default_agent_with_cwd) {
    astrala::testing::TestAppOptions o;
    for (const auto* f : astrala_features_chats()) o.features.push_back(f);
    for (const auto* f : astrala_features_workspace()) o.features.push_back(f);
    o.mode = "local";
    o.name = "codeenv-ported-tasks";
    astrala::testing::TestApp app(std::move(o));
    REQUIRE(app.ok());
    // Current times: the startup retention pass (28 days) runs in the background and would purge 1970 rows.
    const double now = static_cast<double>(std::time(nullptr));
    auto& db = app.services().db();
    auto put = [&](std::string_view sid, std::string_view agent, std::string_view cwd) {
        const std::string tr = cwd.empty() ? "{}" : Json::object({{"cwd", std::string(cwd)}}).dump();
        auto st = db.execute("INSERT INTO sessions(id, title, agent_id, created, updated, transcript) VALUES (?,?,?,?,?,?)",
                             {db::Value(std::string(sid)), db::Value(std::string(sid)), db::Value(std::string(agent)), db::Value(now),
                              db::Value(now), db::Value(tr)});
        CHECK(st.has_value());
    };
    put("t1", "default", "/work/a");
    put("t2", "default", "");
    put("t3", "custom-agent", "/work/b");
    auto r = astrala::testing::http_request(app.port(), "GET", "/api/codeenv/tasks", {}, {});
    REQUIRE(r.status == 200);
    const Json d = body_of(r);
    if (d["total"].int_or(-1) != 2) std::fprintf(stderr, "  tasks: %s\n  rows: %s\n", r.body.c_str(), db::to_json(*db.query("SELECT id, agent_id, user_id, channel, archived FROM sessions"), db::BlobPolicy::null)->dump().c_str());
    std::map<std::string, std::string> got;
    for (const auto& c : d["chats"].items()) got[c["id"].str()] = c["cwd"].str();
    CHECK((got == std::map<std::string, std::string>{{"t1", "/work/a"}, {"t2", ""}}));
    CHECK_EQ(d["total"].int_or(-1), std::int64_t{2});
}

TEST(codeenv_ported_non_admin_refused_everywhere) {
    World w(true, false, "codeenv-ported-user");
    REQUIRE(w.app->ok());
    const fs::path tmp = w.scratch() / "codeenv-user";
    fs::create_directories(tmp);
    const std::string who = "u,user";
    const std::string t = tmp.string();
    CHECK_EQ(w.req("GET", who, "/api/codeenv/browse").status, 403);
    CHECK_EQ(w.req("GET", who, "/api/codeenv/recent").status, 403);
    CHECK_EQ(w.req("GET", who, "/api/codeenv/tasks").status, 403);
    CHECK_EQ(w.req("GET", who, "/api/codeenv/info?path=" + enc(t)).status, 403);
    CHECK_EQ(w.req("POST", who, "/api/codeenv/recent", Json::object({{"path", t}}).dump()).status, 403);
    CHECK_EQ(w.req("POST", who, "/api/codeenv/mkdir", Json::object({{"parent", t}, {"name", "x"}}).dump()).status, 403);
    CHECK(!fs::exists(tmp / "x"));
}

TEST(codeenv_ported_policy_is_admin) {
    const app::Feature* codeenv = nullptr;
    for (const auto* f : astrala_features_workspace())
        if (f->name == "codeenv") codeenv = f;
    REQUIRE(codeenv != nullptr);
    REQUIRE(codeenv->policy.size() == 1u);
    CHECK(codeenv->policy[0].methods == app::kAnyMethod);
    CHECK_EQ(codeenv->policy[0].pattern, std::string_view(R"(^/api/codeenv(/|$))"));
    CHECK(codeenv->policy[0].role == app::Role::admin);
}
