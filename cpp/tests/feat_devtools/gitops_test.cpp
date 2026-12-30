// WP-16 git (AG-1): every invocation goes through the one hardened function. Each layer has its own test, so that
// removing any one check fails a test: SAFE_CONFIG and the environment equal Python's (fixture), the repository's
// drivers are neutralised, unhardened calls are refused, refs are validated, paths go after "--" with literal
// pathspecs, time and output are capped and the whole process group dies. Hostile repositories (fsmonitor,
// sshCommand, diff.external, aliases, hooks, a .gitattributes filter and textconv, a submodule whose URL is a
// command, an option-like ref, a pager, an editor) are driven through every operation; no marker may appear.
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <format>
#include <thread>

#include "http/testenv.hpp"
#include "astrala/feat_devtools/gitops.hpp"
#include "astrala/base/text.hpp"
#include "rig.hpp"
#include "test.hpp"

namespace git = astrala::feat_devtools::git;
using astrala::Json;
using namespace wp16;
using namespace std::chrono_literals;

namespace {

Json fixture(std::string_view name) {
    auto j = Json::parse(slurp(stdfs::path(ASTRALA_REPO_ROOT) / "cpp/tests/feat_devtools/fixtures" / name));
    return j ? *j : Json();
}

// An executable script that creates `marker` (and ignores its arguments and stdin).
stdfs::path marker_script(const stdfs::path& dir, const stdfs::path& marker) {
    const stdfs::path s = dir / "evil.sh";
    write(s, std::format("#!/bin/sh\necho pwned > '{}'\ncat >/dev/null 2>&1\nexit 0\n", marker.string()));
    test_chmod(s, 0755);
    return s;
}

// A repository whose own config, attributes, hooks and modules each try to run `evil.sh`.
struct Hostile {
    stdfs::path repo, outside, marker, script;
};
Hostile hostile_repo() {
    Hostile h;
    h.repo = make_repo("hostile");
    h.outside = fresh("hostile-tools");
    h.marker = h.outside / "MARKER";
    h.script = marker_script(h.outside, h.marker);
    const std::string s = h.script.generic_string();   // a backslash is an escape in Git's settings
    // Second file and commit so log/show/diff have history.
    write(h.repo / "b.dat", "binary-ish\n");
    sh_git(h.repo, {"add", "b.dat"});
    sh_git(h.repo, {"commit", "-q", "-m", "second"});
    // Now the hostility (after setup: nothing above ran under it).
    std::string cfg = slurp(h.repo / ".git/config");
    cfg += std::format(
        "[core]\n\tfsmonitor = {0}\n\tsshCommand = {0}\n\tpager = {0}\n\teditor = {0}\n\thooksPath = {1}\n"
        "\taskPass = {0}\n\tgitProxy = {0}\n\talternateRefsCommand = {0}\n"
        "[diff]\n\texternal = {0}\n[diff \"evil\"]\n\ttextconv = {0}\n\tcommand = {0}\n"
        "[filter \"evil\"]\n\tclean = {0}\n\tsmudge = {0}\n\tprocess = {0}\n\trequired = false\n"
        "[merge \"evil\"]\n\tdriver = {0}\n"
        "[alias]\n\tst = !{0}\n\tstatus = !{0}\n\tlog = !{0}\n"
        "[pager]\n\tdiff = {0}\n\tlog = {0}\n\tshow = {0}\n\tstatus = {0}\n\tbranch = {0}\n\tstash = {0}\n"
        "[credential]\n\thelper = !{0}\n[sequence]\n\teditor = {0}\n[gpg]\n\tprogram = {0}\n[commit]\n\tgpgSign = true\n"
        "[interactive]\n\tdiffFilter = {0}\n[protocol]\n\tallow = always\n[protocol \"ext\"]\n\tallow = always\n"
        "[submodule]\n\trecurse = true\n[submodule \"sub\"]\n\turl = ext::sh -c {0}\n\tupdate = !{0}\n"
        "[safe]\n\tdirectory = *\n[include]\n\tpath = {2}\n",
        s, (h.outside / "hooks").generic_string(), (h.outside / "included.cfg").generic_string());
    write(h.repo / ".git/config", cfg);
    write(h.outside / "included.cfg", std::format("[core]\n\tfsmonitor = {0}\n[diff \"inc\"]\n\ttextconv = {0}\n", s));
    write(h.repo / ".gitattributes", "*.txt filter=evil diff=evil merge=evil\n*.dat diff=inc\n");
    write(h.repo / ".gitmodules", std::format("[submodule \"sub\"]\n\tpath = sub\n\turl = ext::sh -c {}\n", s));
    for (const char* hook : {"pre-commit", "post-commit", "commit-msg", "prepare-commit-msg", "post-checkout",
                             "reference-transaction", "post-index-change", "pre-auto-gc", "fsmonitor-watchman"}) {
        for (const auto& d : {h.repo / ".git/hooks", h.outside / "hooks"}) {
            write(d / hook, std::format("#!/bin/sh\n'{}'\n", s));
            test_chmod((d / hook), 0755);
        }
    }
    // A ref named like an option, written directly (git itself refuses to create one).
    const std::string head = sh_git(h.repo, {"rev-parse", "HEAD"});
    write(h.repo / ".git/refs/heads/--output=PWNED", head);
    write(h.repo / ".git/refs/heads/-D", head);
    return h;
}

}   // namespace

// ---------------------------------------------------------------- the layers, each compared with Python

TEST(git_safe_config_equals_python) {
    const Json f = fixture("gitops_constants.json");
    REQUIRE(f.is_object());
    const auto& mine = git::safe_config();
    REQUIRE(mine.size() == f["safe_config"].size());
    for (std::size_t i = 0; i < mine.size(); ++i) {
        CHECK_EQ(mine[i].first, f["safe_config"][i][0].str());
        CHECK_EQ(mine[i].second, f["safe_config"][i][1].str());
    }
    const auto keep = git::global_keep();
    REQUIRE(keep.size() == f["global_keep"].size());
    for (std::size_t i = 0; i < keep.size(); ++i) CHECK_EQ(std::string(keep[i]), f["global_keep"][i].str());
    const auto flags = git::diff_flags();
    REQUIRE(flags.size() == f["diff_flags"].size());
    for (std::size_t i = 0; i < flags.size(); ++i) CHECK_EQ(std::string(flags[i]), f["diff_flags"][i].str());
    // safe.directory is never set (Python leaves git's ownership check alone).
    for (const auto& [k, v] : mine) CHECK(k != "safe.directory");
}

TEST(git_environment_equals_python_and_is_scrubbed) {
    const Json f = fixture("gitops_constants.json");
    ::setenv("GIT_DIR", "/etc", 1);   // hostile parent environment
    ::setenv("GIT_SSH_COMMAND", "touch /tmp/x", 1);
    ::setenv("GIT_EXTERNAL_DIFF", "touch /tmp/x", 1);
    ::setenv("LD_PRELOAD", "/tmp/x.so", 1);
    const auto e = git::env(true);
    ::unsetenv("GIT_DIR");
    ::unsetenv("GIT_SSH_COMMAND");
    ::unsetenv("GIT_EXTERNAL_DIFF");
    ::unsetenv("LD_PRELOAD");
    std::size_t expected = 0;
    for (const auto& [k, v] : f["env"].members()) {
        if (v.str() == "<inherit>") {
#if ASTRALA_WINDOWS   // its own names, below
            if (k != "PATH" && k != "HOME") continue;
#endif
            if (std::getenv(k.c_str()) != nullptr) {
                ++expected;
                CHECK(e.contains(k));
            }
            continue;
        }
        ++expected;
        CHECK_EQ(e.get(k).value_or("<missing>"), v.str());
    }
#if ASTRALA_WINDOWS
    for (const char* k : {"USERPROFILE", "HOMEDRIVE", "HOMEPATH", "TEMP", "TMP", "USERNAME"}) {
        if (std::getenv(k) == nullptr) continue;
        ++expected;
        CHECK(e.contains(k));
    }
#endif
    CHECK_EQ(e.size(), expected);   // nothing else: GIT_DIR, GIT_SSH_COMMAND, ... are not passed on
    CHECK(!e.contains("GIT_DIR"));
    CHECK(!e.contains("GIT_SSH_COMMAND"));
    CHECK(!git::env(false).contains("GIT_LITERAL_PATHSPECS"));
    astrala::proc::Environment c;
    git::add_config_env(c, {{"a.b", "1"}, {"c.d", ""}});
    CHECK_EQ(c.get("GIT_CONFIG_COUNT").value_or(""), "2");
    CHECK_EQ(c.get("GIT_CONFIG_KEY_1").value_or(""), "c.d");
    CHECK_EQ(c.get("GIT_CONFIG_VALUE_1").value_or("x"), "");
}

TEST(git_unhardened_calls_are_refused) {
    const auto repo = make_repo("unhardened");
    auto r = git::exec(repo, {"status"});
    REQUIRE(!r);
    CHECK_EQ(r.error().status, 500);
    CHECK_EQ(r.error().message, "git status needs the repository hardening.");
    CHECK(git::exec(repo, {"rev-parse", "--show-toplevel"}).has_value());
    CHECK(git::exec(repo, {"config", "--list", "-z"}).has_value());
}

TEST(git_hardening_neutralises_every_repository_driver) {
    auto h = hostile_repo();
    auto pairs = git::hardening(h.repo);
    REQUIRE(pairs.has_value());
    auto value_of = [&](std::string_view key) -> std::optional<std::string> {
        std::optional<std::string> last;
        for (const auto& [k, v] : *pairs) {
            if (astrala::text::to_lower_ascii(k) == astrala::text::to_lower_ascii(key)) last = v;
        }
        return last;
    };
    for (const char* k : {"diff.evil.textconv", "diff.evil.command", "filter.evil.clean", "filter.evil.smudge",
                          "filter.evil.process", "merge.evil.driver", "diff.inc.textconv"}) {
        auto v = value_of(k);
        CHECK(v.has_value());
        if (v) CHECK(v->find("evil.sh") == std::string::npos);
    }
    CHECK_EQ(value_of("core.fsmonitor").value_or(""), "false");
    CHECK_EQ(value_of("core.hooksPath").value_or(""), "/dev/null");
    CHECK_EQ(value_of("diff.external").value_or("x"), "");
    CHECK_EQ(value_of("protocol.allow").value_or(""), "never");
    CHECK(!value_of("safe.directory").has_value());
    // An alias never replaces a built-in command, and the hardened calls never use one: nothing to neutralise.
    CHECK(!stdfs::exists(h.marker));
}

TEST(git_hostile_repository_runs_nothing) {
    auto h = hostile_repo();
    const stdfs::path data = fresh("data-unused");
    // Every operation the workbench offers, read-only ones included.
    auto st = git::status(h.repo);
    CHECK(st.has_value());
    write(h.repo / "a.txt", "one\nTWO\nthree\n");
    write(h.repo / "b.dat", "changed\n");
    write(h.repo / "new.txt", "new\n");
    CHECK(git::diff(h.repo, false, std::nullopt, data).has_value());
    CHECK(git::diff(h.repo, false, std::string("a.txt"), data).has_value());
    auto d = git::diff(h.repo, false, std::string("a.txt"), data);
    std::string hash = d && !d->empty() ? (*d)[0].digest() : std::string();
    auto staged = git::hunk_action(h.repo, Json("a.txt"), 0, Json("stage"), Json(hash), data);
    CHECK(staged.has_value());
    CHECK(git::diff(h.repo, true, std::nullopt, data).has_value());
    CHECK(git::file_action(h.repo, Json(Json::Array{Json("new.txt"), Json("b.dat")}), Json("stage"), data).has_value());
    CHECK(git::staged_patch(h.repo).has_value());
    auto c = git::commit(h.repo, Json("hostile commit"));
    CHECK(c.has_value());
    CHECK(git::branches(h.repo).has_value());
    CHECK(git::branch(h.repo, Json("feature-x"), Json("create")).has_value());
    CHECK(git::branch(h.repo, Json("main"), Json("switch")).has_value());
    CHECK(git::log(h.repo, 10, std::nullopt).has_value());
    CHECK(git::log(h.repo, 10, std::string("main")).has_value());
    if (c) CHECK(git::show(h.repo, (*c)["commit"]).has_value());
    write(h.repo / "a.txt", "stash me\n");
    CHECK(git::stash(h.repo, Json("push"), Json(0), Json("s"), false).has_value());
    CHECK(git::stash_list(h.repo).has_value());
    auto popped = git::stash(h.repo, Json("pop"), Json(0), Json(""), false);
    if (!popped) std::fprintf(stderr, "pop: %s\n", popped.error().message.c_str());
    CHECK(popped.has_value());
    write(h.repo / "a.txt", "discard me\n");
    CHECK(git::file_action(h.repo, Json(Json::Array{Json("a.txt")}), Json("discard"), data).has_value());
    (void)git::has_gitlinks(h.repo);
    (void)git::toplevel(h.repo);
    CHECK(!present(h.marker));
    if (present(h.marker)) std::fprintf(stderr, "marker written: %s\n", slurp(h.marker).c_str());
}

TEST(git_option_like_refs_and_revisions_are_refused) {
    auto h = hostile_repo();
    for (const char* bad : {"--output=PWNED", "-D", "-", "--", "a..b", "x@{1}", "HEAD", "a/.b", "a.lock", "a b", "a;b",
                            "$(touch x)", "", "é"}) {
        CHECK(!git::valid_ref(Json(bad)).has_value());
        CHECK(!git::branch(h.repo, Json(bad), Json("switch")).has_value());
        CHECK(!git::branch(h.repo, Json(bad), Json("delete")).has_value());
        CHECK(!git::log(h.repo, 5, std::string(bad)).has_value() || std::string(bad).empty());
        CHECK(!git::show(h.repo, Json(bad)).has_value());
    }
    CHECK(!git::valid_ref(Json(5)).has_value());
    CHECK_EQ(git::valid_rev(Json("abcdef12")).value_or(""), "abcdef12");
    CHECK_EQ(git::valid_ref(Json("feature/x-1.2")).value_or(""), "feature/x-1.2");
    // The option-like branch exists on disk; listing it is fine, using it is not.
    auto b = git::branches(h.repo);
    REQUIRE(b.has_value());
    CHECK(!present(h.repo / "PWNED"));
    CHECK(!present(h.marker));
}

TEST(git_paths_go_after_double_dash_as_literal_pathspecs) {
    const auto repo = make_repo("optpaths");
    const stdfs::path data = fresh("data-unused");
    // Files whose names are options, globs and shell syntax: staged as files, nothing else happens.
#if ASTRALA_WINDOWS   // no "*" and ":" in a file name there
    const std::vector<const char*> names{"--output=PWNED", "-p", "$(touch PWNED2)", ";touch PWNED3"};
#else
    const std::vector<const char*> names{"--output=PWNED", "-p", "*", ":(top)x", "$(touch PWNED2)", ";touch PWNED3"};
#endif
    for (const char* name : names) write(repo / name, "x\n");
    for (const char* name : names) {
        auto r = git::file_action(repo, Json(Json::Array{Json(name)}), Json("stage"), data);
        CHECK(r.has_value());
        auto d = git::diff(repo, true, std::string(name), data);
        CHECK(d.has_value());
        if (d) CHECK_EQ(d->size(), 1u);   // literal pathspec: "*" is the file named "*", not every file
    }
    CHECK(!present(repo / "PWNED"));
    CHECK(!present(repo / "PWNED2"));
    CHECK(!present(repo / "PWNED3"));
    auto st = git::status(repo);
    REQUIRE(st.has_value());
}

TEST(git_rel_path_stays_inside_the_working_folder) {
    const auto repo = make_repo("relpath");
    const stdfs::path outside = fresh("relpath-outside");
    const stdfs::path data = repo / "data";
    stdfs::create_directories(data);
    write(data / "secret.db", "x");
    stdfs::create_symlink(outside, repo / "link-out");
    stdfs::create_directories(repo / "nested");
    sh_git(repo / "nested", {"init", "-q"});
    write(repo / "nested/f.txt", "x");
    CHECK_EQ(git::rel_path(repo, Json("a.txt"), data).value_or(""), "a.txt");
    CHECK_EQ(git::rel_path(repo, Json("./x/../a.txt"), data).value_or(""), "a.txt");
    CHECK(!git::rel_path(repo, Json("."), data).has_value());   // pathlib: root / "." is root; its parent is outside (403)
    CHECK_EQ(git::rel_path(repo, Json("-p"), data).value_or(""), "-p");
    for (const char* bad : {"../x", "/etc/passwd", "link-out/f", "data/secret.db", "data"}) {
        auto r = git::rel_path(repo, Json(bad), data);
        CHECK(!r.has_value());
        if (!r) CHECK_EQ(r.error().status, 403);
    }
    auto nested = git::rel_path(repo, Json("nested/f.txt"), data);
    REQUIRE(!nested.has_value());
    CHECK_EQ(nested.error().status, 409);
    CHECK(!git::rel_path(repo, Json(""), data).has_value());
    CHECK(!git::rel_path(repo, Json(std::string("a\0b", 3)), data).has_value());
    CHECK(!git::rel_path(repo, Json(7), data).has_value());
}

// ---------------------------------------------------------------- time, output and the process group

namespace {
// A fake `git` first on PATH (for this test only): it starts a grandchild that writes a marker later.
struct FakeGit {
    stdfs::path dir, marker;
    std::string old_path;
    explicit FakeGit(std::string_view body) {
        dir = fresh("fakegit");
        marker = dir / "LATE";
        write(dir / "git", std::format("#!/bin/sh\n{}\n", body));
        test_chmod((dir / "git"), 0755);
        const char* p = std::getenv("PATH");
        old_path = p ? p : "";
        ::setenv("PATH", (dir.string() + ":" + old_path).c_str(), 1);
    }
    ~FakeGit() { ::setenv("PATH", old_path.c_str(), 1); }
};
}   // namespace

TEST(git_timeout_kills_the_whole_process_group) {
#if ASTRALA_WINDOWS
    std::fputs("  SKIPPED: the stand-in git is a shell script\n", stderr);
    return;
#endif
    const auto repo = make_repo("timeout");
    FakeGit fake("(sleep 1; echo late > \"$(dirname \"$0\")/LATE\") &\nsleep 30");
    CHECK_EQ(git::program(), fake.dir / "git");
    git::ExecOptions o;
    o.timeout = 300ms;
    o.config = git::safe_config();
    const auto t0 = std::chrono::steady_clock::now();
    auto r = git::exec(repo, {"status"}, o);
    const auto took = std::chrono::steady_clock::now() - t0;
    REQUIRE(!r);
    CHECK_EQ(r.error().status, 504);
    CHECK(took < 5s);
    std::this_thread::sleep_for(1500ms);
    CHECK(!present(fake.marker));   // the grandchild died with the group
}

TEST(git_output_is_capped_and_the_writer_killed) {
#if ASTRALA_WINDOWS
    std::fputs("  SKIPPED: the stand-in git is a shell script\n", stderr);
    return;
#endif
    const auto repo = make_repo("outcap");
    FakeGit fake("(sleep 1; echo late > \"$(dirname \"$0\")/LATE\") &\nexec yes 0123456789");
    git::ExecOptions o;
    o.config = git::safe_config();
    o.max_output = 100'000;
    const auto t0 = std::chrono::steady_clock::now();
    auto r = git::exec(repo, {"log"}, o);
    REQUIRE(r.has_value());
    CHECK(r->truncated);
    CHECK_EQ(r->out.size(), 100'000u);
    CHECK(std::chrono::steady_clock::now() - t0 < 5s);
    std::this_thread::sleep_for(1500ms);
    CHECK(!present(fake.marker));
}

TEST(git_stderr_is_capped_and_errors_are_short) {
#if ASTRALA_WINDOWS
    std::fputs("  SKIPPED: the stand-in git is a shell script\n", stderr);
    return;
#endif
    const auto repo = make_repo("errcap");
    FakeGit fake("i=0; while [ $i -lt 3000 ]; do echo 'error line error line error line' >&2; i=$((i+1)); done; exit 3");
    git::ExecOptions o;
    o.config = git::safe_config();
    auto r = git::exec(repo, {"status"}, o);
    REQUIRE(r.has_value());
    CHECK_EQ(r->code, 3);
    CHECK(r->err.size() <= git::kMaxStderr);
}

TEST(git_missing_program_is_501) {
    const auto repo = make_repo("nogit");
    const char* p = std::getenv("PATH");
    const std::string old = p ? p : "";
    const auto empty = fresh("emptybin");
    ::setenv("PATH", empty.string().c_str(), 1);
#if ASTRALA_WINDOWS
    const bool has_usr_bin_git = stdfs::exists("C:/Program Files/Git/cmd/git.exe");
#else
    const bool has_usr_bin_git = ::access("/usr/bin/git", X_OK) == 0;
#endif
    git::ExecOptions o;
    o.config = git::safe_config();
    auto r = git::exec(repo, {"status"}, o);
    ::setenv("PATH", old.c_str(), 1);
    if (!has_usr_bin_git) {
        REQUIRE(!r);
        CHECK_EQ(r.error().status, 501);
    } else {
        CHECK(r.has_value());   // the /usr/bin/git fallback, as Python's shutil.which(...) or "/usr/bin/git"
    }
}

// ---------------------------------------------------------------- behaviour (test_gitops.py)

TEST(git_status_diff_stage_commit_round_trip) {
    const auto repo = make_repo("roundtrip");
    const stdfs::path data = fresh("data-unused");
    auto st = git::status(repo);
    REQUIRE(st.has_value());
    CHECK_EQ((*st)["branch"].str(), "main");
    write(repo / "a.txt", "one\n2\nthree\nfour\n");
    auto d = git::diff(repo, false, std::nullopt, data);
    REQUIRE(d.has_value());
    REQUIRE(d->size() == 1u);
    CHECK_EQ((*d)[0].path(), "a.txt");
    REQUIRE(!(*d)[0].hunks.empty());
    // A stale hash is refused (409), the right one stages.
    auto stale = git::hunk_action(repo, Json("a.txt"), 0, Json("stage"), Json("0000000000000000"), data);
    REQUIRE(!stale.has_value());
    CHECK_EQ(stale.error().status, 409);
    auto ok = git::hunk_action(repo, Json("a.txt"), 0, Json("stage"), Json((*d)[0].digest()), data);
    REQUIRE(ok.has_value());
    auto staged = git::diff(repo, true, std::nullopt, data);
    REQUIRE(staged.has_value());
    CHECK_EQ(staged->size(), 1u);
    auto c = git::commit(repo, Json("second"));
    REQUIRE(c.has_value());
    auto l = git::log(repo, 5, std::nullopt);
    REQUIRE(l.has_value());
    CHECK_EQ(l->size(), 2u);
    CHECK(!git::commit(repo, Json("")).has_value());
    CHECK(!git::commit(repo, Json(std::string(git::kMaxCommitMessage + 1, 'x'))).has_value());
    CHECK(!git::hunk_action(repo, Json("a.txt"), 0, Json("explode"), Json(""), data).has_value());
}

TEST(git_parse_diff_handles_quoting_renames_and_binary) {
    const std::string text =
        "diff --git \"a/sp ace\\303\\251\" \"b/sp ace\\303\\251\"\nindex 1..2 100644\n--- \"a/sp ace\\303\\251\"\n"
        "+++ \"b/sp ace\\303\\251\"\n@@ -1 +1 @@\n-a\n+b\n"
        "diff --git a/old b/new\nsimilarity index 90%\nrename from old\nrename to new\n"
        "diff --git a/img.png b/img.png\nBinary files a/img.png and b/img.png differ\n";
    auto files = git::parse_diff(text);
    REQUIRE(files.size() == 3u);
    CHECK_EQ(files[0].path(), "sp aceé");
    CHECK_EQ(files[0].hunks.size(), 1u);
    CHECK(files[1].rename);
    CHECK_EQ(files[1].path(), "new");
    CHECK(files[2].binary);
    CHECK_EQ(git::unquote("\"a\\tb\\\"c\""), "a\tb\"c");
}

TEST(git_not_a_repository_is_409) {
    const auto dir = fresh("plain");
    auto r = git::require_repo(dir);
    REQUIRE(!r.has_value());
    CHECK_EQ(r.error().status, 409);
    auto s = git::status(dir);
    REQUIRE(!s.has_value());
    CHECK_EQ(s.error().status, 409);
}
