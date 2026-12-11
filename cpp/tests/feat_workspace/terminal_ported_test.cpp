// Port of the terminal tests of tests/unit/test_devtools.py (astrala/terminal.py -> feat_workspace terminal.cpp),
// builder port-u3, see cpp/tests/PORTED_UNIT_UI.md (ledger of port-u3): scrub_env, decide / split, and the Runner (argument vector, no
// shell; no secret in the environment; stop; time limit; output cap; a missing program is code 127; ownership).
// terminal.decide takes the rule engine's verdict in C++ (rule matching is the rules engine's, tested there), so the
// Python rule lists become the effect they evaluate to.
#include <chrono>
#include <cstdlib>
#include <thread>

#include "astrala/feat_workspace/terminal.hpp"
#include "astrala/proc/process.hpp"
#include "ws_support.hpp"

using namespace astrala;
using namespace astrala::feat_workspace;
using wstest::World;
namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {

Json wait_done(Runner& r, std::string_view user, std::string_view id, std::chrono::milliseconds limit = 10s) {
    const auto end = std::chrono::steady_clock::now() + limit;
    Json v;
    while (std::chrono::steady_clock::now() < end) {
        auto x = r.view(user, id);
        if (!x) return Json();
        v = *x;
        if (v["done"].bool_or(false)) return v;
        std::this_thread::sleep_for(20ms);
    }
    return v;
}

Runner::StartOptions opts(std::chrono::seconds t, std::size_t max_bytes) {
    Runner::StartOptions o;
    o.timeout = t;
    o.max_bytes = max_bytes;
    return o;
}

}   // namespace

TEST(terminal_ported_scrub_env) {
    const std::vector<std::string> in = {"PATH=/bin", "HOME=/h", "OPENAI_API_KEY=sk-x", "AWS_SECRET_ACCESS_KEY=a", "GITHUB_TOKEN=g",
                                         "MY_PASSWORD=p", "ASTRALA_DATA=/d", "SSH_AUTH_SOCK=/s", "DATABASE_URL=postgres://u:p@h/db",
                                         "PROXY=http://user:pw@proxy:1", "LANG=C"};
    const auto env = proc::Environment::scrubbed(in);
    CHECK(env.get("PATH") == std::optional<std::string>("/bin"));
    CHECK(env.get("HOME") == std::optional<std::string>("/h"));
    CHECK(env.get("LANG") == std::optional<std::string>("C"));
    for (auto k : {"OPENAI_API_KEY", "AWS_SECRET_ACCESS_KEY", "GITHUB_TOKEN", "MY_PASSWORD", "ASTRALA_DATA", "SSH_AUTH_SOCK", "DATABASE_URL",
                   "PROXY"}) {
        const bool gone = !env.get(k).has_value();
        CHECK(gone);
        if (!gone) std::fprintf(stderr, "  kept: %s\n", k);
    }
}

// terminal.scrub_env sets TERM=dumb for the commands the workbench runs (no colour codes in the captured output).
TEST(terminal_ported_runner_sets_term_dumb) {
#if ASTRALA_WINDOWS
    std::fputs("  SKIPPED terminal_ported_runner_sets_term_dumb: runs POSIX programs (/usr/bin/env, sleep, head; not on Windows)\n", stderr);
    return;
#endif
    World w(false, false, "terminal-ported-term");
    Runner r(w.data());
    const fs::path dir = w.scratch() / "term";
    fs::create_directories(dir);
    ::setenv("TERM", "xterm-256color", 1);
    auto id = r.start("u", dir.string(), "env", {"/usr/bin/env"}, opts(10s, 100'000));
    REQUIRE(id.has_value());
    const Json v = wait_done(r, "u", *id);
    ::unsetenv("TERM");
    const std::string out = v["out"].str();
    CHECK(out.find("TERM=dumb\n") != std::string::npos);
}

TEST(terminal_ported_decide_rules_and_modes) {
    CHECK((decide("deny", "", "auto", true) == std::pair<std::string, std::string>{"deny", "deny_rule"}));
    CHECK((decide("", "", "plan", true) == std::pair<std::string, std::string>{"deny", "plan"}));
    CHECK((decide("", "", "ask", false) == std::pair<std::string, std::string>{"confirm", "ask"}));
    CHECK((decide("", "", "ask", true) == std::pair<std::string, std::string>{"run", "confirmed"}));
    CHECK((decide("allow", "", "ask", false) == std::pair<std::string, std::string>{"run", "rule"}));
    CHECK((decide("", "", "auto", false) == std::pair<std::string, std::string>{"run", "auto"}));
    for (const std::string& bad : {std::string(), std::string("   "), std::string("a\0b", 3), std::string("echo 'unterminated")})
        CHECK(!split_command(Json(bad)).has_value());
}

TEST(terminal_ported_runner_argv_no_shell_stop_and_timeout) {
#if ASTRALA_WINDOWS
    std::fputs("  SKIPPED terminal_ported_runner_argv_no_shell_stop_and_timeout: runs POSIX programs (/usr/bin/env, sleep, head; not on Windows)\n", stderr);
    return;
#endif
    World w(false, false, "terminal-ported-runner");
    Runner r(w.data());
    const fs::path root = w.scratch() / "runner";
    fs::create_directories(root);
    ::setenv("OPENAI_API_KEY", "sk-should-not-leak", 1);
    auto argv = split_command(Json("echo hello; touch " + (root / "pwned").string()));
    REQUIRE(argv.has_value());
    auto j = r.start("u", root.string(), "x", *argv, opts(10s, 10'000));
    REQUIRE(j.has_value());
    Json v = wait_done(r, "u", *j);
    CHECK_EQ(v["code"].int_or(-1), std::int64_t{0});
    CHECK(v["out"].str().find("hello;") != std::string::npos);
    CHECK(!fs::exists(root / "pwned"));
    auto e = r.start("u", root.string(), "env", {"env"}, opts(10s, 100'000));
    REQUIRE(e.has_value());
    v = wait_done(r, "u", *e);
    ::unsetenv("OPENAI_API_KEY");
    CHECK(v["out"].str().find("sk-should-not-leak") == std::string::npos);
    CHECK(v["out"].str().find("OPENAI_API_KEY") == std::string::npos);
    auto s = r.start("u", root.string(), "sleep", {"sleep", "30"}, opts(60s, 1000));
    REQUIRE(s.has_value());
    std::this_thread::sleep_for(200ms);
    CHECK(r.stop("u", *s));
    v = wait_done(r, "u", *s, 5s);
    CHECK(v["done"].bool_or(false));
    CHECK(v["stopped"].bool_or(false));
    auto t = r.start("u", root.string(), "sleep", {"sleep", "30"}, opts(1s, 1000));
    REQUIRE(t.has_value());
    v = wait_done(r, "u", *t, 5s);
    CHECK(v["timed_out"].bool_or(false));
    auto big = r.start("u", root.string(), "yes", {"head", "-c", "50000", "/dev/zero"}, opts(10s, 1000));
    REQUIRE(big.has_value());
    v = wait_done(r, "u", *big);
    CHECK(v["truncated"].bool_or(false));
    CHECK(r.output("u", *big).value_or(std::string(5000, 'x')).size() < 1200u);
    auto missing = r.start("u", root.string(), "nope", {"definitely-not-a-command-xyz"}, opts(5s, 1000));
    REQUIRE(missing.has_value());
    v = wait_done(r, "u", *missing);
    CHECK_EQ(v["code"].int_or(-1), std::int64_t{127});
    CHECK(v["error"].truthy());
    CHECK(!r.view("other", *j).has_value());
    CHECK(r.view("u", *j).has_value());
}
