// HTTP tests of /api/workspace and /api/codeenv over a real server: ownership with two accounts over every route
// (table-driven), admin-only hooks and working directories, Python texts and status codes, the skill import limits.
#include <chrono>
#include <format>
#include <thread>

#include "astrala/db/database.hpp"
#include "astrala/proc/process.hpp"
#include "astrala/feat_workspace/terminal.hpp"
#include "astrala/feat_workspace/workspace.hpp"
#include "ws_support.hpp"

using namespace astrala;
using wstest::World;
namespace fs = std::filesystem;

namespace {
Json body_of(const astrala::testing::HttpReply& r) { return Json::parse(r.body).value_or(Json()); }
const char* A = "alice,user";
const char* B = "bob,user";
const char* ADMIN = "root,admin";
}   // namespace

TEST(ws_routes_two_accounts_every_route) {
    World w;
    // Alice's things.
    auto p = body_of(w.req("POST", A, "/api/workspace/projects", R"({"name":"Alice project","instructions":"be brief"})"));
    const std::string pid = p["id"].str();
    REQUIRE(!pid.empty());
    auto m = body_of(w.req("POST", A, "/api/workspace/memory", std::format(R"({{"text":"alice fact","project_id":"{}"}})", pid)));
    const auto mid = m["id"].int_or(0);
    REQUIRE(mid > 0);
    auto s = body_of(w.req("POST", A, "/api/workspace/skills", R"({"name":"alice-skill","description":"d","body":"b"})"));
    const std::string sid = s["id"].str();
    REQUIRE(!sid.empty());
    auto c = body_of(w.req("POST", A, "/api/workspace/commands", R"({"name":"alicecmd","body":"do $ARGUMENTS"})"));
    const std::string cid = c["id"].str();
    REQUIRE(!cid.empty());

    struct Row {
        const char* method;
        std::string path;
        std::string body;
        int status;
        const char* detail;
    };
    const std::vector<Row> rows = {
        {"GET", "/api/workspace/projects/" + pid, "", 404, "No such project"},
        {"PUT", "/api/workspace/projects/" + pid, R"({"name":"stolen"})", 404, "No such project"},
        {"DELETE", "/api/workspace/projects/" + pid, "", 404, "No such project"},
        {"GET", "/api/workspace/projects/" + pid + "/chats", "", 404, "No such project"},
        {"PUT", "/api/workspace/projects/" + pid + "/chats/abc123", "", 404, "No such project"},
        {"DELETE", "/api/workspace/projects/" + pid + "/chats/abc123", "", 404, "No such project"},
        {"GET", "/api/workspace/memory?project=" + pid, "", 404, "No such project"},
        {"POST", "/api/workspace/memory", std::format(R"({{"text":"x","project_id":"{}"}})", pid), 404, "No such project"},
        {"PUT", std::format("/api/workspace/memory/{}", mid), R"({"text":"stolen"})", 404, "No such memory"},
        {"DELETE", std::format("/api/workspace/memory/{}", mid), "", 404, "No such memory"},
        {"POST", "/api/workspace/memory/clear", std::format(R"({{"project_id":"{}"}})", pid), 404, "No such project"},
        {"GET", "/api/workspace/skills?project=" + pid, "", 404, "No such project"},
        {"POST", "/api/workspace/skills", std::format(R"({{"name":"x","description":"d","body":"b","project_id":"{}"}})", pid), 404,
         "No such project"},
        {"POST", "/api/workspace/skills/import?project=" + pid, "---\nname: x\ndescription: d\n---\nb", 404, "No such project"},
        {"PUT", "/api/workspace/skills/" + sid, R"({"body":"stolen"})", 404, "No such skill"},
        {"DELETE", "/api/workspace/skills/" + sid, "", 404, "No such skill"},
        {"GET", "/api/workspace/commands?project=" + pid, "", 404, "No such project"},
        {"POST", "/api/workspace/commands", std::format(R"({{"name":"x","body":"b","project_id":"{}"}})", pid), 404, "No such project"},
        {"PUT", "/api/workspace/commands/" + cid, R"({"body":"stolen"})", 404, "No such command"},
        {"DELETE", "/api/workspace/commands/" + cid, "", 404, "No such command"},
        {"POST", "/api/workspace/commands/expand", R"({"name":"alicecmd"})", 404, "No command /alicecmd"},
        {"POST", "/api/workspace/commands/expand", std::format(R"({{"name":"x","project_id":"{}"}})", pid), 404, "No such project"},
    };
    for (const auto& r : rows) {
        auto rep = w.req(r.method, B, r.path, r.body);
        if (rep.status != r.status || body_of(rep)["detail"].str() != r.detail)
            std::fprintf(stderr, "  route %s %s -> %d %s\n", r.method, r.path.c_str(), rep.status, rep.body.c_str());
        CHECK_EQ(rep.status, r.status);
        CHECK_EQ(body_of(rep)["detail"].str(), std::string(r.detail));
    }
    // Lists show only the caller's own things.
    CHECK_EQ(body_of(w.req("GET", B, "/api/workspace/projects"))["projects"].size(), 0u);
    CHECK_EQ(body_of(w.req("GET", B, "/api/workspace/memory?all=1"))["memories"].size(), 0u);
    CHECK_EQ(body_of(w.req("GET", B, "/api/workspace/skills"))["skills"].size(), 0u);
    CHECK_EQ(body_of(w.req("GET", B, "/api/workspace/commands"))["mine"].size(), 0u);
    CHECK_EQ(body_of(w.req("GET", B, "/api/workspace/chat-projects"))["map"].size(), 0u);
    auto exp = w.req("GET", B, "/api/workspace/memory/export");
    CHECK(exp.status == 200 && exp.body.find("alice fact") == std::string::npos);
    CHECK_EQ(body_of(w.req("POST", B, "/api/workspace/memory/clear", R"({"all":true})"))["deleted"].int_or(-1), 0);
    // Bob's prefs are his own.
    CHECK_EQ(w.req("PUT", B, "/api/workspace/prefs", R"({"memory_enabled":false})").status, 200);
    CHECK(body_of(w.req("GET", A, "/api/workspace/prefs"))["memory_enabled"].bool_or(false));
    // Alice still has everything, untouched.
    auto mine = body_of(w.req("GET", A, "/api/workspace/projects/" + pid));
    CHECK_EQ(mine["name"].str(), std::string("Alice project"));
    CHECK_EQ(mine["memories"].int_or(0), 1);
    CHECK_EQ(body_of(w.req("GET", A, "/api/workspace/memory?all=1"))["memories"][0]["text"].str(), std::string("alice fact"));
    auto ex = body_of(w.req("POST", A, "/api/workspace/commands/expand", R"({"name":"/alicecmd","arguments":"now"})"));
    CHECK_EQ(ex["text"].str(), std::string("do now"));
    auto md = w.req("GET", A, "/api/workspace/memory/export?format=md");
    CHECK(md.body.find("- (project Alice project) alice fact") != std::string::npos);
    CHECK(md.header("content-disposition").find("astrala-memory.md") != std::string::npos);
    // Nobody signed in: 401 on every workspace route.
    CHECK_EQ(w.req("GET", "", "/api/workspace/projects").status, 401);
    CHECK_EQ(w.req("GET", "", "/api/workspace/status").status, 401);
}

TEST(ws_routes_hooks_and_cwd_are_admin_only) {
    World w;
    const std::string hook = astrala::testing::hook_json(R"({"hooks":[{"event":"pre_tool","command":["/usr/bin/true"]}]})");
    for (const char* who : {A, "alice,user,api_key"}) {
        CHECK_EQ(w.req("GET", who, "/api/workspace/hooks").status, 403);
        CHECK_EQ(w.req("PUT", who, "/api/workspace/hooks", hook).status, 403);
        CHECK_EQ(w.req("POST", who, "/api/workspace/hooks/test", R"({"id":"x"})").status, 403);
        CHECK_EQ(w.req("GET", who, "/api/codeenv/recent").status, 403);
        CHECK_EQ(w.req("GET", who, "/api/codeenv/browse").status, 403);
    }
    CHECK(feat_workspace::get_hooks(w.svc().db()).size() == 0);
    auto put = w.req("PUT", ADMIN, "/api/workspace/hooks", hook);
    CHECK_EQ(put.status, 200);
    const std::string hid = body_of(put)["hooks"][0]["id"].str();
    auto bad = w.req("PUT", ADMIN, "/api/workspace/hooks", R"({"hooks":[{"event":"pre_tool","command":["true"]}]})");
    CHECK_EQ(bad.status, 400);
    CHECK_EQ(body_of(bad)["detail"].str(), std::string("Hook 1: the program must be an absolute path to an executable file (true)."));
    auto t = body_of(w.req("POST", ADMIN, "/api/workspace/hooks/test", std::format(R"({{"id":"{}"}})", hid)));
    CHECK_EQ(t["code"].int_or(-1), 0);
    CHECK_EQ(w.req("POST", ADMIN, "/api/workspace/hooks/test", R"({"id":"nope"})").status, 404);
    auto audit = w.svc().db().query("SELECT tool, source FROM audit_log WHERE source='hook'", {});
    CHECK(audit && audit->size() == 1);

    // A working directory: users cannot set one; an administrator can, within the rules.
    fs::create_directories(w.scratch() / "code");
    const std::string dir = fs::canonical(w.scratch() / "code").string();
    auto u = w.req("POST", A, "/api/workspace/projects", std::format(R"({{"name":"p","cwd":{}}})", Json(dir).dump()));
    CHECK_EQ(u.status, 403);
    CHECK_EQ(body_of(u)["detail"].str(), std::string("Only an administrator can set a project's working directory."));
    auto a = body_of(w.req("POST", ADMIN, "/api/workspace/projects", std::format(R"({{"name":"p","cwd":{}}})", Json(dir).dump())));
    CHECK_EQ(a["cwd"].str(), dir);
    for (const std::string& bad_dir : {std::string(astrala::testing::kRootFolder), w.data().string(), std::string(astrala::testing::kSystemFolder), std::string("rel")}) {
        auto r = w.req("POST", ADMIN, "/api/workspace/projects", std::format(R"({{"name":"p","cwd":{}}})", Json(bad_dir).dump()));
        CHECK_EQ(r.status, 400);
    }
    // A user's project shows no server path; unchanged cwd in an update is not an admin action.
    auto up = w.req("POST", A, "/api/workspace/projects", R"({"name":"mine","cwd":""})");
    CHECK_EQ(up.status, 200);
    CHECK_EQ(w.req("PUT", A, "/api/workspace/projects/" + body_of(up)["id"].str(), R"({"cwd":"","name":"x"})").status, 200);
    // The CSRF check runs on writes.
    CHECK_EQ(w.req("POST", A, "/api/workspace/memory", R"({"text":"x"})", "X-Test-Nocsrf: 1\r\n").status, 403);
}

TEST(ws_routes_texts_and_import_limits) {
    World w;
    CHECK_EQ(body_of(w.req("POST", A, "/api/workspace/memory", R"({"text":"my password: hunter22x"})"))["detail"].str().find("never stored") !=
                 std::string::npos,
             true);
    auto k = w.req("POST", A, "/api/workspace/projects", R"({"name":"p","knowledge":"x"})");
    CHECK_EQ(body_of(k)["detail"].str(), std::string("knowledge must be a list of at most 10 knowledge bases."));
    k = w.req("POST", A, "/api/workspace/projects", R"({"name":"p","knowledge":[5]})");
    CHECK_EQ(body_of(k)["detail"].str(), std::string("Each knowledge base is {agent_id, kb_id}."));
    k = w.req("POST", A, "/api/workspace/projects", R"({"name":"p","knowledge":[{"agent_id":"zz","kb_id":"kb1"}]})");
    CHECK_EQ(body_of(k)["detail"].str(), std::string("No such knowledge base, or you cannot use it: kb1"));
    auto e = w.req("POST", A, "/api/workspace/commands/expand", R"({"name":"x","arguments":5})");
    CHECK_EQ(body_of(e)["detail"].str(), std::string("arguments must be text."));
    auto imp = w.req("POST", A, "/api/workspace/skills/import?name=Hello.md", "---\ndescription: from upload\n---\nbody");
    CHECK_EQ(imp.status, 200);
    CHECK_EQ(body_of(imp)["name"].str(), std::string("hello"));
    auto big = w.req("POST", A, "/api/workspace/skills/import", std::string(2 * 1024 * 1024 + 10, 'a'));
    CHECK_EQ(big.status, 413);
    CHECK_EQ(body_of(big)["detail"].str(), std::string("Too large: the limit is 2 MB."));
    CHECK_EQ(w.req("POST", A, "/api/workspace/skills/import", "").status, 400);
    auto st = body_of(w.req("GET", A, "/api/workspace/status"));
    CHECK(!st["host"].bool_or(true) && st["limits"]["memories"].int_or(0) == feat_workspace::kMaxMemories);
    CHECK(!st["seams"]["tools"].bool_or(true));   // no agent in this world
}

TEST(ws_codeenv_routes) {
    World w;
    const fs::path root = w.scratch() / "envs";
    fs::create_directories(root / "proj");
    {   // a repository of its own inside the scratch folder (never the enclosing checkout)
        proc::SpawnOptions o;
        o.argv = {astrala::testing::git_program(), "init", "-q", (root / "proj").string()};
        o.env = proc::Environment::scrubbed_parent();
        auto g = proc::Process::spawn(o);
        REQUIRE(g.has_value());
        (void)g->wait();
    }
    std::ofstream(root / "proj" / "package.json") << R"({"scripts":{"test":"jest","build":"tsc"}})";
    std::ofstream(root / "proj" / "Makefile") << "test:\n\techo hi\nlint: x\n";
    const std::string proj = fs::canonical(root / "proj").generic_string();
    auto b = w.req("GET", ADMIN, "/api/codeenv/browse?path=" + fs::canonical(root).generic_string());
    CHECK_EQ(b.status, 200);
    CHECK(b.body.find("\"proj\"") != std::string::npos);
    CHECK_EQ(w.req("GET", ADMIN, "/api/codeenv/browse?path=" + w.data().generic_string()).status, 403);
    auto i = body_of(w.req("GET", ADMIN, "/api/codeenv/info?path=" + proj));
    CHECK_EQ(i["commands"][0]["command"].str(), std::string("npm run test"));
    CHECK_EQ(i["commands"].size(), 3u);   // one per kind: make test is not added after npm's
    CHECK(fs::path(i["git"]["root"].str()) == fs::path(proj));
    CHECK(i["project"].dump() == R"(["Node.js","Make"])");
    auto mk = w.req("POST", ADMIN, "/api/codeenv/mkdir", std::format(R"({{"parent":"{}","name":"new one"}})", proj));
    CHECK_EQ(mk.status, 200);
    CHECK(fs::is_directory(fs::path(proj) / "new one"));
    CHECK_EQ(w.req("POST", ADMIN, "/api/codeenv/mkdir", std::format(R"({{"parent":"{}","name":"../x"}})", proj)).status, 400);
    CHECK_EQ(w.req("POST", ADMIN, "/api/codeenv/recent", std::format(R"({{"path":"{}","action":"favourite"}})", proj)).status, 200);
    auto rec = body_of(w.req("GET", ADMIN, "/api/codeenv/recent"));
    const std::string stored = Json(fs::path(proj).make_preferred().string()).dump();   // as JSON text
    CHECK(rec.dump().find(stored) != std::string::npos);
    CHECK(body_of(w.req("GET", "other,admin", "/api/codeenv/recent")).dump().find(stored) == std::string::npos);
    CHECK_EQ(w.req("POST", ADMIN, "/api/codeenv/recent", std::format(R"({{"path":"{}","action":"use"}})", astrala::testing::kSystemFolder)).status, 403);
    CHECK_EQ(w.req("POST", ADMIN, "/api/codeenv/recent", "[1]").status, 422);   // FastAPI `body: dict`
    // /tasks needs the conversations feature, which this world does not load.
    CHECK_EQ(w.req("GET", ADMIN, "/api/codeenv/tasks").status, 503);
}
