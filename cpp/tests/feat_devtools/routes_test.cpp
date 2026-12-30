// WP-16 routes (test_devtools_routes.py, round 6 AG-2/AG-6/AG-7): who gets the workbench (admins only, never with
// an API key or a published agent's web key), ownership of working directories and review sessions on EVERY route
// (a table over the 31 routes with two admin accounts), folders refused at save and at use, ids validated, and the
// tool classes registered for the agent loop.
#include <unistd.h>

#include <format>

#include "astrala/app/services.hpp"
#include "astrala/app/tool.hpp"
#include "astrala/db/database.hpp"
#include "programs.hpp"
#include "rig.hpp"
#include "test.hpp"

const astrala::app::Feature& astrala_feature_agent();
astrala::app::FeatureSet astrala_features_mcp();

using astrala::Json;
using astrala::app::Role;
using astrala::app::Via;
using namespace wp16;

namespace {

struct Route {
    std::string method, target, body;   // "{root}", "{other_root}", "{sid}" substituted
};

std::string subst(std::string s, const std::string& root, const std::string& sid, const std::string& dir) {
    for (auto [k, v] : {std::pair<std::string, std::string>{"{root}", root}, {"{sid}", sid}, {"{dir}", dir}}) {
        for (std::size_t i; (i = s.find(k)) != std::string::npos;) s.replace(i, k.size(), v);
    }
    return s;
}

// Every route of the package (31), with a body or query naming a working directory / session where it takes one.
std::vector<Route> all_routes() {
    return {
        {"POST", "/api/devtools/ask", R"({"kind":"commit","root":{root}})"},
        {"GET", "/api/devtools/file?root={root}&path=a.txt", ""},
        {"POST", "/api/devtools/git/branch", R"({"root":{root},"name":"x","action":"create"})"},
        {"GET", "/api/devtools/git/branches?root={root}", ""},
        {"POST", "/api/devtools/git/commit", R"({"root":{root},"message":"m"})"},
        {"GET", "/api/devtools/git/diff?root={root}", ""},
        {"POST", "/api/devtools/git/file", R"({"root":{root},"paths":["a.txt"],"action":"stage"})"},
        {"POST", "/api/devtools/git/hunk", R"({"root":{root},"path":"a.txt","hunk":0,"action":"stage","hash":""})"},
        {"GET", "/api/devtools/git/log?root={root}", ""},
        {"GET", "/api/devtools/git/show?root={root}&rev=HEAD~0", ""},
        {"GET", "/api/devtools/git/stash?root={root}", ""},
        {"POST", "/api/devtools/git/stash", R"({"root":{root},"action":"push"})"},
        {"GET", "/api/devtools/git/status?root={root}", ""},
        {"GET", "/api/devtools/outline?root={root}&path=a.txt", ""},
        {"GET", "/api/devtools/project?root={root}", ""},
        {"POST", "/api/devtools/project/run", R"({"root":{root},"kind":"test"})"},
        {"GET", "/api/devtools/review?session={sid}", ""},
        {"POST", "/api/devtools/review", R"({"session":"{sid}","action":"accept_all"})"},
        {"GET", "/api/devtools/review/sessions", ""},
        {"GET", "/api/devtools/roots", ""},
        {"POST", "/api/devtools/roots", R"({"path":"{dir}"})"},
        {"DELETE", "/api/devtools/roots/{root}", ""},
        {"GET", "/api/devtools/search?root={root}&q=one", ""},
        {"GET", "/api/devtools/settings", ""},
        {"PUT", "/api/devtools/settings", R"({})"},
        {"GET", "/api/devtools/term", ""},
        {"POST", "/api/devtools/term", R"({"root":{root},"command":"ls"})"},
        {"GET", "/api/devtools/term/abc", ""},
        {"POST", "/api/devtools/term/abc/stop", ""},
        {"GET", "/api/devtools/todos?root={root}", ""},
        {"GET", "/api/devtools/tree?root={root}", ""},
    };
}

DevApp::Options people() {
    DevApp::Options o;
    o.people = {person("alice", Role::admin), person("bob", Role::admin), person("carol", Role::user),
                person("dave", Role::builder), person("keyadmin", Role::admin, Via::api_key),
                person("webadmin", Role::admin, Via::web_key)};
    return o;
}

}   // namespace

TEST(routes_there_are_31_and_each_is_admin_only) {
    REQUIRE(all_routes().size() == 31u);
    DevApp app(people());
    REQUIRE(app.ok());
    const auto dir = make_repo("roles");
    for (const auto& r : all_routes()) {
        const std::string t = subst(r.target, "1", "s1", dir.generic_string()), b = subst(r.body, "1", "s1", dir.generic_string());
        CHECK_EQ(app.call("", r.method, t, b).status, 401);
        for (const char* who : {"carol", "dave"}) {
            auto rep = app.call(who, r.method, t, b);
            CHECK_EQ(rep.status, 403);
        }
        for (const char* who : {"keyadmin", "webadmin"}) {
            auto rep = app.call(who, r.method, t, b);
            CHECK(rep.status == 403 || rep.status == 401);
            if (rep.status == 200) std::fprintf(stderr, "%s got %s %s\n", who, r.method.c_str(), t.c_str());
        }
    }
}

TEST(routes_ownership_table_two_accounts) {
    DevApp app(people());
    REQUIRE(app.ok());
    const auto repo = make_repo("own-alice");
    auto added = app.call("alice", "POST", "/api/devtools/roots", std::format(R"({{"path":"{}"}})", repo.generic_string()));
    REQUIRE(added.status == 200);
    const std::string rid = std::to_string(added.json()["id"].int_or(0));
    // A conversation of alice's with a checkpoint (the review routes).
    auto& db = app.services().db();
    (void)db.execute("INSERT INTO sessions(id, title, created, updated, user_id) VALUES ('alice-chat', 't', 1, 1, 'alice')");
    // Bob, also an admin, reaches none of it: every route that names alice's folder or chat answers 404.
    for (const auto& r : all_routes()) {
        const std::string t = subst(r.target, rid, "alice-chat", "/nonexistent-x"), b = subst(r.body, rid, "alice-chat", "/nonexistent-x");
        const bool names_root = r.target.find("{root}") != std::string::npos || r.body.find("{root}") != std::string::npos;
        const bool names_sid = r.target.find("{sid}") != std::string::npos || r.body.find("{sid}") != std::string::npos;
        if (!names_root && !names_sid) continue;
        auto rep = app.call("bob", r.method, t, b);
        if (rep.status != 404 && rep.status != 503)
            std::fprintf(stderr, "bob %s %s -> %d %s\n", r.method.c_str(), t.c_str(), rep.status, rep.body.c_str());
        CHECK(rep.status == 404 || (rep.status == 503 && r.target.find("term") != std::string::npos) ||
              (rep.status == 503 && r.target.find("project/run") != std::string::npos));
        if (names_root && rep.status == 404) CHECK_EQ(rep.jstr("detail"), "No such working directory.");
        if (names_sid && rep.status == 404) CHECK_EQ(rep.jstr("detail"), "No such chat");
    }
    // Bob's list does not show alice's folder; alice still has it.
    const std::string shown = Json(stdfs::path(repo).make_preferred().string()).dump();   // as JSON text
    CHECK(app.call("bob", "GET", "/api/devtools/roots").body.find(shown) == std::string::npos);
    CHECK(app.call("alice", "GET", "/api/devtools/roots").body.find(shown) != std::string::npos);
    CHECK_EQ(app.call("alice", "GET", std::format("/api/devtools/git/status?root={}", rid)).status, 200);
    CHECK_EQ(app.call("alice", "GET", std::format("/api/devtools/tree?root={}", rid)).status, 200);
    auto file = app.call("alice", "GET", std::format("/api/devtools/file?root={}&path=a.txt", rid));
    CHECK_EQ(file.status, 200);
    CHECK_EQ(file.json()["text"].str(), "one\ntwo\nthree\n");
    CHECK(app.call("alice", "GET", "/api/devtools/review?session=alice-chat").status == 200);
}

TEST(routes_folders_refused_at_save_and_at_use) {
    DevApp app(people());
    REQUIRE(app.ok());
    for (const std::string& bad : {std::string(astrala::testing::kRootFolder), app.data().generic_string(), (app.data() / "uploads").generic_string(),
                                  std::string(astrala::testing::kSystemFolder),
                                  std::string("relative/x"), std::string(""), std::string("/nonexistent-wp16")}) {
        auto r = app.call("alice", "POST", "/api/devtools/roots", std::format(R"({{"path":"{}"}})", bad));
        CHECK(r.status == 400 || r.status == 403);
        if (r.status == 200) std::fprintf(stderr, "accepted %s\n", bad.c_str());
    }
    // A folder that becomes a protected one after it was saved is refused at use (no fail-open).
    const auto repo = make_repo("swap");
    auto added = app.call("alice", "POST", "/api/devtools/roots", std::format(R"({{"path":"{}"}})", repo.generic_string()));
    REQUIRE(added.status == 200);
    const std::string rid = std::to_string(added.json()["id"].int_or(0));
    stdfs::rename(repo, repo.string() + "-away");   // not removed: Git's object files are read-only, which Windows refuses to delete
    stdfs::create_directory_symlink(app.data(), repo);   // the saved path now leads into the data folder
    for (const char* t : {"/api/devtools/tree?root={}", "/api/devtools/git/status?root={}", "/api/devtools/file?root={}&path=astrala.db"}) {
        auto r = app.call("alice", "GET", std::vformat(t, std::make_format_args(rid)));
        CHECK(r.status >= 400);
        CHECK(r.body.find("SQLite") == std::string::npos);
    }
    // Ids are validated before they reach a query or a path (AG-7).
    CHECK_EQ(app.call("alice", "GET", "/api/devtools/tree?root=abc").status, 422);
    CHECK_EQ(app.call("alice", "DELETE", "/api/devtools/roots/1%2f..").status, 404);
    CHECK_EQ(app.call("alice", "GET", "/api/devtools/review?session=../../etc").status, 404);
    CHECK_EQ(app.call("alice", "POST", "/api/devtools/review", R"({"session":"x'; DROP TABLE sessions;--","action":"accept_all"})").status, 404);
    // Paths inside a working folder stay inside.
    const auto repo2 = make_repo("paths");
    auto a2 = app.call("alice", "POST", "/api/devtools/roots", std::format(R"({{"path":"{}"}})", repo2.generic_string()));
    REQUIRE(a2.status == 200);
    const std::string r2 = std::to_string(a2.json()["id"].int_or(0));
    for (const char* p : {"../../../../etc/passwd", "/etc/passwd", "%2e%2e/%2e%2e/etc/passwd"}) {
        auto r = app.call("alice", "GET", std::format("/api/devtools/file?root={}&path={}", r2, p));
        CHECK(r.status >= 400);
        CHECK(r.body.find("root:") == std::string::npos);
    }
}

TEST(routes_settings_round_trip_and_audit) {
    DevApp app(people());
    REQUIRE(app.ok());
    auto s = app.call("alice", "GET", "/api/devtools/settings");
    REQUIRE(s.status == 200);
    auto put = app.call("alice", "PUT", "/api/devtools/settings", R"({"commit_style":"plain","features":{"terminal":false}})");
    CHECK_EQ(put.status, 200);
    CHECK_EQ(put.json()["commit_style"].str(), "plain");
    auto term = app.call("alice", "POST", "/api/devtools/term", R"({"root":1,"command":"ls"})");
    CHECK_EQ(term.status, 409);
    auto rows = app.services().db().query("SELECT tool, user_id, source FROM audit_log WHERE tool='devtools.settings'");
    REQUIRE(rows.has_value());
    CHECK_EQ(rows->size(), 1u);
    if (!rows->empty()) CHECK_EQ(std::string((*rows)[0].text_or("user_id", "")), "alice");
}

TEST(tools_are_registered_with_python_classes) {
    DevApp::Options o = people();
    o.extra = {&astrala_feature_agent()};
    for (const auto* f : astrala_features_mcp()) o.extra.push_back(f);
    DevApp app(o);
    REQUIRE(app.ok());
    auto& tools = app.services().tools();
    struct Want {
        const char* name;
        bool read_only, host, approval;
    };
    for (const Want w : {Want{"javascript_run", false, true, true}, Want{"browser_open", false, false, true},
                         Want{"screen_capture", true, true, true}, Want{"clipboard_read", true, true, true},
                         Want{"clipboard_write", false, true, true}}) {
        const auto* t = tools.find(w.name);
        REQUIRE(t != nullptr);
        CHECK_EQ(t->read_only, w.read_only);
        CHECK_EQ(t->host, w.host);
        CHECK_EQ(t->needs_approval, w.approval);
        CHECK(static_cast<bool>(t->available));
        if (std::string(w.name) != "javascript_run") CHECK(static_cast<bool>(t->needs_approval_fn));
    }
    const auto* py = tools.find("javascript_run");
    REQUIRE(py != nullptr);
    CHECK_EQ(py->schema["function"]["parameters"]["required"][0].str(), "code");
}
