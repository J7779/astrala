// The `browser` helper program end to end: started by proc::Helper (the core's client), every page request asked of
// a fake core through on_ask. The fake core plays feat_devtools::browser::FetchBroker: it refuses every address but
// the pages server (so "the app's own listener" on kPortHelperOwn is refused), fetches with a plain GET (no redirect
// following) and writes the body into the helper's temp folder. Ported cases: browser.py's limits and texts.
#if ASTRALA_WINDOWS
#include <cstdio>

#include "test.hpp"

TEST(helper_browser_windows) {
    std::fputs("  SKIPPED helper_* / browser_ported_*: Browser::launch is unavailable on Windows (no headless browser yet)\n", stderr);
}
#elif defined(CDP_HELPER_BIN)

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <format>
#include <fstream>
#include <mutex>
#include <thread>

#include "astrala/cdp/render.hpp"
#include "astrala/proc/helper.hpp"
#include "common.hpp"
#include "test.hpp"
#include "testserver.hpp"

using namespace astrala;
using namespace cdptest;

namespace {

// Plain blocking GET to 127.0.0.1:port; at most `cap` body bytes kept.
struct Got {
    int status = 0;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
};
std::optional<Got> http_get(std::uint16_t port, const std::string& path, std::size_t cap) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return std::nullopt;
    timeval tv{5, 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
        ::close(fd);
        return std::nullopt;
    }
    const std::string req = std::format("GET {} HTTP/1.1\r\nHost: 127.0.0.1:{}\r\nConnection: close\r\n\r\n", path, port);
    (void)::send(fd, req.data(), req.size(), 0);
    std::string in;
    char buf[65536];
    for (;;) {
        const ssize_t n = ::recv(fd, buf, sizeof buf, 0);
        if (n <= 0) break;
        in.append(buf, static_cast<std::size_t>(n));
        if (in.size() > cap + 65536) break;
    }
    ::close(fd);
    const auto end = in.find("\r\n\r\n");
    if (end == std::string::npos) return std::nullopt;
    Got g;
    g.status = std::atoi(in.c_str() + 9);
    std::size_t pos = in.find("\r\n") + 2;
    while (pos < end) {
        const auto eol = in.find("\r\n", pos);
        const std::string line = in.substr(pos, eol - pos);
        const auto colon = line.find(':');
        if (colon != std::string::npos) {
            g.headers.emplace_back(line.substr(0, colon), line.substr(line.find_first_not_of(' ', colon + 1)));
        }
        pos = eol + 2;
    }
    g.body = in.substr(end + 4, cap);
    return g;
}

struct FakeCore {
    FakeCore(std::uint16_t port, std::filesystem::path dir) : pages_port(port), tmp(std::move(dir)) {}
    std::uint16_t pages_port;
    std::filesystem::path tmp;
    std::mutex m;
    std::vector<std::string> asked;
    std::atomic<int> n{0};
    std::atomic<std::size_t> gets{0};   // connections the fake core made to the pages server
    // Special answers by path (return nullopt to fall through to the normal fetch).
    std::function<std::optional<Result<Json>>(const std::string& path)> special;

    Result<Json> answer(std::string_view question, const Json& d) {
        if (question != "fetch") return fail("denied", "unknown question");
        const std::string url = d["url"].str();
        {
            std::lock_guard lk(m);
            asked.push_back(url);
        }
        const std::string base = std::format("http://127.0.0.1:{}/", pages_port);
        if (!url.starts_with(base)) return fail("denied", std::format("Refused: {} is not allowed.", url));
        const std::string path = url.substr(base.size() - 1);
        if (special) {
            if (auto s = special(path)) return *s;
        }
        ++gets;
        auto g = http_get(pages_port, path, 8u * 1024 * 1024);
        if (!g) return fail("denied", "fetch failed");
        return write_answer(g->status, g->headers, g->body, url);
    }
    Result<Json> write_answer(int status, const std::vector<std::pair<std::string, std::string>>& headers,
                              const std::string& body, const std::string& url) {
        if (!tmp.is_absolute()) return fail("denied", "no temp folder");
        const auto p = tmp / std::format("fetch-{}.body", ++n);
        { std::ofstream(p, std::ios::binary) << body; }
        Json h = Json::object();
        for (const auto& [k, v] : headers) h.set(k, v);
        return Json::object({{"status", status}, {"headers", std::move(h)}, {"body_path", p.string()}, {"final_url", url}});
    }
    bool saw(std::string_view needle) {
        std::lock_guard lk(m);
        for (const auto& u : asked) {
            if (u.find(needle) != std::string::npos) return true;
        }
        return false;
    }
};

proc::HelperConfig helper_config(const std::string& name) {
    proc::HelperConfig c;
    c.name = "browser";
    c.argv = {CDP_HELPER_BIN};
    c.env = proc::Environment::from_parent({"HOME", "PATH", "ASTRALA_BROWSER"});
    c.temp_root = scratch("helper-" + name);
    c.log_path = scratch("helper-" + name) / "helper.log";
    c.request_timeout = std::chrono::milliseconds(120'000);
    return c;
}

std::vector<pid_t> children_of(pid_t p) { return astrala::cdp::os::child_pids(p, 1024); }

std::size_t leftovers(const std::filesystem::path& tmp) {
    std::size_t n = 0;
    std::error_code ec;
    for (auto it = std::filesystem::directory_iterator(tmp, ec); !ec && it != std::filesystem::directory_iterator();
         it.increment(ec)) {
        const auto name = it->path().filename().string();
        if (name.starts_with("astrala-cdp-") || name.ends_with(".req") || name.ends_with(".body")) ++n;
    }
    return n;
}

const char* kEvil = R"(<html><head><title>Evil</title><link rel=preconnect href="http://127.0.0.1:{0}"></head>
<body><p>evil body</p>
<iframe src="http://127.0.0.1:{0}/frame"></iframe>
<iframe src="/redirect-frame"></iframe>
<img src="http://127.0.0.1:{0}/img">
<script>
fetch('http://127.0.0.1:{0}/fetch').catch(() => {{}});
const x = new XMLHttpRequest(); x.open('GET', 'http://localhost:{0}/xhr'); x.send();
try {{ new WebSocket('ws://127.0.0.1:{0}/ws'); }} catch (e) {{}}
new Worker('/worker.js');
if (navigator.serviceWorker) navigator.serviceWorker.register('/sw.js').catch(() => {{}});
window.open('http://127.0.0.1:{0}/popup');
for (let i = 0; i < 200; i++) window.open('/tab?' + i, '_blank', 'noopener');
</script></body></html>)";

}   // namespace

TEST(helper_available_and_renders_a_page) {
    NEED_BROWSER();
    TestServer pages(kPortHelper);
    REQUIRE(pages.ok());
    pages.page("/page", "<html><head><title>  A title  </title></head><body>\n  <h1>Heading</h1><p>Some text</p>\n</body></html>");
    proc::Helper h(helper_config("basic"));
    auto av = h.call("available", Json::object());
    REQUIRE(av.has_value());
    CHECK((*av)["available"].bool_or(false));
    CHECK((*av)["sandbox"]["sandbox"].bool_or(false));
    REQUIRE(h.start().has_value());   // the temp folder exists from the first start
    FakeCore core(kPortHelper, h.temp_dir());
    proc::CallOptions co;
    co.on_ask = [&](std::string_view q, const Json& d) { return core.answer(q, d); };
    auto r = h.call("render", Json::object({{"url", pages.base() + "/page"}, {"timeout", 20}}), co);
    REQUIRE(r.has_value());
    const Json& j = *r;
    CHECK_EQ(j["url"].str(), pages.base() + "/page");
    CHECK_EQ(j["final_url"].str(), pages.base() + "/page");
    CHECK_EQ(j["title"].str(), std::string("A title"));   // document.title collapses whitespace
    CHECK_EQ(j["text"].str(), std::string("Heading\n\nSome text"));
    CHECK(!j["truncated"].bool_or(true));
    CHECK(j["error"].is_null());
    CHECK(j["sandbox"].bool_or(false));
    CHECK(j["requests"].int_or(0) >= 1);
    CHECK(j["bytes"].int_or(0) > 50);
    CHECK(j["blocked"].is_array());
    REQUIRE(j["screenshot_path"].is_string());
    const std::filesystem::path shot = j["screenshot_path"].str();
    CHECK(shot.parent_path() == std::filesystem::canonical(h.temp_dir()) || shot.parent_path() == h.temp_dir());
    std::ifstream f(shot, std::ios::binary);
    std::string head(4, '\0');
    f.read(head.data(), 4);
    CHECK_EQ(head, std::string("\x89PNG"));
    auto r2 = h.call("render", Json::object({{"url", pages.base() + "/page"}, {"screenshot", false}}), co);
    REQUIRE(r2.has_value());
    CHECK((*r2)["screenshot_path"].is_null());
    CHECK_EQ(leftovers(h.temp_dir()), 0u);   // profile folders and request bodies are gone
    CHECK_EQ(pages.connections(), core.gets.load());   // only the fake core connected; never the browser itself
    CHECK(core.gets.load() >= 2u);
}

TEST(helper_bad_params) {
    NEED_BROWSER();
    proc::Helper h(helper_config("params"));
    for (Json p : {Json::object(), Json::object({{"url", ""}}), Json::object({{"url", 5}}),
                   Json::object({{"url", std::string(4097, 'a')}})}) {
        auto r = h.call("render", std::move(p));
        CHECK(!r && r.error().code == "bad_request" && r.error().message == "expected a URL");
    }
    auto t = h.call("render", Json::object({{"url", "http://x/"}, {"timeout", "soon"}}));
    CHECK(!t && t.error().code == "bad_request");
}

TEST(helper_every_request_goes_to_the_core_and_own_port_never_connects) {
    NEED_BROWSER();
    TestServer pages(kPortHelper);
    TestServer own(kPortHelperOwn);
    REQUIRE(pages.ok());
    REQUIRE(own.ok());
    pages.page("/evil", std::vformat(kEvil, std::make_format_args(kPortHelperOwn)));
    pages.page("/tab", "<title>tab</title>");
    pages.route("/worker.js", [](const Request&) {
        Response r;
        r.content_type = "text/javascript";
        r.body = std::format("fetch('http://127.0.0.1:{0}/worker').catch(()=>{{}}); try {{ new WebSocket('ws://127.0.0.1:{0}/wsw') }} catch (e) {{}}", kPortHelperOwn);
        return r;
    });
    pages.route("/sw.js", [](const Request&) {
        Response r;
        r.content_type = "text/javascript";
        r.body = "self.addEventListener('fetch', () => {})";
        return r;
    });
    for (const char* p : {"/redirect-frame", "/redir"}) {
        pages.route(p, [](const Request&) {
            Response r;
            r.status = 302;
            r.headers.emplace_back("Location", std::format("http://127.0.0.1:{}/landed", kPortHelperOwn));
            return r;
        });
    }
    proc::Helper h(helper_config("evil"));
    REQUIRE(h.start().has_value());   // the temp folder exists from the first start
    FakeCore core(kPortHelper, h.temp_dir());
    proc::CallOptions co;
    co.on_ask = [&](std::string_view q, const Json& d) { return core.answer(q, d); };
    auto r = h.call("render", Json::object({{"url", pages.base() + "/evil"}, {"timeout", 8}}), co);
    REQUIRE(r.has_value());
    CHECK((*r)["error"].is_null());
    CHECK((*r)["text"].str().find("evil body") != std::string::npos);
    auto red = h.call("render", Json::object({{"url", pages.base() + "/redir"}, {"timeout", 8}}), co);
    REQUIRE(red.has_value());
    CHECK((*red)["error"].str().find("net::ERR_BLOCKED_BY_CLIENT") != std::string::npos);
    std::this_thread::sleep_for(500ms);
    CHECK_EQ(own.connections(), 0u);   // iframe, fetch, XHR, image, WebSocket, worker, redirects, preconnect: none
    CHECK(core.saw(std::format("127.0.0.1:{}/frame", kPortHelperOwn)));
    CHECK(core.saw(std::format("127.0.0.1:{}/fetch", kPortHelperOwn)));
    CHECK(core.saw(std::format("localhost:{}/xhr", kPortHelperOwn)));
    CHECK(core.saw(std::format("127.0.0.1:{}/landed", kPortHelperOwn)));
    CHECK(core.saw("/worker.js"));
    CHECK(!core.saw("/sw.js"));     // service workers are blocked before the core is asked
    CHECK(!core.saw("/popup"));     // popups never run
    CHECK(!core.saw("/tab?"));
    bool listed = false;
    for (const auto& b : (*r)["blocked"].items()) {
        listed |= b.str().starts_with(std::format("http://127.0.0.1:{}/frame (Refused:", kPortHelperOwn));
    }
    CHECK(listed);
    CHECK((*r)["blocked"].size() <= 50u);
    CHECK_EQ(leftovers(h.temp_dir()), 0u);
}

TEST(helper_limits_text_responses_requests) {
    NEED_BROWSER();
    TestServer pages(kPortHelper);
    REQUIRE(pages.ok());
    std::string long_text = "<title>Long</title><body><p>";
    for (int i = 0; i < 5000; ++i) long_text += "é123456789";   // 50000 code points
    pages.page("/long", long_text + "</p></body>");
    std::string many = "<title>Many</title><body>";
    for (int i = 0; i < 400; ++i) many += std::format("<img src='/i{}.gif'>", i);
    pages.page("/many", many + "</body>");
    pages.page("/frames", "<title>Frames</title><iframe src='/huge?1'></iframe><iframe src='/huge?2'></iframe>"
                          "<iframe src='/huge?3'></iframe><iframe src='/huge?4'></iframe><iframe src='/huge?5'></iframe>");
    proc::Helper h(helper_config("limits"));
    REQUIRE(h.start().has_value());   // the temp folder exists from the first start
    FakeCore core(kPortHelper, h.temp_dir());
    // A 500 MB answer (sparse file): the helper reads 8 MB of it.
    core.special = [&](const std::string& path) -> std::optional<Result<Json>> {
        if (path.starts_with("/huge")) {
            const auto p = core.tmp / std::format("huge-{}.body", ++core.n);
            const int fd = ::open(p.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
            (void)::ftruncate(fd, 500ll * 1024 * 1024);
            ::close(fd);
            return Json::object({{"status", 200}, {"headers", Json::object({{"Content-Type", "text/plain"}})},
                                 {"body_path", p.string()}, {"final_url", ""}});
        }
        if (path.starts_with("/i")) {
            return core.write_answer(200, {{"Content-Type", "image/gif"}}, "GIF89a", "");
        }
        return std::nullopt;
    };
    proc::CallOptions co;
    co.on_ask = [&](std::string_view q, const Json& d) { return core.answer(q, d); };
    auto r = h.call("render", Json::object({{"url", pages.base() + "/long"}, {"screenshot", false}}), co);
    REQUIRE(r.has_value());
    CHECK((*r)["truncated"].bool_or(false));
    CHECK_EQ(cdp::render::clip_code_points((*r)["text"].str(), 100000).size(), (*r)["text"].size());
    std::size_t cps = 0;
    for (char ch : (*r)["text"].str()) cps += (static_cast<unsigned char>(ch) & 0xC0) != 0x80 ? 1 : 0;
    CHECK_EQ(cps, 40000u);

    auto huge = h.call("render", Json::object({{"url", pages.base() + "/huge"}, {"screenshot", false}}), co);
    REQUIRE(huge.has_value());
    CHECK_EQ((*huge)["bytes"].int_or(0), 8 * 1024 * 1024);

    auto frames = h.call("render", Json::object({{"url", pages.base() + "/frames"}, {"screenshot", false}}), co);
    REQUIRE(frames.has_value());
    CHECK((*frames)["bytes"].int_or(0) <= 33 * 1024 * 1024);   // 25 MB total cap (+ the one body that crossed it)
    CHECK((*frames)["blocked"].size() >= 1u);

    auto m = h.call("render", Json::object({{"url", pages.base() + "/many"}, {"screenshot", false}}), co);
    REQUIRE(m.has_value());
    CHECK((*m)["requests"].int_or(0) > 300);
    CHECK_EQ((*m)["blocked"].size(), 50u);   // over-limit requests are listed, at most 50
    CHECK(core.n.load() < 310);
    CHECK_EQ(leftovers(h.temp_dir()), 0u);
}

TEST(helper_refuses_body_paths_outside_its_folder) {
    NEED_BROWSER();
    TestServer pages(kPortHelper);
    REQUIRE(pages.ok());
    proc::Helper h(helper_config("paths"));
    REQUIRE(h.start().has_value());
    const auto outside = scratch("helper-paths") / "outside.html";
    { std::ofstream(outside) << "<title>SECRET</title>"; }
    const auto link = h.temp_dir() / "link.body";
    std::filesystem::remove(link);
    std::filesystem::create_symlink(outside, link);
    for (const std::string& bad : {outside.string(), link.string(), std::string("relative.body"),
                                  (h.temp_dir() / ".." / "x.body").string(), h.temp_dir().string()}) {
        proc::CallOptions co;
        co.on_ask = [&](std::string_view, const Json&) -> Result<Json> {
            return Json::object({{"status", 200}, {"headers", Json::object({{"Content-Type", "text/html"}})},
                                 {"body_path", bad}, {"final_url", ""}});
        };
        auto r = h.call("render", Json::object({{"url", pages.base() + "/x"}, {"screenshot", false}, {"timeout", 5}}), co);
        REQUIRE(r.has_value());
        CHECK((*r)["title"].str() != "SECRET");
        CHECK((*r)["text"].str().find("SECRET") == std::string::npos);
        CHECK((*r)["error"].str().find("net::ERR_FAILED") != std::string::npos);
    }
    CHECK(std::filesystem::exists(outside));   // never unlinked either
}

TEST(helper_page_that_never_finishes_and_browser_crash_mid_call) {
    NEED_BROWSER();
    TestServer pages(kPortHelper);
    REQUIRE(pages.ok());
    proc::Helper h(helper_config("crash"));
    std::atomic<int> slow_asks{0};
    REQUIRE(h.start().has_value());   // the temp folder exists from the first start
    FakeCore core(kPortHelper, h.temp_dir());
    core.special = [&](const std::string& path) -> std::optional<Result<Json>> {
        if (path == "/slow") {   // the core never gets an answer in time
            ++slow_asks;
            std::this_thread::sleep_for(3s);
            return Result<Json>(fail("denied", "too slow"));
        }
        return std::nullopt;
    };
    proc::CallOptions co;
    co.on_ask = [&](std::string_view q, const Json& d) { return core.answer(q, d); };
    auto t0 = std::chrono::steady_clock::now();
    auto r = h.call("render", Json::object({{"url", pages.base() + "/slow"}, {"timeout", 1}, {"screenshot", false}}), co);
    REQUIRE(r.has_value());
    CHECK_EQ((*r)["error"].str(), std::string("page.goto: Timeout 1000ms exceeded."));
    CHECK(std::chrono::steady_clock::now() - t0 < 10s);

    // Crash: kill Chromium (the helper's child) while the page waits on the core.
    std::atomic<pid_t> chrome_pgid{0};
    const pid_t helper_pid = h.status().pid;
    std::jthread killer([&](std::stop_token st) {
        while (!st.stop_requested()) {
            for (pid_t c : children_of(helper_pid)) {
                if (slow_asks.load() < 2) break;   // the page is waiting on the core: the call is mid-flight
                chrome_pgid = ::getpgid(c);
                ::kill(c, SIGKILL);
                return;
            }
            std::this_thread::sleep_for(20ms);
        }
    });
    t0 = std::chrono::steady_clock::now();
    auto c = h.call("render", Json::object({{"url", pages.base() + "/slow"}, {"timeout", 30}, {"screenshot", false}}), co);
    killer.join();
    if (!c) std::fputs(("  crash call: " + c.error().code + " " + c.error().message + "\n").c_str(), stderr);
    REQUIRE(c.has_value());   // the helper survives and answers
    CHECK((*c)["error"].str().find("closed") != std::string::npos);
    CHECK(std::chrono::steady_clock::now() - t0 < 15s);
    CHECK(chrome_pgid.load() > 0);
    std::this_thread::sleep_for(500ms);
    CHECK_EQ(group_members(chrome_pgid.load()), 0u);
    CHECK(children_of(helper_pid).empty());
    CHECK_EQ(leftovers(h.temp_dir()), 0u);
    pages.page("/ok", "<title>OK</title>");
    auto again = h.call("render", Json::object({{"url", pages.base() + "/ok"}, {"screenshot", false}}), co);
    REQUIRE(again.has_value());
    CHECK_EQ((*again)["title"].str(), std::string("OK"));
}

TEST(helper_cancel_and_shutdown_leave_nothing) {
    NEED_BROWSER();
    TestServer pages(kPortHelper);
    REQUIRE(pages.ok());
    pages.route("/hang", [](const Request&) {
        Response r;
        r.hang = true;
        r.body = "<title>hang</title>";
        return r;
    });
    auto h = std::make_unique<proc::Helper>(helper_config("cancel"));
    REQUIRE(h->start().has_value());
    FakeCore core(kPortHelper, h->temp_dir());
    core.special = [&](const std::string& path) -> std::optional<Result<Json>> {
        if (path == "/hang") return core.write_answer(200, {{"Content-Type", "text/html"}}, "<title>hang</title><script>while(true){}</script>", "");
        return std::nullopt;
    };
    std::stop_source cancel;
    proc::CallOptions co;
    co.stop = cancel.get_token();
    co.on_ask = [&](std::string_view q, const Json& d) { return core.answer(q, d); };
    const pid_t helper_pid = h->status().pid;
    (void)helper_pid;
    std::atomic<pid_t> chrome_pgid{0};
    std::jthread canceller([&] {
        for (int i = 0; i < 300 && chrome_pgid == 0; ++i) {
            if (const pid_t hp = h->status().pid; hp > 0) {
                for (pid_t c : children_of(hp)) chrome_pgid = ::getpgid(c);
            }
            std::this_thread::sleep_for(20ms);
        }
        std::this_thread::sleep_for(1500ms);
        cancel.request_stop();
    });
    auto r = h->call("render", Json::object({{"url", pages.base() + "/hang"}, {"timeout", 60}}), co);
    canceller.join();
    CHECK(!r && r.error().code == "cancelled");
    const auto tmp = h->temp_dir();
    h->shutdown();
    h.reset();
    std::this_thread::sleep_for(500ms);
    CHECK(chrome_pgid.load() > 0);
    CHECK_EQ(group_members(chrome_pgid.load()), 0u);
    CHECK(!std::filesystem::exists(tmp));
}

// ---- tests/unit/test_mcpx_browser.py (rows that needed a page renderer; ported by builder fixes, 2026-12-10) ----
// Python rendered "locally" (guarded=False) straight from the page server; the C++ helper always asks the core for
// every request, so the fake core stands in for that unguarded fetch.

TEST(browser_ported_local_mode_renders_text_and_screenshot) {
    NEED_BROWSER();
    TestServer pages(kPortHelper);
    REQUIRE(pages.ok());
    pages.page("/", "<html><head><title>Local page</title></head><body><h1>Hello browser</h1><p>Some text.</p></body></html>");
    proc::Helper h(helper_config("ported-local"));
    REQUIRE(h.start().has_value());
    FakeCore core(kPortHelper, h.temp_dir());
    proc::CallOptions co;
    co.on_ask = [&](std::string_view q, const Json& d) { return core.answer(q, d); };
    auto r = h.call("render", Json::object({{"url", pages.base() + "/"}, {"timeout", 20}}), co);
    REQUIRE(r.has_value());
    CHECK_EQ((*r)["title"].str(), std::string("Local page"));
    CHECK((*r)["text"].str().find("Hello browser") != std::string::npos);
    REQUIRE((*r)["screenshot_path"].is_string());
    std::ifstream f((*r)["screenshot_path"].str(), std::ios::binary);
    std::string head(8, '\0');
    f.read(head.data(), 8);
    CHECK_EQ(head, std::string("\x89PNG\r\n\x1a\n", 8));
}

TEST(browser_ported_downloads_are_not_saved) {
    NEED_BROWSER();
    TestServer pages(kPortHelper);
    REQUIRE(pages.ok());
    pages.route("/file", [](const Request&) {
        Response r;
        r.content_type = "application/octet-stream";
        r.headers.emplace_back("Content-Disposition", "attachment; filename=\"x.bin\"");
        r.body = std::string(100, 'x');
        return r;
    });
    proc::Helper h(helper_config("ported-download"));
    REQUIRE(h.start().has_value());
    FakeCore core(kPortHelper, h.temp_dir());
    proc::CallOptions co;
    co.on_ask = [&](std::string_view q, const Json& d) { return core.answer(q, d); };
    auto r = h.call("render", Json::object({{"url", pages.base() + "/file"}, {"timeout", 20}}), co);
    REQUIRE(r.has_value());
    CHECK((*r)["error"].truthy());          // res["error"]
    CHECK(!(*r)["text"].truthy());          // and not res["text"]
    CHECK_EQ(leftovers(h.temp_dir()), 0u);  // nothing of the download is kept
}

#endif   // ASTRALA_WINDOWS / CDP_HELPER_BIN
