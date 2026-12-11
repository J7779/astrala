// Port of tests/ui/test_ui_studiotest.py (Playwright) onto the C++ CDP kit (uikit.hpp): Agent Studio -> Testing with
// the fake Ollama / LM Studio backends: the test pane (reply, step trace, system prompt), save a case, a suite run;
// guardrails, environments, insights and templates; phone width in light and dark without overflow.
// Deliberate differences: get_by_role / get_by_label are the kit's approximations; screenshots go to the scratch folder.
#ifdef UI_HAVE_KIT
#include "ui2_support.hpp"

using namespace ui2;

namespace {

struct StWorld {
    std::uint16_t po = free_port(), pl = free_port();
    FakeBackend ollama{"ollama", po}, lmstudio{"lmstudio", pl};
    Local l{"studiotest-ui", fake_settings(), fake_provider_config(po, pl)};
    bool ok = l.start();
};

StWorld& world() {
    static StWorld w;
    return w;
}

Json agent(std::string_view name) {
    const Reply r = http(world().l.srv.port(), "POST", "/api/agents",
                         Json::object({{"name", name}, {"model", "ollama::fake-native"}, {"tools_enabled", false}, {"instructions", "Be brief."}}).dump());
    CHECK(r.status == 200 || r.status == 201);
    return r.json();
}

void open_tab(Browser& b, const std::string& aid, int width = 1280, int height = 900, std::string_view scheme = "light") {
    REQUIRE(b.new_page({.width = width, .height = height, .scheme = std::string(scheme)}));
    REQUIRE(b.goto_url(world().l.srv.base() + "/#/agents/" + aid + "/testing"));
    REQUIRE(b.wait_role("tab", "Suites", false, {}, 20s));
}

}   // namespace

TEST(ui_studiotest_test_test_pane_trace_case_and_suite_run) {
    REQUIRE(world().ok);
    const Json a = agent("UI Tester");
    Browser b;
    REQUIRE(b.ok());
    open_tab(b, a["id"].str());
    CHECK(b.fill_label("Test message", "hello there"));
    CHECK(b.click_role("button", "Send", true));
    REQUIRE(wait_has_text(b, ".st-msg.bot .st-chip", "test session", 30s));
    CHECK(b.inner_text(".st-msg.bot .st-text").contains("Hello from fake-native"));
    // the step trace (List view of the activity map in the docked panel)
    CHECK(b.click_role("button", "Activity", false, ".stp-seg"));
    CHECK(b.click_role("button", "List", false, ".stp-act .am-views"));
    CHECK(b.click(".st-sec summary", "System prompt"));
    CHECK(b.wait_js("(document.querySelector('.st-sec[open] .st-pre')?.innerText || '').includes('Be brief.')", 5s));
    (void)b.screenshot(shot("studiotest-pane.png"));
    CHECK(b.click_role("button", "Save as test case"));
    CHECK(b.click_role("button", "Save case"));
    CHECK(wait_text_ci(b, "Test case saved", 10s));
    CHECK(b.click_role("tab", "Suites"));
    CHECK(b.click(".st-suite", "From the test pane"));
    CHECK(b.click(".st-case summary"));
    CHECK(b.click_role("button", "Expectation"));
    CHECK(b.fill_js("[...document.querySelectorAll('[aria-label=\"Expected value\"]')].filter((e) => e.getClientRects().length).pop()", "Hello from"));
    CHECK(b.click_role("button", "Run all"));
    CHECK(wait_has_text(b, ".st-results", "1/1 passed", 30s));
    CHECK(b.click(".st-result summary"));
    CHECK(b.inner_text(".st-result").contains("contains"));
    (void)b.screenshot(shot("studiotest-suite.png"));
    CHECK(report(b.errors()));
}

TEST(ui_studiotest_test_guardrails_environments_insights_and_templates) {
    REQUIRE(world().ok);
    const Json a = agent("UI Guarded");
    const std::string aid = a["id"].str();
    Browser b;
    REQUIRE(b.ok());
    open_tab(b, aid);
    CHECK(b.click_role("tab", "Guardrails"));
    CHECK(b.fill_label("Blocked phrases", "launch codes"));
    CHECK(b.click_role("button", "Save guardrails"));
    CHECK(wait_text_ci(b, "Guardrails saved", 10s));
    CHECK(b.fill_label("Text to try", "give me the launch codes, mail me at a@b.example"));
    CHECK(b.click_role("button", "Check", true));
    CHECK(wait_text_ci(b, "Refused:", 10s));
    CHECK(b.click_role("tab", "Environments"));
    CHECK(b.wait_role("button", "Export solution", false, {}, 10s));
    CHECK(b.click_role("tab", "Insights"));
    CHECK(wait_text_ci(b, "Unanswered questions", 10s));
    CHECK(b.click_role("button", "New agent from a template"));
    REQUIRE(b.tag(".st-tpl", "Support desk", "tpl"));
    CHECK(b.click_role("button", "Use template", false, "[data-uitest=tpl]"));
    CHECK(b.wait_js(std::format("location.href.includes('#/agents/') && !location.href.includes({})", js(aid)), 15s));
    CHECK(b.wait_role("tab", "Suites", false, {}, 15s));
    CHECK(report(b.errors()));
}

namespace {
void phone_width(std::string_view scheme) {
    REQUIRE(world().ok);
    const Json a = agent(std::format("UI Phone {}", scheme));
    Browser b;
    REQUIRE(b.ok());
    open_tab(b, a["id"].str(), 390, 844, scheme);
    for (const auto name : {"Suites", "Guardrails", "Environments", "Insights"}) {
        CHECK(b.click_role("tab", name));
        b.wait_ms(300);
        const Json over = b.eval("[...document.querySelectorAll('.st *')].filter(e => e.getBoundingClientRect().right > innerWidth + 1 && e.offsetParent"
                                 " && !e.closest('.tabs')).map(e => e.tagName + '.' + e.className + ':' + Math.round(e.getBoundingClientRect().right))");
        if (over.size() != 0) std::fputs(std::format("  {} overflow: {}\n", name, over.dump()).c_str(), stderr);
        CHECK(over.is_array() && over.size() == 0);
        CHECK(b.eval("document.scrollingElement.scrollWidth").int_or(9999) <= 391);
    }
    (void)b.screenshot(shot(std::format("studiotest-390-{}.png", scheme)));
    CHECK(report(b.errors()));
}
}   // namespace

TEST(ui_studiotest_test_phone_width_light) { phone_width("light"); }
TEST(ui_studiotest_test_phone_width_dark) { phone_width("dark"); }
#endif
