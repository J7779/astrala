// Interception proofs at the library level: with an Interceptor and the unreachable proxy (browser.py's setup), no
// request of any kind (iframe, fetch, redirect, image, beacon, worker, service worker, popup, EventSource, form post,
// WebSocket) ever connects to a refused port. Controls show the same page DOES connect without them, so the
// assertions are not vacuous.
#include <format>
#include <mutex>
#include <set>
#include <thread>

#include "common.hpp"
#include "test.hpp"
#include "testserver.hpp"

using namespace astrala;
using namespace cdptest;

namespace {

std::string evil_page(std::uint16_t own) {
    return std::format(R"(<html><head><title>Evil</title>
<link rel=prefetch href="http://127.0.0.1:{0}/prefetch"><link rel=preconnect href="http://127.0.0.1:{0}">
<link rel=stylesheet href="/style.css"></head><body><p>evil body</p>
<iframe src="http://127.0.0.1:{0}/frame"></iframe>
<iframe src="http://localhost:{0}/frame2"></iframe>
<iframe src="/redirect-frame"></iframe>
<iframe src="file:///etc/hosts"></iframe>
<iframe src="chrome://version"></iframe>
<iframe srcdoc="<form id=f method=post action='http://127.0.0.1:{0}/form'><input name=a value=b></form><script>f.submit()</script>"></iframe>
<img src="http://127.0.0.1:{0}/img">
<script>
fetch('http://127.0.0.1:{0}/fetch').catch(() => {{}});
fetch('/redirect').catch(() => {{}});
new Image().src = 'http://[::1]:{0}/img6';
try {{ new WebSocket('ws://127.0.0.1:{0}/ws'); }} catch (e) {{}}
try {{ new WebSocket('ws://localhost:{0}/ws2'); }} catch (e) {{}}
navigator.sendBeacon('http://127.0.0.1:{0}/beacon', 'x');
new Worker(URL.createObjectURL(new Blob(["fetch('http://127.0.0.1:{0}/blobworker').catch(()=>{{}}); try {{ new WebSocket('ws://127.0.0.1:{0}/wsw') }} catch (e) {{}}"])));
new Worker('/worker.js');
if (navigator.serviceWorker) navigator.serviceWorker.register('/sw.js').catch(() => {{}});
window.open('http://127.0.0.1:{0}/popup');
try {{ new EventSource('http://127.0.0.1:{0}/es'); }} catch (e) {{}}
const x = new XMLHttpRequest(); x.open('GET', 'http://127.0.0.1:{0}/xhr'); x.send();
</script></body></html>)",
                       own);
}

struct Recorder {
    std::mutex m;
    std::vector<std::string> urls;
    std::vector<std::string> types;
    void add(const cdp::PausedRequest& r) {
        std::lock_guard lk(m);
        urls.push_back(r.url);
        types.push_back(r.target_type + ":" + r.resource_type);
    }
    bool saw(std::string_view needle) {
        std::lock_guard lk(m);
        for (const auto& u : urls) {
            if (u.find(needle) != std::string::npos) return true;
        }
        return false;
    }
};

// The "core": fulfils synthetic pages for kPortPages, refuses every other address.
cdp::Interceptor fake_core(Recorder& rec, std::uint16_t own) {
    return [&rec, own](const cdp::PausedRequest& r, std::stop_token) -> cdp::Decision {
        rec.add(r);
        const std::string base = std::format("http://127.0.0.1:{}", kPortPages);
        if (!r.url.starts_with(base + "/")) return cdp::Decision::refuse();
        const std::string path = r.url.substr(base.size());
        auto html = [](std::string body) {
            return cdp::Decision::fulfill(200, {{"Content-Type", "text/html"}}, std::move(body));
        };
        if (path == "/evil") return html(evil_page(own));
        if (path == "/redirect" || path == "/redirect-frame" || path == "/redir") {
            return cdp::Decision::fulfill(302, {{"Location", std::format("http://127.0.0.1:{}/landed", own)}}, "");
        }
        if (path == "/worker.js") {
            return cdp::Decision::fulfill(
                200, {{"Content-Type", "text/javascript"}},
                std::format("fetch('http://127.0.0.1:{0}/worker').catch(()=>{{}}); "
                            "try {{ new WebSocket('ws://127.0.0.1:{0}/wsworker') }} catch (e) {{}}",
                            own));
        }
        if (path == "/sw.js") {
            return cdp::Decision::fulfill(200, {{"Content-Type", "text/javascript"}},
                                          std::format("fetch('http://127.0.0.1:{}/sw').catch(()=>{{}})", own));
        }
        if (path == "/style.css") {
            return cdp::Decision::fulfill(200, {{"Content-Type", "text/css"}},
                                          std::format("@import url(http://127.0.0.1:{}/import.css); body{{color:red}}", own));
        }
        return cdp::Decision::fulfill(404, {{"Content-Type", "text/plain"}}, "nope");
    };
}

}   // namespace

TEST(intercept_nothing_reaches_a_refused_port) {
    NEED_BROWSER();
    TestServer pages(kPortPages);   // must see no connection at all: everything is fulfilled by the interceptor
    TestServer own(kPortOwn);
    REQUIRE(pages.ok());
    REQUIRE(own.ok());
    own.route("/ws", [](const Request&) {
        Response r;
        r.status = 101;
        r.websocket = true;
        return r;
    });
    Recorder rec;
    auto o = launch_options("intercept");
    o.proxy_server = "http://127.0.0.1:9";
    o.interceptor = fake_core(rec, kPortOwn);
    auto b = cdp::Browser::launch(o);
    REQUIRE(b.has_value());
    auto s = b->new_page();
    REQUIRE(s.has_value());
    auto nav = s->navigate(pages.base() + "/evil", cdp::WaitUntil::load, 15s);
    CHECK(nav.has_value());
    // Workers, the service worker, the popup and the form get their chance (up to 15 s under the sanitizers).
    for (int i = 0; i < 150 && !(rec.saw(std::format("127.0.0.1:{}/worker", kPortOwn)) &&
                                 rec.saw(std::format("127.0.0.1:{}/sw", kPortOwn)));
         ++i) {
        std::this_thread::sleep_for(100ms);
    }
    std::this_thread::sleep_for(1s);
    CHECK(s->text().value_or("").find("evil body") != std::string::npos);
    // Redirect of the main frame to the refused port.
    auto red = s->navigate(pages.base() + "/redir", cdp::WaitUntil::load, 10s);
    CHECK(!red && red.error().message.find("net::ERR_BLOCKED_BY_CLIENT") != std::string::npos);
    std::this_thread::sleep_for(500ms);
    CHECK_EQ(own.connections(), 0u);
    CHECK_EQ(pages.connections(), 0u);
    // The interceptor saw (and refused) the attempts it can see: frames, fetch, XHR, redirects, images, worker fetches.
    CHECK(rec.saw(std::format("127.0.0.1:{}/frame", kPortOwn)));
    CHECK(rec.saw(std::format("localhost:{}/frame2", kPortOwn)));
    CHECK(rec.saw(std::format("127.0.0.1:{}/fetch", kPortOwn)));
    CHECK(rec.saw(std::format("127.0.0.1:{}/xhr", kPortOwn)));
    CHECK(rec.saw(std::format("127.0.0.1:{}/landed", kPortOwn)));   // the redirect hop was paused again
    CHECK(rec.saw(std::format("127.0.0.1:{}/img", kPortOwn)));
    CHECK(rec.saw(std::format("127.0.0.1:{}/import.css", kPortOwn)));
    CHECK(rec.saw("/worker.js"));
    CHECK(rec.saw(std::format("127.0.0.1:{}/worker", kPortOwn)));   // a dedicated worker's own fetch
    CHECK(rec.saw(std::format("127.0.0.1:{}/sw", kPortOwn)));       // the service worker target's own fetch (child Fetch)
    CHECK(!rec.saw("file:"));      // never even asked: the browser refuses file: from web pages
    CHECK(!rec.saw("chrome:"));
    CHECK(!rec.saw("/popup"));     // the popup was refused before it ran
    CHECK(s->events().popups_closed >= 1u);
    CHECK(b->close());
}

TEST(intercept_control_same_page_without_guards_does_connect) {
    // Control for the test above: with no interceptor and no proxy the same requests DO reach the server, so a
    // regression that drops interception or the proxy makes the test above fail.
    NEED_BROWSER();
    TestServer pages(kPortPages);
    TestServer own(kPortOwn);
    REQUIRE(pages.ok());
    REQUIRE(own.ok());
    pages.page("/evil", evil_page(kPortOwn));
    own.route("/ws", [](const Request&) {
        Response r;
        r.status = 101;
        r.websocket = true;
        return r;
    });
    auto b = cdp::Browser::launch(launch_options("control"));
    REQUIRE(b.has_value());
    auto s = b->new_page();
    REQUIRE(s.has_value());
    CHECK(s->navigate(pages.base() + "/evil", cdp::WaitUntil::load, 15s).has_value());
    std::this_thread::sleep_for(2s);
    CHECK(own.connections() > 0u);
    CHECK(own.hits("/frame") > 0u);
    CHECK(own.hits("/fetch") > 0u);
    CHECK(own.hits("/ws") > 0u);
    CHECK(b->close());
}

TEST(intercept_proxy_off_lets_sockets_out) {
    // Mutation check of the proxy: interceptor on, proxy off -> connections the interceptor never sees (preconnect,
    // speculative sockets) reach the refused port. With the proxy (first test) there are none.
    NEED_BROWSER();
    TestServer own(kPortOwn);
    REQUIRE(own.ok());
    own.route("/ws", [](const Request&) {
        Response r;
        r.status = 101;
        r.websocket = true;
        return r;
    });
    Recorder rec;
    auto o = launch_options("wsproxy");
    o.interceptor = fake_core(rec, kPortOwn);
    auto b = cdp::Browser::launch(o);
    REQUIRE(b.has_value());
    auto s = b->new_page();
    REQUIRE(s.has_value());
    CHECK(s->navigate(std::format("http://127.0.0.1:{}/evil", kPortPages), cdp::WaitUntil::load, 15s).has_value());
    std::this_thread::sleep_for(2s);
    CHECK(own.connections() > 0u);
    CHECK_EQ(own.hits("/frame"), 0u);   // the interceptor still held everything it can pause
    CHECK(b->close());
}
