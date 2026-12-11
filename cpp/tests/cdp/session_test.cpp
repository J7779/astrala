// Real-browser tests of cdp::Browser / cdp::Session against pages on a loopback test server (ports 19700-19702).
// Python reference for the behaviour: astrala/browser_tool.py render, tests/ui (Playwright usage).
#if ASTRALA_WINDOWS
#include <cstdio>

#include "test.hpp"

TEST(session_browser_windows) {
    std::fputs("  SKIPPED session_* / launch_*: Browser::launch is unavailable on Windows (no headless browser yet)\n", stderr);
}
#else
#include <unistd.h>

#include <algorithm>
#include <format>
#include <fstream>
#include <thread>

#include "common.hpp"
#include "test.hpp"
#include "testserver.hpp"

using namespace astrala;
using namespace cdptest;

TEST(session_navigates_and_reads_a_page) {
    NEED_BROWSER();
    TestServer srv(kPortPages);
    REQUIRE(srv.ok());
    srv.page("/hello", "<html><head><title>Hello page</title></head><body><h1>Hi there</h1><p id=p>text</p></body></html>");
    auto b = cdp::Browser::launch(launch_options("nav"));
    REQUIRE(b.has_value());
    CHECK(!b->version().empty());
    const auto folder = b->folder();
    const pid_t pgid = b->pgid();
    CHECK(std::filesystem::exists(folder / "profile"));
    {
        auto s = b->new_page();
        REQUIRE(s.has_value());
        auto nav = s->navigate(srv.base() + "/hello", cdp::WaitUntil::load, 15s);
        if (!nav) std::fputs(std::format("  nav error: {}\n", nav.error().message).c_str(), stderr);
        REQUIRE(nav.has_value());
        CHECK_EQ(s->title().value_or(""), std::string("Hello page"));
        CHECK(s->text().value_or("").find("Hi there") != std::string::npos);
        CHECK_EQ(s->url().value_or(""), srv.base() + "/hello");
        CHECK_EQ(srv.hits("/hello"), 1u);
    }
    CHECK(b->close());
    CHECK(!std::filesystem::exists(folder));
    CHECK_EQ(group_members(pgid), 0u);
}

namespace {

const char* kOpsPage = R"(<html><head><title>Ops</title>
<style>body{background:#fff} @media (prefers-color-scheme: dark){body{background:#000}}</style></head>
<body><h1>Ops page</h1>
<button id=b onclick="document.getElementById('out').textContent='clicked'">Go button</button>
<div id=out></div>
<input id=i aria-label="Name field" oninput="document.getElementById('echo').textContent=this.value">
<div id=echo></div>
<input id=f type=file onchange="document.getElementById('fname').textContent=this.files[0].name">
<div id=fname></div>
<div id=keys></div>
<div id=hidden style="display:none">secret</div>
<img src="/pixel.gif">
<nav aria-label="Main"><a href="/hello">Link one</a></nav>
<script>
console.log('hello', 42); console.error('bad thing');
document.addEventListener('keydown', e => { document.getElementById('keys').textContent += e.key + ','; });
setTimeout(() => { const d = document.createElement('p'); d.id = 'late'; d.textContent = 'Late text'; document.body.appendChild(d); }, 300);
alert('a dialog');
</script></body></html>)";

}   // namespace

TEST(session_every_operation) {
    NEED_BROWSER();
    TestServer srv(kPortPages);
    REQUIRE(srv.ok());
    srv.page("/ops", kOpsPage);
    srv.page("/hello", "<title>Hello page</title><p>Hi</p>");
    srv.route("/pixel.gif", [](const Request&) {
        Response r;
        r.content_type = "image/gif";
        r.body = std::string("GIF89a\x01\x00\x01\x00\x00\x00\x00;", 14);
        return r;
    });
    auto b = cdp::Browser::launch(launch_options("ops"));
    REQUIRE(b.has_value());
    auto s = b->new_page();
    REQUIRE(s.has_value());
    REQUIRE(s->navigate(srv.base() + "/ops", cdp::WaitUntil::networkidle, 15s).has_value());
    CHECK_EQ(s->events().dialogs_dismissed, 1u);   // alert() did not block the page

    // waits
    CHECK(s->wait_for_selector("#late", 5s).has_value());
    CHECK(s->wait_for_text("Late text", 5s).has_value());
    auto miss = s->wait_for_selector("#never", 300ms);
    CHECK(!miss && miss.error().code == "timeout");
    auto hid = s->wait_for_selector("#hidden", 300ms, true);
    CHECK(!hid);
    CHECK(s->wait_for_selector("#hidden", 300ms, false).has_value());

    // click / fill / press
    CHECK(s->click("#b").has_value());
    CHECK(s->wait_for_text("clicked", 3s).has_value());
    auto nc = s->click("#nothing-here", 300ms);
    CHECK(!nc && nc.error().code == "not_found");
    auto nv = s->click("#hidden", 300ms);
    CHECK(!nv && nv.error().code == "not_visible");
    CHECK(s->fill("#i", "first").has_value());
    CHECK(s->fill("#i", "héllo wörld").has_value());
    CHECK_EQ(s->evaluate("document.getElementById('echo').textContent").value_or(Json()).str(), std::string("héllo wörld"));
    CHECK(s->fill("#i", "").has_value());
    CHECK_EQ(s->evaluate("document.getElementById('i').value").value_or(Json("x")).str(), std::string(""));
    CHECK(s->press("a").has_value());
    CHECK(s->press("Enter").has_value());
    CHECK(s->press("Shift+Tab").has_value());
    CHECK(!s->press("NoSuchKey").has_value());
    const std::string keys = s->evaluate("document.getElementById('keys').textContent").value_or(Json()).str();
    CHECK(keys.find("a,Enter,") != std::string::npos);
    CHECK(keys.find("Tab") != std::string::npos);

    // evaluate
    CHECK_EQ(s->evaluate("1 + 2").value_or(Json()).int_or(0), 3);
    CHECK_EQ(s->evaluate("Promise.resolve({a: [1, 'x']})").value_or(Json())["a"][1].str(), std::string("x"));
    CHECK(s->evaluate("undefined").value_or(Json(1)).is_null());
    auto thrown = s->evaluate("(() => { throw new Error('boom') })()");
    CHECK(!thrown && thrown.error().code == "evaluation" && thrown.error().message.find("boom") != std::string::npos);
    auto spin = s->evaluate("while (true) {}", 500ms);
    CHECK(!spin && spin.error().code == "timeout");
    CHECK_EQ(s->evaluate("6 * 7").value_or(Json()).int_or(0), 42);   // execution was terminated, page still usable

    // reading
    CHECK_EQ(s->title().value_or(""), std::string("Ops"));
    CHECK(s->text().value_or("").find("Ops page") != std::string::npos);
    auto ax = s->accessibility_tree();
    REQUIRE(ax.has_value());
    bool button = false, textbox = false, link = false;
    for (const auto& n : *ax) {
        button |= n.role == "button" && n.name == "Go button";
        textbox |= n.role == "textbox" && n.name == "Name field";
        link |= n.role == "link" && n.name == "Link one" && n.depth > 0;
    }
    CHECK(button);
    CHECK(textbox);
    CHECK(link);

    // console and network
    bool hello = false, err = false;
    for (const auto& c : s->console_messages()) {
        hello |= c.level == "log" && c.text == "hello 42";
        err |= c.level == "error" && c.text == "bad thing";
    }
    CHECK(hello);
    CHECK(err);
    bool doc = false, pix = false;
    for (const auto& n : s->network_requests()) {
        doc |= n.url == srv.base() + "/ops" && n.status == 200 && n.resource_type == "Document";
        pix |= n.url == srv.base() + "/pixel.gif" && n.status == 200 && n.finished;
    }
    CHECK(doc);
    CHECK(pix);

    // screenshot, viewport, colour scheme
    auto png = s->screenshot();
    REQUIRE(png.has_value());
    CHECK(png->size() > 100 && png->starts_with("\x89PNG"));
    CHECK(s->set_viewport(400, 300).has_value());
    CHECK_EQ(s->evaluate("innerWidth").value_or(Json()).int_or(0), 400);
    CHECK(!s->set_viewport(0, 300).has_value());
    CHECK(!s->set_viewport(9000, 300).has_value());
    auto full = s->screenshot(true);
    CHECK(full.has_value());
    { auto cs = s->set_color_scheme(cdp::ColorScheme::dark); if (!cs) std::fputs(("  cs: " + cs.error().message + "\n").c_str(), stderr); CHECK(cs.has_value()); }
    CHECK_EQ(s->evaluate("getComputedStyle(document.body).backgroundColor").value_or(Json()).str(),
             std::string("rgb(0, 0, 0)"));
    CHECK(s->set_color_scheme(cdp::ColorScheme::light).has_value());
    CHECK_EQ(s->evaluate("matchMedia('(prefers-color-scheme: dark)').matches").value_or(Json(true)).bool_or(true), false);

    // upload
    const auto up = scratch("ops") / "upload me.txt";
    { std::ofstream(up) << "file body"; }
    CHECK(s->set_input_files("#f", {up}).has_value());
    CHECK(s->wait_for_text("upload me.txt", 3s).has_value());
    CHECK(!s->set_input_files("#f", {"relative.txt"}).has_value());
    CHECK(!s->set_input_files("#f", {scratch("ops")}).has_value());   // a folder
    CHECK(!s->set_input_files("#none", {up}).has_value());

    // navigation errors
    auto bad = s->navigate("file:///etc/hosts", cdp::WaitUntil::load, 5s);
    CHECK(!bad && bad.error().code == "invalid");
    CHECK(!s->navigate("chrome://version", cdp::WaitUntil::load, 5s).has_value());
    CHECK(!s->navigate("javascript:alert(1)", cdp::WaitUntil::load, 5s).has_value());
    auto refused = s->navigate("http://127.0.0.1:19749/", cdp::WaitUntil::load, 10s);   // nothing listens there
    CHECK(!refused && refused.error().code == "navigation" &&
          refused.error().message.find("net::ERR_CONNECTION_REFUSED") != std::string::npos);
    CHECK(s->navigate("about:blank", cdp::WaitUntil::load, 5s).has_value());
    CHECK(s->navigate("data:text/html,<title>D</title>", cdp::WaitUntil::load, 5s).has_value());
    CHECK(b->close());
}

TEST(session_page_that_never_finishes_loading) {
    NEED_BROWSER();
    TestServer srv(kPortPages);
    REQUIRE(srv.ok());
    srv.route("/slow", [](const Request&) {
        Response r;
        r.hang = true;
        r.body = "<title>Slow</title><p>partial text";
        return r;
    });
    srv.page("/stuck", "<title>Stuck</title><p>body here</p><script async src='/slow'></script>");
    auto b = cdp::Browser::launch(launch_options("slow"));
    REQUIRE(b.has_value());
    auto s = b->new_page();
    REQUIRE(s.has_value());
    auto t0 = std::chrono::steady_clock::now();
    auto r = s->navigate(srv.base() + "/slow", cdp::WaitUntil::load, 1500ms);
    auto took = std::chrono::steady_clock::now() - t0;
    CHECK(!r && r.error().code == "timeout");
    CHECK_EQ(r ? std::string() : r.error().message, std::string("page.goto: Timeout 1500ms exceeded."));
    CHECK(took < 4s);
    CHECK(s->text().value_or("").find("partial text") != std::string::npos);   // what arrived is readable
    // A document whose sub-resource never ends: DOMContentLoaded comes, load does not.
    CHECK(s->navigate(srv.base() + "/stuck", cdp::WaitUntil::domcontentloaded, 5s).has_value());
    CHECK(!s->wait_for_load_state(cdp::WaitUntil::load, 800ms).has_value());
    CHECK_EQ(s->title().value_or(""), std::string("Stuck"));
    const pid_t pgid = b->pgid();
    const auto folder = b->folder();
    srv.stop();   // the hanging connection ends here; the browser must not care
    CHECK(b->close());
    CHECK(!std::filesystem::exists(folder));
    CHECK_EQ(group_members(pgid), 0u);
}

TEST(session_page_opening_200_tabs) {
    NEED_BROWSER();
    TestServer srv(kPortPages);
    REQUIRE(srv.ok());
    srv.page("/tabs", "<title>Tabs</title><button id=go onclick=\"for (let i = 0; i < 200; i++) window.open('/hello?' + i)\">"
                      "open</button><script>for (let i = 0; i < 200; i++) window.open('/hello?n' + i, '_blank', 'noopener');</script>");
    srv.page("/hello", "<title>Hello page</title>");
    auto b = cdp::Browser::launch(launch_options("tabs"));
    REQUIRE(b.has_value());
    auto s = b->new_page();
    REQUIRE(s.has_value());
    REQUIRE(s->navigate(srv.base() + "/tabs", cdp::WaitUntil::load, 10s).has_value());
    { auto ck = s->click("#go"); if (!ck) std::fputs(("  click: " + ck.error().code + " " + ck.error().message + "\n").c_str(), stderr); CHECK(ck.has_value()); }   // a user gesture: the popup blocker lets the first one through
    std::this_thread::sleep_for(1500ms);
    auto targets = b->command("Target.getTargets", Json::object());
    REQUIRE(targets.has_value());
    std::size_t pages = 0;
    for (const auto& t : (*targets)["targetInfos"].items()) pages += t["type"].str() == "page" ? 1 : 0;
    CHECK(pages <= 2);   // ours, plus at most one popup that is being closed
    CHECK_EQ(srv.hits("/hello"), 0u);   // no popup ever ran: closed before it was resumed
    CHECK_EQ(s->title().value_or(""), std::string("Tabs"));   // our page still answers
    CHECK(b->close());
}

TEST(session_browser_crash_mid_call) {
    NEED_BROWSER();
    TestServer srv(kPortPages);
    REQUIRE(srv.ok());
    srv.route("/slow", [](const Request&) {
        Response r;
        r.hang = true;
        return r;
    });
    auto b = cdp::Browser::launch(launch_options("crash"));
    REQUIRE(b.has_value());
    auto s = b->new_page();
    REQUIRE(s.has_value());
    const pid_t pid = b->pid(), pgid = b->pgid();
    const auto folder = b->folder();
    std::jthread killer([pid] {
        std::this_thread::sleep_for(700ms);
        ::kill(pid, SIGKILL);
    });
    auto t0 = std::chrono::steady_clock::now();
    auto r = s->navigate(srv.base() + "/slow", cdp::WaitUntil::load, 20s);
    CHECK(std::chrono::steady_clock::now() - t0 < 5s);
    CHECK(!r && r.error().code == "closed");
    CHECK(!b->alive());
    CHECK_EQ(b->end_reason(), std::string("The browser closed unexpectedly."));
    auto again = s->title();
    CHECK(!again && again.error().code == "closed");
    CHECK(!b->new_page().has_value());
    CHECK(b->close());
    CHECK(!std::filesystem::exists(folder));
    CHECK_EQ(group_members(pgid), 0u);
    CHECK(!pid_alive(pid));
}

TEST(session_renderer_crash) {
    NEED_BROWSER();
    auto b = cdp::Browser::launch(launch_options("rcrash"));
    REQUIRE(b.has_value());
    auto s = b->new_page();
    REQUIRE(s.has_value());
    REQUIRE(s->navigate("data:text/html,<title>x</title>", cdp::WaitUntil::load, 5s).has_value());
    (void)s->command("Page.crash", Json::object(), 2s);
    std::this_thread::sleep_for(500ms);
    auto t = s->title();
    CHECK(!t && (t.error().code == "crashed" || t.error().code == "closed"));
    auto s2 = b->new_page();   // the browser itself lives on
    REQUIRE(s2.has_value());
    CHECK(s2->navigate("data:text/html,<title>y</title>", cdp::WaitUntil::load, 5s).has_value());
    CHECK(b->close());
}

TEST(session_downloads_are_refused) {
    NEED_BROWSER();
    TestServer srv(kPortPages);
    REQUIRE(srv.ok());
    srv.route("/big.bin", [](const Request&) {
        Response r;
        r.content_type = "application/octet-stream";
        r.stream_bytes = 500ull * 1024 * 1024;   // 500 MB
        r.headers.emplace_back("Content-Disposition", "attachment; filename=big.bin");
        return r;
    });
    srv.page("/dl", "<title>DL</title><a id=a href='/big.bin' download>get</a>");
    auto opts = launch_options("dl");
    auto b = cdp::Browser::launch(opts);
    REQUIRE(b.has_value());
    const auto folder = b->folder();
    auto s = b->new_page();
    REQUIRE(s.has_value());
    REQUIRE(s->navigate(srv.base() + "/dl", cdp::WaitUntil::load, 10s).has_value());
    CHECK(s->click("#a").has_value());
    auto direct = s->navigate(srv.base() + "/big.bin", cdp::WaitUntil::load, 10s);
    CHECK(!direct);   // a download is not a page
    std::this_thread::sleep_for(1s);
    CHECK(s->events().downloads_refused >= 1u);
    CHECK(srv.bytes_sent() < 200ull * 1024 * 1024);   // the browser stopped reading long before 500 MB
    std::size_t files = 0;
    std::error_code ec;
    for (auto it = std::filesystem::recursive_directory_iterator(folder, ec); !ec && it != decltype(it)(); it.increment(ec)) {
        if (it->is_regular_file() && it->file_size() > 10 * 1024 * 1024) ++files;
    }
    CHECK_EQ(files, 0u);   // nothing large written anywhere in the browser's folder
    CHECK_EQ(s->title().value_or(""), std::string("DL"));
    CHECK(b->close());
}

TEST(launch_refuses_unsafe_arguments_and_finds_no_browser_honestly) {
    auto o = launch_options("args");
    for (const char* bad : {"--no-sandbox", "--disable-gpu-sandbox", "--remote-debugging-port=9222", "--user-data-dir=/x",
                            "--proxy-server=direct://", "--disable-web-security", "--single-process", "about:blank",
                            "--load-extension=/x", "--allow-file-access-from-files"}) {
        o.extra_args = {bad};
        auto b = cdp::Browser::launch(o);
        CHECK(!b && b.error().code == "invalid");
    }
    cdp::FindOptions none;
    none.use_env = false;
    none.use_playwright_cache = false;
    none.use_installed = false;
    auto f = cdp::find_browser(none);
    CHECK(!f && f.error().code == "unavailable");
    cdp::FindOptions bad;
    bad.explicit_path = "/bin/does-not-exist";
    CHECK(!cdp::find_browser(bad).has_value());
    auto args = cdp::launch_arguments(o, "/tmp/p");
    CHECK(std::ranges::find(args, std::string("--remote-debugging-pipe")) != args.end());
    for (const auto& a : args) {
        CHECK(a.find("sandbox") == std::string::npos);
        CHECK(a.find("remote-debugging-port") == std::string::npos);
    }
}
#endif   // !ASTRALA_WINDOWS
