// Port of tests/ui/test_ui_actions.py (Playwright) onto the C++ CDP kit (uikit.hpp): connectors in the browser.
// Settings -> Connections & secrets (a write-only secret; a connection by reference), Agent Studio -> Actions (new
// action, test runner with a masked request, OpenAPI import, handoff chips, a webhook trigger shown once), at
// 1280/light and 390/dark, with no console errors and no horizontal overflow.
// The small API the connection points at is the HTTP kit's FakeHttpServer answering {"pong": true, "auth": ...}.
// Deliberate differences: dialogs are found by their accessible name with a script (get_by_role("dialog", name=...));
// screenshots go to the scratch folder.
#ifdef UI_HAVE_KIT
#include "kit/fake_http.hpp"
#include "ui2_support.hpp"

using namespace ui2;
namespace kit = astrala::kit;

namespace {

constexpr std::string_view SECRET = "ui-secret-value-8812";
constexpr std::string_view SPEC =
    R"({"openapi": "3.0.0", "info": {"title": "Mini"}, "paths": {"/ping": {"get": {"operationId": "ping", "summary": "Ping"}},)"
    R"( "/items/{id}": {"delete": {"operationId": "deleteItem", "parameters": [{"name": "id", "in": "path", "required": true}]}}}})";

struct ActWorld {
    kit::FakeHttpServer api{"actions-api", [](astrala::http::Request& q) {
                                const auto auth = q.header("authorization");
                                return kit::json_reply(Json::object({{"pong", true}, {"auth", auth ? Json(std::string(*auth)) : Json()}}));
                            }};
    Local l{"actions-ui", Json::object({{"preload_on_open", false}})};
    bool ok = l.start();
};

ActWorld& world() {
    static ActWorld w;
    return w;
}

// The visible dialog whose accessible name (aria-label / aria-labelledby / first heading) contains `name`, tagged
// data-uitest=<tag> so later lookups can be scoped to it.
bool dialog(Browser& b, std::string_view name, std::string_view tag) {
    const std::string expr = std::format(
        "(() => {{ const want = {}.toLowerCase();"
        " const nameOf = (d) => (d.getAttribute('aria-label') || (d.getAttribute('aria-labelledby') || '').split(/\\s+/).map((i) => (document.getElementById(i) || {{}}).textContent || '').join(' ')"
        " || (d.querySelector('h1,h2,h3,h4') || {{}}).textContent || '').trim().toLowerCase();"
        " const d = [...document.querySelectorAll('[role=dialog],[role=alertdialog],dialog')].filter((x) => x.getClientRects().length && nameOf(x).includes(want)).pop();"
        " if (!d) return false; document.querySelectorAll('[data-uitest={}]').forEach((x) => x.removeAttribute('data-uitest')); d.setAttribute('data-uitest', {}); return true; }})()",
        js(name), tag, js(tag));
    return b.wait_js(expr, 15s);
}

void select_in(Browser& b, std::string_view css, int nth, std::string_view value, bool by_label = false) {
    const bool ok = b.eval(std::format(
        "(() => {{ const s = document.querySelectorAll({})[{}]; if (!s) return false; const o = [...s.options].find((x) => {} === {});"
        " if (!o) return false; s.value = o.value; s.dispatchEvent(new Event('input', {{bubbles: true}})); s.dispatchEvent(new Event('change', {{bubbles: true}})); return true; }})()",
        js(css), nth, by_label ? "x.label.trim()" : "x.value", js(value))).truthy();
    if (!ok) std::fputs(std::format("  no option {} in {}[{}]\n", value, css, nth).c_str(), stderr);
    CHECK(ok);
}

int overflow(Browser& b, std::string_view sel) {
    return static_cast<int>(b.eval(std::format("(() => {{ const p = document.querySelector({}); return p ? p.scrollWidth - p.clientWidth : 0; }})()", js(sel))).int_or(999));
}

bool page_has(Browser& b, std::string_view text) { return b.eval("document.documentElement.outerHTML").string_or("").contains(text); }

void settings_and_studio_tab(int width, std::string_view scheme) {
    ActWorld& w = world();
    REQUIRE(w.ok);
    const std::string tag = std::format("{}{}", width, scheme);
    std::string up = tag;
    for (char& c : up) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    const std::string tok = "TOK_" + up;
    Browser b;
    REQUIRE(b.ok());
    REQUIRE(b.new_page({.width = width, .height = 860, .scheme = std::string(scheme), .nosplash_script = false}));
    REQUIRE(b.goto_url(w.l.srv.base() + "/?nosplash#/chat"));
    REQUIRE(b.wait_visible("#page-chat:not([hidden])"));
    (void)b.eval("import('/static/js/app.js').then((m) => m.openSettings('connectors'))");
    REQUIRE(b.wait_visible(".act-settings .card"));
    CHECK(uikit::count_is([&] { return b.count_text(".settings-nav", "Connections & secrets"); }, 1));
    // secret: write-only
    CHECK(b.click_role("button", "Add secret"));
    REQUIRE(dialog(b, "Add secret", "dlg"));
    b.wait_ms(400);   // entry animation + autofocus
    CHECK(b.fill("[data-uitest=dlg] input[type=text]", tok));
    CHECK(b.fill("[data-uitest=dlg] input[type=password]", SECRET));
    CHECK(b.click_role("button", "Save", false, "[data-uitest=dlg]"));
    CHECK(wait_has_text(b, ".act-settings .h", tok));
    CHECK(!page_has(b, SECRET));
    // connection by reference
    CHECK(b.click_role("button", "New connection"));
    REQUIRE(dialog(b, "New connection", "dlg"));
    b.wait_ms(400);
    CHECK(b.fill("[data-uitest=dlg] input[type=text]", "Local " + tag));
    CHECK(b.fill("[data-uitest=dlg] input[type=url]", std::format("http://127.0.0.1:{}", w.api.port())));
    CHECK(b.click_js("[...document.querySelectorAll('[data-uitest=dlg] *')].find((e) => [...e.childNodes].some((n) => n.nodeType === 3"
                     " && n.textContent.includes('Allow this local address')))"));
    select_in(b, "[data-uitest=dlg] select", 0, "bearer");
    select_in(b, "[data-uitest=dlg] select", 1, tok);
    CHECK(b.click_role("button", "Save", false, "[data-uitest=dlg]"));
    CHECK(wait_has_text(b, ".act-settings .h", "Local " + tag));
    (void)b.screenshot(shot(std::format("actions-settings-{}.png", tag)));
    CHECK(overflow(b, ".settings-pane") <= 1);
    b.press("Escape");

    // Agent Studio -> Actions
    const Json agent = http(w.l.srv.port(), "POST", "/api/agents", Json::object({{"name", "Act " + tag}}).dump()).json();
    const Json other = http(w.l.srv.port(), "POST", "/api/agents", Json::object({{"name", "Helper " + tag}}).dump()).json();
    const std::string aid = agent["id"].str();
    REQUIRE(b.goto_url(w.l.srv.base() + "/?nosplash#/agents/" + aid + "/actions"));
    REQUIRE(b.wait_visible(".act-tab"));
    CHECK(b.click_role("button", "New action"));
    REQUIRE(dialog(b, "New action", "dlg"));
    b.wait_ms(400);
    CHECK(b.fill("[data-uitest=dlg] input[type=text]", "ping"));
    select_in(b, "[data-uitest=dlg] select", 0, std::format("Local {} — http://127.0.0.1:{}", tag, w.api.port()), true);
    CHECK(b.fill("[data-uitest=dlg] [placeholder='/repos/{owner}/{repo}/issues']", "/ping"));
    CHECK(b.click_role("button", "Save", false, "[data-uitest=dlg]"));
    REQUIRE(b.wait_visible(".act-tab .act-row"));
    // test runner: request shown with the token masked
    CHECK(b.click_role("button", "Test ping"));
    REQUIRE(dialog(b, "Test ping", "dlg"));
    b.wait_ms(400);
    CHECK(b.click_role("button", "Send", false, "[data-uitest=dlg]"));
    CHECK(wait_has_text(b, "[data-uitest=dlg]", "HTTP 200"));
    CHECK(b.inner_text("[data-uitest=dlg]").contains("authorization: ****"));
    CHECK(!page_has(b, SECRET));
    (void)b.screenshot(shot(std::format("actions-test-{}.png", tag)));
    CHECK(b.click_js("[...document.querySelectorAll('[data-uitest=dlg] button')].filter((e) => (e.getAttribute('aria-label') || e.innerText).includes('Close')).pop()"));
    b.wait_ms(300);
    // OpenAPI import
    CHECK(b.click_role("button", "Import OpenAPI"));
    REQUIRE(dialog(b, "Import from OpenAPI", "dlg"));
    b.wait_ms(400);
    CHECK(b.fill_label("OpenAPI document", SPEC, false, "[data-uitest=dlg]"));
    CHECK(b.click_role("button", "Next", false, "[data-uitest=dlg]"));
    CHECK(wait_has_text(b, "[data-uitest=dlg]", "delete_item"));
    CHECK(b.click_js("(() => { const c = document.querySelectorAll('[data-uitest=dlg] input[type=checkbox]')[1]; return c && !c.checked ? c : null; })()"));
    CHECK(b.click_role("button", "Add actions", false, "[data-uitest=dlg]"));
    CHECK(wait_has_text(b, ".act-tab", "delete_item"));
    std::map<std::string, bool> acts;
    for (const auto& a : http(w.l.srv.port(), "GET", "/api/actions/agents/" + aid).json()["actions"].items())
        acts[a["name"].str()] = a["needs_approval"].bool_or(false);
    CHECK((acts == std::map<std::string, bool>{{"ping", false}, {"delete_item", true}}));
    // handoff chip
    CHECK(b.click_role("button", "Helper " + tag));
    CHECK(b.click_js(std::format("(() => {{ const s = document.querySelectorAll('.act-tab section')[1]; return s && {}; }})()",
                                 "[...s.querySelectorAll('button')].find((e) => e.innerText.trim().endsWith('Save') || e.getAttribute('aria-label') === 'Save')")));
    CHECK(b.wait_js(std::format("fetch('/api/actions/agents/{}').then(r => r.json()).then(j => j.handoffs.includes('{}'))", aid, other["id"].str())));
    // webhook trigger: URL and signing secret shown once
    CHECK(b.click_role("button", "New trigger"));
    REQUIRE(dialog(b, "New trigger", "dlg"));
    b.wait_ms(400);
    CHECK(b.click_role("radio", "Webhook", false, "[data-uitest=dlg]"));
    CHECK(b.fill("[data-uitest=dlg] [placeholder='What should the agent do each time?']", "Summarize the payload"));
    CHECK(b.click_role("button", "Create", false, "[data-uitest=dlg]"));
    REQUIRE(dialog(b, "Webhook URL", "once"));
    b.wait_ms(400);
    CHECK(jstr(b.eval("document.querySelector('[data-uitest=once] input')?.value")).contains("/api/pub/hooks/"));
    (void)b.screenshot(shot(std::format("actions-webhook-{}.png", tag)));
    CHECK(b.click_role("button", "Done", false, "[data-uitest=once]"));
    CHECK(wait_has_text(b, ".act-tab", "Webhook · signed"));
    (void)b.screenshot(shot(std::format("actions-tab-{}.png", tag)));
    CHECK(overflow(b, ".act-tab") <= 1);
    CHECK(report(b.errors()));
}

}   // namespace

TEST(ui_actions_test_settings_and_studio_tab_1280_light) { settings_and_studio_tab(1280, "light"); }
TEST(ui_actions_test_settings_and_studio_tab_390_dark) { settings_and_studio_tab(390, "dark"); }
#endif
