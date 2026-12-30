// Port of tests/ui/test_ui_workbench.py (Playwright) onto the C++ CDP kit (uikit.hpp): the Workbench page on a scratch
// git repository (settings cwd, permission_mode ask): file tree and viewer, search, git hunks and staging of one hunk,
// review of a run's checkpoint with a rejected hunk, the terminal with an Ask-mode confirmation, Settings -> Coding
// tools; phone width in light and dark.
// Deliberate differences: the checkpoint row is written with the sqlite3 C API (Python used the sqlite3 module) and
// SHA-1 comes from the crypto library; git runs through an argument vector with HOME in the repository; the repository
// lives in the suite's scratch folder; screenshots go there too.
#ifdef UI_HAVE_KIT
#include <sqlite3.h>

#include <ctime>

#include "astrala/crypto/hash.hpp"
#include "ui2_support.hpp"

using namespace ui2;

namespace {

struct WbWorld {
    fs::path repo;
    std::unique_ptr<Local> l;
    bool ok = false;
    std::vector<std::string> genv;
    int git(std::vector<std::string> args) {
        std::vector<std::string> argv{"/usr/bin/git", "-C", repo.string(), "-c", "core.hooksPath=/dev/null"};
        argv.insert(argv.end(), args.begin(), args.end());
        return run(argv, nullptr, genv);
    }
    std::string git_out(std::vector<std::string> args) {
        std::vector<std::string> argv{"/usr/bin/git", "-C", repo.string()};
        argv.insert(argv.end(), args.begin(), args.end());
        std::string out;
        (void)run(argv, &out, genv);
        return out;
    }
    WbWorld() {
        repo = fs::weakly_canonical(scratch_root() / "devtools-ui-repo");
        std::error_code ec;
        fs::remove_all(repo, ec);
        fs::create_directories(repo, ec);
        genv = {"PATH=/usr/bin:/bin:/usr/local/bin:/opt/homebrew/bin", "HOME=" + repo.string(), "GIT_CONFIG_NOSYSTEM=1"};
        std::string main_py;
        for (int i = 0; i < 30; ++i) main_py += std::format("value_{} = {}\n", i, i);
        main_py += "def hello():\n    return 1\n";
        std::string notes;
        for (int i = 0; i < 30; ++i) notes += std::format("note {}\n", i);
        bool g = git({"init", "-q", "-b", "main"}) == 0;
        g = g && git({"config", "user.name", "T"}) == 0 && git({"config", "user.email", "t@example.com"}) == 0;
        write_text(repo / "main.py", main_py);
        write_text(repo / "notes.md", notes);
        g = g && git({"add", "-A"}) == 0 && git({"commit", "-q", "-m", "init"}) == 0;
        l = std::make_unique<Local>("devtools-ui", Json::object({{"cwd", repo.string()}, {"permission_mode", "ask"}, {"tools_enabled", false},
                                                                 {"preload_on_open", false}}));
        ok = g && l->start();
    }
};

WbWorld& world() {
    static WbWorld w;
    return w;
}

bool exec_sql(sqlite3* db, const char* sql, const std::vector<std::string>& text, const std::vector<std::pair<int, double>>& reals = {},
              const std::string* blob = nullptr, int blob_at = 0) {
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return false;
    for (std::size_t i = 0; i < text.size(); ++i)
        if (!text[i].empty()) sqlite3_bind_text(st, static_cast<int>(i + 1), text[i].c_str(), -1, SQLITE_TRANSIENT);
    for (const auto& [at, v] : reals) sqlite3_bind_double(st, at, v);
    if (blob != nullptr) sqlite3_bind_blob(st, blob_at, blob->data(), static_cast<int>(blob->size()), SQLITE_TRANSIENT);
    const int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) std::fputs(std::format("  sqlite: {}\n", sqlite3_errmsg(db)).c_str(), stderr);
    return rc == SQLITE_DONE;
}

void confirm(Browser& b, std::string_view label) {
    CHECK(b.click_js(std::format("[...document.querySelectorAll('.scrim .dialog .btn')].filter((e) => e.innerText.includes({})).pop()", js(label))));
}

}   // namespace

TEST(ui_workbench_test_workbench_tree_diff_review_terminal) {
    WbWorld& w = world();
    REQUIRE(w.ok);
    const fs::path& repo = w.repo;
    Browser b;
    REQUIRE(b.ok());
    REQUIRE(b.new_page({.width = 1280, .height = 820}));
    REQUIRE(b.goto_url(w.l->srv.base() + "/#/workbench"));
    // files: tree, viewer with line numbers, search -> open at line
    CHECK(b.click(".wb-node", "main.py", 15s));
    REQUIRE(b.wait_visible(".wb-code .wb-pre code"));
    CHECK(b.inner_text(".wb-pre").contains("value_29"));
    CHECK(b.fill("#wb-search", "def hello"));
    b.press("Enter");
    CHECK(b.click(".wb-hit", "main.py:31"));
    CHECK(b.wait_visible(".wb-band:not([hidden])"));
    // git: two hunks in main.py, stage the second one
    std::string changed;
    for (int i = 0; i < 30; ++i) changed += std::format("value_{} = {}\n", i, i * (i == 1 || i == 26 ? 5 : 1));
    changed += "def hello():\n    return 1\n";
    write_text(repo / "main.py", changed);
    CHECK(b.click(".tabs .tab", "Git"));
    CHECK(b.click(".wb-file-open", "main.py"));
    REQUIRE(b.wait_visible(".wb-stage-hunk"));
    CHECK(uikit::count_is([&] { return b.count(".wb-hunk"); }, 2));
    CHECK(b.click_js("document.querySelectorAll('.wb-stage-hunk')[1]"));
    CHECK(b.wait_js("[...(document.querySelector('.wb-group')?.querySelectorAll('.wb-file') || [])].some((e) => e.innerText.includes('main.py'))"));
    b.wait_ms(300);
    const std::string staged = w.git_out({"diff", "--cached"});
    CHECK(staged.contains("+value_26 = 130") && !staged.contains("value_1 = 5"));
    (void)b.screenshot(shot("workbench-git.png"));
    // review: a run that edited notes.md (two hunks) -> reject the first hunk
    const std::string before = read_text(repo / "notes.md");
    std::string after = before;
    after.replace(after.find("note 2\n"), 7, "NOTE TWO\n");
    after.replace(after.find("note 27\n"), 8, "NOTE 27\n");
    write_text(repo / "notes.md", after);
    {
        sqlite3* db = nullptr;
        REQUIRE(sqlite3_open((w.l->srv.data() / "astrala.db").c_str(), &db) == SQLITE_OK);
        sqlite3_busy_timeout(db, 5000);
        const double t = static_cast<double>(std::time(nullptr));
        CHECK(exec_sql(db, "INSERT INTO sessions(id, title, created, updated, user_id) VALUES ('wb-run','Edit notes',?1,?2,'owner')", {}, {{1, t}, {2, t}}));
        const auto sha = astrala::crypto::sha1(astrala::crypto::as_bytes(after));
        const std::string hex = astrala::crypto::codec::hex_encode(astrala::crypto::ByteView(sha.data(), sha.size()));
        CHECK(exec_sql(db, "INSERT INTO checkpoints(session_id, ts, path, existed, before, after_hash, tool) VALUES ('wb-run',?2,?3,1,?4,?5,'edit_file')",
                       {"", "", (repo / "notes.md").string(), "", hex}, {{2, t}}, &before, 4));
        sqlite3_close(db);
    }
    CHECK(b.click(".tabs .tab", "Review"));
    REQUIRE(b.wait_visible(".wb-reject-hunk"));
    CHECK(uikit::count_is([&] { return b.count(".wb-rfile .wb-hunk"); }, 2));
    CHECK(b.click(".wb-reject-hunk"));
    CHECK(b.wait_js("document.querySelectorAll('.wb-rfile .wb-hunk').length === 1", 10s));
    std::string want = before;
    want.replace(want.find("note 27\n"), 8, "NOTE 27\n");
    CHECK(read_text(repo / "notes.md") == want);
    CHECK(b.click(".seg button", "Side by side"));
    CHECK(b.wait_visible(".wb-sbs"));
    // terminal: echo hello, confirmed in Ask mode
    CHECK(b.click(".tabs .tab", "Terminal"));
    CHECK(b.fill("#wb-cmd", "echo hello"));
    CHECK(b.click("#wb-run"));
    REQUIRE(b.wait_visible(".scrim .dialog"));
    CHECK(b.inner_text(".scrim .dialog").contains("echo hello"));
    confirm(b, "Run");
    CHECK(wait_has_text(b, "#wb-out", "hello"));
    CHECK(wait_has_text(b, ".wb-status", "Exit code 0"));
    (void)b.screenshot(shot("workbench-terminal.png"));
    // Settings -> Coding tools renders and saves
    CHECK(b.click("#rail-settings"));
    CHECK(b.click_js("[...document.querySelectorAll('body *')].find((e) => [...e.childNodes].some((n) => n.nodeType === 3 && n.textContent.trim() === 'Coding tools'))"));
    REQUIRE(b.wait_visible("#dt-save"));
    CHECK(b.fill("#dt-cwd", repo.string()));
    CHECK(b.click("#dt-save"));
    CHECK(wait_text_ci(b, "Coding tools saved."));
    (void)b.screenshot(shot("workbench-settings.png"));
    CHECK(report(b.errors()));
}

namespace {
void phone_width(std::string_view scheme) {
    WbWorld& w = world();
    REQUIRE(w.ok);
    Browser b;
    REQUIRE(b.ok());
    REQUIRE(b.new_page({.width = 390, .height = 844, .scheme = std::string(scheme)}));
    REQUIRE(b.goto_url(w.l->srv.base() + "/#/workbench"));
    REQUIRE(b.wait_visible(".wb-node"));
    CHECK(b.click(".tabs .tab", "Project"));
    CHECK(b.wait_visible(".wb-cmds"));
    (void)b.screenshot(shot(std::format("workbench-phone-{}.png", scheme)));
    CHECK(no_horizontal_overflow(b));
    CHECK(report(b.errors()));
}
}   // namespace

TEST(ui_workbench_test_workbench_phone_width_light) { phone_width("light"); }
TEST(ui_workbench_test_workbench_phone_width_dark) { phone_width("dark"); }
#endif
