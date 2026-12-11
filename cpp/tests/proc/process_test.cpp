// Process, Environment, LineReader and run_capture with real child processes.
// Ported behaviour: tests/unit/test_imagegen.py test_child_env_has_no_secrets, tests/security/test_round5_exec.py
// test_exec12_run_command_environment_has_no_credentials, tools.py run_command (head/tail cap, timeout kills).
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <unistd.h>

#include <atomic>
#include <thread>

#include "common.hpp"

using namespace astrala::proc;
using namespace std::chrono_literals;
using proctest::py;

TEST(echo_reads_one_line_and_exits_zero) {
    SpawnOptions o;
    o.argv = {"/bin/echo", "hello", "world"};
    o.out = Stdio::pipe();
    auto p = Process::spawn(o);
    REQUIRE(p.has_value());
    CHECK(p->pid() > 0);
    CHECK_EQ(p->pgid(), p->pid());
    LineReader r(p->take_stdout());
    auto line = r.next(5s);
    REQUIRE(line && *line);
    CHECK_EQ((*line)->text, std::string("hello world"));
    auto end = r.next(5s);
    CHECK(end && !*end);
    const auto st = p->wait();
    CHECK(st.success());
    CHECK_EQ(st.returncode(), 0);
    CHECK(p->peak_rss().has_value());
}

TEST(relative_and_missing_executables_are_refused) {
    SpawnOptions o;
    o.argv = {"echo", "x"};
    auto p = Process::spawn(o);
    REQUIRE(!p);
    CHECK_EQ(p.error().code, std::string("invalid"));
    o.argv = {"/nonexistent/bin/tool"};
    auto q = Process::spawn(o);
    REQUIRE(!q);
    CHECK_EQ(q.error().code, std::string("not_found"));
    o.argv = {"bin/echo"};
    o.lookup = Lookup::path_lookup;
    CHECK(!Process::spawn(o));    // a name with '/' must be absolute even with lookup
}

TEST(path_lookup_uses_only_absolute_path_entries) {
    // An executable named "echo" in the working directory must not be found through "." or an empty entry.
    const auto dir = proctest::scratch() / "pathdir";
    std::filesystem::create_directories(dir);
    const auto fake = dir / "echo";
    std::filesystem::copy_file("/bin/echo", fake, std::filesystem::copy_options::overwrite_existing);
    std::error_code ec;
    const auto old = std::filesystem::current_path();
    std::filesystem::current_path(dir);
    auto r1 = resolve_executable("echo", Lookup::path_lookup, ".::relative/dir");
    CHECK(!r1);
    auto r2 = resolve_executable("echo", Lookup::path_lookup, ".:/bin");
    REQUIRE(r2.has_value());
    CHECK_EQ(r2->string(), std::string("/bin/echo"));
    std::filesystem::current_path(old);
    auto r3 = resolve_executable("echo", Lookup::absolute_only, "/bin");
    CHECK(!r3);

    SpawnOptions o;
    o.argv = {"echo", "found"};
    o.lookup = Lookup::path_lookup;
    o.env.set("PATH", "/usr/bin:/bin");
    o.out = Stdio::pipe();
    auto p = Process::spawn(o);
    REQUIRE(p.has_value());
    CHECK_EQ(proctest::read_all(p->take_stdout()), std::string("found\n"));
    CHECK(p->wait().success());
    std::filesystem::remove_all(dir, ec);
}

TEST(nul_bytes_and_bad_environment_are_refused) {
    SpawnOptions o;
    o.argv = {"/bin/echo", std::string("a\0b", 3)};
    auto p = Process::spawn(o);
    REQUIRE(!p);
    CHECK_EQ(p.error().code, std::string("invalid"));
    SpawnOptions e;
    e.argv = {"/bin/echo"};
    e.env.set("BAD=NAME", "x");
    CHECK(e.env.error().has_value());
    CHECK(!Process::spawn(e));
    Environment env;
    env.set("", "x");
    CHECK(env.error().has_value());
    Environment env2;
    env2.set("OK", std::string("a\0b", 3));
    CHECK(env2.error().has_value());
    CHECK_EQ(env2.size(), std::size_t{0});
}

TEST(is_safe_argument_rules) {
    CHECK(is_safe_argument("model.gguf"));
    CHECK(is_safe_argument("a prompt with spaces; and $(symbols) `x` | & > <"));
    CHECK(is_safe_argument("Grüße 日本語"));
    CHECK(!is_safe_argument("-rf"));
    CHECK(!is_safe_argument("--output=/etc/passwd"));
    CHECK(is_safe_argument("-5", {.allow_leading_dash = true}));
    CHECK(!is_safe_argument(""));
    CHECK(is_safe_argument("", {.allow_empty = true}));
    CHECK(!is_safe_argument(std::string("a\0b", 3)));
    CHECK(!is_safe_argument("line\nbreak"));
    CHECK(!is_safe_argument("esc\x1b[0m"));
    CHECK(is_safe_argument("tab\there"));
    CHECK(!is_safe_argument("\xff\xfe"));
    CHECK(!is_safe_argument("\xc0\xaf"));            // overlong '/'
    CHECK(!is_safe_argument("\xed\xa0\x80"));        // surrogate
    CHECK(!is_safe_argument(std::string(70000, 'a')));
    CHECK(is_safe_argument(std::string(100, 'a'), {.max_bytes = 100}));
}

TEST(argument_injection_reaches_the_child_literally) {
    const auto marker = proctest::scratch() / "injected";
    std::error_code ec;
    std::filesystem::remove(marker, ec);
    const std::vector<std::string> hostile = {"; touch " + marker.string(), "$(touch " + marker.string() + ")",
                                              "`touch " + marker.string() + "`", "| touch x", "&& touch x", "*",
                                              "$HOME", "'quoted'", "\"dq\""};
    SpawnOptions o;
    o.argv = {"/bin/echo"};
    for (const auto& h : hostile) o.argv.push_back(h);
    o.out = Stdio::pipe();
    auto p = Process::spawn(o);
    REQUIRE(p.has_value());
    const auto out = proctest::read_all(p->take_stdout());
    CHECK(p->wait().success());
    std::string expect;
    for (std::size_t i = 0; i < hostile.size(); ++i) expect += (i ? " " : "") + hostile[i];
    CHECK_EQ(out, expect + "\n");
    CHECK(!std::filesystem::exists(marker));
}

TEST(stdin_pipe_round_trip_through_cat) {
    SpawnOptions o;
    o.argv = {"/bin/cat"};
    o.in = Stdio::pipe();
    o.out = Stdio::pipe();
    auto p = Process::spawn(o);
    REQUIRE(p.has_value());
    {
        UniqueFd in = p->take_stdin();
        CHECK(write_all(in.get(), "one\ntwo\n", 5s).has_value());
    }   // closed: cat sees EOF
    CHECK_EQ(proctest::read_all(p->take_stdout()), std::string("one\ntwo\n"));
    CHECK(p->wait().success());
    CHECK(!p->take_stdin().valid());   // each end can be taken once
}

TEST(write_to_a_dead_reader_fails_without_sigpipe) {
    SpawnOptions o;
    o.argv = {"/usr/bin/true"};
    o.in = Stdio::pipe();
    auto p = Process::spawn(o);
    REQUIRE(p.has_value());
    UniqueFd in = p->take_stdin();
    (void)p->wait();
    const std::string big(1 << 20, 'z');
    auto st = write_all(in.get(), big, 5s);
    CHECK(!st);
    if (!st) CHECK_EQ(st.error().code, std::string("io"));
}

TEST(exit_codes_and_signals) {
    auto p = Process::spawn(py({"exit", "3"}));
    REQUIRE(p.has_value());
    auto st = p->wait();
    CHECK(st.exited);
    CHECK_EQ(st.code, 3);
    CHECK_EQ(st.returncode(), 3);
    SpawnOptions o;
    o.argv = {"/bin/sleep", "30"};
    auto s = Process::spawn(o);
    REQUIRE(s.has_value());
    CHECK(s->running());
    CHECK(s->signal(SIGKILL).has_value());
    const auto ks = s->wait();
    CHECK(!ks.exited);
    CHECK_EQ(ks.signal, SIGKILL);
    CHECK_EQ(ks.returncode(), -SIGKILL);
    CHECK(s->signal(SIGTERM).has_value());   // after reaping: no signal is sent, no error
}

TEST(wait_for_times_out_then_stop_terminates) {
    SpawnOptions o;
    o.argv = {"/bin/sleep", "30"};
    auto p = Process::spawn(o);
    REQUIRE(p.has_value());
    const auto t0 = std::chrono::steady_clock::now();
    auto w = p->wait_for(200ms);
    REQUIRE(!w);
    CHECK_EQ(w.error().code, std::string("timeout"));
    CHECK(std::chrono::steady_clock::now() - t0 < 2s);
    const auto st = p->stop(2s);
    CHECK_EQ(st.signal, SIGTERM);
    CHECK(!pid_alive(p->pid()));
}

TEST(child_ignoring_sigterm_is_killed_after_the_grace) {
    auto o = py({"ignore_term"});
    o.out = Stdio::pipe();
    auto p = Process::spawn(o);
    REQUIRE(p.has_value());
    LineReader r(p->take_stdout());
    auto ready = r.next(30s);
    REQUIRE(ready && *ready);
    const auto t0 = std::chrono::steady_clock::now();
    const auto st = p->stop(300ms);
    const auto took = std::chrono::steady_clock::now() - t0;
    CHECK_EQ(st.signal, SIGKILL);
    CHECK(took >= 250ms);
    CHECK(took < 5s);
}

TEST(signals_start_at_their_defaults_in_the_child) {
    ::signal(SIGTERM, SIG_IGN);   // the parent ignores SIGTERM: the child must not inherit that
    auto o = py({"sigmask"});
    o.out = Stdio::pipe();
    auto p = Process::spawn(o);
    ::signal(SIGTERM, SIG_DFL);
    REQUIRE(p.has_value());
    CHECK_EQ(proctest::read_all(p->take_stdout()), std::string("True True\n"));
    (void)p->wait();
}

TEST(grandchildren_die_when_the_leader_exits) {
    auto o = py({"fork_exit"});
    o.out = Stdio::pipe();
    auto p = Process::spawn(o);
    REQUIRE(p.has_value());
    LineReader r(p->take_stdout());
    auto line = r.next(30s);
    REQUIRE(line && *line);
    const auto pids = proctest::parse_pids((*line)->text);
    REQUIRE(pids.size() == 3);
    const auto st = p->wait();
    CHECK(st.success());
    for (const pid_t g : pids) CHECK(proctest::gone_within(g, 5s));
}

TEST(stop_kills_grandchildren_that_ignore_sigterm) {
    auto o = py({"fork_stay"});
    o.out = Stdio::pipe();
    auto p = Process::spawn(o);
    REQUIRE(p.has_value());
    LineReader r(p->take_stdout());
    auto line = r.next(30s);
    REQUIRE(line && *line);
    const auto pids = proctest::parse_pids((*line)->text);
    REQUIRE(pids.size() == 3);
    const auto st = p->stop(300ms);
    CHECK_EQ(st.signal, SIGKILL);
    for (const pid_t g : pids) CHECK(proctest::gone_within(g, 5s));
}

TEST(kill_tree_finds_grandchildren_that_left_the_group) {
    auto o = py({"fork_setsid"});
    o.out = Stdio::pipe();
    auto p = Process::spawn(o);
    REQUIRE(p.has_value());
    LineReader r(p->take_stdout());
    auto line = r.next(30s);
    REQUIRE(line && *line);
    const auto pids = proctest::parse_pids((*line)->text);
    REQUIRE(pids.size() == 3);
    std::this_thread::sleep_for(300ms);   // the grandchildren call setsid() right after the fork
    for (const pid_t g : pids) CHECK(::getpgid(g) != p->pgid());
    (void)p->stop(200ms);
    for (const pid_t g : pids) {
        const bool gone = proctest::gone_within(g, 5s);
        CHECK(gone);
        if (!gone) ::kill(g, SIGKILL);
    }
}

TEST(child_closing_stdout_but_living_on) {
    auto o = py({"close_stdout"});
    o.out = Stdio::pipe();
    auto p = Process::spawn(o);
    REQUIRE(p.has_value());
    LineReader r(p->take_stdout());
    auto a = r.next(30s);
    REQUIRE(a && *a);
    CHECK_EQ((*a)->text, std::string("bye"));
    auto b = r.next(10s);
    CHECK(b && !*b);   // EOF although the child still runs
    CHECK(p->running());
    const auto st = p->stop(2s);
    CHECK_EQ(st.signal, SIGTERM);
}

TEST(one_endless_line_is_cut_and_memory_stays_bounded) {
    auto o = py({"flood_line"});
    o.out = Stdio::pipe();
    auto p = Process::spawn(o);
    REQUIRE(p.has_value());
    LineReader r(p->take_stdout(), {.max_line = 1 << 20, .max_total = 32 << 20, .split_on_cr = false});
    auto first = r.next(30s);
    REQUIRE(first && *first);
    CHECK((*first)->truncated);
    CHECK_EQ((*first)->text.size(), std::size_t{1} << 20);
    astrala::Result<std::optional<Line>> last = std::optional<Line>();
    while (true) {
        last = r.next(30s);
        if (!last) break;
        REQUIRE(last->has_value());
        CHECK((*last)->truncated);
    }
    CHECK_EQ(last.error().code, std::string("limit"));
    CHECK(r.total_bytes() > (32u << 20));
    CHECK(r.total_bytes() < (32u << 20) + kReadChunk + 1);
    (void)p->stop(1s);
}

TEST(flood_of_lines_is_stopped_by_the_total_cap) {
    auto o = py({"flood_lines"});
    o.out = Stdio::pipe();
    auto p = Process::spawn(o);
    REQUIRE(p.has_value());
    LineReader r(p->take_stdout(), {.max_line = 4096, .max_total = 8 << 20, .split_on_cr = false});
    std::size_t lines = 0;
    while (true) {
        auto l = r.next(30s);
        if (!l) {
            CHECK_EQ(l.error().code, std::string("limit"));
            break;
        }
        REQUIRE(*l);
        ++lines;
    }
    CHECK(lines > 1000);
    auto again = r.next(1s);   // stays failed
    CHECK(!again);
    (void)p->stop(1s);
}

TEST(line_reader_splits_cr_and_returns_the_unterminated_last_line) {
    auto o = py({"cr"});
    o.out = Stdio::pipe();
    auto p = Process::spawn(o);
    REQUIRE(p.has_value());
    LineReader r(p->take_stdout(), {.max_line = 100, .max_total = 0, .split_on_cr = true});
    std::vector<std::string> got;
    while (true) {
        auto l = r.next(30s);
        REQUIRE(l.has_value());
        if (!*l) break;
        got.push_back((*l)->text);
    }
    const std::vector<std::string> want = {"a", "b", "c", "", "last"};
    CHECK(got == want);
    (void)p->wait();
}

TEST(line_reader_timeout_and_stop_token) {
    SpawnOptions o;
    o.argv = {"/bin/sleep", "30"};
    o.out = Stdio::pipe();
    auto p = Process::spawn(o);
    REQUIRE(p.has_value());
    LineReader r(p->take_stdout());
    auto t = r.next(100ms);
    REQUIRE(!t);
    CHECK_EQ(t.error().code, std::string("timeout"));
    std::stop_source src;
    std::jthread stopper([&] {
        std::this_thread::sleep_for(100ms);
        src.request_stop();
    });
    const auto t0 = std::chrono::steady_clock::now();
    auto c = r.next(kForever, src.get_token());
    REQUIRE(!c);
    CHECK_EQ(c.error().code, std::string("cancelled"));
    CHECK(std::chrono::steady_clock::now() - t0 < 2s);
    (void)p->stop(1s);
}

TEST(environment_scrubbing_proven_by_the_child) {
    for (const char* k : {"OPENAI_API_KEY", "ASTRALA_SESSION_SECRET", "ANTHROPIC_API_KEY", "HF_TOKEN", "MY_DB_PASSWORD"}) {
        ::setenv(k, (std::string("CANARY-ENV-") + k).c_str(), 1);
    }
    ::setenv("DATABASE_MIRROR", "postgres://user:CANARY-ENV-URL@db.example/x", 1);
    ::setenv("EXEC12_PLAIN", "visible", 1);
    const auto run_env = [](Environment env) {
        auto o = py({"env"});
        o.env = std::move(env);
        o.out = Stdio::pipe();
        auto p = Process::spawn(o);
        if (!p) return std::string("spawn failed");
        auto out = proctest::read_all(p->take_stdout());
        (void)p->wait();
        return out;
    };
    const auto cmd = run_env(Environment::command());
    CHECK(cmd.find("CANARY-ENV") == std::string::npos);
    CHECK(cmd.find("EXEC12_PLAIN=visible") != std::string::npos);
    CHECK(cmd.find(std::string("HOME=") + ::getenv("HOME")) != std::string::npos);
    CHECK(cmd.find("PATH=") != std::string::npos);
    CHECK(cmd.find("PAGER=cat") != std::string::npos);
    const auto eng = run_env(Environment::engine());
    CHECK(eng.find("CANARY-ENV") == std::string::npos);
    CHECK(eng.find("EXEC12_PLAIN") == std::string::npos);
    CHECK(eng.find("PATH=") != std::string::npos);
    // an allow-list naming a secret still drops it; an explicit set() passes it (convert.py HF_TOKEN)
    auto allowed = Environment::from_parent({"HF_TOKEN", "OPENAI_API_KEY", "DATABASE_MIRROR", "EXEC12_PLAIN"});
    CHECK(!allowed.contains("HF_TOKEN"));
    CHECK(!allowed.contains("DATABASE_MIRROR"));
    CHECK(allowed.contains("EXEC12_PLAIN"));
    allowed.set("HF_TOKEN", "explicit");
    const auto exp = run_env(allowed.harden_for_models());
    CHECK(exp.find("HF_TOKEN=explicit") != std::string::npos);
    CHECK(exp.find("TORCH_FORCE_WEIGHTS_ONLY_LOAD=1") != std::string::npos);
    CHECK(exp.find("HF_HUB_DISABLE_IMPLICIT_TOKEN=1") != std::string::npos);
    for (const char* k : {"OPENAI_API_KEY", "ASTRALA_SESSION_SECRET", "ANTHROPIC_API_KEY", "HF_TOKEN", "MY_DB_PASSWORD",
                          "DATABASE_MIRROR", "EXEC12_PLAIN"}) {
        ::unsetenv(k);
    }
}

TEST(secret_detection_rules_match_terminal_py) {
    CHECK(env_name_looks_secret("OPENAI_API_KEY"));
    CHECK(env_name_looks_secret("my_token"));
    CHECK(env_name_looks_secret("TERM_SESSION_ID"));
    CHECK(env_name_looks_secret("SSL_CERT_FILE"));
    CHECK(!env_name_looks_secret("PATH"));
    CHECK(env_name_has_secret_prefix("pg_host"));
    CHECK(env_name_has_secret_prefix("ASTRALA_DATA"));
    CHECK(!env_name_has_secret_prefix("HOME"));
    CHECK(env_value_has_url_credentials("postgres://u:p@h/db"));
    CHECK(env_value_has_url_credentials("x https://a:b@c"));
    CHECK(!env_value_has_url_credentials("https://example.com/a:b@c"));
    CHECK(!env_value_has_url_credentials("https://user@host"));
    CHECK(!env_value_has_url_credentials("https://a: b@c"));
    const std::vector<std::string> entries = {"A=1", "GH_TOKEN=x", "URL=http://u:p@h", "CI=0", "noequals"};
    const auto env = Environment::scrubbed(entries);
    CHECK(env.contains("A"));
    CHECK(!env.contains("GH_TOKEN"));
    CHECK(!env.contains("URL"));
    CHECK_EQ(env.get("CI").value_or(""), std::string("0"));
    CHECK_EQ(env.get("TERM").value_or(""), std::string("dumb"));
    CHECK_EQ(Environment::scrubbed({}).get("CI").value_or(""), std::string("1"));
}

TEST(no_descriptor_of_the_parent_leaks_into_the_child) {
    const int opened = ::open("/dev/null", O_RDONLY);   // deliberately without O_CLOEXEC
    REQUIRE(opened >= 0);
    const int leaky = ::dup2(opened, 200);   // a number the child would not reuse for its own listing
    ::close(opened);
    REQUIRE(leaky == 200);
    auto o = py({"fds"});
    o.out = Stdio::pipe();
    auto p = Process::spawn(o);
    REQUIRE(p.has_value());
    const auto fds = proctest::parse_pids(proctest::read_all(p->take_stdout()));
    (void)p->wait();
    ::close(leaky);
    // 0, 1, 2 and the descriptor Python opened to list /dev/fd
    CHECK(fds.size() <= 4);
    for (const auto fd : fds) CHECK(fd != leaky);
}

TEST(working_directory_and_file_streams) {
    const auto dir = std::filesystem::canonical(proctest::scratch());
    const auto log = dir / "out.log";
    std::error_code ec;
    std::filesystem::remove(log, ec);
    SpawnOptions o;
    o.argv = {"/bin/pwd"};
    o.cwd = dir;
    o.out = Stdio::file(log);
    auto p = Process::spawn(o);
    REQUIRE(p.has_value());
    CHECK(p->wait().success());
    auto o2 = py({"stderr"});
    o2.out = Stdio::file(log, true);
    o2.err = Stdio::to_stdout();
    auto q = Process::spawn(o2);
    REQUIRE(q.has_value());
    CHECK(q->wait().success());
    std::string content;
    {
        LineReader r(UniqueFd(::open(log.c_str(), O_RDONLY | O_CLOEXEC)));
        while (auto l = r.next(1s)) {
            if (!*l) break;
            content += (*l)->text + "\n";
        }
    }
    CHECK_EQ(content, dir.string() + "\nout\nerr\n");
    CHECK_EQ(std::filesystem::status(log).permissions() & std::filesystem::perms::all, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
    SpawnOptions bad;
    bad.argv = {"/bin/pwd"};
    bad.cwd = dir / "missing-dir";
    auto b = Process::spawn(bad);
    REQUIRE(!b);
    CHECK_EQ(b.error().code, std::string("invalid"));
    SpawnOptions bad2;
    bad2.argv = {"/bin/pwd"};
    bad2.in = Stdio::to_stdout();
    CHECK(!Process::spawn(bad2));
    std::filesystem::remove(log, ec);
}

TEST(resource_limits_through_the_trampoline) {
    auto o = py({"limits"});
    o.limits.cpu_seconds = 7;
    o.limits.file_bytes = 1 << 20;
    o.limits.open_files = 64;
    o.limits.no_core_dumps = true;
    o.out = Stdio::pipe();
    auto p = Process::spawn(o);
    REQUIRE(p.has_value());
    const auto out = proctest::read_all(p->take_stdout());
    CHECK(p->wait().success());
    CHECK(out.find("RLIMIT_CPU=7,8") != std::string::npos);
    CHECK(out.find("RLIMIT_FSIZE=1048576,1048576") != std::string::npos);
    CHECK(out.find("RLIMIT_NOFILE=64,64") != std::string::npos);
    CHECK(out.find("RLIMIT_CORE=0,0") != std::string::npos);
    SpawnOptions bad = py({"limits"});
    bad.limits.cpu_seconds = 1;
    bad.trampoline = "relative/tramp";
    CHECK(!Process::spawn(bad));
}

TEST(run_capture_keeps_head_and_tail) {
    auto r = run_capture(py({"bytes", "100000"}), {.timeout = 30s, .head_bytes = 20000, .tail_bytes = 10000, .stdin_data = {}});
    REQUIRE(r.has_value());
    CHECK(r->status.success());
    CHECK_EQ(r->total_bytes, std::size_t{100000});
    CHECK_EQ(r->head.size(), std::size_t{20000});
    CHECK_EQ(r->tail.size(), std::size_t{10000});
    CHECK_EQ(r->omitted_bytes, std::size_t{70000});
    CHECK(!r->timed_out);
    SpawnOptions cat;
    cat.argv = {"/bin/cat"};
    auto c = run_capture(cat, {.timeout = 10s, .head_bytes = 100, .tail_bytes = 100, .stdin_data = "fed via stdin"});
    REQUIRE(c.has_value());
    CHECK_EQ(c->head, std::string("fed via stdin"));
}

TEST(run_capture_timeout_and_cancel_kill_the_group) {
    auto o = py({"fork_stay"});
    const auto t0 = std::chrono::steady_clock::now();
    auto r = run_capture(o, {.timeout = 1500ms, .head_bytes = 1000, .tail_bytes = 0, .stdin_data = {}});
    REQUIRE(r.has_value());
    CHECK(r->timed_out);
    CHECK_EQ(r->status.signal, SIGKILL);
    CHECK(std::chrono::steady_clock::now() - t0 < 8s);
    for (const pid_t g : proctest::parse_pids(r->head)) CHECK(proctest::gone_within(g, 5s));
    std::stop_source src;
    std::jthread stopper([&] {
        std::this_thread::sleep_for(200ms);
        src.request_stop();
    });
    SpawnOptions s;
    s.argv = {"/bin/sleep", "30"};
    auto c = run_capture(s, {.timeout = 30s, .head_bytes = 10, .tail_bytes = 10, .stdin_data = {}}, src.get_token());
    REQUIRE(c.has_value());
    CHECK(c->cancelled);
}

TEST(destructor_kills_and_reaps) {
    pid_t pid = 0;
    {
        SpawnOptions o;
        o.argv = {"/bin/sleep", "60"};
        auto p = Process::spawn(o);
        REQUIRE(p.has_value());
        pid = p->pid();
        Process moved = std::move(*p);
        CHECK_EQ(moved.pid(), pid);
        CHECK_EQ(p->pid(), -1);
    }
    CHECK(!pid_alive(pid));   // reaped, not a zombie
}

TEST(two_hundred_rapid_cycles_leak_nothing) {
    const auto before = open_descriptor_count();
    for (int i = 0; i < 200; ++i) {
        SpawnOptions o;
        o.argv = {i % 2 ? "/bin/echo" : "/bin/sleep", i % 2 ? "x" : "10"};
        o.out = Stdio::pipe();
        o.err = Stdio::pipe();
        o.in = Stdio::pipe();
        auto p = Process::spawn(o);
        REQUIRE(p.has_value());
        if (i % 2) {
            (void)proctest::read_all(p->take_stdout());
            CHECK(p->wait().success());
        } else if (i % 4 == 0) {
            (void)p->stop(1s);
        }   // else: dropped while running; the destructor kills and reaps
    }
    CHECK_EQ(open_descriptor_count(), before);
    CHECK_EQ(proctest::my_children(), std::size_t{0});
}

TEST(concurrent_wait_and_stop_from_two_threads) {
    for (int round = 0; round < 20; ++round) {
        SpawnOptions o;
        o.argv = {"/bin/sleep", "30"};
        auto p = Process::spawn(o);
        REQUIRE(p.has_value());
        std::atomic<int> code{0};
        std::jthread waiter([&] { code = p->wait().returncode(); });
        std::jthread stopper([&] { (void)p->stop(500ms); });
        std::jthread poller([&] {
            for (int i = 0; i < 50; ++i) (void)p->try_wait();
        });
        waiter.join();
        stopper.join();
        CHECK_EQ(code.load(), -SIGTERM);
    }
    CHECK_EQ(proctest::my_children(), std::size_t{0});
}
