// Port of tests/ui/test_ui_rules.py (Playwright) onto the C++ CDP kit (uikit.hpp).
// Deliberate differences: `get_by_role("button", name="Add")` is "a visible .rules-form button whose text contains
// Add"; the row's delete button is the first button inside the .rules-row containing the pattern; the optional
// confirmation is "a visible button whose trimmed text is exactly Delete", tried for 1.5 s as in Python.
#include <format>
#include <string>

#include "test.hpp"
#include "uikit.hpp"

using namespace uikit;

namespace {

Server& rules_server() {   // @pytest.fixture(scope="module")
    static Server srv(make_data("rules-ui", Json::object({{"preload_on_open", false}})));
    static const bool started = srv.start();
    (void)started;
    return srv;
}

void rules_section_adds_and_deletes_a_rule(int width) {
    Server& srv = rules_server();
    REQUIRE(http(srv.port(), "GET", "/healthz").status == 200);
    Browser b;
    REQUIRE(b.ok());
    REQUIRE(b.new_page({.width = width, .height = 800, .nosplash_script = false}));
    REQUIRE(b.goto_url(srv.base() + "/?nosplash#/chat"));
    REQUIRE(b.wait_visible("#page-chat:not([hidden])"));
    (void)b.eval("import('/static/js/app.js').then((m) => m.openSettings('rules'))");
    REQUIRE(b.wait_visible(".rules-sec .rules-form"));
    CHECK_EQ(b.eval("[...document.querySelectorAll('.rules-sec *')].filter((e) => [...e.childNodes].some((n) => n.nodeType === 3 && " 
                    "n.textContent.includes('Offline mode'))).length").int_or(-1), 1);
    const std::string pattern = std::format("git status* w{}", width);
    CHECK(b.fill(".rules-form input[aria-label=Pattern]", pattern));
    CHECK(b.click(".rules-form button", "Add"));
    CHECK(b.wait_js(std::format("[...document.querySelectorAll('.rules-row')].some((r) => r.innerText.includes({}))", js(pattern))));
    int mine = 0;
    bool shape = false;
    for (const auto& r : http(srv.port(), "GET", "/api/rules").json()["rules"].items()) {
        if (r["pattern"].str() != pattern) continue;
        ++mine;
        shape = r["effect"].str() == "allow" && r["tool"].str() == "run_command";
    }
    CHECK(mine == 1 && shape);
    CHECK(b.wait_visible(".rules-audit"));
    (void)b.screenshot(scratch_root() / "shots" / std::format("rules-{}.png", width));
    CHECK(b.eval(std::format("(() => {{ const r = [...document.querySelectorAll('.rules-row')].find((x) => x.innerText.includes({})); "
                             "const btn = r && r.querySelector('button'); if (btn) btn.setAttribute('data-uitest', 'row-del'); "
                             "return !!btn; }})()", js(pattern))).bool_or(false));
    CHECK(b.click("[data-uitest=row-del]"));
    if (b.wait_js("[...document.querySelectorAll('button')].some((e) => e.innerText.trim() === 'Delete' && e.getClientRects().length)", 1500ms)) {
        (void)b.eval("[...document.querySelectorAll('button')].find((e) => e.innerText.trim() === 'Delete' && e.getClientRects().length)"
                     ".setAttribute('data-uitest', 'confirm-del')");
        (void)b.click("[data-uitest=confirm-del]", {}, 1500ms);
    }
    CHECK(b.wait_js(std::format("![...document.querySelectorAll('.rules-row')].some((r) => r.innerText.includes({}))", js(pattern))));
    bool still = false;
    for (const auto& r : http(srv.port(), "GET", "/api/rules").json()["rules"].items()) still = still || r["pattern"].str() == pattern;
    CHECK(!still);
    const auto errors = b.errors();
    for (const auto& e : errors) std::fputs(std::format("  error: {}\n", e).c_str(), stderr);
    CHECK(errors.empty());
}

}   // namespace

TEST(test_rules_section_adds_and_deletes_a_rule_1280) { rules_section_adds_and_deletes_a_rule(1280); }
TEST(test_rules_section_adds_and_deletes_a_rule_390) { rules_section_adds_and_deletes_a_rule(390); }
