// Port of tests/ui/test_ui_publish.py (Playwright) onto the C++ CDP kit (uikit.hpp): published agents with the fake
// Ollama / LM Studio: publish from the Agent Studio's Publish tab, an API key (secret shown once), the draft-differs
// hint, the hosted page /a/<slug> at 1280 light and 390 dark (starter chip, streamed reply, rating, reload keeps the
// conversation), then the widget on a page of another, allowed origin (a message in its frame, close), and refused on
// an origin that is not listed (frame-ancestors).
// The host page is served by the HTTP kit's FakeHttpServer. The widget's frame is reached with Page.getFrameTree +
// Page.createIsolatedWorld (Playwright frame_locator); text goes in with the frame's input focused and Input.insertText.
// Deliberate differences: screenshots go to the scratch folder.
#ifdef UI_HAVE_KIT
#include <mutex>

#include "kit/fake_http.hpp"
#include "ui2_support.hpp"

using namespace ui2;
namespace kit = astrala::kit;

namespace {

struct PubWorld {
    std::uint16_t po = free_port(), pl = free_port();
    FakeBackend ollama{"ollama", po}, lmstudio{"lmstudio", pl};
    Local l{"publish-ui", fake_settings(), fake_provider_config(po, pl)};
    bool ok = l.start();
    Json agent = ok ? http(l.srv.port(), "POST", "/api/agents",
                           Json::object({{"name", "Desk Helper"}, {"model", "ollama::fake-native"}, {"tools_enabled", false},
                                         {"starters", Json(Json::Array{Json("What can you do?")})}, {"instructions", "Be brief."}}).dump(), {}, 60s).json()
                    : Json();
};

PubWorld& world() {
    static PubWorld w;
    return w;
}

bool page_has(Browser& b, std::string_view text) { return b.eval("document.documentElement.outerHTML").string_or("").contains(text); }

}   // namespace

TEST(ui_publish_test_publish_tab_key_and_hosted_page) {
    PubWorld& w = world();
    REQUIRE(w.ok);
    const std::string aid = w.agent["id"].str();
    const std::uint16_t port = w.l.srv.port();
    {
        Browser b;
        REQUIRE(b.ok());
        REQUIRE(b.new_page({.width = 1280, .height = 800}));
        REQUIRE(b.goto_url(w.l.srv.base() + "/#/agents/" + aid + "/publish"));
        // By id, not by name: the tab in the tab bar is a button called "Publish" too, and is there before the panel is.
        REQUIRE(b.click("#pub-publish", {}, 15s));
        REQUIRE(b.wait_visible(".pub-status.live", 15s));
        CHECK(b.inner_text(".pub-status.live").contains("version 1"));
        // an API key: the secret is shown once with a copy button
        CHECK(b.click("#pub-new-key"));
        CHECK(b.fill("#pub-key-name", "Backend"));
        CHECK(b.click_role("button", "Create", true));
        REQUIRE(b.wait_visible("#pub-secret", 10s));
        const std::string secret = trim(b.inner_text("#pub-secret"));
        CHECK(secret.starts_with("wk_"));
        CHECK(b.visible("#pub-copy-secret"));
        CHECK(b.click_role("button", "Done", true));
        CHECK(wait_has_text(b, "#pub-keys .pub-item", secret.substr(0, 20), 10s));
        // the key works from "another project"
        const Reply r = http(port, "POST", "/api/pub/chat", R"({"message": "hi", "stream": false})", "Authorization: Bearer " + secret + "\r\n", 60s);
        CHECK(r.status == 200 && r.json()["reply"].str().contains("fake-native"));
        CHECK(!page_has(b, secret));   // the secret is not kept on the page after the dialog closes
        // the draft-differs hint
        Json full = http(port, "GET", "/api/agents/" + aid).json();
        full.set("description", "Changed");
        CHECK_EQ(http(port, "PUT", "/api/agents/" + aid, full.dump()).status, 200);
        b.reload();
        REQUIRE(b.wait_visible("#pub-dirty", 10s));
        CHECK(b.click("#pub-publish"));
        CHECK(b.wait_text("Version 2", 10s));
        b.wait_ms(200);
        CHECK(!b.visible("#pub-dirty"));
        // hosted page on
        CHECK(b.click("#pub-page-on"));
        CHECK(b.wait_visible("#pub-open-page", 10s));
        (void)b.screenshot(shot("publish-tab.png"));
        CHECK(report(b.errors()));
    }
    for (const auto& [width, height, scheme] : {std::tuple{1280, 800, "light"}, std::tuple{390, 844, "dark"}}) {
        Browser b;
        REQUIRE(b.ok());
        REQUIRE(b.new_page({.width = width, .height = height, .scheme = scheme, .nosplash_script = false}));
        REQUIRE(b.goto_url(w.l.srv.base() + "/a/desk-helper"));
        REQUIRE(b.wait_visible("body[data-ready='1']", 10s));
        CHECK_EQ(b.inner_text(".pc-title h1"), std::string("Desk Helper"));
        CHECK(b.click(".pc-chip", "What can you do?"));
        CHECK(wait_has_text(b, ".pc-assistant:not(.pc-pending) .pc-bubble", "Hello from fake-native", 20s));
        CHECK(b.click(".pc-assistant .pc-rate[data-rating='up']"));
        CHECK(b.wait_visible(".pc-rate[data-rating='up'][aria-pressed='true']", 10s));
        CHECK(b.fill("#pc-input", "And again?"));
        b.press("Enter");
        CHECK(b.wait_js("document.querySelectorAll('.pc-assistant:not(.pc-pending)').length >= 2", 20s));
        CHECK(b.eval("document.documentElement.scrollWidth").int_or(99999) <= width);   // no horizontal scrolling
        (void)b.screenshot(shot(std::format("publish-page-{}-{}.png", width, scheme)));
        // the conversation survives a reload (same tab session)
        b.reload();
        REQUIRE(b.wait_visible("body[data-ready='1']", 10s));
        CHECK(uikit::count_is([&] { return b.count(".pc-assistant"); }, 2));
        CHECK(report(b.errors()));
    }
    const Json ov = http(port, "GET", "/api/publish/" + aid + "/overview").json();
    CHECK(ov["satisfaction"]["up"].int_or(-1) == 2 && ov["sessions"].int_or(0) >= 3);
}

TEST(ui_publish_test_widget_on_an_allowed_origin) {
    PubWorld& w = world();
    REQUIRE(w.ok);
    const std::string aid = w.agent["id"].str();
    const std::uint16_t port = w.l.srv.port();
    auto html = std::make_shared<std::pair<std::mutex, std::string>>();
    kit::FakeHttpServer host("widget-host", [html](astrala::http::Request&) {
        const std::scoped_lock lock(html->first);
        return kit::raw_reply(html->second, "text/html; charset=utf-8");
    });
    const std::string origin = std::format("http://127.0.0.1:{}", host.port());
    // Published here too, so this test also passes when it runs without the one above: /embed/ is a 404 page that
    // cannot be framed until the agent has a published version.
    REQUIRE(http(port, "POST", "/api/publish/" + aid + "/publish", "{}").status == 200);
    const Json key = http(port, "POST", "/api/publish/" + aid + "/keys",
                          Json::object({{"name", "Shop"}, {"kind", "widget"}, {"allowed_origins", Json(Json::Array{Json(origin)})}}).dump())
                         .json()["key"];
    const std::string snippet = http(port, "GET", "/api/publish/" + aid).json()["snippets"]["widget"].str();
    CHECK(snippet.contains(std::format("data-key=\"{}\"", key["id"].str())));
    {
        const std::scoped_lock lock(html->first);
        html->second = "<!doctype html><html><head><title>Shop</title></head><body><h1>Shop</h1>" + snippet + "</body></html>";
    }
    {
        Browser b;
        REQUIRE(b.ok());
        REQUIRE(b.new_page({.width = 1280, .height = 800, .nosplash_script = false}));
        REQUIRE(b.goto_url(origin + "/"));
        CHECK(b.click(".astrala-launcher", {}, 10s));
        REQUIRE(wait_in_frame(b, "/embed/", "document.body && document.body.dataset.ready === '1'", 10s));
        CHECK(eval_in_frame(b, "/embed/", "(() => { const i = document.querySelector('#pc-input'); i.focus(); return document.activeElement === i; })()").truthy());
        (void)b.command("Input.insertText", Json::object({{"text", "Hello widget"}}));
        b.press("Enter");
        CHECK(wait_in_frame(b, "/embed/", "[...document.querySelectorAll('.pc-assistant:not(.pc-pending) .pc-bubble')].some((e) => e.innerText.includes('Hello from fake-native'))", 20s));
        (void)b.screenshot(shot("publish-widget.png"));
        (void)eval_in_frame(b, "/embed/", "(document.querySelector('#pc-close').click(), true)");
        CHECK(b.wait_js("getComputedStyle(document.querySelector('.astrala-frame')).display === 'none'", 5s));
        CHECK(report(b.errors()));
    }
    // the same widget on a site that is not listed: the frame is refused by frame-ancestors
    {
        Browser b;
        REQUIRE(b.ok());
        REQUIRE(b.new_page({.width = 1280, .height = 800, .nosplash_script = false}));
        REQUIRE(b.goto_url(std::format("http://localhost:{}/", host.port())));
        CHECK(b.click(".astrala-launcher", {}, 10s));
        // The browser's own report of the refusal, naming the listed site. (The frame itself is no evidence: localhost
        // and 127.0.0.1 are different sites, so Chrome gives the frame its own DevTools target, which eval_in_frame
        // cannot see whether or not the chat loaded.)
        const auto refused = [&b, want = "frame-ancestors " + origin + "\""] {
            const auto errors = b.errors();
            return std::ranges::any_of(errors, [&want](const std::string& e) { return e.contains(want); });
        };
        for (int i = 0; i < 100 && !refused(); ++i) b.wait_ms(100);
        CHECK(refused());   // an unlisted site cannot show the chat
    }
    host.shutdown();
}
#endif
