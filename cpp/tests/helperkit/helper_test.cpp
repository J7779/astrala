// helperkit tests: the C++ helper side of protocol v1. (1) In-process: run() on pipes (framing, hostile input from the
// core, ending). (2) Real child: astrala-fake-helper through proc::Helper (hello, results, events, errors, limits,
// cancel, ask/answer, bounded ending). Python matched: cpp/tests/proc/python tests of astrala_helper.py.
#include <fcntl.h>
#if ASTRALA_WINDOWS
#include <io.h>
#else
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include "http/testenv.hpp"
#include "astrala/base/fs.hpp"
#include "astrala/helperkit/helper.hpp"
#include "astrala/proc/helper.hpp"
#include "astrala/proc/line_reader.hpp"
#include "astrala/proc/process.hpp"
#include "test.hpp"

using namespace astrala;
using namespace std::chrono_literals;
namespace hk = astrala::helperkit;

namespace {

#if ASTRALA_WINDOWS
// C runtime pipes and read / write (Helper::run takes C runtime descriptors on Windows too).
int pipe(int fds[2]) { return ::_pipe(fds, 65536, _O_BINARY | _O_NOINHERIT); }
int read(int fd, void* into, std::size_t n) { return ::_read(fd, into, static_cast<unsigned>(n)); }
int write(int fd, const void* data, std::size_t n) { return ::_write(fd, data, static_cast<unsigned>(n)); }
int close(int fd) { return ::_close(fd); }
#else
using ::close;
using ::pipe;
using ::read;
using ::write;
#endif

std::filesystem::path scratch(const std::string& name) {
    std::filesystem::path p = std::filesystem::weakly_canonical(ASTRALA_NP02_SCRATCH) / name;
    std::error_code ec;
    std::filesystem::remove_all(p, ec);
    (void)fs::create_directories(p, 0700);
    return std::filesystem::canonical(p);
}

// Runs a Helper in-process on pipes: writes `input` (then closes), returns every output line parsed.
struct InProcess {
    std::vector<Json> lines;
    std::string raw;
};
InProcess run_in_process(hk::Helper& h, const std::string& input, const std::filesystem::path& tmp,
                         std::chrono::milliseconds linger = 600ms) {
    int in[2], out[2];
    REQUIRE(pipe(in) == 0);
    REQUIRE(pipe(out) == 0);
    InProcess res;
    std::jthread reader([&] {
        char buf[65536];
        while (true) {
            const auto n = read(out[0], buf, sizeof buf);
            if (n <= 0) break;
            res.raw.append(buf, static_cast<std::size_t>(n));
        }
    });
    std::jthread writer([&] {
        std::string_view s(input);
        while (!s.empty()) {
            const auto n = write(in[1], s.data(), s.size());
            if (n <= 0) break;
            s.remove_prefix(static_cast<std::size_t>(n));
        }
        std::this_thread::sleep_for(linger);   // let queued requests run before end of stdin cancels them
        close(in[1]);
    });
    const int rc = h.run({.in_fd = in[0], .out_fd = out[1], .redirect_stdout = false, .exit_process = false,
                          .watch_parent = false, .max_line = 4096, .heartbeat = 60'000ms, .tmpdir = tmp});
    CHECK_EQ(rc, 0);
    writer.join();
    close(out[1]);
    reader.join();
    close(in[0]);
    close(out[0]);
    std::size_t pos = 0;
    while (pos < res.raw.size()) {
        const auto nl = res.raw.find('\n', pos);
        if (nl == std::string::npos) break;
        auto j = Json::parse(std::string_view(res.raw).substr(pos, nl - pos));
        CHECK(j.has_value());
        if (j) res.lines.push_back(std::move(*j));
        pos = nl + 1;
    }
    CHECK_EQ(pos, res.raw.size());   // every line ends in '\n'
    return res;
}

const Json* reply_for(const InProcess& r, long long id) {
    for (const auto& l : r.lines)
        if (l["id"].is_int() && l["id"].int_or(0) == id && (l.contains("result") || l.contains("error"))) return &l;
    return nullptr;
}

proc::HelperConfig fake_config(const std::string& name, std::vector<std::string> extra = {}) {
    proc::HelperConfig c;
    c.name = "fake";
    c.argv = {ASTRALA_FAKE_HELPER};
    for (auto& a : extra) c.argv.push_back(std::move(a));
    c.temp_root = scratch(name);
    c.log_path = c.temp_root / "helper.log";
    c.start_timeout = 20'000ms;
    c.heartbeat_interval = 300ms;
    c.heartbeat_timeout = 3'000ms;
    c.backoff_initial = 50ms;
    c.backoff_max = 200ms;
    return c;
}

proc::CallOptions quick(std::chrono::milliseconds t = 15'000ms) { return {.timeout = t, .on_event = {}, .stop = {}, .on_ask = {}}; }

}   // namespace

// ------------------------------------------------------------------------------------------------ in-process

TEST(inprocess_hello_and_dispatch_rules) {
    hk::Helper h({.name = "unit", .max_workers = 2, .capabilities = Json::object({{"x", 1}}), .model_guard = false});
    CHECK(h.method("echo", [](hk::Request& r) -> Result<Json> { return r.params(); }).has_value());
    CHECK(!h.method("", [](hk::Request&) -> Result<Json> { return Json(); }).has_value());
    CHECK(!h.method(std::string(65, 'm'), [](hk::Request&) -> Result<Json> { return Json(); }).has_value());
    std::string input;
    input += "{\"id\":1,\"method\":\"echo\",\"params\":{\"a\":1}}\n";
    input += "not json\n";                                              // skipped
    input += "[1,2]\n";                                                 // not an object: skipped
    input += "{\"id\":\"2\",\"method\":\"echo\"}\n";                    // id not an integer: ignored
    input += "{\"id\":true,\"method\":\"echo\"}\n";                     // bool id: ignored
    input += "{\"id\":0,\"method\":\"echo\"}\n";                        // id out of range: ignored
    input += "{\"id\":9007199254740992,\"method\":\"echo\"}\n";         // 2^53: ignored
    input += "{\"id\":3,\"method\":\"echo\",\"params\":[1]}\n";         // params not an object
    input += "{\"id\":4,\"method\":5}\n";                               // method not a string
    input += "{\"id\":5,\"method\":\"nope\"}\n";                        // unknown method
    input += "{\"id\":6,\"method\":\"echo\",\"params\":null}\n";        // null params = {}
    input += "{\"id\":7,\"method\":\"echo\",\"params\":{\"big\":\"" + std::string(5000, 'x') + "\"}}\n";   // over 4096
    input += "\n   \n";                                                 // blank lines
    input += "{\"answer\":99,\"result\":1}\n";                          // answer nobody waits for: ignored
    input += "{\"cancel\":12345}\n";                                    // cancel of an unknown id: ignored
    input += "{\"id\":8,\"method\":\"echo\",\"params\":{\"after\":true}}\n";
    input += std::string(10000, 'y');                                   // an over-long line without its end
    auto r = run_in_process(h, input, scratch("inproc1"));
    REQUIRE(!r.lines.empty());
    const Json& hello = r.lines[0]["hello"];
    CHECK_EQ(hello["protocol"].int_or(0), 1);
    CHECK_EQ(std::string(hello["helper"].str()), std::string("unit"));
    CHECK_EQ(hello["pid"].int_or(0), static_cast<long long>(test_pid()));
    CHECK_EQ(hello["methods"].size(), std::size_t{1});
    CHECK_EQ(hello["capabilities"]["x"].int_or(0), 1);
    CHECK(hello["model_guard"].is_bool() && !hello["model_guard"].bool_or(true));
    REQUIRE(reply_for(r, 1) != nullptr);
    CHECK_EQ((*reply_for(r, 1))["result"]["a"].int_or(0), 1);
    REQUIRE(reply_for(r, 3) != nullptr);
    CHECK_EQ(std::string((*reply_for(r, 3))["error"]["code"].str()), std::string("bad_request"));
    CHECK_EQ(std::string((*reply_for(r, 4))["error"]["code"].str()), std::string("bad_request"));
    CHECK_EQ(std::string((*reply_for(r, 5))["error"]["code"].str()), std::string("unknown_method"));
    CHECK_EQ(std::string((*reply_for(r, 5))["error"]["message"].str()), std::string("unit has no method 'nope'"));
    REQUIRE(reply_for(r, 6) != nullptr);
    CHECK((*reply_for(r, 6))["result"].is_object());
    CHECK(reply_for(r, 7) == nullptr);        // the over-long line was skipped as a whole
    REQUIRE(reply_for(r, 8) != nullptr);      // and the next line was read normally
    CHECK((*reply_for(r, 8))["result"]["after"].bool_or(false));
    for (long long bad : {0LL, 2LL, 9007199254740992LL}) CHECK(reply_for(r, bad) == nullptr);
    // every message has exactly the protocol's keys
    for (const auto& l : r.lines) CHECK(l.is_object() && l.size() <= 3);
}

TEST(inprocess_shutdown_cancels_and_refuses_after) {
    std::atomic<bool> saw_cancel{false};
    hk::Helper h({.name = "unit2", .max_workers = 1, .capabilities = Json::object(), .model_guard = false});
    (void)h.method("wait", [&](hk::Request& r) -> Result<Json> {
        auto s = r.sleep(20'000ms);
        saw_cancel = !s.has_value();
        return Json("finished");
    });
    // a request still running at shutdown may finish within the grace; it does not finish, so it is cancelled
    const auto t0 = std::chrono::steady_clock::now();
    auto r = run_in_process(h, "{\"id\":1,\"method\":\"wait\"}\n{\"shutdown\":true}\n{\"id\":2,\"method\":\"wait\"}\n",
                            scratch("inproc2"));
    const auto took = std::chrono::steady_clock::now() - t0;
    CHECK(saw_cancel.load());
    REQUIRE(reply_for(r, 1) != nullptr);
    CHECK_EQ(std::string((*reply_for(r, 1))["error"]["code"].str()), std::string("cancelled"));
    CHECK(reply_for(r, 2) == nullptr);           // never read: the helper stopped reading at shutdown
    CHECK(took >= hk::kHostGoneGrace - 200ms);   // the grace was given
    CHECK(took < hk::kHostGoneGrace + 3s);
    // end of stdin: running work is cancelled at once (no grace needed)
    hk::Helper h2({.name = "unit3", .max_workers = 1, .capabilities = Json::object(), .model_guard = false});
    (void)h2.method("wait", [](hk::Request& r) -> Result<Json> {
        if (auto s = r.sleep(20'000ms); !s) return std::unexpected(s.error());
        return Json("finished");
    });
    const auto t1 = std::chrono::steady_clock::now();
    auto r2 = run_in_process(h2, "{\"id\":1,\"method\":\"wait\"}\n", scratch("inproc3"), 300ms);
    CHECK(std::chrono::steady_clock::now() - t1 < 3s);
    REQUIRE(reply_for(r2, 1) != nullptr);
    CHECK_EQ(std::string((*reply_for(r2, 1))["error"]["code"].str()), std::string("cancelled"));
}

TEST(inprocess_duplicate_id_and_cut_texts) {
    hk::Helper h({.name = "unit4", .max_workers = 1, .capabilities = Json::object(), .model_guard = false});
    (void)h.method("slow", [](hk::Request& r) -> Result<Json> {
        (void)r.sleep(300ms);
        return Json(1);
    });
    (void)h.method("long_error", [](hk::Request&) -> Result<Json> {
        return fail(std::string(100, 'c'), std::string(20'000, 'm') + "\xC3\xA9");
    });
    (void)h.method("empty_code", [](hk::Request&) -> Result<Json> { return fail("", "x"); });
    auto r = run_in_process(h, "{\"id\":1,\"method\":\"slow\"}\n{\"id\":1,\"method\":\"slow\"}\n"
                               "{\"id\":2,\"method\":\"long_error\"}\n{\"id\":3,\"method\":\"empty_code\"}\n",
                            scratch("inproc4"));
    int dup = 0;
    for (const auto& l : r.lines)
        if (l["id"].int_or(0) == 1 && l["error"]["message"].string_or("") == "this id is already in use") ++dup;
    CHECK_EQ(dup, 1);
    REQUIRE(reply_for(r, 2) != nullptr);
    // limits of the error text: code 64 bytes, message 16 KiB (here: 20000 bytes cut; the line limit 4096 makes it
    // too large for the stream, so the helper must not send a broken frame)
    for (const auto& l : r.lines) CHECK(l.dump().size() <= 4096);
    CHECK_EQ(std::string((*reply_for(r, 3))["error"]["code"].str()), std::string("failed"));
    CHECK_EQ(hk::cut_utf8("ab\xC3\xA9", 3), std::string("ab"));
    CHECK_EQ(hk::cut_utf8("abc", 3), std::string("abc"));
}

// ------------------------------------------------------------------------------------------------ real child

TEST(child_round_trip_through_proc_helper) {
    proc::Helper helper(fake_config("child1"));
    auto r = helper.call("echo", Json::object({{"a", 1}, {"s", "é "}}), quick());
    REQUIRE(r.has_value());
    CHECK_EQ((*r)["a"].int_or(0), 1);
    CHECK_EQ(std::string((*r)["s"].str()), std::string("é "));
    const auto st = helper.status();
    CHECK_EQ(st.hello["protocol"].int_or(0), 1);
    CHECK_EQ(std::string(st.hello["helper"].str()), std::string("fake"));
    CHECK(st.hello["capabilities"]["fake"].bool_or(false));
    // methods are listed sorted
    std::vector<std::string> m;
    for (const auto& x : st.hello["methods"].items()) m.push_back(x.str());
    CHECK(std::ranges::is_sorted(m));
    // events in order
    std::vector<std::string> toks;
    auto s = helper.call("stream", Json::object({{"n", 5}}),
                         {.timeout = 15'000ms, .on_event = [&](std::string_view ev, const Json& d) {
                              if (ev == "token") toks.push_back(d["text"].str());
                          }, .stop = {}, .on_ask = {}});
    REQUIRE(s.has_value());
    CHECK_EQ(toks.size(), std::size_t{5});
    if (toks.size() == 5) CHECK_EQ(toks[4], std::string("t4"));
    // errors: own code, exception, too large result and event
    auto f = helper.call("fail", Json::object({{"code", "nope"}, {"message", "it failed"}}), quick());
    REQUIRE(!f.has_value());
    CHECK_EQ(f.error().code, std::string("nope"));
    CHECK_EQ(f.error().message, std::string("it failed"));
    auto t = helper.call("throw", Json::object(), quick());
    REQUIRE(!t.has_value());
    CHECK_EQ(t.error().code, std::string("failed"));
    CHECK_EQ(t.error().message, std::string("Exception: boom"));
    auto big = helper.call("big_result", Json::object(), quick());
    REQUIRE(!big.has_value());
    CHECK_EQ(big.error().code, std::string("too_large"));
    auto be = helper.call("big_event", Json::object(), quick());
    REQUIRE(be.has_value());
    CHECK_EQ(std::string((*be)["emit_error"].str()), std::string("too_large"));
    auto u = helper.call("missing", Json::object(), quick());
    CHECK(!u.has_value() && u.error().code == "unknown_method");
    // the helper survived all of that (no restart)
    CHECK_EQ(helper.status().starts, std::uint64_t{1});
}

TEST(child_temp_paths_and_resolve) {
    proc::Helper helper(fake_config("child2"));
    auto t = helper.call("temp", Json::object(), quick());
    REQUIRE(t.has_value());
    const std::filesystem::path p((*t)["path"].str());
    CHECK(std::filesystem::exists(p));
    CHECK_EQ(std::filesystem::canonical(p.parent_path()), std::filesystem::canonical(helper.temp_dir()));
    CHECK(p.filename().string().starts_with("temp-"));
    auto in = helper.call("resolve", Json::object({{"path", p.string()}}), quick());
    CHECK(in.has_value());
    for (const std::string& bad : {std::string("/etc/hosts"), helper.temp_dir().string() + "/../x",
                                  helper.temp_dir().string() + "x/y", std::string("")}) {
        auto o = helper.call("resolve", Json::object({{"path", bad}}), quick());
        CHECK(!o.has_value() && o.error().code == "bad_request");
    }
    // a symlink inside the folder that points outside is outside
    const auto link = helper.temp_dir() / "out-link";
#if ASTRALA_WINDOWS
    std::filesystem::create_directory_symlink("C:/Windows/System32/drivers/etc", link);
#else
    std::filesystem::create_directory_symlink("/etc", link);
#endif
    auto o = helper.call("resolve", Json::object({{"path", (link / "hosts").string()}}), quick());
    CHECK(!o.has_value() && o.error().code == "bad_request");
    auto o2 = helper.call("resolve", Json::object({{"path", 5}}), quick());
    CHECK(!o2.has_value() && o2.error().code == "bad_request");
    auto bs = helper.call("bad_suffix", Json::object(), quick());
    REQUIRE(bs.has_value());
    CHECK_EQ(std::string((*bs)["code"].str()), std::string("invalid"));
}

TEST(child_cancel_frees_the_worker) {
    proc::Helper helper(fake_config("child3", {"--workers", "1"}));
    std::stop_source ss;
    std::jthread canceller([&] {
        std::this_thread::sleep_for(300ms);
        ss.request_stop();
    });
    const auto t0 = std::chrono::steady_clock::now();
    auto r = helper.call("slow", Json::object({{"ms", 30'000}}), {.timeout = 20'000ms, .on_event = {}, .stop = ss.get_token(), .on_ask = {}});
    CHECK(!r.has_value() && r.error().code == "cancelled");
    // with one worker, the next call is answered only if the cancelled request really stopped
    auto e = helper.call("echo", Json::object({{"x", 1}}), quick(5'000ms));
    CHECK(e.has_value());
    CHECK(std::chrono::steady_clock::now() - t0 < 6s);
    auto to = helper.call("slow", Json::object({{"ms", 30'000}}), quick(400ms));
    CHECK(!to.has_value() && to.error().code == "timeout");
    CHECK(helper.call("echo", Json::object(), quick(5'000ms)).has_value());
}

TEST(child_ask_and_answer) {
    proc::Helper helper(fake_config("child4"));
    auto yes = helper.call("ask", Json::object({{"question", "may_load"}, {"data", Json::object({{"url", "https://x/"}})}}),
                           {.timeout = 15'000ms, .on_event = {}, .stop = {},
                            .on_ask = [](std::string_view q, const Json& d) -> Result<Json> {
                                return Json::object({{"q", q}, {"url", d["url"]}});
                            }});
    REQUIRE(yes.has_value());
    CHECK_EQ(std::string((*yes)["answer"]["q"].str()), std::string("may_load"));
    CHECK_EQ(std::string((*yes)["answer"]["url"].str()), std::string("https://x/"));
    auto no = helper.call("ask", Json::object(), {.timeout = 15'000ms, .on_event = {}, .stop = {},
                                                  .on_ask = [](std::string_view, const Json&) -> Result<Json> {
                                                      return fail("denied", "not this one");
                                                  }});
    REQUIRE(no.has_value());
    CHECK((*no)["denied"].bool_or(false));
    CHECK_EQ(std::string((*no)["message"].str()), std::string("not this one"));
    auto none = helper.call("ask", Json::object(), quick());   // no on_ask: denied
    REQUIRE(none.has_value());
    CHECK_EQ(std::string((*none)["code"].str()), std::string("denied"));
    // no answer in time counts as denied
    auto slow = helper.call("ask", Json::object({{"timeout_ms", 300}}),
                            {.timeout = 15'000ms, .on_event = {}, .stop = {},
                             .on_ask = [](std::string_view, const Json&) -> Result<Json> {
                                 std::this_thread::sleep_for(1500ms);
                                 return Json(true);
                             }});
    REQUIRE(slow.has_value());
    CHECK_EQ(std::string((*slow)["code"].str()), std::string("denied"));
    // at most 16 questions wait at once per helper process
    auto many = helper.call("many_asks", Json::object(),
                            {.timeout = 30'000ms, .on_event = {}, .stop = {},
                             .on_ask = [](std::string_view, const Json&) -> Result<Json> {
                                 std::this_thread::sleep_for(100ms);
                                 return Json(true);
                             }});
    REQUIRE(many.has_value());
    CHECK((*many)["too_many"].int_or(0) >= 4);
}

TEST(child_ending_is_bounded_even_when_work_ignores_cancel) {
    auto cfg = fake_config("child5");
    cfg.shutdown_grace = 30'000ms;   // the core would wait long: the helper itself must leave within its grace
    proc::Helper helper(std::move(cfg));
    REQUIRE(helper.start().has_value());
    const pid_t pid = helper.status().pid;
    std::jthread worker([&] { (void)helper.call("ignore_cancel", Json::object(), quick(500ms)); });
    worker.join();
    const auto t0 = std::chrono::steady_clock::now();
    helper.shutdown();
    const auto took = std::chrono::steady_clock::now() - t0;
    CHECK(!proc::pid_alive(pid));
    CHECK(took < hk::kHostGoneGrace + 2500ms);   // HOST_GONE_GRACE (+0.5 s), not the core's 30 s
}

TEST(child_closed_stdin_ends_the_process) {
    // A raw child (no proc::Helper): close its stdin and it must exit by itself, its ignore-cancel work notwithstanding.
    proc::SpawnOptions so;
    so.argv = {ASTRALA_FAKE_HELPER};
    so.in = proc::Stdio::pipe();
    so.out = proc::Stdio::pipe();
    so.err = proc::Stdio::null();
    auto p = proc::Process::spawn(so);
    REQUIRE(p.has_value());
    auto in = p->take_stdin();
    auto out = p->take_stdout();
    const std::string req = "{\"id\":1,\"method\":\"ignore_cancel\",\"params\":{}}\n";
#if ASTRALA_WINDOWS   // a pipe HANDLE of Process, written with proc::write_all
    REQUIRE(proc::write_all(in.get(), req, 5000ms).has_value());
#else
    REQUIRE(::write(in.get(), req.data(), req.size()) == static_cast<ssize_t>(req.size()));
#endif
    std::this_thread::sleep_for(300ms);
    const auto t0 = std::chrono::steady_clock::now();
    in = proc::UniqueFd();   // close
    auto ex = p->wait_for(15'000ms);
    REQUIRE(ex.has_value());
    CHECK(ex->exited && ex->code == 0);
    CHECK(std::chrono::steady_clock::now() - t0 < hk::kHostGoneGrace + 2500ms);
}
