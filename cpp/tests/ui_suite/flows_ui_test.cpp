// Port of tests/ui/test_ui_flows.py (Playwright) onto the C++ CDP kit (uikit.hpp): Agent Studio -> Flows: build a
// small flow in the editor (new flow, a question, connect with the keyboard-accessible selects, set the start, edit
// texts and the trigger), drag and arrow-key a node, undo, save, reload, run it in the chat; the phone-width list +
// form fallback in light and dark; no console errors.
// Deliberate differences: the drag is Input.dispatchMouseEvent (press, six moves, release) at the same offsets;
// get_by_label(...).select_option is a script that finds the control by its accessible label and sets the value
// with a change event; screenshots go to the scratch folder.
#ifdef UI_HAVE_KIT
#include "ui2_support.hpp"

using namespace ui2;

namespace {

constexpr std::string_view FAKE = "ollama::fake-native";

struct FlWorld {
    std::uint16_t po = free_port();
    FakeBackend ollama{"ollama", po};
    Local l{"flows-ui", Json::object({{"default_model", FAKE}, {"tools_enabled", false}, {"preload_on_open", false}}),
            fake_provider_config(po, 0)};
    bool ok = l.start();
    Json agent = ok ? http(l.srv.port(), "POST", "/api/agents",
                           Json::object({{"name", "Greeter"}, {"model", FAKE}, {"tools_enabled", false}}).dump()).json()
                    : Json();
};

FlWorld& world() {
    static FlWorld w;
    return w;
}

// The form control inside scope whose label (aria-label, <label for>, wrapping label or field label) is `name`.
std::string control_js(std::string_view scope, std::string_view name) {
    return std::format(
        "(() => {{ const want = {}; const root = document.querySelector({}) || document;"
        " const nameOf = (e) => (e.getAttribute('aria-label') || (e.labels && e.labels[0] && e.labels[0].innerText)"
        " || (e.closest('label') && e.closest('label').innerText) || '').trim();"
        " return [...root.querySelectorAll('input, select, textarea')].find((e) => e.getClientRects().length && nameOf(e).split('\\n')[0].trim() === want); }})()",
        js(name), js(scope));
}

bool select_label(Browser& b, std::string_view scope, std::string_view name, std::string_view value) {
    return b.eval(std::format("(() => {{ const e = {}; if (!e) return false; e.value = {}; e.dispatchEvent(new Event('input', {{bubbles: true}}));"
                              " e.dispatchEvent(new Event('change', {{bubbles: true}})); return e.value === {}; }})()",
                              control_js(scope, name), js(value), js(value)))
        .truthy();
}

std::string style_of(Browser& b, std::string_view css, std::string_view prop) {
    return jstr(b.eval(std::format("document.querySelector({})?.style[{}] || ''", js(css), js(prop))));
}

void mouse(Browser& b, std::string_view type, double x, double y) {
    (void)b.command("Input.dispatchMouseEvent", Json::object({{"type", type}, {"x", x}, {"y", y}, {"button", "left"},
                                                              {"buttons", type == "mouseReleased" ? 0 : 1}, {"clickCount", 1}}));
}

}   // namespace

TEST(ui_flows_test_build_save_reload_and_run_a_flow) {
    FlWorld& w = world();
    REQUIRE(w.ok);
    const std::string aid = w.agent["id"].str();
    Browser b;
    REQUIRE(b.ok());
    REQUIRE(b.new_page({.width = 1400, .height = 900, .nosplash_script = false}));
    REQUIRE(b.goto_url(w.l.srv.base() + "/?nosplash#/agents/" + aid + "/flows"));
    REQUIRE(b.wait_visible(".fl-root", 10s));
    CHECK(b.click(".fl-new"));
    REQUIRE(b.wait_visible(".fl-node.t-message"));
    CHECK(b.fill_js(control_js(".fl-side", "Name"), "Hello flow"));
    CHECK(b.fill_js(control_js(".fl-side", "Trigger phrases (one per line)"), "say hi"));
    const std::string end_id = jstr(b.eval("document.querySelector('.fl-node.t-end').dataset.id"));
    const std::string msg_id = jstr(b.eval("document.querySelector('.fl-node.t-message').dataset.id"));
    REQUIRE(!end_id.empty() && !msg_id.empty());

    // add a question (end node selected: nothing to auto-connect), connect it with the select, make it the start
    (void)b.eval(std::format("document.querySelector('.fl-node[data-id=\"{}\"]').focus()", end_id));
    (void)b.select_option(".fl-add", "question");   // (the select resets itself to "Add node…" at once)
    REQUIRE(b.wait_visible(".fl-node.t-question"));
    CHECK(b.fill_js(control_js(".fl-side", "Question"), "What is your name?"));
    CHECK(b.fill_js(control_js(".fl-side", "Store the answer in"), "who"));
    CHECK(select_label(b, ".fl-side", "Answered connection", msg_id));
    CHECK(b.click_role("button", "Make start", false, ".fl-side"));
    CHECK(b.wait_visible(".fl-node.t-question .fl-start"));

    (void)b.eval(std::format("document.querySelector('.fl-node[data-id=\"{}\"]').focus()", msg_id));
    CHECK(b.fill_js(control_js(".fl-side", "Message"), "Nice to meet you, {who}!"));
    (void)b.eval(std::format("{}?.blur()", control_js(".fl-side", "Message")));
    b.wait_ms(600);   // debounced validation
    CHECK(trim(b.inner_text(".fl-bar .chip")).ends_with("Valid"));
    CHECK(uikit::count_is([&] { return b.count(".fl-edges path"); }, 2));

    // drag a node, undo it; move with the keyboard
    if (b.visible("[aria-label=\"Close the test panel\"]")) CHECK(b.click("[aria-label=\"Close the test panel\"]"));   // the docked panel narrows the canvas
    b.wait_ms(300);
    CHECK(b.click_role("button", "Fit to view"));
    b.wait_ms(300);
    // a point 60, 12 into the node, or the nearest point of it that is not covered (the side panel overlays the canvas)
    const Json box = b.eval("(() => { const n = document.querySelector('.fl-node.t-question'); const r = n.getBoundingClientRect();"
                            " for (let dx = 60; dx < r.width; dx += 10) for (let dy = 12; dy < r.height; dy += 6) { const e = document.elementFromPoint(r.x + dx, r.y + dy);"
                            " if (e && n.contains(e) && !e.closest('button, input, select')) return {x: r.x + dx - 60, y: r.y + dy - 12}; } return {x: r.x, y: r.y}; })()");
    const std::string before = style_of(b, ".fl-node.t-question", "left");
    const double x0 = box["x"].double_or(0) + 60, y0 = box["y"].double_or(0) + 12;
    mouse(b, "mouseMoved", x0, y0);
    mouse(b, "mousePressed", x0, y0);
    for (int i = 1; i <= 6; ++i) mouse(b, "mouseMoved", x0 + 100.0 * i / 6, y0 + 100.0 * i / 6);
    mouse(b, "mouseReleased", x0 + 100, y0 + 100);
    CHECK(style_of(b, ".fl-node.t-question", "left") != before);
    CHECK(b.click_role("button", "Undo"));
    CHECK_EQ(style_of(b, ".fl-node.t-question", "left"), before);
    const std::string top = style_of(b, ".fl-node.t-question", "top");
    (void)b.eval("document.querySelector('.fl-node.t-question').focus()");
    b.press("ArrowDown");
    b.wait_ms(100);
    const int top_px = top.size() > 2 ? std::atoi(top.substr(0, top.size() - 2).c_str()) : -1;
    CHECK_EQ(style_of(b, ".fl-node.t-question", "top"), std::format("{}px", top_px + 20));
    (void)b.screenshot(shot("flows-editor-1400-light.png"));

    CHECK(b.click("#fl-save"));
    CHECK(b.wait_js("document.querySelector('#fl-save')?.disabled === true", 8s));
    b.reload();
    REQUIRE(b.wait_visible(".fl-root", 10s));
    CHECK(b.wait_js("(document.querySelector('.fl-list')?.innerText || '').includes('Hello flow')", 5s));
    const Json stored = http(w.l.srv.port(), "GET", "/api/flows/" + aid).json();
    const Json flow = stored["flows"][0];
    CHECK(flow["trigger"]["phrases"] == Json(Json::Array{Json("say hi")}));
    bool errors_free = true;
    for (const auto& e : stored["errors"].items())
        if (e["level"].str() == "error") errors_free = false;
    CHECK(errors_free);
    std::set<std::string> types;
    for (const auto& n : flow["nodes"].items()) types.insert(n["type"].str());
    CHECK(types == std::set<std::string>({"question", "message", "end"}));

    // run it in the chat: the agent page has no "Chat" button any more; the agent's chat UI is mounted with
    // embedAgentChat (static/js/pages/chat.js), as the Agents page does
    (void)b.eval(std::format("(async () => {{ const host = document.createElement('div'); host.id = 'test-host';"
                             " host.style.cssText = 'position:fixed;inset:0 0 0 80px;z-index:50;display:flex;background:var(--surface)'; document.body.append(host);"
                             " await (await import('/static/js/pages/chat.js')).embedAgentChat(host, {{ agentId: {} }}); }})()", js(aid)));
    REQUIRE(b.wait_visible("#test-host textarea#composer-input", 10s));
    CHECK(b.fill("#test-host textarea#composer-input", "say hi please"));
    b.press("Enter");
    CHECK(b.wait_text("What is your name?", 15s));
    b.wait_ms(500);
    CHECK(b.fill("#test-host textarea#composer-input", "Ada"));
    b.press("Enter");
    CHECK(b.wait_text("Nice to meet you, Ada!", 15s));
    (void)b.screenshot(shot("flows-chat-1400-light.png"));
    CHECK(report(b.errors()));
}

namespace {
void phone_width(std::string_view scheme) {
    FlWorld& w = world();
    REQUIRE(w.ok);
    const std::string aid = w.agent["id"].str();
    if (http(w.l.srv.port(), "GET", "/api/flows/" + aid).json()["flows"].size() == 0)
        (void)http(w.l.srv.port(), "PUT", "/api/flows/" + aid,
                   R"({"flows": [{"id": "f1", "name": "Tiny", "trigger": {"phrases": ["x"]}, "start": "a", "nodes": [{"id": "a", "type": "message", "text": "Hi"}]}]})");
    Browser b;
    REQUIRE(b.ok());
    REQUIRE(b.new_page({.width = 390, .height = 844, .scheme = std::string(scheme), .nosplash_script = false}));
    REQUIRE(b.goto_url(w.l.srv.base() + "/?nosplash#/agents/" + aid + "/flows"));
    REQUIRE(b.wait_visible(".fl-root", 10s));
    CHECK(b.click(".fl-flowname"));
    b.wait_ms(300);
    CHECK(!b.visible(".fl-canvas"));
    CHECK(b.count(".fl-step") >= 1);
    CHECK(b.visible(".fl-step"));
    CHECK(b.click(".fl-step"));
    CHECK(b.wait_visible(".fl-side .fl-form", 5s));
    CHECK(b.eval("(() => { const e = document.querySelector('.fl-side textarea, .fl-side input'); return !!e && e.getClientRects().length > 0"
                 " && getComputedStyle(e).visibility !== 'hidden'; })()").truthy());
    const auto width = b.eval("document.documentElement.scrollWidth").int_or(9999);
    (void)b.screenshot(shot(std::format("flows-390-{}.png", scheme)));
    CHECK(width <= 400);
    CHECK(report(b.errors()));
}
}   // namespace

TEST(ui_flows_test_phone_width_uses_list_and_form_light) { phone_width("light"); }
TEST(ui_flows_test_phone_width_uses_list_and_form_dark) { phone_width("dark"); }
#endif
