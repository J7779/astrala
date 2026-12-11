// The core side of the custom_tool helper's network access (helperkit/customtool_http.hpp) with the real `custom_tool`
// program, run under sandbox-exec with (deny network*) and (deny process-fork) as the helper host runs it: the tool
// reaches the network only through ask("http"), answered by the guarded client. The "public" server is a loopback
// fake reached through netclient's test seam (port 19652). Adapted from the engine-conversion snapshot's
// cpp/tests/feat_helpers/customtool_test.cpp.
#include "http/tsock.hpp"

#include <atomic>
#include <filesystem>
#include <format>
#include <thread>

#include "astrala/base/fs.hpp"
#include "astrala/helperkit/customtool.hpp"
#include "astrala/helperkit/customtool_http.hpp"
#include "astrala/netclient/guard.hpp"
#include "astrala/proc/helper.hpp"
#include "test.hpp"
#include <cstdio>

// JavaScriptCore exists only on macOS (src/helperkit/CMakeLists.txt): elsewhere the JavaScript programs are not built
// and the tests that run them are skipped with a note.
[[maybe_unused]] static bool skip_without_js(const char* test) {
#if ASTRALA_HAVE_JS
    (void)test;
    return false;
#else
    std::fprintf(stderr, "SKIP %s: needs JavaScriptCore (macOS only)\n", test);
    return true;
#endif
}

using namespace astrala;
using namespace std::chrono_literals;
namespace ct = astrala::helperkit::customtool;

namespace {

constexpr std::uint16_t kFakePort = 19652;
// A tiny HTTP/1.1 server on 127.0.0.1:kFakePort: answers "echo:<method> <target> <body>" and counts connections.
class FakeServer {
public:
    FakeServer() {
        fd_ = tsock::socket(AF_INET, SOCK_STREAM, 0);
        int one = 1;
#if ASTRALA_WINDOWS
        (void)tsock::setsockopt(fd_, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, &one, sizeof one);
#else
        (void)tsock::setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
#endif
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(kFakePort);
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ok_ = tsock::bind(fd_, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0 && tsock::listen(fd_, 8) == 0;   // C API boundary
        thread_ = std::jthread([this](std::stop_token st) { serve(st); });
    }
    ~FakeServer() {
        thread_.request_stop();
        thread_.join();
        tsock::close(fd_);
    }
    FakeServer(const FakeServer&) = delete;
    FakeServer& operator=(const FakeServer&) = delete;
    [[nodiscard]] bool ok() const { return ok_; }
    [[nodiscard]] int connections() const { return connections_.load(); }

private:
    void serve(const std::stop_token& st) {
        while (!st.stop_requested()) {
            tsock::PollFd p{fd_, POLLIN, 0};
            if (tsock::poll(&p, 1, 100) <= 0) continue;
            const int c = tsock::accept(fd_, nullptr, nullptr);
            if (c < 0) continue;
            ++connections_;
            std::string req;
            char buf[4096];
            std::size_t need = std::string::npos;
            while (true) {
                tsock::PollFd q{c, POLLIN, 0};
                if (tsock::poll(&q, 1, 2000) <= 0) break;
                const tsock::ssize_type n = tsock::read(c, buf, sizeof buf);
                if (n <= 0) break;
                req.append(buf, static_cast<std::size_t>(n));
                const auto end = req.find("\r\n\r\n");
                if (end != std::string::npos && need == std::string::npos) {
                    std::size_t len = 0;
                    if (auto cl = req.find("Content-Length: "); cl != std::string::npos && cl < end) len = std::stoul(req.substr(cl + 16));
                    need = end + 4 + len;
                }
                if (need != std::string::npos && req.size() >= need) break;
            }
            const auto sp1 = req.find(' '), sp2 = req.find(' ', sp1 + 1);
            const auto end = req.find("\r\n\r\n");
            std::string body = "echo:" + req.substr(0, sp1) + " " + req.substr(sp1 + 1, sp2 - sp1 - 1) + " " +
                               (end == std::string::npos ? std::string() : req.substr(end + 4));
            if (req.find("/big") != std::string::npos) body = std::string(700 * 1024, 'B');
            const std::string resp = std::format("HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nSet-Cookie: s=1\r\n"
                                                 "Content-Length: {}\r\nConnection: close\r\n\r\n{}", body.size(), body);
            std::string_view v(resp);
            while (!v.empty()) {
                const tsock::ssize_type n = tsock::write(c, v.data(), v.size());
                if (n <= 0) break;
                v.remove_prefix(static_cast<std::size_t>(n));
            }
            tsock::close(c);
        }
    }
    int fd_ = -1;
    bool ok_ = false;
    std::atomic<int> connections_{0};
    std::jthread thread_;
};

// api.example.test -> a public address; the connect seam sends that address to the loopback fake.
class FakeResolver final : public netclient::Resolver {
public:
    Result<std::vector<netclient::IpAddress>> resolve(std::string_view host, std::uint16_t, const netclient::ResolveContext&) override {
        if (host == "api.example.test") return std::vector<netclient::IpAddress>{*netclient::parse_ip("93.184.216.34")};
        if (host == "inside.example.test") return std::vector<netclient::IpAddress>{*netclient::parse_ip("127.0.0.1")};
        return fail("blocked", "unknown host");
    }
};

ct::HttpOptions seam() {
    ct::HttpOptions o;
    o.client.resolver = std::make_shared<FakeResolver>();
    o.client.test.connect_override = [](const netclient::IpAddress& ip, std::uint16_t port) -> std::optional<netclient::Endpoint> {
        if (ip.to_string() == "93.184.216.34" && port == 80) return netclient::Endpoint{*netclient::parse_ip("127.0.0.1"), kFakePort};
        return std::nullopt;
    };
    return o;
}

// The custom_tool program inside a Seatbelt profile without network and without process creation.
proc::HelperConfig sandboxed_tool(const std::string& name) {
    proc::HelperConfig c;
    c.name = "custom_tool";
    c.argv = {"/usr/bin/sandbox-exec", "-p", "(version 1)\n(allow default)\n(deny network*)\n(deny process-fork)\n", ASTRALA_CUSTOM_TOOL};
    std::filesystem::path p = std::filesystem::weakly_canonical(ASTRALA_NP02_SCRATCH) / "tool-http" / name;
    std::error_code ec;
    std::filesystem::remove_all(p, ec);
    (void)fs::create_directories(p, 0700);
    c.temp_root = std::filesystem::canonical(p);
    c.log_path = c.temp_root / "helper.log";
    c.start_timeout = 20'000ms;
    c.shutdown_grace = 2'000ms;
    return c;
}

Json run_tool(const std::string& name, const std::string& code, std::function<Result<Json>(std::string_view, const Json&)> on_ask) {
    proc::Helper h(sandboxed_tool(name));
    auto r = h.call("run", Json::object({{"code", code}, {"args", Json::object()}}),
                    {.timeout = 30'000ms, .on_event = {}, .stop = {}, .on_ask = std::move(on_ask)});
    if (!r) return Json::object({{"call_error", r.error().code}, {"message", r.error().message}});
    return *r;
}

}   // namespace

TEST(customtool_http_through_the_guarded_client_from_a_sandboxed_tool) {
    if (skip_without_js("customtool_http_through_the_guarded_client_from_a_sandboxed_tool")) return;
    FakeServer server;
    REQUIRE(server.ok());
    auto r = run_tool("http",
                      "function run() {\n"
                      "  const g = http.get('http://api.example.test/ping?q=1');\n"
                      "  const p = http.post('http://api.example.test/save', 'data=1', {'Content-Type': 'text/plain'});\n"
                      "  const big = http.get('http://api.example.test/big');\n"
                      "  const refused = [];\n"
                      "  for (const u of ['http://127.0.0.1:" + std::to_string(kFakePort) + "/', 'http://inside.example.test/',\n"
                      "                   'http://localhost:" + std::to_string(kFakePort) + "/', 'http://api.example.test:" +
                          std::to_string(kFakePort) + "/', 'file:///etc/hosts', 'http://169.254.169.254/latest/meta-data/']) {\n"
                      "    try { http.get(u); refused.push('WENT ' + u) } catch (e) { refused.push('no') }\n"
                      "  }\n"
                      "  return {g: g.body, gs: g.status, p: p.body, cookie: g.headers['set-cookie'] || null,\n"
                      "          ct: g.headers['content-type'], big: big.body.length, cut: big.truncated, refused};\n"
                      "}",
                      ct::on_ask(seam()));
    if (!r["ok"].bool_or(false)) std::fprintf(stderr, "tool result: %s\n", r.dump().c_str());
    REQUIRE(r["ok"].bool_or(false));
    const Json& v = r["result"];
    CHECK_EQ(std::string(v["g"].str()), std::string("echo:GET /ping?q=1 "));
    CHECK_EQ(v["gs"].int_or(0), 200);
    CHECK_EQ(std::string(v["p"].str()), std::string("echo:POST /save data=1"));
    CHECK(v["cookie"].is_null());
    CHECK_EQ(std::string(v["ct"].str()), std::string("text/plain"));
    CHECK_EQ(v["big"].int_or(0), static_cast<long long>(ct::kMaxResponseBody));
    CHECK(v["cut"].bool_or(false));
    for (const auto& x : v["refused"].items()) CHECK_EQ(std::string(x.str()), std::string("no"));
    CHECK_EQ(server.connections(), 3);   // the refused ones never connected
}

TEST(customtool_http_refuses_the_apps_own_listener_and_other_questions) {
    FakeServer server;
    REQUIRE(server.ok());
    netclient::own_listeners().add("127.0.0.1", kFakePort);
    auto r = ct::answer_http(Json::object({{"url", std::format("http://127.0.0.1:{}/api/settings", kFakePort)}}), seam());
    CHECK(!r.has_value());
    if (!r) CHECK_EQ(r.error().code, std::string("blocked"));
    auto r2 = ct::answer_http(Json::object({{"url", "http://inside.example.test/"}}), seam());
    CHECK(!r2.has_value());
    netclient::own_listeners().remove("127.0.0.1", kFakePort);
    CHECK_EQ(server.connections(), 0);
    auto ask = ct::on_ask(seam());
    auto other = ask("fetch_file", Json::object({{"path", "/etc/hosts"}}));
    CHECK(!other.has_value() && other.error().code == "denied");
    auto inv = ct::answer_http(Json::object({{"url", "http://api.example.test/"}, {"headers", Json::object({{"Host", "x"}})}}), seam());
    CHECK(!inv.has_value() && inv.error().code == "invalid");
}

TEST(customtool_sandboxed_tool_cannot_open_sockets_itself) {
    if (skip_without_js("customtool_sandboxed_tool_cannot_open_sockets_itself")) return;
    // No socket API exists in the tool's JavaScript; the profile denies the network to the process anyway. A tool
    // that tries the usual browser/Node names gets exceptions, and a Python tool is refused before it runs.
    auto r = run_tool("nonet",
                      "function run() { const out = [];\n"
                      "  for (const f of [() => fetch('http://93.184.216.34/'), () => new XMLHttpRequest(), () => require('net'),\n"
                      "                   () => new WebSocket('ws://127.0.0.1:1/')]) {\n"
                      "    try { f(); out.push('WENT') } catch (e) { out.push('no') } }\n"
                      "  return out; }",
                      {});
    REQUIRE(r["ok"].bool_or(false));
    for (const auto& x : r["result"].items()) CHECK_EQ(std::string(x.str()), std::string("no"));
    auto py = run_tool("py", "def run(text):\n    return text\n", {});
    CHECK_EQ(std::string(py["error"].str()), std::string(ct::kPythonToolMessage));
}
