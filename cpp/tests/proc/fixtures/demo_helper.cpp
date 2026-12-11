// Demo helper: a TEST FIXTURE of the proc library (cpp/tests/proc/helper_test.cpp), the C++ peer of helper protocol
// v1 on astrala_helperkit. It replaced fixtures/demo_helper.py (2026-12-10). It never ships.
//
//     astrala-test-proc-demo-helper [--no-hello] [--bad-hello] [--exit-at-start]
//
// To misbehave on purpose it keeps its own copy of the protocol stream (raw lines: huge_line, bad_json, garbage, raw,
// unknown_id) and stops itself with SIGSTOP to stop its heartbeats (freeze). Raw lines are written with one write()
// each; the ones the tests send small are under PIPE_BUF, so a heartbeat cannot land inside them.
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#if defined(__APPLE__)
#include <crt_externs.h>
static char** env_array() { return *_NSGetEnviron(); }
#else
extern char** environ;
static char** env_array() { return environ; }
#endif
#include <cstdio>
#include <cstring>
#include <format>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "astrala/helperkit/helper.hpp"

using astrala::Json;
using astrala::Result;
using astrala::helperkit::Request;
using namespace std::chrono_literals;

namespace {

int g_proto = -1;   // the protocol stream (a private duplicate of the original stdout)

void raw_line(std::string line) {
    line.push_back('\n');
    std::string_view s(line);
    while (!s.empty()) {
        const ssize_t n = ::write(g_proto, s.data(), s.size());
        if (n <= 0) return;
        s.remove_prefix(static_cast<std::size_t>(n));
    }
}

double num(const Json& params, std::string_view key, double fallback) {
    return params.is_object() && params.contains(key) && params[key].is_number() ? params[key].double_or(fallback) : fallback;
}

std::chrono::milliseconds secs(double s) { return std::chrono::milliseconds(static_cast<std::int64_t>(std::max(0.0, s) * 1000.0)); }

astrala::Error error(std::string code, std::string message) { return astrala::Error{std::move(code), std::move(message), 500}; }

std::string octal_mode(mode_t m) { return std::format("0o{:o}", m & 0777u); }

}   // namespace

int main(int argc, char** argv) {
    const std::vector<std::string> args(argv + 1, argv + argc);
    const auto has = [&](std::string_view a) { return std::ranges::find(args, a) != args.end(); };
    if (has("--exit-at-start")) return 4;
    if (has("--no-hello")) {
        std::this_thread::sleep_for(60s);
        return 0;
    }
    if (has("--bad-hello")) {
        std::fputs("{\"hello\":{\"protocol\":99}}\n", stdout);
        std::fflush(stdout);
        std::this_thread::sleep_for(60s);
        return 0;
    }
    // The protocol stream is a private copy of fd 1; fd 1 then points at stderr (the core's log), as helperkit does.
    g_proto = ::dup(1);
    if (g_proto < 0 || ::dup2(2, 1) < 0) return 2;

    astrala::helperkit::Helper helper({.name = "demo", .capabilities = Json::object({{"demo", true}})});
    auto& h = helper;
    auto add = [&](std::string_view name, astrala::helperkit::Method fn) { (void)h.method(name, std::move(fn)); };

    add("echo", [](Request& req) -> Result<Json> { return req.params(); });
    add("stream", [](Request& req) -> Result<Json> {
        const auto n = static_cast<std::int64_t>(num(req.params(), "n", 3));
        const double delay = num(req.params(), "delay", 0.0);
        for (std::int64_t i = 0; i < n; ++i) {
            if (auto s = req.check_cancelled(); !s) return std::unexpected(s.error());
            if (auto s = req.emit("token", Json::object({{"i", i}})); !s) return std::unexpected(s.error());
            if (delay > 0) {
                if (auto s = req.sleep(secs(delay)); !s) return std::unexpected(s.error());
            }
        }
        return Json::object({{"count", n}});
    });
    add("sleep", [](Request& req) -> Result<Json> {
        if (auto s = req.sleep(secs(num(req.params(), "seconds", 1.0))); !s) return std::unexpected(s.error());
        return Json("slept");
    });
    add("stubborn", [](Request& req) -> Result<Json> {   // a long job that ignores cancellation
        std::this_thread::sleep_for(secs(num(req.params(), "seconds", 60)));
        return Json("done");
    });
    add("crash", [](Request& req) -> Result<Json> {
        std::fputs("crashing on purpose\n", stderr);
        std::fflush(stderr);
        ::_exit(static_cast<int>(num(req.params(), "code", 3)));
    });
    add("huge_line", [](Request& req) -> Result<Json> {
        const auto n = static_cast<std::size_t>(num(req.params(), "bytes", 2 << 20));
        raw_line(std::format(R"({{"id":{},"result":"{}"}})", req.id(), std::string(n, 'x')));
        std::this_thread::sleep_for(5s);
        return Json("late");
    });
    add("bad_json", [](Request&) -> Result<Json> {
        raw_line("{not json");
        std::this_thread::sleep_for(5s);
        return Json("late");
    });
    add("garbage", [](Request& req) -> Result<Json> {
        std::uint64_t x = static_cast<std::uint64_t>(num(req.params(), "seed", 1)) * 0x9E3779B97F4A7C15ULL + 1;
        const auto n = static_cast<std::size_t>(num(req.params(), "n", 100));
        std::string data;
        for (std::size_t i = 0; i < n; ++i) {
            x ^= x >> 12;
            x ^= x << 25;
            x ^= x >> 27;
            const auto b = static_cast<char>((x * 0x2545F4914F6CDD1DULL) >> 56);
            data.push_back(b == '\n' ? ' ' : b);
        }
        raw_line(data);
        std::this_thread::sleep_for(5s);
        return Json("late");
    });
    add("raw", [](Request& req) -> Result<Json> {   // one raw protocol line (mutation tests)
        const Json& t = req.params()["text"];
        raw_line(t.is_string() ? t.str() : std::string());
        return Json("sent");
    });
    add("freeze", [](Request&) -> Result<Json> {   // no more heartbeats from here on: the whole process stops
        ::raise(SIGSTOP);
        return Json("thawed");
    });
    add("write_file", [](Request& req) -> Result<Json> {
        const auto size = static_cast<std::size_t>(num(req.params(), "size", 1 << 20));
        auto p = req.temp_path(".bin");
        if (!p) return std::unexpected(p.error());
        std::ofstream f(*p, std::ios::binary);
        const std::string block(size, '\x01');
        f.write(block.data(), static_cast<std::streamsize>(block.size()));
        if (!f) return std::unexpected(error("io", "cannot write"));
        return Json::object({{"path", p->string()}});
    });
    add("read_file", [](Request& req) -> Result<Json> {
        auto p = req.resolve_path(req.params()["path"]);
        if (!p) return std::unexpected(p.error());
        std::error_code ec;
        const auto size = std::filesystem::file_size(*p, ec);
        if (ec) return std::unexpected(error("not_found", ec.message()));
        return Json::object({{"size", static_cast<std::int64_t>(size)}});
    });
    add("env", [](Request&) -> Result<Json> {
        std::vector<std::string> keys;
        for (char** e = env_array(); e != nullptr && *e != nullptr; ++e) {
            const std::string_view kv(*e);
            keys.emplace_back(kv.substr(0, kv.find('=')));
        }
        std::ranges::sort(keys);
        Json out = Json::array();
        for (auto& k : keys) out.push_back(Json(k));
        return out;
    });
    add("fail", [](Request&) -> Result<Json> { return std::unexpected(error("failed", "ValueError: boom")); });
    add("coded", [](Request&) -> Result<Json> { return std::unexpected(error("not_found", "no such voice")); });
    add("stray_print", [](Request&) -> Result<Json> {
        std::puts("stray text that must not reach the protocol stream");
        std::fflush(stdout);
        const std::string_view b = "stray bytes on fd 1\n";
        (void)::write(1, b.data(), b.size());
        return Json("ok");
    });
    add("info", [&h](Request&) -> Result<Json> {
        struct stat sb {};
        ::stat(h.tmpdir().c_str(), &sb);
        std::error_code ec;
        return Json::object({{"pid", static_cast<std::int64_t>(::getpid())}, {"pgid", static_cast<std::int64_t>(::getpgid(0))},
                             {"cwd", std::filesystem::current_path(ec).string()}, {"tmp", h.tmpdir().string()},
                             {"tmp_mode", octal_mode(sb.st_mode)}});
    });
    add("spawn_child", [](Request&) -> Result<Json> {   // a grandchild that sleeps (it must die with the helper's group)
        const pid_t pid = ::fork();
        if (pid == 0) {
            for (int fd = 0; fd < 256; ++fd) ::close(fd);
            ::sleep(120);
            ::_exit(0);
        }
        return Json::object({{"child", static_cast<std::int64_t>(pid)}});
    });
    add("unknown_id", [](Request&) -> Result<Json> {
        raw_line(R"({"id":987654321,"result":"nobody asked"})");
        return Json("ok");
    });
    add("nan", [](Request&) -> Result<Json> { return Json(std::nan("")); });
    add("big_result", [](Request& req) -> Result<Json> {
        return Json(std::string(static_cast<std::size_t>(num(req.params(), "bytes", 2 << 20)), 'y'));
    });
    add("ask_urls", [](Request& req) -> Result<Json> {   // a refusal or no answer is a deny
        Json out = Json::object();
        const auto timeout = secs(num(req.params(), "timeout", 5));
        for (const auto& u : req.params()["urls"].items()) {
            if (!u.is_string()) continue;
            auto r = req.ask("may_load", Json::object({{"url", u}}), timeout);
            if (r) out.set(u.str(), Json(r->truthy()));
            else out.set(u.str(), Json(r.error().code));
        }
        return out;
    });
    add("hog", [](Request& req) -> Result<Json> {   // hold N MiB resident until cancelled (memory-limit tests)
        const auto mib = static_cast<std::size_t>(num(req.params(), "mib", 100));
        std::vector<unsigned char> block(mib * 1024 * 1024);
        for (std::size_t i = 0; i < block.size(); i += 4096) block[i] = 1;
        if (auto s = req.sleep(secs(num(req.params(), "seconds", 30))); !s) return std::unexpected(s.error());
        return Json(static_cast<std::int64_t>(block.size()));
    });

    astrala::helperkit::RunOptions ro;
    ro.out_fd = g_proto;
    ro.redirect_stdout = false;
    return helper.run(ro);
}
