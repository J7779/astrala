// Port of the assertions of tests/unit/test_gitops.py (astrala/gitops.py -> feat_devtools git) that gitops_test.cpp
// does not make, builder port-u3, see cpp/tests/PORTED_UNIT_UI.md (ledger of port-u3): one hunk staged / unstaged / discarded with the
// exact index and working-tree bytes (LF, CRLF, no newline at end of file), renames and binary files are whole-file
// only, a removed line that looks like a header stays in its hunk, commit / branch / log / show / stash, the "not a
// Git repository" text, the full hostile ref list, and literal pathspec magic. Repositories are made with the test
// rig's plain git (setup only); every operation under test goes through the hardened git.
#include <unistd.h>

#include <format>
#include <set>

#include "astrala/feat_devtools/gitops.hpp"
#include "rig.hpp"
#include "test.hpp"

namespace git = astrala::feat_devtools::git;
using astrala::Json;
using namespace wp16;

namespace {

std::string lines(std::string_view nl, int changed_a = 0, int changed_b = 0) {
    std::string out;
    for (int i = 1; i <= 40; ++i) {
        if (i == changed_a || i == changed_b) out += std::format("CHANGED {}", i);
        else out += std::format("line {}", i);
        out += nl;
    }
    return out;
}

void commit_all(const stdfs::path& repo) {
    sh_git(repo, {"add", "-A"});
    sh_git(repo, {"commit", "-q", "--no-verify", "-m", "c"});
}

std::string index_blob(const stdfs::path& repo, const std::string& path) { return sh_git(repo, {"show", ":" + path}); }

// two_change: base committed, lines 3 and 36 changed in the working tree.
std::pair<std::string, std::string> two_change(const stdfs::path& repo, const std::string& name, std::string_view nl) {
    const std::string base = lines(nl);
    write(repo / name, base);
    commit_all(repo);
    const std::string cur = lines(nl, 3, 36);
    write(repo / name, cur);
    return {base, cur};
}

std::string replace(std::string s, std::string_view from, std::string_view to) {
    const auto at = s.find(from);
    if (at != std::string::npos) s.replace(at, from.size(), to);
    return s;
}

Json arr(std::initializer_list<const char*> xs) {
    Json a = Json::array();
    for (const char* x : xs) a.push_back(Json(x));
    return a;
}

}   // namespace

TEST(gitops_ported_stage_unstage_discard_one_hunk) {
    const auto repo = make_repo("p-hunks");
    const auto data = fresh("p-hunks-data");
    const auto [base, cur] = two_change(repo, "f.txt", "\n");
    auto files = git::diff(repo, false, std::nullopt, data);
    REQUIRE(files.has_value() && files->size() == 1u);
    REQUIRE((*files)[0].hunks.size() == 2u);
    CHECK_EQ((*files)[0].path(), std::string("f.txt"));
    REQUIRE(git::hunk_action(repo, Json("f.txt"), 1, Json("stage"), Json((*files)[0].digest()), data).has_value());
    auto staged = git::diff(repo, true, std::nullopt, data);
    REQUIRE(staged.has_value() && staged->size() == 1u);
    CHECK_EQ((*staged)[0].hunks.size(), 1u);
    CHECK((*staged)[0].text().find("+CHANGED 36") != std::string::npos);
    CHECK(index_blob(repo, "f.txt") == replace(base, "line 36\n", "CHANGED 36\n"));
    CHECK_EQ((*git::diff(repo, false, std::nullopt, data))[0].hunks.size(), 1u);
    REQUIRE(git::hunk_action(repo, Json("f.txt"), 0, Json("unstage"), Json(), data).has_value());
    CHECK(index_blob(repo, "f.txt") == base);
    CHECK(git::diff(repo, true, std::nullopt, data)->empty());
    const std::string h = (*git::diff(repo, false, std::nullopt, data))[0].digest();
    REQUIRE(git::hunk_action(repo, Json("f.txt"), 0, Json("discard"), Json(h), data).has_value());
    CHECK(slurp(repo / "f.txt") == replace(base, "line 36\n", "CHANGED 36\n"));
    auto stale = git::hunk_action(repo, Json("f.txt"), 0, Json("stage"), Json("stale-hash"), data);
    REQUIRE(!stale.has_value());
    CHECK_EQ(stale.error().status, 409);
}

TEST(gitops_ported_crlf_round_trip) {
    const auto repo = make_repo("p-crlf");
    const auto data = fresh("p-crlf-data");
    const auto [base, cur] = two_change(repo, "w.txt", "\r\n");
    auto f = git::diff(repo, false, std::nullopt, data);
    REQUIRE(f.has_value() && f->size() == 1u);
    for (const auto& hk : (*f)[0].hunks)
        for (const auto& ln : hk.lines)
            if (!ln.empty() && (ln[0] == '+' || ln[0] == '-' || ln[0] == ' ')) CHECK(ln.ends_with("\r"));
    REQUIRE(git::hunk_action(repo, Json("w.txt"), 0, Json("stage"), Json((*f)[0].digest()), data).has_value());
    CHECK(index_blob(repo, "w.txt") == replace(base, "line 3\r\n", "CHANGED 3\r\n"));
    REQUIRE(git::hunk_action(repo, Json("w.txt"), 0, Json("discard"), Json(), data).has_value());
    CHECK(slurp(repo / "w.txt") == replace(base, "line 3\r\n", "CHANGED 3\r\n"));
}

TEST(gitops_ported_no_newline_at_eof) {
    const auto repo = make_repo("p-nonl");
    const auto data = fresh("p-nonl-data");
    write(repo / "n.txt", "a\nb\nc");
    commit_all(repo);
    write(repo / "n.txt", "a\nb\nC");
    auto f = git::diff(repo, false, std::nullopt, data);
    REQUIRE(f.has_value() && f->size() == 1u && !(*f)[0].hunks.empty());
    bool marker = false;
    for (const auto& ln : (*f)[0].hunks[0].lines) marker = marker || ln.starts_with("\\ No newline");
    CHECK(marker);
    REQUIRE(git::hunk_action(repo, Json("n.txt"), 0, Json("stage"), Json((*f)[0].digest()), data).has_value());
    CHECK(index_blob(repo, "n.txt") == "a\nb\nC");
    REQUIRE(git::hunk_action(repo, Json("n.txt"), 0, Json("unstage"), Json(), data).has_value());
    REQUIRE(git::hunk_action(repo, Json("n.txt"), 0, Json("discard"), Json(), data).has_value());
    CHECK(slurp(repo / "n.txt") == "a\nb\nc");
}

TEST(gitops_ported_rename_and_binary_are_whole_file) {
    const auto repo = make_repo("p-rename");
    const auto data = fresh("p-rename-data");
    std::string bin, bin2;
    for (int i = 0; i < 50; ++i) {
        bin += std::string("\x00\x01\x02", 3);
        bin2 += std::string("\x00\x09\x02", 3);
    }
    write(repo / "old.txt", lines("\n"));
    write(repo / "img.bin", bin);
    commit_all(repo);
    sh_git(repo, {"mv", "old.txt", "new.txt"});
    write(repo / "img.bin", bin2);
    sh_git(repo, {"add", "-A"});
    auto files = git::diff(repo, true, std::nullopt, data);
    REQUIRE(files.has_value());
    const git::FileDiff* renamed = nullptr;
    const git::FileDiff* binary = nullptr;
    for (const auto& f : *files) {
        if (f.path() == "new.txt") renamed = &f;
        if (f.path() == "img.bin") binary = &f;
    }
    REQUIRE(renamed != nullptr && binary != nullptr);
    CHECK(renamed->rename);
    CHECK(renamed->old_path == std::optional<std::string>("old.txt"));
    CHECK(binary->binary);
    CHECK(!renamed->hunk_patch(0).has_value());
    CHECK(!binary->hunk_patch(0).has_value());
    auto st = git::status(repo);
    REQUIRE(st.has_value());
    Json row;
    for (const auto& f : (*st)["files"].items())
        if (f["path"].str() == "new.txt") row = f;
    CHECK_EQ(row["orig"].str(), std::string("old.txt"));
    CHECK_EQ(row["x"].str(), std::string("R"));
    REQUIRE(git::file_action(repo, arr({"img.bin"}), Json("unstage"), data).has_value());
    REQUIRE(git::file_action(repo, arr({"img.bin"}), Json("discard"), data).has_value());
    CHECK(slurp(repo / "img.bin") == bin);
}

TEST(gitops_ported_quoted_paths_parse) {
    const std::string text =
        "diff --git \"a/sp ace\\tx\" \"b/sp ace\\tx\"\nindex 1..2 100644\n--- \"a/sp ace\\tx\"\n+++ \"b/sp ace\\tx\"\n@@ -1 +1 @@\n-a\n+b\n";
    auto f = git::parse_diff(text);
    REQUIRE(f.size() == 1u);
    CHECK_EQ(f[0].path(), std::string("sp ace\tx"));
    REQUIRE(f[0].hunks.size() == 1u);
    CHECK((f[0].hunks[0].lines == std::vector<std::string>{"-a", "+b"}));
    const std::string t2 = "diff --git a/x b/x\n--- a/x\n+++ b/x\n@@ -1,2 +1 @@\n--- not a header\n keep\n";
    auto f2 = git::parse_diff(t2);
    REQUIRE(f2.size() == 1u && f2[0].hunks.size() == 1u);
    CHECK((f2[0].hunks[0].lines == std::vector<std::string>{"--- not a header", " keep"}));
}

TEST(gitops_ported_commit_branch_log_show_stash) {
    const auto repo = make_repo("p-commit");
    const auto data = fresh("p-commit-data");
    write(repo / "b.txt", "one\n");
    REQUIRE(git::file_action(repo, arr({"b.txt"}), Json("stage"), data).has_value());
    auto c = git::commit(repo, Json("first: add b"));
    REQUIRE(c.has_value());
    CHECK_EQ((*git::log(repo, 10, std::nullopt))[0]["subject"].str(), std::string("first: add b"));
    auto shown = git::show(repo, (*c)["commit"]);
    REQUIRE(shown.has_value());
    CHECK_EQ((*shown)["files"][0]["path"].str(), std::string("b.txt"));
    REQUIRE(git::branch(repo, Json("feature/x"), Json("create")).has_value());
    CHECK_EQ((*git::status(repo))["branch"].str(), std::string("feature/x"));
    REQUIRE(git::branch(repo, Json("main"), Json("switch")).has_value());
    std::set<std::string> names;
    for (const auto& b : (*git::branches(repo))["branches"].items()) names.insert(b["name"].str());
    CHECK((names == std::set<std::string>{"main", "feature/x"}));
    write(repo / "b.txt", "two\n");
    REQUIRE(git::stash(repo, Json("push"), Json(0), Json("wip"), false).has_value());
    CHECK(slurp(repo / "b.txt") == "one\n");
    auto list = git::stash_list(repo);
    REQUIRE(list.has_value() && list->size() == 1u);
    CHECK((*list)[0]["message"].str().ends_with("wip"));
    auto popped = git::stash(repo, Json("pop"), Json(0), Json(""), false);
    if (!popped) std::fprintf(stderr, "  stash pop: %s\n", popped.error().message.c_str());
    REQUIRE(popped.has_value());
    CHECK(slurp(repo / "b.txt") == "two\n");
    CHECK_EQ(git::stash_list(repo)->size(), 0u);
    CHECK(!git::stash(repo, Json("drop"), Json(5), Json(""), false).has_value());
    CHECK(!git::commit(repo, Json("   ")).has_value());
}

TEST(gitops_ported_not_a_repository_text) {
    // Outside any repository (the scratch folders live inside this checkout), as Python's tmp_path is.
    const stdfs::path dir = stdfs::temp_directory_path() / std::format("astrala-port-u3-plain-{}", ::getpid());
    stdfs::create_directories(dir);
    auto s = git::status(dir);
    REQUIRE(!s.has_value());
    CHECK_EQ(s.error().status, 409);
    CHECK(s.error().message.find("not a Git repository") != std::string::npos);
    if (s.error().message.find("not a Git repository") == std::string::npos) std::fprintf(stderr, "  message: %s\n", s.error().message.c_str());
    std::error_code ec;
    stdfs::remove_all(dir, ec);
}

TEST(gitops_ported_hostile_refs) {
    const auto repo = make_repo("p-refs");
    const std::vector<Json> bad = {Json("-x"), Json("--upload-pack=touch"), Json("--output=/tmp/x"), Json("a..b"), Json("a b"),
                                   Json("x.lock"), Json("a@{1}"), Json("HEAD"), Json("a//b"), Json("a/"), Json(".hidden"),
                                   Json("a/.b"), Json(""), Json(std::string(200, 'x')), Json("a\nb"), Json("a;b"), Json("$(x)"),
                                   Json(), Json(5)};
    for (const auto& b : bad) {
        CHECK(!git::valid_ref(b).has_value());
        CHECK(!git::branch(repo, b, Json("create")).has_value());
        if (b.truthy() && b.is_string()) CHECK(!git::log(repo, 5, b.str()).has_value());   // an empty rev is the current branch
    }
}

TEST(gitops_ported_hostile_paths) {
    const auto repo = make_repo("p-paths");
    const auto data = fresh("p-paths-data");
    CHECK(!git::rel_path(repo, Json("sub/../../x"), data).has_value());
    write(repo / "a.txt", "b\n");
    auto d = git::diff(repo, false, std::string(":(glob)*"), data);   // pathspec magic is literal: no file has that name
#if ASTRALA_WINDOWS   // ':' and '*' cannot be in a file name there: refused before Git sees it
    CHECK(!d.has_value() || d->empty());
#else
    REQUIRE(d.has_value());
    CHECK(d->empty());
#endif
}
