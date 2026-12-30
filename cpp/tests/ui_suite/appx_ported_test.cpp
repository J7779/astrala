// Port of tests/ui/test_ui_appx.py (Playwright) onto the C++ CDP kit: the rail with the More sheet at 1280x800,
// 1280x560 and 390x844 without horizontal overflow, g-shortcuts, pinning, theme presets and a custom accent, language
// switch including RTL, the onboarding tour, splash variants, the service worker and offline page. Console errors and
// CSP violations (window.__csp, filled by a securitypolicyviolation listener added before every document) fail every
// test. Screenshots go to the scratch data folder, as in Python.
#include <algorithm>
#include <cstdlib>

#include "port_ui1_kit.hpp"
#include "test.hpp"

using namespace ui1;

namespace {

constexpr std::string_view kCspHook =
    "window.__csp = []; document.addEventListener('securitypolicyviolation', (e) => window.__csp.push(e.violatedDirective + ' ' + e.blockedURI));";

struct AppxSite {
    std::unique_ptr<FakeBackend> fo, fl;
    std::unique_ptr<Server> srv;
    bool ok = false;
    AppxSite() {
        const std::uint16_t po = free_port(), pl = free_port();
        fo = std::make_unique<FakeBackend>("ollama", po);
        fl = std::make_unique<FakeBackend>("lmstudio", pl);
        const auto data = make_data("appx-ui", Json::object({{"default_model", kFake}, {"tools_enabled", false}, {"preload_on_open", false}}),
                                    fake_provider_config(po, pl));
        srv = std::make_unique<Server>(data, std::vector<std::string>{}, engines_env(data));
        ok = srv->start();
    }
};

AppxSite& site() {
    static AppxSite s;
    return s;
}

std::string base() { return site().srv->base(); }

bool open_page(Browser& b, std::string_view url, int width = 1280, int height = 800, std::string_view scheme = "light") {
    if (!b.ok() || !b.new_page({.width = width, .height = height, .scheme = std::string(scheme), .nosplash_script = false})) return false;
    (void)b.command("Page.addScriptToEvaluateOnNewDocument", Json::object({{"source", kCspHook}}));
    if (!b.goto_url(url)) return false;
    return b.wait_js("document.querySelector('#pages > .page:not([hidden])') && !document.querySelector('.page-loading')", 10s);
}

void clean(Browser& b) {
    const Json csp = b.eval("window.__csp");
    if (csp.size()) note("CSP violations: " + csp.dump());
    CHECK(csp.is_array() && csp.size() == 0);
    const auto errors = b.errors();
    report(errors);
    CHECK(errors.empty());
}

std::int64_t overflow(Browser& b) {
    return b.eval("Math.max(document.documentElement.scrollWidth, document.body.scrollWidth) - innerWidth").int_or(999);
}

void reset_prefs(Browser& b) {
    (void)b.eval("fetch('/api/appx/prefs', {method: 'PUT', headers: {'Content-Type': 'application/json'}, body: JSON.stringify("
                 "{preset: 'default', accent_hex: '', lang: 'en', nav_order: [], nav_pinned: [], density: 'comfortable', font_scale: 1})}).then(() => 1)");
    (void)b.eval("localStorage.removeItem('astrala.appx'); localStorage.removeItem('astrala.lang'); 1");
}

std::vector<std::string> strings(const Json& j) {
    std::vector<std::string> out;
    for (const auto& x : j.items()) out.push_back(S(x));
    return out;
}

void click_at(Browser& b, double x, double y) {
    mouse(b, "mouseMoved", x, y);
    mouse(b, "mousePressed", x, y);
    mouse(b, "mouseReleased", x, y);
}

void open_appx_settings(Browser& b) {
    CHECK(b.click("#rail-settings"));
    CHECK(b.click(".settings-nav button", "App & appearance extras"));
}

std::string html_data(Browser& b, std::string_view key) {
    return S(b.eval(std::format("document.documentElement.dataset.{} || ''", key)));
}

void rail_more_sheet(int width, int height) {
    REQUIRE(site().ok);
    Browser b;
    REQUIRE(open_page(b, base() + "/?nosplash", width, height));
    // the side bar has its final buttons: they have not changed for a second
    REQUIRE(b.wait_js("(() => { const s = [...document.querySelectorAll('.rail-items .rail-item')].map((a) => a.hidden + a.className).join();"
                      " const seen = window.__railSeen ||= { s: '', at: 0 };"
                      " if (s !== seen.s) { seen.s = s; seen.at = performance.now(); }"
                      " return !!document.querySelector('.rail-items.ready') && performance.now() - seen.at > 1000; })()"));
    const auto eligible = strings(b.eval("[...document.querySelectorAll('.rail-items .rail-item[data-page]')].filter(a => !a.hidden).map(a => a.dataset.page)"));
    const auto shown = strings(b.eval("[...document.querySelectorAll('.rail-items .rail-item[data-page]')].filter(a => !a.hidden && !a.classList.contains('ovf')).map(a => a.dataset.page)"));
    const bool more_visible = b.visible("#rail-more");
    CHECK(eligible.size() >= 8);
    CHECK(std::ranges::find(eligible, "projects") != eligible.end());
    const Json nav = b.eval("fetch('/api/appx/nav').then(r => r.json())");
    const bool create_on = nav.at_path({"pages", "create"}).truthy();
    CHECK((std::ranges::find(eligible, "create") != eligible.end()) == create_on || !create_on);
    if (width == 390 || height == 560) {
        CHECK(more_visible);
        CHECK(shown.size() < eligible.size());
    }
    // every rail item that is shown fits inside the rail (nothing clipped)
    CHECK(b.eval("(() => { const box = document.querySelector('.rail-items').getBoundingClientRect();"
                 " return [...document.querySelectorAll('.rail-items > .rail-item')].filter(a => a.offsetParent).every(a => {"
                 " const r = a.getBoundingClientRect(); return r.bottom <= box.bottom + 1 && r.right <= box.right + 1; }); })()").bool_or(false));
    CHECK(overflow(b) <= 0);
    if (more_visible) {
        CHECK(b.click("#rail-more"));
        CHECK(b.wait_visible(".nav-sheet"));
        CHECK_EQ(static_cast<std::size_t>(b.count(".nav-sheet .nav-tile")), eligible.size() - shown.size());
        CHECK(overflow(b) <= 0);
        const std::string target = S(b.eval("document.querySelector('.nav-tile').getAttribute('href')"));
        b.press("Enter");   // the first tile has focus
        CHECK(b.wait_js(std::format("location.hash === {}", js(target)), 10s));
        CHECK(b.wait_detached(".nav-sheet", 2s));
        CHECK(b.wait_visible("#rail-more.on", 3s));   // the open page lives under More
    }
    // g then a letter
    click_at(b, width / 2.0, 5);
    b.press("g");
    b.press("m");
    CHECK(b.wait_js("location.hash === '#/models'", 10s));
    for (const char* p : {"chat", "agents", "sessions", "projects", "analytics"}) {
        (void)b.eval(std::format("location.hash = '#/{}'", p));
        b.wait_ms(350);
        const auto o = overflow(b);
        if (o > 0) note(std::format("{} overflows by {} px", p, o));
        CHECK(o <= 0);
    }
    (void)b.screenshot(site().srv->data() / std::format("appx-rail-{}x{}.png", width, height));
    clean(b);
}

}   // namespace

TEST(ui_appx__rail_more_sheet_without_overflow_1280x800) { rail_more_sheet(1280, 800); }
TEST(ui_appx__rail_more_sheet_without_overflow_1280x560) { rail_more_sheet(1280, 560); }
TEST(ui_appx__rail_more_sheet_without_overflow_390x844) { rail_more_sheet(390, 844); }

TEST(ui_appx__customize_pin_persists) {
    REQUIRE(site().ok);
    Browser b;
    REQUIRE(open_page(b, base() + "/?nosplash", 390, 844));
    reset_prefs(b);
    b.reload();
    REQUIRE(b.wait_visible("#rail-more:not([hidden])"));
    CHECK(S(b.eval("document.querySelector('.rail-item[data-page=\"api\"]').className")).contains("ovf"));
    CHECK(b.click("#rail-more"));
    CHECK(b.click(".nav-sheet-head button", "Customize"));
    CHECK(b.tag(".nav-row", "API", "api-row"));
    CHECK(b.click("[data-uitest=api-row] button[aria-pressed]"));
    b.wait_ms(500);   // saved after a short debounce
    CHECK_EQ(b.eval("fetch('/api/appx/prefs').then(r => r.json())")["nav_pinned"].dump(), std::string("[\"api\"]"));
    b.press("Escape");
    b.reload();
    REQUIRE(b.wait_visible("#rail-more:not([hidden])"));
    CHECK(!S(b.eval("document.querySelector('.rail-item[data-page=\"api\"]').className")).contains("ovf"));
    CHECK_EQ(S(b.eval("[...document.querySelectorAll('.rail-items .rail-item[data-page]')].filter(a => !a.hidden)[0].dataset.page")), std::string("api"));
    CHECK(overflow(b) <= 0);
    reset_prefs(b);
    clean(b);
}

TEST(ui_appx__theme_presets_and_custom_accent) {
    REQUIRE(site().ok);
    Browser b;
    REQUIRE(open_page(b, base() + "/?nosplash"));
    reset_prefs(b);
    open_appx_settings(b);
    CHECK(b.click(".appx-preset[data-preset=\"midnight\"]"));
    CHECK(b.wait_js("document.documentElement.dataset.preset === 'midnight'", 3s));
    CHECK_EQ(html_data(b, "theme"), std::string("dark"));
    CHECK_EQ(S(b.eval("getComputedStyle(document.documentElement).getPropertyValue('--surface').trim()")), std::string("#07070d"));
    CHECK(b.click(".appx-preset[data-preset=\"contrast\"]"));
    CHECK(b.click(".appx-preset[data-preset=\"solar\"]"));
    CHECK(b.wait_js("document.documentElement.dataset.preset === 'solar'", 3s));
    CHECK_EQ(html_data(b, "theme"), std::string("light"));
    (void)b.eval("import('/static/js/app.js').then(m => m.setAccentHex('#ff0000')).then(() => 1)");
    CHECK(b.wait_js("document.documentElement.dataset.accent === 'custom'", 10s));
    const std::string primary = S(b.eval("getComputedStyle(document.documentElement).getPropertyValue('--primary').trim()"));
    CHECK(primary.starts_with("#"));
    CHECK(primary != "#8a4f00");
    CHECK(b.click(".seg button", "Compact"));
    CHECK(b.wait_js("document.documentElement.dataset.density === 'compact'", 3s));
    b.wait_ms(500);
    // survives a reload (account preferences + the pre-paint cache)
    b.reload();
    REQUIRE(b.wait_visible("#rail-settings"));
    CHECK_EQ(b.eval("[document.documentElement.dataset.preset, document.documentElement.dataset.accent, document.documentElement.dataset.density]").dump(),
             std::string("[\"solar\",\"custom\",\"compact\"]"));
    reset_prefs(b);
    clean(b);
}

TEST(ui_appx__language_switch_and_rtl) {
    REQUIRE(site().ok);
    Browser b;
    REQUIRE(open_page(b, base() + "/?nosplash"));
    reset_prefs(b);
    open_appx_settings(b);
    CHECK(b.wait_visible("#appx-lang"));
    CHECK(b.select_option("#appx-lang", "ar"));
    CHECK(b.wait_js("document.documentElement.dir === 'rtl'", 10s));
    CHECK_EQ(S(b.eval("document.documentElement.lang")), std::string("ar"));
    // Python expected the Arabic for "Chat"; static/ has since renamed this rail entry to "Code" (key nav.chat), so the
    // label must be the Arabic string of static/locales/ar.json for that key.
    const std::string ar_chat = S(J(slurp(fs::path(UI_REPO) / "static/locales/ar.json"))["nav.chat"]);
    CHECK(!ar_chat.empty() && ar_chat != "Code");
    CHECK_EQ(b.inner_text(".rail-item[data-page=\"chat\"] .lbl"), ar_chat);
    b.press("Escape");
    CHECK(overflow(b) <= 0);
    (void)b.screenshot(site().srv->data() / "appx-rtl.png");
    b.reload();
    REQUIRE(b.wait_visible("#rail-settings"));
    CHECK_EQ(b.eval("[document.documentElement.dir, document.documentElement.lang]").dump(), std::string("[\"rtl\",\"ar\"]"));
    (void)b.eval("import('/static/js/i18n.js').then(m => m.setLanguage('fr')).then(() => 1)");
    CHECK(b.wait_js("document.documentElement.dir === 'ltr'", 10s));
    CHECK_EQ(b.inner_text(".rail-item[data-page=\"models\"] .lbl"), std::string("Modèles"));
    CHECK_EQ(S(b.eval("import('/static/js/i18n.js').then(m => m.fmtNumber(1234.5))")), std::string("1 234,5"));
    reset_prefs(b);
    clean(b);
}

TEST(ui_appx__tour_keyboard_and_dismissal) {
    REQUIRE(site().ok);
    Browser b;
    REQUIRE(open_page(b, base() + "/?nosplash"));
    reset_prefs(b);
    (void)b.eval("fetch('/api/appx/prefs', {method: 'PUT', headers: {'Content-Type': 'application/json'}, body: JSON.stringify({tour_done: false})}).then(() => 1)");
    REQUIRE(b.goto_url(base() + "/?nosplash&tour"));
    REQUIRE(b.wait_visible(".tour-pop"));
    CHECK(b.wait_js("document.activeElement && document.activeElement.dataset.act === 'next'", 3s));
    CHECK(b.inner_text(".tour-pop").contains("1 of 6"));
    arrow_right(b);
    CHECK(b.wait_js("document.querySelector('.tour-pop').innerText.includes('2 of 6')", 2s));
    CHECK(b.visible(".tour-hole"));   // points at the model picker
    b.press("Enter");
    CHECK(b.wait_js("document.querySelector('.tour-pop').innerText.includes('3 of 6')", 2s));
    b.press("Escape");
    CHECK(b.wait_detached(".tour-pop", 2s));
    b.wait_ms(500);
    CHECK(b.eval("fetch('/api/appx/prefs').then(r => r.json())")["tour_done"] == Json(true));
    // shortcut sheet search
    b.press(b.eval("/Mac/.test(navigator.platform)").bool_or(false) ? "Meta+/" : "Control+/");
    CHECK(b.fill(".sc-search", "models"));
    CHECK(b.wait_js("document.querySelector('.sc-list').innerText.includes('g m')", 2s));
    CHECK(b.fill(".sc-search", "zzzz-nothing"));
    CHECK(b.wait_js("document.querySelectorAll('.sc-list .palette-empty').length === 1", 2s));
    clean(b);
}

TEST(ui_appx__splash_variants_skip_and_reduced_motion) {
    REQUIRE(site().ok);
    Browser b;
    REQUIRE(open_page(b, base() + "/?nosplash"));
    // Whatever this computer is set to: virtual Macs have "reduce motion" on, and then no splash is shown (rightly).
    (void)b.command("Emulation.setEmulatedMedia", Json::object({{"features", Json(Json::Array{Json::object(
        {{"name", "prefers-reduced-motion"}, {"value", "no-preference"}})})}}));
    auto prefs = [&](const Json& p) {
        (void)b.eval(std::format("(p => fetch('/api/appx/prefs', {{method: 'PUT', headers: {{'Content-Type': 'application/json'}}, body: JSON.stringify(p)}})"
                                 ".then(() => {{ localStorage.setItem('astrala.appx', JSON.stringify(p)); sessionStorage.removeItem('astrala.splash'); return 1; }}))({})",
                                 p.dump()));
    };
    for (const char* variant : {"warp", "shooting", "constellation"}) {
        prefs(Json::object({{"splash", variant}, {"motion", "system"}}));
        REQUIRE(b.goto_url(base() + "/"));
        CHECK_EQ(html_data(b, "splash"), std::string(variant));
        // It leaves by itself 1.5 s after the page opened, which a slow machine may need for loading alone.
        if (b.eval("performance.now() > 1200").truthy() && b.count("#splash") == 0) {
            note("the page took too long to load to see its splash: skipping it is not exercised");
            continue;
        }
        CHECK(uikit::count_is([&] { return b.count("#splash"); }, 1));
        space(b);   // skip
        CHECK(b.wait_js("!document.getElementById('splash')", 1500ms));
    }
    prefs(Json::object({{"splash", "warp"}, {"motion", "reduce"}}));
    REQUIRE(b.goto_url(base() + "/"));
    CHECK(b.eval("document.documentElement.classList.contains('no-splash')").bool_or(false));
    CHECK_EQ(html_data(b, "motion"), std::string("reduce"));
    prefs(Json::object({{"splash", "classic"}, {"motion", "system"}}));
    (void)b.eval("localStorage.removeItem('astrala.appx'); 1");
    clean(b);
}

TEST(ui_appx__service_worker_and_offline_page) {
    const auto data = make_data("appx-ui-sw", Json::object());
    Server s(data, {}, engines_env(data));
    REQUIRE(s.start());
    Browser b;
    REQUIRE(b.ok() && b.new_page({.width = 1000, .height = 700, .nosplash_script = false}));
    (void)b.command("Page.addScriptToEvaluateOnNewDocument", Json::object({{"source", kCspHook}}));
    REQUIRE(b.goto_url(s.base() + "/?nosplash"));
    (void)b.eval("navigator.serviceWorker.ready.then(() => 1)");
    b.reload();
    CHECK(b.wait_js("!!navigator.serviceWorker.controller", 15s));
    const auto keys = strings(b.eval("caches.keys()"));
    CHECK(!keys.empty());
    CHECK(std::ranges::all_of(keys, [](const std::string& k) { return k.starts_with("astrala-shell-"); }));
    if (!keys.empty()) {
        const auto cached = strings(b.eval(std::format("caches.open({}).then(c => c.keys()).then(ks => ks.map(r => new URL(r.url).pathname))", js(keys[0]))));
        CHECK(std::ranges::find(cached, "/static/offline.html") != cached.end());
        CHECK(std::ranges::none_of(cached, [](const std::string& p) { return p.starts_with("/api/") || p == "/"; }));
    }
    CHECK(b.eval("window.__csp").size() == 0);
    s.stop();
    (void)b.goto_url(s.base() + "/");
    CHECK(b.wait_visible("h1", 10s));
    CHECK(b.inner_text("h1").contains("not reachable"));
    std::vector<std::string> page_errors;   // Python listened to pageerror only here
    for (auto& e : b.errors()) if (e.starts_with("pageerror:")) page_errors.push_back(e);
    report(page_errors);
    CHECK(page_errors.empty());
}
