// Test helper (never shipped): speaks protocol v1 through astrala_helperkit and misbehaves on request. Used by the
// helperkit tests (round trip through proc::Helper) and the feat_helpers host tests (hostile helpers through the real
// ProcessHelperHost). Replaces cpp/tests/feat_helpers/fixtures/fake_helper.py.
//
//   astrala-fake-helper [--name N] [--crash-at-start] [--slow-hello MS] [--workers N]
//
// Raw garbage is written to the protocol stream through a descriptor this program duplicated itself (helperkit has
// no write_raw on purpose).
#if ASTRALA_WINDOWS
#include <direct.h>
#include <fcntl.h>
#include <io.h>
#include <process.h>
#include <sys/stat.h>

#include <filesystem>

#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#endif
#include "http/tsock.hpp"   // Winsock on Windows; the POSIX calls themselves elsewhere

#include <atomic>
#include <charconv>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <format>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "astrala/helperkit/helper.hpp"

#if !ASTRALA_WINDOWS
extern char** environ;
#endif

using astrala::Json;
using astrala::Result;
using astrala::helperkit::Request;
using namespace std::chrono_literals;

namespace {

int g_out = -1;   // this program's own copy of the protocol stream (for raw garbage only)

void raw(std::string_view s) {
    while (!s.empty()) {
#if ASTRALA_WINDOWS
        const int n = ::_write(g_out, s.data(), static_cast<unsigned>(s.size() > 0x40000000u ? 0x40000000u : s.size()));
#else
        const ssize_t n = ::write(g_out, s.data(), s.size());
#endif
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return;
        }
        s.remove_prefix(static_cast<std::size_t>(n));
    }
}

long long arg_int(const Json& p, std::string_view key, long long fallback) { return p[key].is_int() ? p[key].int_or(fallback) : fallback; }

Result<Json> stall(Request& req, std::chrono::milliseconds d) {
    if (auto s = req.sleep(d); !s) return std::unexpected(s.error());
    return Json::object();
}

}   // namespace

int main(int argc, char** argv) {
    std::string name = "fake";
    std::size_t workers = 4;
    long long slow_hello_ms = 0;
    for (int i = 1; i < argc; ++i) {
        const std::string_view a(argv[i]);
        if (a == "--crash-at-start") return 5;
        if (a == "--name" && i + 1 < argc) name = argv[++i];
        else if (a == "--slow-hello" && i + 1 < argc) slow_hello_ms = std::atoll(argv[++i]);
        else if (a == "--workers" && i + 1 < argc) workers = static_cast<std::size_t>(std::atoll(argv[++i]));
    }
    if (slow_hello_ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(slow_hello_ms));

    astrala::helperkit::Helper helper({.name = name, .max_workers = workers,
                                       .capabilities = Json::object({{"fake", true}}), .model_guard = false});
    auto add = [&](std::string_view n, astrala::helperkit::Method fn) { (void)helper.method(n, std::move(fn)); };

    add("echo", [](Request& r) -> Result<Json> { return r.params(); });
    add("env", [](Request&) -> Result<Json> {
        Json env = Json::object();
#if ASTRALA_WINDOWS
        for (char** e = _environ; *e != nullptr; ++e) {
#else
        for (char** e = environ; *e != nullptr; ++e) {
#endif
            const std::string_view kv(*e);
            const auto eq = kv.find('=');
            if (eq != std::string_view::npos) env.set(kv.substr(0, eq), kv.substr(eq + 1));
        }
        char cwd[4096] = {};
#if ASTRALA_WINDOWS
        const bool have = ::_getcwd(cwd, static_cast<int>(sizeof cwd)) != nullptr;
        const long long pid = ::_getpid();
#else
        const bool have = ::getcwd(cwd, sizeof cwd) != nullptr;
        const long long pid = static_cast<long long>(::getpid());
#endif
        return Json::object({{"env", std::move(env)}, {"pid", pid},
                             {"cwd", have ? std::string(cwd) : std::string()}});
    });
    add("stream", [](Request& r) -> Result<Json> {
        const long long n = arg_int(r.params(), "n", 3);
        for (long long i = 0; i < n; ++i)
            if (auto s = r.emit("token", Json::object({{"text", std::format("t{}", i)}})); !s) return std::unexpected(s.error());
        return Json::object({{"n", n}});
    });
    add("slow", [](Request& r) -> Result<Json> { return stall(r, std::chrono::milliseconds(arg_int(r.params(), "ms", 30'000))); });
    add("fail", [](Request& r) -> Result<Json> {
        return astrala::fail(std::string(r.params()["code"].string_or("custom")), std::string(r.params()["message"].string_or("it failed")));
    });
    add("throw", [](Request&) -> Result<Json> { throw std::runtime_error("boom"); });
    add("big_result", [](Request& r) -> Result<Json> {
        return Json::object({{"blob", std::string(static_cast<std::size_t>(arg_int(r.params(), "bytes", 2 << 20)), 'b')}});
    });
    add("big_event", [](Request& r) -> Result<Json> {
        auto s = r.emit("blob", std::string(2u << 20, 'e'));
        return Json::object({{"emit_error", s ? std::string() : s.error().code}});
    });
    add("ask", [](Request& r) -> Result<Json> {
        const auto t = std::chrono::milliseconds(arg_int(r.params(), "timeout_ms", 30'000));
        auto a = r.ask(r.params()["question"].string_or("may_load"), r.params()["data"], t);
        if (!a) return Json::object({{"denied", true}, {"code", a.error().code}, {"message", a.error().message}});
        return Json::object({{"answer", *a}});
    });
    add("many_asks", [](Request& r) -> Result<Json> {   // 20 questions from 20 threads: at most 16 may wait
        std::atomic<int> too_many{0};
        std::vector<std::jthread> ts;
        for (int i = 0; i < 20; ++i)
            ts.emplace_back([&] {
                auto a = r.ask("hold", Json(), 1500ms);
                if (!a && a.error().code == "too_many_asks") ++too_many;
            });
        ts.clear();
        return Json::object({{"too_many", too_many.load()}});
    });
    add("temp", [](Request& r) -> Result<Json> {
        auto p = r.temp_path(".txt");
        if (!p) return std::unexpected(p.error());
        std::ofstream(*p) << "hello";
        return Json::object({{"path", p->string()}});
    });
    add("resolve", [](Request& r) -> Result<Json> {
        auto p = r.resolve_path(r.params()["path"]);
        if (!p) return std::unexpected(p.error());
        return Json::object({{"path", p->string()}});
    });
    add("bad_suffix", [](Request& r) -> Result<Json> {
        auto p = r.temp_path("a/b");
        return Json::object({{"code", p ? std::string() : p.error().code}});
    });

    // ---- hostile behaviour (the core must kill and restart this process)
    add("huge_line", [](Request& r) -> Result<Json> {   // one frame far over the 1 MiB limit
        raw(std::format("{{\"id\":{},\"event\":\"x\",\"data\":\"", r.id()));
        raw(std::string(3u << 20, 'a'));
        raw("\"}\n");
        return stall(r, 30s);
    });
    add("flood", [](Request&) -> Result<Json> {         // endless output without a newline
        const std::string chunk(65536, 'z');
        while (true) raw(chunk);
    });
    add("bad_json", [](Request& r) -> Result<Json> {
        raw("{\"id\": 1, \"result\": \n");
        return stall(r, 30s);
    });
    add("second_hello", [](Request& r) -> Result<Json> {
        raw("{\"hello\":{\"protocol\":1,\"helper\":\"fake\",\"pid\":1}}\n");
        return stall(r, 30s);
    });
    add("hang", [](Request& r) -> Result<Json> {         // the whole process stops: no heartbeats either
#if ASTRALA_WINDOWS
        (void)r;
        return astrala::fail("unavailable", "hang: no SIGSTOP on Windows");
#else
        ::kill(::getpid(), SIGSTOP);
        return stall(r, 30s);
#endif
    });
    add("exit_mid", [](Request& r) -> Result<Json> {     // dies in the middle of a stream
        (void)r.emit("token", Json::object({{"text", "partial"}}));
        std::this_thread::sleep_for(50ms);
        ::_exit(7);
    });
    add("ignore_cancel", [](Request& r) -> Result<Json> {   // never looks at cancellation, never returns in time
        const auto ms = arg_int(r.params(), "ms", 600'000);
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        while (std::chrono::steady_clock::now() < end) std::this_thread::sleep_for(20ms);
        return Json::object({{"finished", true}});
    });
    add("write_file", [](Request& r) -> Result<Json> {    // writes where it is told; the sandbox refuses outside
        const std::string p(r.params()["path"].string_or(""));
#if ASTRALA_WINDOWS
        const std::filesystem::path wp(std::u8string(p.begin(), p.end()));
        const int fd = ::_wopen(wp.c_str(), _O_WRONLY | _O_CREAT | _O_TRUNC | _O_BINARY | _O_NOINHERIT, _S_IREAD | _S_IWRITE);
        if (fd < 0) return astrala::fail("failed", std::format("PermissionError: {}", std::strerror(errno)));
        (void)::_write(fd, "x", 1);
        ::_close(fd);
#else
        const int fd = ::open(p.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (fd < 0) return astrala::fail("failed", std::format("PermissionError: {}", std::strerror(errno)));
        (void)::write(fd, "x", 1);
        ::close(fd);
#endif
        return Json::object({{"path", p}});
    });
    add("make_output", [](Request& r) -> Result<Json> {   // a file in the temp folder, or a link pointing out
        auto p = r.temp_path(".txt");
        if (!p) return std::unexpected(p.error());
        if (r.params()["link_to"].is_string()) {
#if ASTRALA_WINDOWS
            const std::string to = r.params()["link_to"].str();
            std::error_code ec;
            std::filesystem::create_symlink(std::filesystem::path(std::u8string(to.begin(), to.end())), *p, ec);
            if (ec) return astrala::fail("failed", "symlink");
#else
            if (::symlink(r.params()["link_to"].str().c_str(), p->c_str()) != 0) return astrala::fail("failed", "symlink");
#endif
        } else {
            std::ofstream(*p) << "hello";
        }
        return Json::object({{"path", p->string()}});
    });
    add("connect", [](Request& r) -> Result<Json> {       // network attempt: must fail in the sandbox
        const int s = tsock::socket(AF_INET, SOCK_STREAM, 0);
        if (s < 0) return Json::object({{"connected", false}, {"error", std::strerror(errno)}});
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(static_cast<std::uint16_t>(arg_int(r.params(), "port", 1)));
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        const bool ok = tsock::connect(s, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0;   // C API boundary
        const int err = errno;
        tsock::close(s);
        return Json::object({{"connected", ok}, {"error", ok ? std::string() : std::string(std::strerror(err))}});
    });
    add("fork_children", [](Request& r) -> Result<Json> {   // fork-bomb attempt, bounded: children that sleep
#if ASTRALA_WINDOWS
        (void)r;
        return astrala::fail("unavailable", "fork_children: no fork() on Windows");
#else
        const long long want = arg_int(r.params(), "n", 50);
        Json pids = Json::array();
        long long refused = 0;
        for (long long i = 0; i < want; ++i) {
            const pid_t p = ::fork();
            if (p == 0) {
                ::sleep(120);
                ::_exit(0);
            }
            if (p < 0) ++refused;
            else pids.push_back(static_cast<long long>(p));
        }
        return Json::object({{"pids", std::move(pids)}, {"refused", refused}});
#endif
    });

#if ASTRALA_WINDOWS
    g_out = ::_dup(1);
    if (g_out < 0) return 2;
    (void)::_setmode(g_out, _O_BINARY);
    ::_dup2(2, 1);
#else
    g_out = ::fcntl(1, F_DUPFD_CLOEXEC, 3);
    if (g_out < 0) return 2;
    ::dup2(2, 1);
#endif
    return helper.run({.in_fd = 0, .out_fd = g_out, .redirect_stdout = false});
}
