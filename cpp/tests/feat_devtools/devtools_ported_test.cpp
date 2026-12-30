// Port of the assertions of tests/unit/test_devtools.py that engine_test.cpp does not make, builder port-u3, see
// cpp/tests/PORTED_UNIT_UI.md (ledger of port-u3): in the review round trip, accepting the remaining hunk ends the file's review and
// reject_all of a second conversation restores the exact bytes; binary files are reviewed as a whole file only; the
// outline's line numbers of A and g and the TODO texts. Checkpoints are written as the agent's edit_file /
// write_file tools write them (one row per file per conversation, before-bytes), as engine_test.cpp does.
#include <format>
#include <set>

#include "astrala/app/services.hpp"
#include "astrala/db/database.hpp"
#include "astrala/feat_devtools/devtools.hpp"
#include "rig.hpp"
#include "test.hpp"

namespace dt = astrala::feat_devtools;
using astrala::Json;
using namespace wp16;
namespace adb = astrala::db;

namespace {

adb::Value blob(const std::string& s) { return adb::Value(adb::Blob{std::vector<std::uint8_t>(s.begin(), s.end())}); }

void checkpoint(adb::Database& db, std::string_view sid, const stdfs::path& path, std::optional<std::string> before, double ts) {
    (void)db.execute("INSERT OR IGNORE INTO sessions(id, title, created, updated) VALUES (?,'t',1,1)", {adb::Value(std::string(sid))});
    auto r = db.insert("checkpoints", {{"session_id", adb::Value(std::string(sid))}, {"ts", adb::Value(ts)},
                                       {"path", adb::Value(path.string())}, {"existed", adb::Value(before ? 1 : 0)},
                                       {"before", before ? blob(*before) : adb::Value()}, {"tool", adb::Value("edit_file")}});
    CHECK(r.has_value());
}

Json file_named(const Json& files, std::string_view name) {
    for (const auto& x : files.items())
        if (stdfs::path(x["path"].str()).filename() == name) return x;
    return Json();
}

}   // namespace

TEST(devtools_ported_review_accept_and_reject_all) {
    DevApp::Options o;
    o.mode = "local";
    DevApp app(o);
    REQUIRE(app.ok());
    auto& db = app.services().db();
    const auto root = fresh("ported-review");
    std::string orig = "one\r\ntwo\r\nthree\r\n";
    for (int i = 0; i < 20; ++i) orig += std::format("pad{}\r\n", i);
    orig += "last";
    std::string now = orig;
    now.replace(now.find("two"), 3, "TWO");
    now.replace(now.find("last"), 4, "LAST");
    write(root / "f.txt", now);
    checkpoint(db, "s1", root / "f.txt", orig, 2.0);
    auto files = dt::review(db, "owner", "s1", 0, app.data());
    REQUIRE(files.has_value());
    Json f = file_named(*files, "f.txt");
    REQUIRE(f["hunks"].size() == 2u);
    REQUIRE(dt::review_action(db, "owner", "s1", f["path"], Json("reject"), Json(1), f["hash"], 0, app.data()).has_value());
    std::string expect = orig;
    expect.replace(expect.find("two"), 3, "TWO");
    CHECK(slurp(root / "f.txt") == expect);
    f = file_named(*dt::review(db, "owner", "s1", 0, app.data()), "f.txt");
    REQUIRE(f.is_object());
    auto stale = dt::review_action(db, "owner", "s1", f["path"], Json("accept"), Json(0), Json("stale"), 0, app.data());
    REQUIRE(!stale.has_value());
    CHECK_EQ(stale.error().status, 409);
    REQUIRE(dt::review_action(db, "owner", "s1", f["path"], Json("accept"), Json(0), f["hash"], 0, app.data()).has_value());
    CHECK(file_named(*dt::review(db, "owner", "s1", 0, app.data()), "f.txt").is_null());   // nothing left to review
    // A second conversation edits the file again; reject_all restores the bytes it started from exactly.
    std::string third = expect;
    third.replace(third.find("three"), 5, "3");
    write(root / "f.txt", third);
    checkpoint(db, "s2", root / "f.txt", expect, 5.0);
    REQUIRE(dt::review_all(db, "owner", "s2", "reject_all", 0, app.data()).has_value());
    CHECK(slurp(root / "f.txt") == expect);
}

TEST(devtools_ported_review_binary_whole_file_only) {
    DevApp::Options o;
    o.mode = "local";
    DevApp app(o);
    REQUIRE(app.ok());
    auto& db = app.services().db();
    const auto root = fresh("ported-binary");
    const std::string bin("\x00\x01" "bin", 5);
    write(root / "b.bin", "now text");
    checkpoint(db, "b1", root / "b.bin", bin, 2.0);
    auto files = dt::review(db, "owner", "b1", 0, app.data());
    REQUIRE(files.has_value() && files->size() == 1u);
    const Json f = (*files)[0];
    CHECK(f["binary"].truthy());
    CHECK(!dt::review_action(db, "owner", "b1", f["path"], Json("reject"), Json(0), Json(), 0, app.data()).has_value());
    auto undone = dt::review_action(db, "owner", "b1", f["path"], Json("reject_file"), Json(), Json(), 0, app.data());
    if (!undone) std::fprintf(stderr, "  reject_file: %s\n", undone.error().message.c_str());
    REQUIRE(undone.has_value());
    CHECK(slurp(root / "b.bin") == bin);
}

TEST(devtools_ported_outline_lines_and_todo_text) {
    const auto root = fresh("ported-outline");
    const auto data = fresh("ported-outline-data");
    write(root / "m.py", "class A:\n    def f(self):\n        pass  # TODO: tidy\n\nasync def g():\n    pass  # FIXME later\n");
    auto py = dt::outline(root, Json("m.py"), data);
    REQUIRE(py.has_value());
    const Json& s = (*py)["symbols"];
    REQUIRE(s.size() == 3u);
    CHECK_EQ(s[0]["line"].int_or(0), std::int64_t{1});
    CHECK_EQ(s[2]["line"].int_or(0), std::int64_t{5});
    const Json t = dt::todos(root, data);
    REQUIRE(t.size() >= 1u);
    const std::string text = t[0]["text"].str();
    CHECK(text == "tidy" || text == "later");
}

// test_devtools_routes.py test_review_routes_and_session_ownership: the conversation with a checkpoint is listed, its
// review has the file with one hunk, another account's conversation is 404, rejecting the hunk over the route
// restores the line.
TEST(devtools_ported_review_routes_and_session_ownership) {
    DevApp::Options o;
    o.mode = "server";
    o.people = {person("alice", astrala::app::Role::admin), person("bob", astrala::app::Role::admin)};
    DevApp app(o);
    REQUIRE(app.ok());
    auto& db = app.services().db();
    const auto repo = make_repo("ported-review-routes");
    std::string orig;
    for (int i = 0; i < 30; ++i) orig += std::format("x{} = {}\n", i, i);
    std::string now = orig;
    now.replace(now.find("x5 = 5\n"), 7, "x5 = 50\n");
    write(repo / "a.py", now);
    (void)db.execute("INSERT INTO sessions(id, title, created, updated, user_id) VALUES ('s1', 't', 1, 1, 'alice')");
    checkpoint(db, "s1", repo / "a.py", orig, 2.0);
    auto sessions = app.call("alice", "GET", "/api/devtools/review/sessions");
    REQUIRE(sessions.status == 200);
    CHECK_EQ(sessions.json()["sessions"][0]["id"].str(), std::string("s1"));
    auto rev = app.call("alice", "GET", "/api/devtools/review?session=s1");
    REQUIRE(rev.status == 200);
    const Json files = rev.json()["files"];
    REQUIRE(files.size() == 1u);
    REQUIRE(files[0]["hunks"].size() == 1u);
    CHECK_EQ(app.call("bob", "GET", "/api/devtools/review?session=s1").status, 404);
    const Json body = Json::object({{"session", "s1"}, {"path", files[0]["path"]}, {"action", "reject"}, {"hunk", 0}, {"hash", files[0]["hash"]}});
    auto r = app.call("alice", "POST", "/api/devtools/review", body.dump());
    CHECK_EQ(r.status, 200);
    CHECK(slurp(repo / "a.py").find("x5 = 5\n") != std::string::npos);
}
