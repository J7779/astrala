// Helper protocol: parse_helper_line (hostile input, mutation loop) and the Helper client driving
// the test fixture program cpp/tests/proc/fixtures/demo_helper.cpp (a helperkit peer).
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <print>
#include <atomic>
#include <cstdint>
#include <fstream>
#include <sstream>

#include "astrala/proc/guardian.hpp"
#include "astrala/proc/helper.hpp"
#include "common.hpp"

using namespace astrala;
using namespace astrala::proc;
using namespace std::chrono_literals;

namespace {

std::string demo() { return ASTRALA_PROC_DEMO_HELPER; }

HelperConfig demo_config(std::string tag, std::vector<std::string> extra = {}) {
    HelperConfig c;
    c.name = "demo";
    c.argv = {demo()};
    c.argv.insert(c.argv.end(), extra.begin(), extra.end());
    c.env = Environment::engine().harden_for_models();
    c.log_path = proctest::scratch() / ("helper-" + tag + ".log");
    c.temp_root = proctest::scratch();
    c.start_timeout = 30s;
    c.heartbeat_interval = 200ms;
    c.heartbeat_timeout = 10s;
    c.request_timeout = 30s;
    c.backoff_initial = 50ms;
    c.backoff_max = 400ms;
    c.shutdown_grace = 3s;
    return c;
}

std::string read_file(const std::filesystem::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

// Fixed-seed PRNG (xorshift64*) for the mutation loop.
struct Rng {
    std::uint64_t s;
    std::uint64_t next() {
        s ^= s >> 12;
        s ^= s << 25;
        s ^= s >> 27;
        return s * 2685821657736338717ull;
    }
    std::size_t below(std::size_t n) { return n == 0 ? 0 : static_cast<std::size_t>(next() % n); }
};

}   // namespace

// ------------------------------------------------------------------------------------------- parse_helper_line

TEST(parse_valid_messages) {
    auto h = parse_helper_line(R"({"hello":{"protocol":1,"helper":"x","methods":["a"]}})");
    REQUIRE(h.has_value());
    CHECK(h->kind == HelperMessage::Kind::hello);
    CHECK_EQ(h->data["helper"].str(), std::string("x"));
    auto b = parse_helper_line(R"({"heartbeat":7})");
    REQUIRE(b.has_value());
    CHECK(b->kind == HelperMessage::Kind::heartbeat);
    CHECK_EQ(b->id, 7);
    auto e = parse_helper_line(R"({"id":3,"event":"progress","data":{"done":1}})");
    REQUIRE(e.has_value());
    CHECK(e->kind == HelperMessage::Kind::event);
    CHECK_EQ(e->name, std::string("progress"));
    CHECK_EQ(e->data["done"].int_or(0), 1);
    auto e2 = parse_helper_line(R"({"id":3,"event":"x"})");
    REQUIRE(e2.has_value());
    CHECK(e2->data.is_null());
    auto r = parse_helper_line(R"({"id":9007199254740991,"result":null})");
    REQUIRE(r.has_value());
    CHECK(r->kind == HelperMessage::Kind::result);
    auto er = parse_helper_line(R"({"id":4,"error":{"code":"not_found","message":"no"}})");
    REQUIRE(er.has_value());
    CHECK(er->kind == HelperMessage::Kind::error);
    CHECK_EQ(er->name, std::string("not_found"));
    CHECK_EQ(er->message, std::string("no"));
}

TEST(parse_ask_messages) {
    auto a = parse_helper_line(R"({"id":3,"ask":7,"question":"may_load","data":{"url":"https://x/"}})");
    REQUIRE(a.has_value());
    CHECK(a->kind == HelperMessage::Kind::ask);
    CHECK_EQ(a->id, 3);
    CHECK_EQ(a->ask, 7);
    CHECK_EQ(a->name, std::string("may_load"));
    CHECK_EQ(a->data["url"].str(), std::string("https://x/"));
    for (const std::string_view bad : {R"({"id":3,"ask":0,"question":"q"})", R"({"id":3,"ask":"1","question":"q"})",
                                       R"({"id":3,"ask":1})", R"({"id":3,"ask":1,"question":""})",
                                       R"({"id":3,"ask":1,"question":"q","result":1})", R"({"ask":1,"question":"q"})",
                                       R"({"id":3,"ask":1,"question":"q","x":1})"}) {
        CHECK(!parse_helper_line(bad));
    }
}

TEST(parse_rejects_every_wrong_shape) {
    for (const std::string_view bad : {
             "", "null", "[]", "1", "\"x\"", "{}", "{not json", R"({"hello":{"protocol":2}})", R"({"hello":{}})",
             R"({"hello":{"protocol":1},"id":1})", R"({"hello":[1]})", R"({"heartbeat":"1"})", R"({"heartbeat":1,"x":2})",
             R"({"id":0,"result":1})", R"({"id":-1,"result":1})", R"({"id":1.5,"result":1})", R"({"id":"1","result":1})",
             R"({"id":9007199254740992,"result":1})", R"({"id":1})", R"({"id":1,"result":1,"error":{}})",
             R"({"id":1,"event":"a","result":1})", R"({"id":1,"event":""})", R"({"id":1,"event":5})",
             R"({"id":1,"result":1,"extra":true})", R"({"id":1,"error":"x"})", R"({"id":1,"error":{"code":"x"}})",
             R"({"id":1,"error":{"code":"","message":"m"}})", R"({"id":1,"error":{"code":"c","message":"m","x":1}})",
             R"({"result":1})", R"({"id":1,"result":1} trailing)", "{\"id\":1,\"result\":\"\xff\"}"}) {
        auto m = parse_helper_line(bad);
        if (m) std::fputs(std::format("accepted: {}\n", bad).c_str(), stderr);
        CHECK(!m);
        if (!m) CHECK_EQ(m.error().code, std::string("protocol"));
    }
    CHECK(!parse_helper_line(std::string(70, 'a').insert(0, R"({"id":1,"event":")") + "\"}"));
    CHECK(!parse_helper_line(std::string(kHelperMaxLine + 1, ' ')));
    CHECK(!parse_helper_line(std::string("{\"id\":1,\"result\":1}\0", 21)));   // embedded NUL
    std::string deep;
    for (int i = 0; i < 200; ++i) deep += "[";
    CHECK(!parse_helper_line(R"({"id":1,"result":)" + deep));
}

TEST(parse_truncated_at_every_offset_and_mutation_loop) {
    const std::vector<std::string> samples = {
        R"({"hello":{"protocol":1,"helper":"demo","pid":123,"methods":["a","b"],"capabilities":{"x":true}}})",
        R"({"heartbeat":12})", R"({"id":5,"event":"token","data":{"text":"Grüße 😀","i":[1,2.5,null,true]}})",
        R"({"id":6,"result":{"path":"/tmp/x","n":-12345678901234,"f":1e300}})",
        R"({"id":7,"error":{"code":"failed","message":"ValueError: boom\n"}})"};
    std::size_t truncations = 0;
    for (const auto& s : samples) {
        for (std::size_t cut = 0; cut < s.size(); ++cut) {
            auto m = parse_helper_line(std::string_view(s).substr(0, cut));
            CHECK(!m);   // no strict prefix of these samples is a complete message
            ++truncations;
        }
        CHECK(parse_helper_line(s).has_value());
    }
    CHECK(truncations > 300);
    Rng rng{0x5eed1234abcdULL};
    std::size_t accepted = 0;
    constexpr int kIterations = 20000;
    for (int i = 0; i < kIterations; ++i) {
        std::string s = samples[rng.below(samples.size())];
        const std::size_t edits = 1 + rng.below(4);
        for (std::size_t e = 0; e < edits; ++e) {
            const auto op = rng.below(3);
            const auto pos = rng.below(s.size() + 1);
            const auto byte = static_cast<char>(rng.below(256));
            if (op == 0 && pos < s.size()) s[pos] = byte;
            else if (op == 1) s.insert(s.begin() + static_cast<std::ptrdiff_t>(pos), byte);
            else if (pos < s.size()) s.erase(pos, 1);
        }
        auto m = parse_helper_line(s);   // a value or an error, never a crash
        if (m) ++accepted;
    }
    CHECK(accepted < static_cast<std::size_t>(kIterations));
}

// ------------------------------------------------------------------------------------------- Helper with a real child

TEST(helper_starts_lazily_and_answers) {
    Helper h(demo_config("basic"));
    CHECK(!h.status().running);
    auto r = h.call("echo", Json::object({{"a", Json(1)}, {"s", Json("ü")}}));
    REQUIRE(r.has_value());
    CHECK_EQ((*r)["a"].int_or(0), 1);
    CHECK_EQ((*r)["s"].str(), std::string("ü"));
    const auto st = h.status();
    CHECK(st.running);
    CHECK(st.pid > 0);
    CHECK_EQ(st.starts, std::uint64_t{1});
    CHECK_EQ(st.hello["helper"].str(), std::string("demo"));
    CHECK_EQ(st.hello["protocol"].int_or(0), 1);
    auto info = h.call("info", Json());
    REQUIRE(info.has_value());
    const auto tmp = h.temp_dir();
    CHECK(!tmp.empty());
    CHECK_EQ((*info)["tmp"].str(), tmp.string());
    CHECK_EQ((*info)["tmp_mode"].str(), std::string("0o700"));
    CHECK_EQ((*info)["pgid"].int_or(0), (*info)["pid"].int_or(-1));   // own session/group
    struct stat sb {};
    REQUIRE(::stat(tmp.c_str(), &sb) == 0);
    CHECK_EQ(sb.st_mode & 0777u, 0700u);
    auto none = h.call("echo", Json());
    REQUIRE(none.has_value());
    CHECK(none->is_object());
    CHECK_EQ(none->size(), std::size_t{0});
    CHECK(!h.call("echo", Json::array()));
    CHECK(!h.call("", Json()));
    h.shutdown();
    CHECK(!std::filesystem::exists(tmp));
    auto after = h.call("echo", Json());
    REQUIRE(!after);
    CHECK_EQ(after.error().code, std::string("shutdown"));
}

TEST(helper_streams_events_on_the_calling_thread) {
    Helper h(demo_config("stream"));
    std::vector<std::int64_t> seen;
    const auto me = std::this_thread::get_id();
    bool same_thread = true;
    CallOptions o;
    o.on_event = [&](std::string_view name, const Json& data) {
        if (name == "token") seen.push_back(data["i"].int_or(-1));
        same_thread = same_thread && std::this_thread::get_id() == me;
    };
    auto r = h.call("stream", Json::object({{"n", Json(25)}}), o);
    REQUIRE(r.has_value());
    CHECK_EQ((*r)["count"].int_or(0), 25);
    REQUIRE(seen.size() == 25);
    for (std::size_t i = 0; i < seen.size(); ++i) CHECK_EQ(seen[i], static_cast<std::int64_t>(i));
    CHECK(same_thread);
}

TEST(helper_multiplexes_concurrent_calls) {
    Helper h(demo_config("concurrent"));
    REQUIRE(h.start().has_value());
    std::atomic<int> ok{0};
    {
        std::vector<std::jthread> threads;
        for (int t = 0; t < 8; ++t) {
            threads.emplace_back([&, t] {
                for (int i = 0; i < 10; ++i) {
                    const auto tag = Json(static_cast<long long>(t * 100 + i));
                    auto r = (i % 3 == 0) ? h.call("sleep", Json::object({{"seconds", Json(0.05)}}))
                                          : h.call("echo", Json::object({{"tag", tag}}));
                    if (r && ((i % 3 == 0) ? r->str() == "slept" : (*r)["tag"] == tag)) ++ok;
                }
            });
        }
    }
    CHECK_EQ(ok.load(), 80);
    CHECK_EQ(h.status().starts, std::uint64_t{1});
}

TEST(helper_timeout_and_cancel_send_cancel_and_keep_the_helper) {
    Helper h(demo_config("cancel"));
    CallOptions o;
    o.timeout = 300ms;
    const auto t0 = std::chrono::steady_clock::now();
    auto r = h.call("sleep", Json::object({{"seconds", Json(30)}}), o);
    REQUIRE(!r);
    CHECK_EQ(r.error().code, std::string("timeout"));
    CHECK(std::chrono::steady_clock::now() - t0 < 5s);
    std::stop_source src;
    CallOptions c;
    c.stop = src.get_token();
    std::jthread stopper([&] {
        std::this_thread::sleep_for(200ms);
        src.request_stop();
    });
    auto r2 = h.call("sleep", Json::object({{"seconds", Json(30)}}), c);
    REQUIRE(!r2);
    CHECK_EQ(r2.error().code, std::string("cancelled"));
    auto ok = h.call("echo", Json::object({{"x", Json(1)}}));
    CHECK(ok.has_value());
    CHECK_EQ(h.status().starts, std::uint64_t{1});
    CHECK_EQ(h.status().crashes, std::uint64_t{0});
}

TEST(helper_errors_pass_through) {
    Helper h(demo_config("errors"));
    auto a = h.call("coded", Json());
    REQUIRE(!a);
    CHECK_EQ(a.error().code, std::string("not_found"));
    CHECK_EQ(a.error().message, std::string("no such voice"));
    auto b = h.call("no_such_method", Json());
    REQUIRE(!b);
    CHECK_EQ(b.error().code, std::string("unknown_method"));
    auto c = h.call("fail", Json());
    REQUIRE(!c);
    CHECK_EQ(c.error().code, std::string("failed"));
    auto big = h.call("echo", Json::object({{"blob", Json(std::string(kHelperMaxLine, 'a'))}}));
    REQUIRE(!big);
    CHECK_EQ(big.error().code, std::string("invalid"));
    auto u = h.call("unknown_id", Json());   // a result for an id nobody asked for is ignored
    REQUIRE(u.has_value());
    CHECK_EQ(u->str(), std::string("ok"));
    CHECK_EQ(h.status().crashes, std::uint64_t{0});
}

TEST(helper_restarts_after_crash_and_protocol_violations) {
    auto cfg = demo_config("crash");
    const auto log = cfg.log_path;
    Helper h(cfg);
    REQUIRE(h.call("echo", Json()).has_value());
    const pid_t first = h.status().pid;
    for (const char* method : {"crash", "huge_line", "bad_json"}) {
        auto r = h.call(method, Json::object({{"code", Json(9)}}));
        REQUIRE(!r);
        CHECK_EQ(r.error().code, std::string("unavailable"));
        CHECK(!pid_alive(first) || h.status().pid != first);
        auto again = h.call("echo", Json::object({{"after", Json(method)}}));
        REQUIRE(again.has_value());
        CHECK_EQ((*again)["after"].str(), std::string(method));
    }
    const auto st = h.status();
    CHECK_EQ(st.crashes, std::uint64_t{3});
    CHECK_EQ(st.starts, std::uint64_t{4});
    CHECK(st.last_error.find("protocol violation") != std::string::npos);
    CHECK(!pid_alive(first));
    h.shutdown();
    // stderr went to the log, rotated to .1 at each start: the crash message is in an older generation
    const auto rotated = read_file(std::filesystem::path(log.string() + ".1")) + read_file(log);
    CHECK(std::filesystem::exists(std::filesystem::path(log.string() + ".1")));
    (void)rotated;
}

TEST(helper_log_captures_stderr) {
    auto cfg = demo_config("log");
    std::error_code ec;
    std::filesystem::remove(cfg.log_path, ec);
    Helper h(cfg);
    REQUIRE(h.call("stray_print", Json()).has_value());
    h.shutdown();
    const auto text = read_file(cfg.log_path);
    CHECK(text.find("stray text that must not reach the protocol stream") != std::string::npos);
    CHECK(text.find("stray bytes on fd 1") != std::string::npos);
}

TEST(helper_log_rotates_by_size) {
    auto cfg = demo_config("logsize");
    cfg.max_log_bytes = 200;
    std::error_code ec;
    std::filesystem::remove(cfg.log_path, ec);
    Helper h(cfg);
    for (int i = 0; i < 10; ++i) REQUIRE(h.call("stray_print", Json()).has_value());
    h.shutdown();
    CHECK(std::filesystem::file_size(cfg.log_path, ec) <= 200);
    CHECK(std::filesystem::exists(std::filesystem::path(cfg.log_path.string() + ".1")));
}

TEST(helper_missing_heartbeats_mean_hung) {
    auto cfg = demo_config("hang");
    cfg.heartbeat_timeout = 1000ms;
    Helper h(cfg);
    const auto t0 = std::chrono::steady_clock::now();
    auto r = h.call("freeze", Json::object({{"seconds", Json(30)}}));
    REQUIRE(!r);
    CHECK_EQ(r.error().code, std::string("unavailable"));
    CHECK(std::chrono::steady_clock::now() - t0 < 6s);
    CHECK(h.status().last_error.find("heartbeat") != std::string::npos);
    CHECK(h.call("echo", Json()).has_value());
}

TEST(helper_start_failures_and_backoff) {
    for (const char* mode : {"--no-hello", "--bad-hello", "--exit-at-start"}) {
        auto cfg = demo_config("startfail", {mode});
        cfg.start_timeout = 1500ms;
        cfg.backoff_initial = 3s;
        Helper h(cfg);
        const auto t0 = std::chrono::steady_clock::now();
        auto st = h.start();
        REQUIRE(!st);
        CHECK_EQ(st.error().code, std::string("unavailable"));
        CHECK(std::chrono::steady_clock::now() - t0 < 10s);
        CallOptions o;
        o.timeout = 300ms;
        auto r = h.call("echo", Json(), o);   // within the backoff: refused at once
        REQUIRE(!r);
        CHECK(r.error().message.find("restarting") != std::string::npos);
        CHECK(!h.status().running);
    }
    HelperConfig missing = demo_config("nobinary");
    missing.argv = {"/nonexistent/python"};
    Helper m(missing);
    auto st = m.start();
    REQUIRE(!st);
    CHECK_EQ(st.error().code, std::string("unavailable"));
}

TEST(helper_shutdown_fails_pending_and_kills_the_group) {
    auto cfg = demo_config("shutdown");
    cfg.guardian = true;
    cfg.guardian_exe = current_executable().value_or("");
    auto h = std::make_unique<Helper>(cfg);
    auto child = h->call("spawn_child", Json());
    REQUIRE(child.has_value());
    const pid_t grandchild = static_cast<pid_t>((*child)["child"].int_or(0));
    const pid_t helper_pid = h->status().pid;
    REQUIRE(grandchild > 0);
    CHECK(pid_alive(grandchild));
    std::string code;
    std::jthread waiter([&] {
        auto r = h->call("sleep", Json::object({{"seconds", Json(60)}}));
        code = r ? "ok" : r.error().code;
    });
    std::this_thread::sleep_for(300ms);
    const auto t0 = std::chrono::steady_clock::now();
    h->shutdown();
    waiter.join();
    CHECK_EQ(code, std::string("shutdown"));
    CHECK(std::chrono::steady_clock::now() - t0 < 5s);
    CHECK(proctest::gone_within(helper_pid, 5s));
    const bool gc_gone = proctest::gone_within(grandchild, 5s);
    CHECK(gc_gone);
    if (!gc_gone) ::kill(grandchild, SIGKILL);
    h.reset();
    CHECK_EQ(proctest::my_children(), std::size_t{0});   // helper and guardian reaped
}

TEST(helper_hard_kill_then_restart) {
    Helper h(demo_config("kill"));
    REQUIRE(h.call("echo", Json()).has_value());
    const pid_t pid = h.status().pid;
    h.kill();
    CHECK(proctest::gone_within(pid, 5s));
    auto r = h.call("echo", Json::object({{"n", Json(2)}}));
    REQUIRE(r.has_value());
    CHECK(h.status().pid != pid);
}

TEST(helper_environment_is_explicit) {
    ::setenv("OPENAI_API_KEY", "CANARY", 1);
    Helper h(demo_config("env"));
    auto r = h.call("env", Json());
    ::unsetenv("OPENAI_API_KEY");
    REQUIRE(r.has_value());
    std::vector<std::string> keys;
    for (const auto& k : r->items()) keys.push_back(k.str());
    const auto has = [&](std::string_view k) { return std::ranges::find(keys, k) != keys.end(); };
    CHECK(!has("OPENAI_API_KEY"));
    CHECK(has("ASTRALA_HELPER_TMP"));
    CHECK(has("TORCH_FORCE_WEIGHTS_ONLY_LOAD"));
    CHECK(has("PATH"));
}

TEST(helper_files_by_path_in_the_private_dir) {
    Helper h(demo_config("files"));
    auto w = h.call("write_file", Json::object({{"size", Json(3 << 20)}}));
    REQUIRE(w.has_value());
    const std::filesystem::path p((*w)["path"].str());
    CHECK(p.parent_path() == h.temp_dir());
    std::error_code ec;
    CHECK_EQ(std::filesystem::file_size(p, ec), std::uintmax_t{3} << 20);
    auto bad = h.call("read_file", Json::object({{"path", Json("/etc/hosts")}}));
    REQUIRE(!bad);
    CHECK_EQ(bad.error().code, std::string("bad_request"));
}

TEST(helper_survives_random_bytes_and_truncated_lines) {
    auto cfg = demo_config("garbage");
    cfg.backoff_initial = 10ms;
    cfg.backoff_max = 20ms;
    Helper h(cfg);
    int restarts = 0;
    for (int seed = 1; seed <= 12; ++seed) {
        auto r = h.call("garbage", Json::object({{"seed", Json(seed)}, {"n", Json(64 + seed * 37)}}));
        if (!r && r.error().code == "unavailable") ++restarts;
    }
    const std::string valid = R"({"id":1,"event":"x","data":{"a":[1,2]}})";
    for (std::size_t cut = 1; cut < valid.size(); cut += 3) {
        auto r = h.call("raw", Json::object({{"text", Json(valid.substr(0, cut))}}));
        if (!r && r.error().code == "unavailable") ++restarts;
    }
    CHECK_EQ(restarts, 12 + static_cast<int>((valid.size() - 2) / 3 + 1));
    auto ok = h.call("echo", Json::object({{"alive", Json(true)}}));
    REQUIRE(ok.has_value());
    CHECK((*ok)["alive"].bool_or(false));
}

TEST(helper_asks_the_core_and_unanswered_means_deny) {
    Helper h(demo_config("ask"));
    std::vector<std::string> asked;
    CallOptions o;
    o.on_ask = [&](std::string_view question, const Json& data) -> Result<Json> {
        asked.push_back(std::string(question) + " " + data["url"].str());
        if (data["url"].str().starts_with("https://ok")) return Json(true);
        return fail("denied", "private address");
    };
    auto r = h.call("ask_urls", Json::object({{"urls", Json(Json::Array{Json("https://ok/"), Json("http://10.0.0.1/")})}}), o);
    REQUIRE(r.has_value());
    CHECK((*r)["https://ok/"].bool_or(false));
    CHECK_EQ((*r)["http://10.0.0.1/"].str(), std::string("denied"));
    CHECK_EQ(asked.size(), std::size_t{2});
    // no on_ask: every question is denied by the core
    auto d = h.call("ask_urls", Json::object({{"urls", Json(Json::Array{Json("https://ok/")})}}));
    REQUIRE(d.has_value());
    CHECK_EQ((*d)["https://ok/"].str(), std::string("denied"));
    CHECK_EQ(h.status().crashes, std::uint64_t{0});
}

TEST(helper_memory_limit_kills_the_helper) {
    auto cfg = demo_config("memory");
    cfg.memory_limit = std::uint64_t{150} << 20;
    cfg.memory_poll = 50ms;
    Helper h(cfg);
    REQUIRE(h.call("echo", Json()).has_value());
    std::this_thread::sleep_for(150ms);
    const auto before = h.status();
    CHECK(before.resident > 0);
    CHECK(before.resident < cfg.memory_limit);
    const pid_t pid = before.pid;
    auto r = h.call("hog", Json::object({{"mib", Json(300)}, {"seconds", Json(30)}}));
    REQUIRE(!r);
    CHECK_EQ(r.error().code, std::string("limit"));
    CHECK(h.status().last_error.find("memory limit") != std::string::npos);
    CHECK(proctest::gone_within(pid, 5s));
    CHECK(h.call("echo", Json()).has_value());   // restarted
}

TEST(sandbox_exec_runs_argv_with_a_0600_profile_file) {
#if !ASTRALA_MACOS
    std::fputs("SKIP sandbox_exec_runs_argv_with_a_0600_profile_file: Seatbelt (sandbox-exec) is macOS only; the Linux "
               "sandbox is tested in sandbox_test.cpp\n", stderr);
#else
    std::filesystem::create_directories(proctest::scratch() / "sandbox");
    const auto dir = std::filesystem::canonical(proctest::scratch() / "sandbox");   // Seatbelt matches real paths
    const auto profile = dir / "profile.sb";
    const auto target = dir / "written";
    std::error_code ec;
    std::filesystem::remove(profile, ec);
    std::filesystem::remove(target, ec);
    SpawnOptions o;
    o.argv = {"/usr/bin/touch", target.string()};
    auto w = wrap_in_sandbox(o, "(version 1)\n(allow default)\n(deny file-write* (subpath \"" + dir.string() + "\"))\n", profile);
    REQUIRE(w.has_value());
    CHECK_EQ(w->argv.front(), std::string(kSandboxExec));
    CHECK_EQ(w->argv[1], std::string("-f"));
    CHECK_EQ(w->argv[2], profile.string());
    CHECK_EQ(w->argv[3], std::string("/usr/bin/touch"));
    CHECK_EQ(std::filesystem::status(profile).permissions() & std::filesystem::perms::all,
             std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
    auto p = Process::spawn(*w);
    REQUIRE(p.has_value());
    CHECK(!p->wait().success());          // the profile forbids the write
    CHECK(!std::filesystem::exists(target));
    CHECK(!wrap_in_sandbox(o, "(version 1)", profile));   // never overwrites an existing file
    CHECK(!wrap_in_sandbox(o, "", dir / "p2.sb"));
    CHECK(!wrap_in_sandbox(o, std::string("a\0b", 3), dir / "p3.sb"));
    CHECK(!wrap_in_sandbox(o, "(version 1)", "relative.sb"));
    std::filesystem::remove_all(dir, ec);
#endif
}
