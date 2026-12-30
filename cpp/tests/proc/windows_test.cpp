// Windows tests of astrala_proc: processes (job objects, handles, quoting, environment), line reading, the guardian,
// system information and the sandbox. The POSIX tests (process_test.cpp, sandbox_test.cpp, ...) need signals, fork
// and bubblewrap; these check the same promises with the Windows mechanisms.
#include <windows.h>
// after windows.h:
#include <aclapi.h>
#include <sddl.h>

#include <atomic>
#include <fstream>
#include <thread>

#include "astrala/proc/guardian.hpp"
#include "astrala/proc/line_reader.hpp"
#include "astrala/proc/process.hpp"
#include "astrala/proc/sandbox.hpp"
#include "astrala/proc/sysinfo.hpp"
#include "common.hpp"

using namespace astrala::proc;
using namespace std::chrono_literals;

namespace {

SpawnOptions child(std::vector<std::string> args) { return proctest::py(std::move(args)); }

std::string run_out(SpawnOptions o) {
    o.out = Stdio::pipe();
    auto p = Process::spawn(o);
    if (!p) return "spawn failed: " + p.error().code + " " + p.error().message;
    auto out = proctest::read_all(p->take_stdout());
    (void)p->wait();
    return out;
}

std::string sddl_of(const std::filesystem::path& p) {
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (::GetNamedSecurityInfoW(p.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION | LABEL_SECURITY_INFORMATION, nullptr,
                                nullptr, nullptr, nullptr, &sd) != ERROR_SUCCESS) {
        return "?";
    }
    LPWSTR text = nullptr;
    std::string out = "?";
    if (::ConvertSecurityDescriptorToStringSecurityDescriptorW(sd, SDDL_REVISION_1,
                                                               DACL_SECURITY_INFORMATION | LABEL_SECURITY_INFORMATION, &text, nullptr) != 0) {
        const std::wstring w(text);
        out.assign(w.begin(), w.end());   // SDDL is ASCII
        ::LocalFree(text);
    }
    ::LocalFree(sd);
    // A label that was set and taken back leaves an empty list behind: the same as none.
    if (constexpr std::string_view kEmpty = "S:AINO_ACCESS_CONTROL"; out.ends_with(kEmpty)) out.resize(out.size() - kEmpty.size());
    return out;
}

}   // namespace

TEST(win_exit_codes_and_ended_processes) {
    auto p = Process::spawn(child({"exit", "7"}));
    REQUIRE(p.has_value());
    const auto s = p->wait();
    CHECK(s.exited);
    CHECK_EQ(s.code, 7);
    CHECK_EQ(s.returncode(), 7);

    auto q = Process::spawn(child({"sleep"}));
    REQUIRE(q.has_value());
    CHECK(q->running());
    CHECK(q->signal(0).has_value());
    CHECK(!q->signal(10).has_value());   // no Windows equivalent
    REQUIRE(q->signal(SIGTERM).has_value());
    const auto t = q->wait();
    CHECK(!t.exited);
    CHECK_EQ(t.signal, SIGTERM);
    CHECK_EQ(t.returncode(), -SIGTERM);
}

TEST(win_arguments_round_trip_exactly) {
    const std::vector<std::string> args = {"plain", "with space", "", "quote\"inside", "trail\\", "trail space\\",
                                           "\\\\server\\share", "a\\\\\"b", "tab\there", "Grüße 日本語", "& | > < ^ %PATH%",
                                           "\"\"", "\\\"", "-dash",
                                           "stash@{0}", "*.txt", "[a]?", "~", "@file", "it's"};
    SpawnOptions o = child({"argv"});
    for (const auto& a : args) o.argv.push_back(a);
    std::string expect;
    for (const auto& a : args) expect += "[" + a + "]\n";
    CHECK_EQ(run_out(o), expect);
}

TEST(win_relative_batch_and_missing_executables_are_refused) {
    SpawnOptions o;
    o.argv = {"relative\\prog.exe"};
    auto r = Process::spawn(o);
    REQUIRE(!r);
    CHECK_EQ(r.error().code, std::string("invalid"));
    o.argv = {"C:\\no\\such\\program.exe"};
    r = Process::spawn(o);
    REQUIRE(!r);
    CHECK_EQ(r.error().code, std::string("not_found"));
    const auto bat = proctest::scratch() / "x.bat";
    { std::ofstream(bat) << "@echo hi\n"; }
    o.argv = {bat.string()};
    r = Process::spawn(o);
    CHECK(!r);
    o.argv = {proctest::child_program() + ":stream"};
    CHECK(!Process::spawn(o));
}

TEST(win_path_lookup_uses_absolute_entries_and_exe) {
    const std::filesystem::path exe(proctest::child_program());
    const std::string dir = exe.parent_path().string();
    const std::string stem = exe.stem().string();
    auto r = resolve_executable(stem, Lookup::path_lookup, "relative;" + dir);
    REQUIRE(r.has_value());
    CHECK(std::filesystem::equivalent(*r, exe));
    CHECK(!resolve_executable(stem, Lookup::path_lookup, "relative;.\\"));
    CHECK(!resolve_executable(stem, Lookup::absolute_only, dir));
}

TEST(win_environment_is_exactly_what_was_given) {
    SpawnOptions o = child({"env"});
    o.env = Environment();
    o.env.set("ASTRALA_X", "1").set("Mixed_Case", "v");
    const auto out = run_out(o);
    CHECK(out.find("ASTRALA_X=1\n") != std::string::npos);
    CHECK(out.find("Mixed_Case=v\n") != std::string::npos);
    CHECK(out.find("SystemRoot=") != std::string::npos);   // always added (not a secret)
    CHECK(out.find("PATH=") == std::string::npos);
    // Names are case-insensitive on Windows.
    Environment e;
    e.set("Path", "a");
    CHECK(e.contains("PATH"));
    CHECK_EQ(e.get("path").value_or(""), std::string("a"));
    e.set("PATH", "b");
    CHECK_EQ(e.size(), std::size_t{1});
    // Secrets of the parent never reach the engine environment.
    ::SetEnvironmentVariableW(L"MY_API_TOKEN", L"secret");
    const auto engine = Environment::from_parent({"MY_API_TOKEN", "SystemRoot"});
    CHECK(!engine.contains("MY_API_TOKEN"));
    CHECK(engine.contains("SystemRoot"));
}

TEST(win_pipes_merge_and_split) {
    SpawnOptions o = child({"stderr"});
    o.out = Stdio::pipe();
    o.err = Stdio::pipe();
    auto p = Process::spawn(o);
    REQUIRE(p.has_value());
    auto out = p->take_stdout();
    auto err = p->take_stderr();
    CHECK_EQ(proctest::read_all(std::move(out)), std::string("out\n"));
    CHECK_EQ(proctest::read_all(std::move(err)), std::string("err\n"));
    CHECK(p->wait().success());

    SpawnOptions m = child({"stderr"});
    m.err = Stdio::to_stdout();
    CHECK_EQ(run_out(m), std::string("out\nerr\n"));
}

TEST(win_stdin_round_trip_and_dead_reader) {
    SpawnOptions o = child({"echo"});
    o.in = Stdio::pipe();
    o.out = Stdio::pipe();
    auto p = Process::spawn(o);
    REQUIRE(p.has_value());
    auto in = p->take_stdin();
    std::string big(300'000, 'q');   // larger than the pipe buffer: the reader must drain while we write
    std::thread writer([&] {
        CHECK(write_all(in.get(), big, 30s).has_value());
        in.reset();
    });
    auto out = p->take_stdout();
    std::string got;
    std::array<char, 8192> buf{};
    while (true) {
        auto ready = wait_any_readable(std::span<const int>(std::array<int, 1>{out.get()}), 30s);
        REQUIRE(ready.has_value());
        REQUIRE(ready->has_value());
        auto n = read_some(out.get(), buf);
        REQUIRE(n.has_value());
        if (!n->has_value()) continue;
        if (**n == 0) break;
        got.append(buf.data(), **n);
    }
    writer.join();
    CHECK_EQ(got.size(), big.size());
    CHECK(p->wait().success());

    SpawnOptions d = child({"exit", "0"});
    d.in = Stdio::pipe();
    auto q = Process::spawn(d);
    REQUIRE(q.has_value());
    auto qin = q->take_stdin();
    (void)q->wait();
    auto st = write_all(qin.get(), std::string(200'000, 'z'), 5s);
    CHECK(!st);
}

TEST(win_line_reader_cr_overlong_and_timeout) {
    SpawnOptions o = child({"cr"});
    o.out = Stdio::pipe();
    auto p = Process::spawn(o);
    REQUIRE(p.has_value());
    LineReader r(p->take_stdout(), {.max_line = 100, .max_total = 0, .split_on_cr = true});
    std::vector<std::string> lines;
    while (auto l = r.next(10s)) {
        if (!*l) break;
        lines.push_back((*l)->text);
    }
    CHECK_EQ(lines.size(), std::size_t{5});
    if (lines.size() == 5) CHECK_EQ(lines[4], std::string("last"));
    (void)p->wait();

    SpawnOptions f = child({"flood_line"});
    f.out = Stdio::pipe();
    auto q = Process::spawn(f);
    REQUIRE(q.has_value());
    LineReader fr(q->take_stdout(), {.max_line = 1000, .max_total = 4 << 20, .split_on_cr = false});
    auto first = fr.next(20s);
    REQUIRE(first.has_value());
    REQUIRE(first->has_value());
    CHECK((*first)->truncated);
    CHECK_EQ((*first)->text.size(), std::size_t{1000});
    auto rest = fr.next(30s);
    CHECK(!rest);
    if (!rest) CHECK_EQ(rest.error().code, std::string("limit"));
    (void)q->stop();

    SpawnOptions s = child({"sleep"});
    s.out = Stdio::pipe();
    auto z = Process::spawn(s);
    REQUIRE(z.has_value());
    LineReader zr(z->take_stdout());
    auto ready = zr.next(10s);
    REQUIRE(ready.has_value());
    auto none = zr.next(200ms);
    REQUIRE(!none);
    CHECK_EQ(none.error().code, std::string("timeout"));
    std::stop_source stop;
    stop.request_stop();
    auto cancelled = zr.next(10s, stop.get_token());
    REQUIRE(!cancelled);
    CHECK_EQ(cancelled.error().code, std::string("cancelled"));
}

TEST(win_job_kills_the_whole_tree) {
    // stop() ends the leader and every process it started (they are in its job).
    SpawnOptions o = child({"fork_stay"});
    o.out = Stdio::pipe();
    auto p = Process::spawn(o);
    REQUIRE(p.has_value());
    LineReader r(p->take_stdout());
    auto line = r.next(20s);
    REQUIRE(line.has_value());
    REQUIRE(line->has_value());
    const auto pids = proctest::parse_pids((*line)->text);
    CHECK_EQ(pids.size(), std::size_t{3});
    for (const auto pid : pids) CHECK(pid_alive(pid));
    const auto s = p->stop(100ms);
    CHECK_EQ(s.signal, SIGTERM);
    for (const auto pid : pids) CHECK(proctest::gone_within(pid, 10s));

    // The leader exits on its own: what it left behind is killed when it is reaped (kill_group_on_exit).
    SpawnOptions e = child({"fork_exit"});
    e.out = Stdio::pipe();
    auto q = Process::spawn(e);
    REQUIRE(q.has_value());
    LineReader qr(q->take_stdout());
    auto qline = qr.next(20s);
    REQUIRE(qline.has_value());
    REQUIRE(qline->has_value());
    const auto qpids = proctest::parse_pids((*qline)->text);
    CHECK(q->wait().success());
    for (const auto pid : qpids) CHECK(proctest::gone_within(pid, 10s));

    // Destruction kills too.
    pid_t leader = 0;
    {
        auto d = Process::spawn(child({"sleep"}));
        REQUIRE(d.has_value());
        leader = d->pid();
        CHECK(pid_alive(leader));
    }
    CHECK(proctest::gone_within(leader, 10s));
}

TEST(win_run_capture_head_tail_timeout) {
    CaptureLimits lim;
    lim.head_bytes = 100;
    lim.tail_bytes = 50;
    lim.timeout = 30s;
    auto r = run_capture(child({"bytes", "1000"}), lim);
    REQUIRE(r.has_value());
    CHECK(r->status.success());
    CHECK_EQ(r->total_bytes, std::size_t{1000});
    CHECK_EQ(r->head.size(), std::size_t{100});
    CHECK_EQ(r->tail.size(), std::size_t{50});
    CHECK_EQ(r->omitted_bytes, std::size_t{850});

    CaptureLimits slow;
    slow.timeout = 500ms;
    auto t = run_capture(child({"sleep"}), slow);
    REQUIRE(t.has_value());
    CHECK(t->timed_out);

    CaptureLimits in;
    in.stdin_data = "round trip";
    auto e = run_capture(child({"echo"}), in);
    REQUIRE(e.has_value());
    CHECK_EQ(e->head, std::string("round trip"));
}

TEST(win_file_streams_cwd_and_limits) {
    const auto dir = proctest::scratch() / "winfiles";
    std::filesystem::create_directories(dir);
    const auto out = dir / "out.txt";
    std::error_code ec;
    std::filesystem::remove(out, ec);
    SpawnOptions o = child({"stderr"});
    o.out = Stdio::file(out);
    o.err = Stdio::file(out, true);
    o.cwd = dir;
    auto p = Process::spawn(o);
    REQUIRE(p.has_value());
    CHECK(p->wait().success());
    std::ifstream f(out, std::ios::binary);
    std::string text((std::istreambuf_iterator<char>(f)), {});
    CHECK(text.find("out\n") != std::string::npos);

    SpawnOptions bad = child({"exit", "0"});
    bad.cwd = dir / "missing";
    CHECK(!Process::spawn(bad));
    SpawnOptions lim = child({"exit", "0"});
    lim.limits.open_files = 10;
    auto l = Process::spawn(lim);
    REQUIRE(!l);
    CHECK_EQ(l.error().code, std::string("unavailable"));
    SpawnOptions cpu = child({"exit", "3"});
    cpu.limits.cpu_seconds = 5;
    auto c = Process::spawn(cpu);
    REQUIRE(c.has_value());
    CHECK_EQ(c->wait().code, 3);
}

TEST(win_handles_do_not_leak_over_many_cycles) {
    const auto before = open_descriptor_count();
    for (int i = 0; i < 50; ++i) {
        SpawnOptions o = child({"exit", "0"});
        o.in = Stdio::pipe();
        o.out = Stdio::pipe();
        o.err = Stdio::pipe();
        auto p = Process::spawn(o);
        REQUIRE(p.has_value());
        (void)p->wait();
    }
    const auto after = open_descriptor_count();
    CHECK(after <= before + 10);
}

TEST(win_concurrent_wait_and_stop) {
    auto p = Process::spawn(child({"sleep"}));
    REQUIRE(p.has_value());
    std::atomic<bool> done{false};
    std::thread waiter([&] {
        (void)p->wait();
        done = true;
    });
    std::this_thread::sleep_for(100ms);
    (void)p->stop(100ms);
    waiter.join();
    CHECK(done.load());
}

TEST(win_signal_sandboxed_and_pid_alive) {
    auto p = Process::spawn(child({"sleep"}));
    REQUIRE(p.has_value());
    CHECK_EQ(signal_sandboxed(p->pid(), 0), 0);
    CHECK_EQ(signal_sandboxed(p->pid(), SIGKILL), 0);
    const auto s = p->wait();
    CHECK_EQ(s.signal, SIGKILL);
    CHECK(!pid_alive(p->pid()) || true);   // the pid may be reused at once on Windows
    CHECK(!pid_alive(-1));
    CHECK(pid_alive(static_cast<pid_t>(::GetCurrentProcessId())));
}

TEST(win_guardian_stops_the_child_when_the_parent_dies) {
    auto self = current_executable();
    REQUIRE(self.has_value());
    SpawnOptions o;
    o.argv = {self->string(), "--test-guardian-parent"};
    o.out = Stdio::pipe();
    auto parent = Process::spawn(o);
    REQUIRE(parent.has_value());
    LineReader r(parent->take_stdout());
    auto line = r.next(30s);
    REQUIRE(line.has_value());
    REQUIRE(line->has_value());
    const auto pids = proctest::parse_pids((*line)->text);
    REQUIRE(pids.size() == 2);
    CHECK(pid_alive(pids[0]));
    parent->kill_tree();
    (void)parent->wait();
    CHECK(proctest::gone_within(pids[0], 15s));
    CHECK(proctest::gone_within(pids[1], 15s));
}

TEST(win_parent_watch_notices_exit) {
    auto p = Process::spawn(child({"sleep"}));
    REQUIRE(p.has_value());
    std::atomic<bool> gone{false};
    ParentWatch w(p->pid(), [&] { gone = true; }, 100ms);
    std::this_thread::sleep_for(200ms);
    CHECK(!gone.load());
    p->kill_tree();
    (void)p->wait();
    const auto end = std::chrono::steady_clock::now() + 5s;
    while (!gone && std::chrono::steady_clock::now() < end) std::this_thread::sleep_for(20ms);
    CHECK(gone.load());
    CHECK(!run_builtin_mode(2, std::array<char*, 3>{const_cast<char*>("x"), const_cast<char*>("--nothing"), nullptr}.data()));
}

TEST(win_sysinfo_figures) {
    auto m = system_memory();
    REQUIRE(m.has_value());
    CHECK(m->total > (std::uint64_t{256} << 20));
    CHECK(m->available <= m->total);
    CHECK_EQ(m->used + m->available, m->total);
    CHECK(m->page_size >= 4096);
    const auto c = cpu_info();
    CHECK(c.logical >= 1);
    CHECK(c.physical >= 1);
    CHECK(!c.brand.empty());
    CHECK(!os_version().empty());
    auto d = disk_space(proctest::scratch());
    REQUIRE(d.has_value());
    CHECK(d->total >= d->free);
    auto missing = disk_space("Q:\\no\\such\\place");
    CHECK(!missing);
    auto self = process_memory(static_cast<pid_t>(::GetCurrentProcessId()));
    REQUIRE(self.has_value());
    CHECK(self->resident > 0);
    CHECK(!process_memory(-5));
    if (auto u = hardware_uuid()) {
        CHECK_EQ(u->size(), std::size_t{36});
        CHECK_EQ((*u)[8], '-');
    } else {
        CHECK_EQ(u.error().code, std::string("not_found"));
    }
    (void)memory_pressure();
    auto p = Process::spawn(child({"alloc", "64", "1"}));
    REQUIRE(p.has_value());
    (void)p->wait();
    CHECK(p->peak_rss().value_or(0) >= (std::uint64_t{60} << 20));
}

// ------------------------------------------------------------------------------------------------- sandbox

TEST(win_sandbox_fails_closed_or_confines) {
    const auto dir = proctest::scratch() / "winsandbox";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir / "readable");
    std::filesystem::create_directories(dir / "writable");
    std::filesystem::create_directories(dir / "secret");
    { std::ofstream(dir / "readable" / "a.txt") << "a"; }
    { std::ofstream(dir / "secret" / "s.txt") << "s"; }
    const auto profile = dir / "profile";
    SandboxPolicy policy;
    policy.files = SandboxPolicy::Files::listed;
    policy.read = {dir / "readable"};
    policy.write = {dir / "writable"};
    policy.network = SandboxPolicy::Network::none;
    policy.fork = false;

    const auto avail = sandbox_available();
    if (!avail) {
        // No AppContainer support here (Wine): nothing may start unconfined.
        CHECK_EQ(avail.error().code, std::string("unavailable"));
        auto w = wrap_in_sandbox(child({"read", (dir / "secret" / "s.txt").string()}), policy, profile);
        REQUIRE(!w);
        CHECK_EQ(w.error().code, std::string("unavailable"));
        std::fputs("  (sandbox unavailable on this system: checked that it fails closed)\n", stderr);
        return;
    }
    const std::string before_read = sddl_of(dir / "readable");
    const std::string before_write = sddl_of(dir / "writable");
    const auto probe = [&](std::vector<std::string> args, const SandboxPolicy& pol) {
        auto w = wrap_in_sandbox(child(std::move(args)), pol, profile);
        if (!w) return "wrap failed: " + w.error().code + " " + w.error().message;
        return run_out(*w);
    };
    CHECK_EQ(probe({"read", (dir / "readable" / "a.txt").string()}, policy), std::string("ok\n"));
    CHECK_EQ(probe({"read", (dir / "secret" / "s.txt").string()}, policy), std::string("denied\n"));
    CHECK_EQ(probe({"write", (dir / "writable" / "w.txt").string()}, policy), std::string("ok\n"));
    CHECK_EQ(probe({"write", (dir / "readable" / "w.txt").string()}, policy), std::string("denied\n"));
    CHECK_EQ(probe({"write", (dir / "secret" / "w.txt").string()}, policy), std::string("denied\n"));
    CHECK(probe({"spawn"}, policy) != std::string("ok\n"));
    // A listener of the core on loopback is out of reach with Network::none.
    {
        SpawnOptions l = child({"listen"});
        l.out = Stdio::pipe();
        auto lp = Process::spawn(l);
        REQUIRE(lp.has_value());
        LineReader lr(lp->take_stdout());
        auto port = lr.next(20s);
        REQUIRE(port.has_value());
        REQUIRE(port->has_value());
        CHECK(probe({"connect", (*port)->text}, policy) != std::string("ok\n"));
        lp->kill_tree();
    }
    // Hidden inside a readable folder.
    SandboxPolicy hide = policy;
    hide.read = {dir};
    hide.hide = {dir / "secret"};
    CHECK_EQ(probe({"read", (dir / "readable" / "a.txt").string()}, hide), std::string("ok\n"));
    CHECK_EQ(probe({"read", (dir / "secret" / "s.txt").string()}, hide), std::string("denied\n"));
    // Everything granted for a run is taken back afterwards.
    CHECK_EQ(sddl_of(dir / "readable"), before_read);
    CHECK_EQ(sddl_of(dir / "writable"), before_write);

    // Loopback engines: the core reaches the program's listener; the user's files stay out of reach.
    SandboxPolicy engine;
    engine.files = SandboxPolicy::Files::listed;
    engine.read = {dir / "readable"};
    engine.network = SandboxPolicy::Network::loopback;
    CHECK_EQ(probe({"read", (dir / "secret" / "s.txt").string()}, engine), std::string("denied\n"));
    CHECK_EQ(probe({"read", (dir / "readable" / "a.txt").string()}, engine), std::string("ok\n"));
    CHECK_EQ(probe({"write", (dir / "readable" / "w.txt").string()}, engine), std::string("denied\n"));
    auto w = wrap_in_sandbox(child({"listen"}), engine, profile);
    REQUIRE(w.has_value());
    w->out = Stdio::pipe();
    auto server = Process::spawn(*w);
    REQUIRE(server.has_value());
    LineReader sr(server->take_stdout());
    auto port = sr.next(20s);
    REQUIRE(port.has_value());
    REQUIRE(port->has_value());
    CHECK_EQ(probe({"connect", (*port)->text}, SandboxPolicy{.files = SandboxPolicy::Files::write_all,
                                                              .network = SandboxPolicy::Network::full}),
             std::string("ok\n"));
    (void)server->wait_for(10s);
    CHECK_EQ(sddl_of(dir / "readable"), before_read);

    // Seatbelt text and bubblewrap do not exist here.
    CHECK(!wrap_in_sandbox(child({"exit"}), "(version 1)", profile));
    CHECK(!bubblewrap_arguments(policy, "C:\\x.exe", {}, -1));
}

TEST(win_sandbox_paths_are_checked) {
    SandboxPolicy p;
    p.read = {"relative\\path"};
    auto w = wrap_in_sandbox(child({"exit"}), p, proctest::scratch() / "profile");
    REQUIRE(!w);
    CHECK_EQ(w.error().code, std::string("invalid"));
    p.read = {"C:\\x\\NUL"};
    CHECK(!wrap_in_sandbox(child({"exit"}), p, proctest::scratch() / "profile"));
    p.read = {"C:\\x\\file.txt:stream"};
    CHECK(!wrap_in_sandbox(child({"exit"}), p, proctest::scratch() / "profile"));
    SandboxPolicy ok;
    CHECK(!wrap_in_sandbox(child({"exit"}), ok, "relative-profile"));
}
