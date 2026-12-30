// WP-16 port of tests/security/test_round5_exec.py, devtools parts: EXEC-4 (a driver whose name contains "=",
// a nested repository's own config), EXEC-11 (git output read up to the cap; the review line budget).
#include <chrono>
#include <format>

#include "astrala/feat_devtools/devtools.hpp"
#include "astrala/feat_devtools/gitops.hpp"
#include "astrala/proc/process.hpp"
#include "rig.hpp"
#include "test.hpp"

namespace git = astrala::feat_devtools::git;
namespace dt = astrala::feat_devtools;
using astrala::Json;
using namespace wp16;
using namespace std::chrono_literals;

namespace {
bool has_pair(const git::ConfigPairs& pairs, std::string_view k, std::string_view v) {
    for (const auto& [a, b] : pairs)
        if (a == k && b == v) return true;
    return false;
}
// Plain git (NOT hardened), for the control steps only, inside scratch.
void plain_git(const stdfs::path& cwd, std::vector<std::string> args) {
    astrala::proc::SpawnOptions o;
    o.argv = {git::program().string()};
    o.argv.insert(o.argv.end(), args.begin(), args.end());
    o.env = astrala::proc::Environment::from_parent({"PATH", "HOME"});
    o.env.set("GIT_CONFIG_NOSYSTEM", "1").set("GIT_AUTHOR_NAME", "T").set("GIT_AUTHOR_EMAIL", "t@example.invalid")
        .set("GIT_COMMITTER_NAME", "T").set("GIT_COMMITTER_EMAIL", "t@example.invalid");
    o.cwd = cwd;
    (void)astrala::proc::run_capture(std::move(o), {});
}
}   // namespace

TEST(exec4_driver_name_with_equals_sign) {
    const auto repo = make_repo("eq");
    write(repo / "f.txt", "one\n");
    sh_git(repo, {"add", "f.txt"});
    sh_git(repo, {"commit", "-qm", "f"});
    const auto mark = repo.parent_path() / std::format("MARK_eq_{}", repo.filename().string());
    write(repo / ".gitattributes", "*.txt filter=a=b diff=c=d merge=e=f\n");
    std::string cfg = slurp(repo / ".git/config");
    const std::string m = mark.generic_string();
    cfg += std::format("[filter \"a=b\"]\n\tclean = \"touch {0}; cat\"\n\tsmudge = \"touch {0}; cat\"\n\tprocess = \"touch {0}; cat\"\n"
                       "[diff \"c=d\"]\n\ttextconv = \"touch {0}; cat\"\n\tcommand = \"touch {0}; true\"\n"
                       "[merge \"e=f\"]\n\tdriver = \"touch {0}; true\"\n[filter \"with space.and.dots\"]\n\tclean = \"touch {0}; cat\"\n",
                       m);
    write(repo / ".git/config", cfg);
    write(repo / "f.txt", "two\n");
    plain_git(repo, {"diff"});
    REQUIRE(present(mark));   // otherwise this test proves nothing
    stdfs::remove(mark);
    auto pairs = git::hardening(repo);
    REQUIRE(pairs.has_value());
    CHECK(has_pair(*pairs, "filter.a=b.clean", ""));
    CHECK(has_pair(*pairs, "diff.c=d.textconv", "cat"));
    CHECK(has_pair(*pairs, "merge.e=f.driver", "false"));
    CHECK(has_pair(*pairs, "filter.with space.and.dots.clean", ""));
    const auto data = fresh("eq-data");
    CHECK(git::status(repo).has_value());
    auto d = git::diff(repo, false, std::nullopt, data);
    REQUIRE(d.has_value());
    REQUIRE(!d->empty());
    CHECK_EQ((*d)[0].path(), "f.txt");
    CHECK(git::file_action(repo, Json(Json::Array{Json("f.txt"), Json(".gitattributes")}), Json("stage"), data).has_value());
    CHECK(git::diff(repo, true, std::nullopt, data).has_value());
    CHECK(git::staged_patch(repo).has_value());
    CHECK(git::file_action(repo, Json(Json::Array{Json("f.txt")}), Json("unstage"), data).has_value());
    CHECK(git::file_action(repo, Json(Json::Array{Json("f.txt")}), Json("discard"), data).has_value());
    CHECK(git::log(repo, 50, std::nullopt).has_value());
    CHECK(!present(mark));
}

TEST(exec4_nested_repository_config_never_runs) {
    const auto repo = make_repo("outer");
    const auto mark = repo.parent_path() / std::format("MARK_sub_{}", repo.filename().string());
    const auto inner = repo / "vendor";
    stdfs::create_directories(inner);
    plain_git(inner, {"init", "-q", "-b", "main"});
    write(inner / "x.txt", "one\n");
    plain_git(inner, {"add", "x.txt"});
    plain_git(inner, {"commit", "-qm", "c"});
    write(inner / ".gitattributes", "*.txt filter=inner\n");
    plain_git(inner, {"config", "filter.inner.clean", std::format("touch {}; cat", mark.generic_string())});
    plain_git(repo, {"add", "vendor"});
    plain_git(repo, {"commit", "-qm", "gitlink"});
    write(inner / "x.txt", "two\n");
    write(repo / "f.txt", "two\n");
    plain_git(repo, {"status"});
    REQUIRE(present(mark));
    stdfs::remove(mark);
    const auto data = fresh("outer-data");
    auto st = git::status(repo);
    REQUIRE(st.has_value());
    REQUIRE((*st)["files"].size() == 1u);
    CHECK_EQ((*st)["files"][0]["path"].str(), "f.txt");
    CHECK(git::diff(repo, false, std::nullopt, data).has_value());
    CHECK(git::file_action(repo, Json(Json::Array{Json("f.txt")}), Json("stage"), data).has_value());
    CHECK(git::diff(repo, true, std::nullopt, data).has_value());
    CHECK(git::staged_patch(repo).has_value());
    CHECK(git::file_action(repo, Json(Json::Array{Json("f.txt")}), Json("unstage"), data).has_value());
    for (bool untracked : {false, true}) {
        auto s = git::stash(repo, Json("push"), Json(0), Json("s"), untracked);
        REQUIRE(!s.has_value());
        CHECK(s.error().message.find("nested repositories") != std::string::npos);
    }
    CHECK(git::log(repo, 50, std::nullopt).has_value());
    CHECK(git::branch(repo, Json("side"), Json("create")).has_value());
    CHECK(git::branch(repo, Json("main"), Json("switch")).has_value());
    CHECK(git::file_action(repo, Json(Json::Array{Json("f.txt")}), Json("stage"), data).has_value());
    auto c = git::commit(repo, Json("m"));
    REQUIRE(c.has_value());
    CHECK(git::show(repo, (*c)["commit"]).has_value());
    write(repo / "f.txt", "three\n");
    CHECK(git::file_action(repo, Json(Json::Array{Json("f.txt")}), Json("discard"), data).has_value());
    CHECK(!present(mark));
    for (const char* p : {"vendor", "vendor/x.txt", "vendor/.gitattributes"}) {
        auto f = git::file_action(repo, Json(Json::Array{Json(p)}), Json("stage"), data);
        REQUIRE(!f.has_value());
        CHECK(f.error().message.find("nested repository") != std::string::npos);
        auto d = git::diff(repo, false, std::string(p), data);
        REQUIRE(!d.has_value());
        CHECK(d.error().message.find("nested repository") != std::string::npos);
    }
    CHECK(!present(mark));
    auto in = git::status(inner);
    REQUIRE(in.has_value());
    CHECK((*in)["files"].size() > 0u);
    CHECK(!present(mark));
}

TEST(exec11_git_output_read_up_to_the_cap) {
    const auto repo = make_repo("big");
    const std::string line = std::string(99, 'x') + "\n";
    std::string big;
    big.reserve(line.size() * 300'000);
    for (int i = 0; i < 300'000; ++i) big += line;
    write(repo / "big.txt", big);
    sh_git(repo, {"add", "big.txt"});
    sh_git(repo, {"commit", "-qm", "big"});
    std::string other;
    const std::string yline = std::string(99, 'y') + "\n";
    for (int i = 0; i < 600'000; ++i) other += yline;
    write(repo / "big.txt", other);
    git::ExecOptions o;
    o.config = git::hardening(repo).value();
    o.max_output = 2'000'000;
    std::vector<std::string> argv = {"--no-pager", "--literal-pathspecs", "diff"};
    for (auto f : git::diff_flags()) argv.emplace_back(f);
    argv.emplace_back("--");
    const auto t0 = std::chrono::steady_clock::now();
    auto r = git::exec(repo, argv, o);
    REQUIRE(r.has_value());
    CHECK(r->truncated);
    CHECK_EQ(r->out.size(), 2'000'000u);
    CHECK(std::chrono::steady_clock::now() - t0 < git::kTimeout);
    auto files = git::diff(repo, false, std::nullopt, fresh("big-data"));
    REQUIRE(files.has_value());
    REQUIRE(!files->empty());
    CHECK_EQ((*files)[0].path(), "big.txt");
}

TEST(exec11_review_line_budget) {
    std::string base, cur;
    for (std::size_t i = 0; i < dt::kReviewMaxLines + 5; ++i) {
        base += std::format("line {}\n", i);
        cur += std::format("other {}\n", i);
    }
    const auto t0 = std::chrono::steady_clock::now();
    CHECK(dt::too_large(base, std::string("x\n")));
    CHECK(dt::too_large(std::nullopt, cur));
    std::string small;
    for (int i = 0; i < 100; ++i) small += "a\n";
    CHECK(!dt::too_large(small, std::string("b\n")));
    auto th = dt::text_hunks(base, cur);
    REQUIRE(!th.has_value());
    CHECK(th.error().message.find("whole") != std::string::npos);
    CHECK(!dt::render_hunks(base, cur).has_value());
    CHECK(!dt::apply_hunk(base, cur, 0).has_value());
    CHECK(!dt::revert_hunk(base, cur, 0).has_value());
    CHECK(dt::unified(base, cur, "a.txt").find("accept or reject this file as a whole") != std::string::npos);
    CHECK(std::chrono::steady_clock::now() - t0 < 2s);
    auto small_h = dt::render_hunks("a\nb\n", "a\nc\n");
    REQUIRE(small_h.has_value());
    CHECK_EQ((*small_h)[0]["added"].int_or(0), 1);
}
