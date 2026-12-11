// WP-16 workbench engine (port of tests/unit/test_devtools.py): the hunk engine round trips byte for byte, paths
// stay inside the working folder, the tree hides ignored and secret files, roots are per account, settings are
// validated, review restores exact bytes, project commands / outline / todos / test summaries.
#include <format>
#include <random>

#include "astrala/app/services.hpp"
#include "astrala/db/database.hpp"
#include "astrala/feat_devtools/devtools.hpp"
#include "rig.hpp"
#include "test.hpp"

namespace dt = astrala::feat_devtools;
using astrala::Json;
using namespace wp16;

namespace {

std::size_t n_hunks(std::string_view a, std::string_view b) {
    auto h = dt::text_hunks(a, b);
    return h ? h->size() : 9999;
}

void round_trip(const std::string& base, const std::string& cur) {
    const std::size_t n = n_hunks(base, cur);
    REQUIRE(n >= 1 && n != 9999);
    std::string c = cur, b = base;
    for (std::size_t i = 0; i < n; ++i) {
        c = dt::revert_hunk(base, c, 0).value_or("<err>");
        b = dt::apply_hunk(b, cur, 0).value_or("<err>");
    }
    CHECK(c == base);
    CHECK(b == cur);
    for (std::size_t i = 0; i < n; ++i) {
        const auto idx = static_cast<std::int64_t>(i);
        CHECK_EQ(n_hunks(base, dt::revert_hunk(base, cur, idx).value_or("")), n - 1);
        CHECK_EQ(n_hunks(dt::apply_hunk(base, cur, idx).value_or(""), cur), n - 1);
    }
}

}   // namespace

TEST(engine_hunks_round_trip) {
    std::string many, fewer;
    for (int i = 0; i < 60; ++i) {
        many += std::format("l{}\n", i);
        if (i != 3 && i != 30 && i != 55) fewer += std::format("l{}\n", i);
    }
    std::string ten, mid;
    for (int i = 0; i < 10; ++i) ten += "a\r\nb\r\nc\r\n";
    for (int i = 0; i < 5; ++i) mid += "a\r\nX\r\nc\r\n";
    mid += "new\r\n";
    for (int i = 0; i < 5; ++i) mid += "a\r\nb\r\nc\r\n";
    const std::vector<std::pair<std::string, std::string>> cases = {
        {"a\nb\nc\n", "a\nB\nc\n"}, {ten, mid}, {"x\ny\nz", "x\ny\nZ"}, {"x\ny\nz\n", "x\ny\nz"}, {"", "created\nfile\n"},
        {"gone\n", ""}, {many, fewer + "tail"}, {"mixed\r\nends\nhere\r", "mixed\nends\r\nhere\r\n"}};
    for (const auto& [b, c] : cases) round_trip(b, c);
}

TEST(engine_hunks_random_round_trips) {
    std::mt19937 rnd(7);
    auto pick = [&](int n) { return static_cast<int>(rnd() % static_cast<unsigned>(n)); };
    for (int k = 0; k < 60; ++k) {
        std::vector<std::string> words;
        const int count = pick(41);
        for (int i = 0; i < count; ++i) words.push_back(std::string(1, static_cast<char>('a' + pick(4))) + (pick(2) ? "\n" : "\r\n"));
        std::string base, cur;
        for (const auto& w : words) {
            base += w;
            if (pick(100) > 15) cur += w;
        }
        if (pick(2)) cur += "end";
        const std::size_t n = n_hunks(base, cur);
        std::string c = cur, b = base;
        for (std::size_t i = 0; i < n; ++i) {
            c = dt::revert_hunk(base, c, 0).value_or("<err>");
            b = dt::apply_hunk(b, cur, 0).value_or("<err>");
        }
        CHECK(c == base);
        CHECK(b == cur);
    }
    CHECK(!dt::apply_hunk("a\n", "b\n", 3).has_value());
}

TEST(engine_render_hunks_shape) {
    auto h = dt::render_hunks("a\nb\n", "a\nc");
    REQUIRE(h.has_value());
    CHECK_EQ((*h)[0]["added"].int_or(0), 1);
    CHECK_EQ((*h)[0]["removed"].int_or(0), 1);
    const Json& rows = (*h)[0]["rows"];
    REQUIRE(rows.size() == 3u);
    CHECK_EQ(rows[0]["t"].str(), " ");
    CHECK_EQ(rows[1]["t"].str(), "-");
    CHECK_EQ(rows[2]["t"].str(), "+");
    CHECK(rows[2]["nl"].is_bool() && !rows[2]["nl"].truthy());
}

TEST(engine_resolve_in_refuses_escapes) {
    const auto root = fresh("eng-root");
    const auto outside = fresh("eng-out");
    const auto data = fresh("eng-data");
    write(root / "ok.txt", "ok");
    stdfs::create_symlink(outside, root / "out");
    stdfs::create_symlink(data, root / "data-link");
    CHECK(dt::resolve_in(root, Json("ok.txt"), data, true).value_or("") == root / "ok.txt");
    for (const char* bad : {"../x", "/etc/passwd", "~/x", "out/anything", "sub/../../x", "data-link"})
        CHECK(!dt::resolve_in(root, Json(bad), data, false).has_value());
    CHECK(!dt::resolve_in(root, Json(std::string("a\0b", 3)), data, false).has_value());
    auto listing = dt::list_dir(root, Json(""), true, data);
    REQUIRE(listing.has_value());
    Json out, dl;
    for (const auto& e : (*listing)["entries"].items()) {
        if (e["name"].str() == "out") out = e;
        if (e["name"].str() == "data-link") dl = e;
    }
    CHECK(out["outside"].truthy());
    CHECK(!out["dir"].truthy());
    CHECK(dl["outside"].truthy());
}

TEST(engine_tree_gitignore_and_secrets) {
    const auto root = make_repo("eng-tree");
    const auto data = fresh("eng-data");
    write(root / ".gitignore", "build/\n*.log\n");
    stdfs::create_directories(root / "build");
    write(root / "x.log", "x");
    write(root / ".env", "API_KEY=sekrit\n");
    write(root / ".env.example", "API_KEY=\n");
    write(root / "src/m.py", "def f():\n    pass\n");
    auto l = dt::list_dir(root, Json(""), false, data);
    REQUIRE(l.has_value());
    std::map<std::string, Json> names;
    for (const auto& e : (*l)["entries"].items()) names[e["name"].str()] = e;
    CHECK(!names.contains("build"));
    CHECK(!names.contains("x.log"));
    CHECK(!names.contains(".git"));
    CHECK(names[".env"]["secret"].truthy());
    CHECK(!names[".env.example"]["secret"].truthy());
    auto hidden = dt::read_text(root, Json(".env"), false, 2048, data);
    REQUIRE(hidden.has_value());
    CHECK((*hidden)["hidden"].truthy());
    CHECK(!hidden->contains("text"));
    auto shown = dt::read_text(root, Json(".env"), true, 2048, data);
    REQUIRE(shown.has_value());
    CHECK((*shown)["text"].str().find("sekrit") != std::string::npos);
    CHECK_EQ(dt::read_text(root, Json("src/m.py"), false, 2048, data).value_or(Json())["lang"].str(), "python");
    write(root / "bin.dat", std::string("\x00\x01", 2));
    CHECK(dt::read_text(root, Json("bin.dat"), false, 2048, data).value_or(Json())["binary"].truthy());
    auto hits = dt::search(root, Json("def f"), "", false, false, Json(""), data);
    REQUIRE(hits.has_value());
    REQUIRE(hits->size() == 1u);
    CHECK_EQ((*hits)[0]["path"].str(), "src/m.py");
    CHECK_EQ((*hits)[0]["line"].int_or(0), 1);
    CHECK_EQ((*hits)[0]["text"].str(), "def f():");
    CHECK_EQ(dt::search(root, Json("sekrit"), "", false, false, Json(""), data).value_or(Json(Json::Array{Json(1)})).size(), 0u);
    CHECK(!dt::search(root, Json("("), "", true, false, Json(""), data).has_value());
}

TEST(engine_roots_per_account_and_settings) {
    DevApp::Options o;
    o.mode = "local";
    DevApp app(o);
    REQUIRE(app.ok());
    auto& db = app.services().db();
    const auto root = fresh("eng-roots");
    auto a = dt::add_root(db, "alice", Json(root.string()), app.data());
    REQUIRE(a.has_value());
    CHECK(dt::get_root(db, "alice", (*a)["id"], app.data()).value_or("") == root);
    auto bob = dt::get_root(db, "bob", (*a)["id"], app.data());
    REQUIRE(!bob.has_value());
    CHECK_EQ(bob.error().status, 404);
    for (const std::string& bad : {std::string("relative"), std::string("/"), app.data().string(), (root / "missing").string()})
        CHECK(!dt::add_root(db, "alice", Json(bad), app.data()).has_value());
    CHECK(!dt::remove_root(db, "bob", (*a)["id"].int_or(0)).value_or(true));
    CHECK(dt::remove_root(db, "alice", (*a)["id"].int_or(0)).value_or(false));

    auto s = dt::save_settings(db, Json::parse(R"({"commit_style":"plain","features":{"terminal":false,"bogus":true},
                                                  "limits":{"command_timeout":999999}})").value(), app.data());
    REQUIRE(s.has_value());
    CHECK_EQ((*s)["commit_style"].str(), "plain");
    CHECK(!(*s)["features"]["terminal"].truthy());
    CHECK(!(*s)["features"].contains("bogus"));
    CHECK_EQ((*s)["limits"]["command_timeout"].int_or(0), 3600);
    CHECK(!dt::load_settings(db)["features"]["terminal"].truthy());
    for (const char* bad : {R"({"commit_style":"rap"})", R"({"limits":{"max_file_kb":"x"}})", R"({"default_cwd":"/"})"})
        CHECK(!dt::save_settings(db, Json::parse(bad).value(), app.data()).has_value());
}

TEST(engine_review_restores_exact_bytes) {
    DevApp::Options o;
    o.mode = "local";
    DevApp app(o);
    REQUIRE(app.ok());
    auto& db = app.services().db();
    const auto root = fresh("eng-review");
    std::string orig = "one\r\ntwo\r\nthree\r\n";
    for (int i = 0; i < 20; ++i) orig += std::format("pad{}\r\n", i);
    orig += "last";
    std::string now = orig;
    now.replace(now.find("two"), 3, "TWO");
    now.replace(now.find("last"), 4, "LAST");
    write(root / "f.txt", now);
    write(root / "new.txt", "brand new\n");
    (void)db.execute("INSERT INTO sessions(id, title, created, updated) VALUES ('s1','t',1,1)");
    auto blob = [](const std::string& s) { return astrala::db::Value(astrala::db::Blob{std::vector<std::uint8_t>(s.begin(), s.end())}); };
    REQUIRE(db.insert("checkpoints", {{"session_id", astrala::db::Value("s1")}, {"ts", astrala::db::Value(2.0)},
                                      {"path", astrala::db::Value((root / "f.txt").string())}, {"existed", astrala::db::Value(1)},
                                      {"before", blob(orig)}, {"tool", astrala::db::Value("edit_file")}})
                .has_value());
    REQUIRE(db.insert("checkpoints", {{"session_id", astrala::db::Value("s1")}, {"ts", astrala::db::Value(3.0)},
                                      {"path", astrala::db::Value((root / "new.txt").string())}, {"existed", astrala::db::Value(0)},
                                      {"before", astrala::db::Value()}, {"tool", astrala::db::Value("write_file")}})
                .has_value());
    auto files = dt::review(db, "owner", "s1", 0, app.data());
    REQUIRE(files.has_value());
    REQUIRE(files->size() == 2u);
    Json f, n;
    for (const auto& x : files->items()) (stdfs::path(x["path"].str()).filename() == "f.txt" ? f : n) = x;
    CHECK(n["created"].truthy());
    REQUIRE(f["hunks"].size() == 2u);
    auto rej = dt::review_action(db, "owner", "s1", f["path"], Json("reject"), Json(1), f["hash"], 0, app.data());
    if (!rej) std::fprintf(stderr, "reject: %s\n", rej.error().message.c_str());
    REQUIRE(rej.has_value());
    std::string expect = orig;
    expect.replace(expect.find("two"), 3, "TWO");
    CHECK(slurp(root / "f.txt") == expect);
    auto again = dt::review(db, "owner", "s1", 0, app.data());
    REQUIRE(again.has_value());
    for (const auto& x : again->items()) {
        if (stdfs::path(x["path"].str()).filename() != "f.txt") continue;
        auto stale = dt::review_action(db, "owner", "s1", x["path"], Json("accept"), Json(0), Json("stale"), 0, app.data());
        REQUIRE(!stale.has_value());
        CHECK_EQ(stale.error().status, 409);
    }
    REQUIRE(dt::review_action(db, "owner", "s1", n["path"], Json("reject_file"), Json(), Json(), 0, app.data()).has_value());
    CHECK(!present(root / "new.txt"));
    CHECK(!dt::review_action(db, "owner", "s1", Json((root / "unrelated.txt").string()), Json("reject_file"), Json(), Json(), 0,
                             app.data())
               .has_value());
    // Ownership of the conversation is the route's check (_my_chat), covered by routes_ownership_table_two_accounts.
}

TEST(engine_detect_commands_outline_todos) {
    const auto root = fresh("eng-proj");
    const auto data = fresh("eng-data");
    write(root / "package.json", R"({"scripts": {"test": "jest", "lint": "eslint .", "build": "tsc", "evil; rm": "x"}})");
    write(root / "Makefile", "check:\n\ttrue\nbuild:\n\ttrue\n");
    write(root / "Cargo.toml", "[package]\n");
    const Json cmds = dt::detect_commands(root);
    std::map<std::string, Json> by;
    for (const auto& c : cmds.items()) by.emplace(c["kind"].str(), c);
    REQUIRE(by.contains("test"));
    CHECK(by["test"]["argv"] == Json(Json::Array{Json("npm"), Json("run"), Json("test")}));
    CHECK(by["lint"]["argv"] == Json(Json::Array{Json("npm"), Json("run"), Json("lint")}));
    for (const auto& c : cmds.items())
        for (const auto& a : c["argv"].items()) CHECK(a.is_string() && a.str().find(';') == std::string::npos);
    write(root / "m.py", "class A:\n    def f(self):\n        pass  # TODO: tidy\n\nasync def g():\n    pass  # FIXME later\n");
    write(root / "m.ts", "export function a() {}\nconst b = async (x) => x;\nexport interface I {}\nclass K {}\n");
    auto py = dt::outline(root, Json("m.py"), data);
    REQUIRE(py.has_value());
    const Json& s = (*py)["symbols"];
    REQUIRE(s.size() == 3u);
    CHECK_EQ(s[0]["name"].str(), "A");
    CHECK_EQ(s[1]["name"].str(), "f");
    CHECK_EQ(s[1]["line"].int_or(0), 2);
    CHECK_EQ(s[2]["name"].str(), "g");
    CHECK(s[1]["depth"].int_or(0) > s[0]["depth"].int_or(0));
    auto ts = dt::outline(root, Json("m.ts"), data);
    REQUIRE(ts.has_value());
    std::vector<std::string> tn;
    for (const auto& x : (*ts)["symbols"].items()) tn.push_back(x["name"].str());
    CHECK(tn == (std::vector<std::string>{"a", "b", "I", "K"}));
    const Json t = dt::todos(root, data);
    std::set<std::pair<std::string, std::int64_t>> got;
    for (const auto& x : t.items()) got.emplace(x["tag"].str(), x["line"].int_or(0));
    CHECK(got == (std::set<std::pair<std::string, std::int64_t>>{{"TODO", 3}, {"FIXME", 6}}));
}

TEST(engine_parse_summary) {
    auto s = dt::parse_summary("..F\n===== 1 failed, 2 passed, 1 skipped in 0.12s =====", 1);
    CHECK_EQ(s["failed"].int_or(-1), 1);
    CHECK_EQ(s["passed"].int_or(-1), 2);
    CHECK_EQ(s["skipped"].int_or(-1), 1);
    CHECK_EQ(s["runner"].str(), "pytest");
    s = dt::parse_summary("Tests:       1 failed, 4 passed, 5 total\n", 1);
    CHECK_EQ(s["runner"].str(), "jest");
    CHECK_EQ(s["passed"].int_or(-1), 4);
    s = dt::parse_summary("test result: FAILED. 3 passed; 2 failed; 1 ignored", 101);
    CHECK_EQ(s["runner"].str(), "cargo");
    CHECK_EQ(s["failed"].int_or(-1), 2);
    CHECK_EQ(s["skipped"].int_or(-1), 1);
    s = dt::parse_summary("Ran 5 tests in 0.1s\n\nFAILED (failures=1, errors=1)", 1);
    CHECK_EQ(s["runner"].str(), "unittest");
    CHECK_EQ(s["errors"].int_or(-1), 1);
    CHECK_EQ(s["passed"].int_or(-1), 3);
    s = dt::parse_summary("--- FAIL: TestX\nFAIL\tpkg\t0.1s\n", 1);
    CHECK_EQ(s["runner"].str(), "go");
    CHECK_EQ(s["failed"].int_or(-1), 1);
    s = dt::parse_summary("all good", 0);
    CHECK(s["ok"].truthy());
    CHECK(s["runner"].is_null());
}
