// Port of tests/ui/test_ui_appupdate.py (Playwright) onto the C++ CDP kit: Settings -> Updates in local mode with a
// loopback signed feed (the http_suite kit's FakeFeed, the port of tests/appupdate_fake_feed.py) through the
// ASTRALA_UPDATE_URL / ASTRALA_UPDATE_PUBKEY test override: the section at 1280 light and 390 dark, Check for updates
// -> offer with notes, Download link, SHA-256 + copy, Skip / Remind; the dot on the Settings button; a critical
// update has no Skip; feed text is never HTML (an <img onerror> planted in the notes stays inert); an unconfigured
// build says so. No console errors. Screenshots go to the scratch data folder.
#ifdef UI_HAVE_KIT
#include "kit/fake_feeds.hpp"
#include "port_ui1_kit.hpp"
#include "test.hpp"

using namespace ui1;

namespace {

constexpr std::string_view kEvil = "Fixes.\n<img src=x onerror=\"window.__pwned=1\"><script>window.__pwned=2</script>\n**bold** stays text";

struct UpdateSite {
    std::unique_ptr<astrala::kit::FakeFeed> feed;
    std::unique_ptr<Server> srv;
    bool ok = false;
    UpdateSite() {
        feed = std::make_unique<astrala::kit::FakeFeed>();
        (void)feed->publish({.notes = std::string(kEvil)});
        const auto data = make_data("appupdate-ui", Json::object({{"preload_on_open", false}}));
        auto env = engines_env(data);
        for (const auto& [k, v] : feed->env()) env.push_back(k + "=" + v);
        env.push_back("ASTRALA_UPDATE_AUTO_DELAY=3600");
        srv = std::make_unique<Server>(data, std::vector<std::string>{}, env);
        ok = srv->start();
    }
};

UpdateSite& site() {
    static UpdateSite s;
    return s;
}

bool open_updates(Browser& b, const Server& srv, int width, std::string_view scheme, bool watch = false) {
    if (!b.ok() || !b.new_page({.width = width, .height = 860, .scheme = std::string(scheme), .nosplash_script = false})) return false;
    if (!b.goto_url(srv.base() + "/?nosplash#/chat")) return false;
    if (!b.wait_visible("#page-chat:not([hidden])")) return false;
    if (watch)   // what app.js does at startup once the lead adds the one-line hook
        (void)b.eval("import('/static/js/settings/appupdate.js').then((m) => m.watch()).then(() => 1)");
    (void)b.eval("import('/static/js/app.js').then((m) => m.openSettings('appupdate')).then(() => 1)");
    return b.wait_visible(".au-sec .au-current");
}

bool sec_has(Browser& b, std::string_view css, std::string_view text, std::chrono::milliseconds timeout = 15s) {
    return b.wait_js(std::format("[...document.querySelectorAll({})].some((e) => e.offsetParent && e.innerText.includes({}))", js(css), js(text)), timeout);
}

void section_check_and_offer(int width, std::string_view scheme) {
    REQUIRE(site().ok);
    const Server& srv = *site().srv;
    (void)site().feed->publish({.notes = std::string(kEvil)});
    CHECK_EQ(http(srv.port(), "POST", "/api/appupdate/settings", Json::object({{"auto", true}}).dump(), "Content-Type: application/json\r\n", 10s).status, 200);
    Browser b;
    REQUIRE(open_updates(b, srv, width, scheme));
    CHECK_EQ(b.inner_text(".settings-pane h3.title-l"), std::string("Updates"));
    CHECK(b.click_role("button", "Check for updates", false, ".au-sec"));
    REQUIRE(b.wait_visible(".au-offer"));
    const std::string offer = b.inner_text(".au-offer");
    CHECK(offer.contains("Astrala 99.1.0 is available"));
    CHECK(offer.contains("Released 2027-01-15"));
    const Json link = b.eval(std::format("(() => {{ const e = {}; return e ? [e.getAttribute('href'), e.getAttribute('target'), e.getAttribute('rel') || ''] : null; }})()",
                                         Browser::role_js("link", "Download", false, ".au-offer")));
    REQUIRE(link.is_array());
    CHECK_EQ(S(link[std::size_t{0}]), std::string("https://127.0.0.1/Astrala-99.1.0.dmg"));
    CHECK_EQ(S(link[std::size_t{1}]), std::string("_blank"));
    CHECK(S(link[std::size_t{2}]).contains("noopener"));
    CHECK(offer.contains("drag Astrala to Applications"));
    CHECK(offer.contains("does not download or install"));
    std::string sha;
    for (int i = 0; i < 32; ++i) sha += "ab";
    CHECK_EQ(b.inner_text(".au-offer .au-sha"), sha);
    CHECK(uikit::count_is([&] { return b.count_role("button", "Copy the SHA-256", false, ".au-offer"); }, 1));
    CHECK(uikit::count_is([&] { return b.count_role("button", "Skip this version", false, ".au-offer"); }, 1));
    CHECK(uikit::count_is([&] { return b.count_role("button", "Remind me later", false, ".au-offer"); }, 1));
    const std::string sec = b.inner_text(".au-sec");
    CHECK(sec.contains("Last checked"));
    CHECK(uikit::count_is([&] { return b.count_text(".au-sec", "Check for updates automatically"); }, 1));
    CHECK(sec.contains("127.0.0.1"));
    CHECK(sec.contains("no identifier"));
    if (width < 500)
        CHECK(b.eval("document.querySelector('.au-sec').scrollWidth <= document.querySelector('.au-sec').clientWidth + 1").bool_or(false));
    b.wait_ms(400);
    (void)b.screenshot(srv.data() / std::format("appupdate-{}-{}.png", width, scheme));
    const auto errors = b.errors();
    report(errors);
    CHECK(errors.empty());
}

}   // namespace

TEST(ui_appupdate__section_check_and_offer_1280_light) { section_check_and_offer(1280, "light"); }
TEST(ui_appupdate__section_check_and_offer_390_dark) { section_check_and_offer(390, "dark"); }

TEST(ui_appupdate__feed_html_is_inert) {
    REQUIRE(site().ok);
    (void)site().feed->publish({.notes = std::string(kEvil)});
    Browser b;
    REQUIRE(open_updates(b, *site().srv, 1280, "light"));
    CHECK(b.click_role("button", "Check for updates", false, ".au-sec"));
    REQUIRE(b.wait_visible(".au-notes"));
    b.wait_ms(500);
    const std::string notes = b.inner_text(".au-notes");
    CHECK(notes.contains("<img src=x onerror="));
    CHECK(notes.contains("<script>"));
    CHECK(uikit::count_is([&] { return b.count(".au-notes img, .au-notes script"); }, 0));
    CHECK(b.eval("window.__pwned === undefined").bool_or(false));
    CHECK(uikit::count_is([&] { return b.count(".au-sec img"); }, 0));
    const auto errors = b.errors();
    report(errors);
    CHECK(errors.empty());
}

TEST(ui_appupdate__dot_skip_and_critical) {
    REQUIRE(site().ok);
    const Server& srv = *site().srv;
    (void)site().feed->publish({.version = "99.4.0", .notes = "Plain notes."});
    CHECK_EQ(http(srv.port(), "POST", "/api/appupdate/check", "{}", "Content-Type: application/json\r\n").status, 200);
    Browser b;
    REQUIRE(open_updates(b, srv, 1280, "light", true));
    REQUIRE(b.wait_visible("#rail-settings .au-dot"));
    CHECK(S(b.eval("document.querySelector('#rail-settings').getAttribute('aria-label')")).contains("99.4.0"));
    CHECK(b.click_role("button", "Skip this version", false, ".au-offer"));
    CHECK(sec_has(b, ".au-sec", "You skipped this version"));
    CHECK(b.wait_detached("#rail-settings .au-dot", 2s));
    // a critical update: no Skip, Remind me later postpones it
    (void)site().feed->publish({.version = "99.5.0", .notes = "Security fix.", .critical = true});
    CHECK(b.click_role("button", "Check for updates", false, ".au-sec"));
    CHECK(b.tag(".au-offer", "99.5.0", "offer"));
    // get_by_text(.., exact=True): an own text node equal to the text
    CHECK_EQ(b.eval("[...document.querySelectorAll('[data-uitest=offer] *')].filter((e) => [...e.childNodes].some((n) => n.nodeType === 3 && n.textContent.trim() === 'Important update')).length").int_or(-1), 1);
    CHECK(uikit::count_is([&] { return b.count_role("button", "Skip this version", false, "[data-uitest=offer]"); }, 0));
    CHECK(b.wait_visible("#rail-settings .au-dot"));
    (void)b.screenshot(srv.data() / "appupdate-critical.png");
    CHECK(b.click_role("button", "Remind me later", false, "[data-uitest=offer]"));
    CHECK(sec_has(b, ".au-sec", "Reminder postponed"));
    CHECK(b.wait_detached("#rail-settings .au-dot", 2s));
    const auto errors = b.errors();
    report(errors);
    CHECK(errors.empty());
}

TEST(ui_appupdate__not_set_up) {
    const auto data = make_data("appupdate-ui-none", Json::object({{"preload_on_open", false}}));
    Server srv(data, {}, engines_env(data));
    REQUIRE(srv.start());
    Browser b;
    REQUIRE(open_updates(b, srv, 1280, "dark", true));
    CHECK(sec_has(b, ".au-sec", "Update checks are not set up for this build."));
    CHECK(uikit::count_is([&] { return b.count_role("button", "Check for updates", false, ".au-sec"); }, 0));
    CHECK(uikit::count_is([&] { return b.count("#rail-settings .au-dot"); }, 0));
    (void)b.screenshot(data / "appupdate-not-set-up.png");
    const auto errors = b.errors();
    report(errors);
    CHECK(errors.empty());
}

#endif   // UI_HAVE_KIT
