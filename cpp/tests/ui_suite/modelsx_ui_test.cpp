// Port of tests/ui/test_ui_modelsx.py (Playwright) onto the C++ CDP kit (uikit.hpp): Settings -> Models extras with
// the fake Ollama and LM Studio backends: every tab renders (1280/390, light/dark), the fit calculator and a
// favourite note, an arena battle with a vote.
// Deliberate differences: the Python filter that drops console errors of missing optional static files is kept as
// "a Log error whose URL is a /static/ file that does not exist in this tree"; screenshots go to the scratch folder.
#ifdef UI_HAVE_KIT
#include "ui2_support.hpp"

using namespace ui2;

namespace {

struct MxWorld {
    std::uint16_t po = free_port(), pl = free_port();
    FakeBackend ollama{"ollama", po}, lmstudio{"lmstudio", pl};
    Local l{"modelsx-ui", fake_settings(), fake_provider_config(po, pl)};
    bool ok = l.start();
};

MxWorld& world() {
    static MxWorld w;
    return w;
}

std::vector<std::string> real_errors(Browser& b) {
    std::vector<std::string> out;
    for (const auto& e : b.errors()) {
        const auto at = e.find(" http://127.0.0.1:");
        if (at != std::string::npos) {
            const auto path_at = e.find('/', at + 18);
            std::string path = path_at == std::string::npos ? std::string() : e.substr(path_at + 1);
            if (const auto q = path.find('?'); q != std::string::npos) path.resize(q);
            if (path.starts_with("static/") && !fs::exists(fs::path(UI_REPO) / path)) continue;
        }
        out.push_back(e);
    }
    return out;
}

void open_section(Browser& b, int width = 1280, std::string_view scheme = "light") {
    REQUIRE(world().ok);
    REQUIRE(b.new_page({.width = width, .height = 860, .scheme = std::string(scheme), .nosplash_script = false}));
    REQUIRE(b.goto_url(world().l.srv.base() + "/?nosplash#/chat"));
    REQUIRE(b.wait_visible("#page-chat:not([hidden])"));
    (void)b.eval("import('/static/js/app.js').then((m) => m.openSettings('modelsx'))");
    REQUIRE(b.wait_visible(".mx-sec .mx-status"));
}

void tabs_render(int width, std::string_view scheme) {
    Browser b;
    REQUIRE(b.ok());
    open_section(b, width, scheme);
    CHECK(b.wait_text("pressure:"));
    CHECK(b.wait_text("When a model would not fit"));
    for (const auto name : {"Memory", "Benchmark", "Arena", "Library", "Templates & routing", "LoRA adapters"}) {
        const bool clicked = b.click_role("tab", name, false, ".mx-sec .tabs");
        if (!clicked) std::fputs(std::format("  no tab {}\n", name).c_str(), stderr);
        CHECK(clicked);
        b.wait_ms(400);
        CHECK(b.count(".mx-sec .mx-card") >= 1);
        if (width < 500)
            CHECK(b.eval("document.querySelector('.mx-sec').scrollWidth <= document.querySelector('.mx-sec').clientWidth + 1").truthy());
        std::string first(name);
        first = first.substr(0, first.find(' '));
        for (char& c : first) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        (void)b.screenshot(shot(std::format("modelsx-{}-{}-{}.png", first, width, scheme)));
    }
    CHECK(report(real_errors(b)));
}

}   // namespace

TEST(ui_modelsx_test_tabs_render_1280_light) { tabs_render(1280, "light"); }
TEST(ui_modelsx_test_tabs_render_1280_dark) { tabs_render(1280, "dark"); }
TEST(ui_modelsx_test_tabs_render_390_light) { tabs_render(390, "light"); }
TEST(ui_modelsx_test_tabs_render_390_dark) { tabs_render(390, "dark"); }

TEST(ui_modelsx_test_fit_calculator_and_notes) {
    Browser b;
    REQUIRE(b.ok());
    open_section(b);
    REQUIRE(b.tag(".mx-sec .mx-card", "Will it fit?", "fitcard"));
    CHECK(b.select_option("[data-uitest=fitcard] select", "ollama::fake-native"));
    REQUIRE(b.wait_visible(".mx-sec .mx-fit"));
    CHECK(b.inner_text(".mx-sec .mx-fit").contains("not managed here"));
    CHECK(b.click_role("tab", "Library", false, ".mx-sec .tabs"));
    CHECK(b.click_role("button", "Favourite fake-native", false, ".mx-sec"));
    b.wait_ms(300);
    CHECK(b.wait_js("[...document.querySelectorAll('.mx-sec button[aria-label]')].some((e) => e.getAttribute('aria-label').includes('Favourite fake-native')"
                    " && e.getAttribute('aria-pressed') === 'true')", 3s));
    b.wait_ms(300);
    const Json notes = b.eval("fetch('/api/modelsx/notes').then((r) => r.json())");
    CHECK(notes["notes"][0]["favorite"].bool_or(false));
    CHECK(report(real_errors(b)));
}

TEST(ui_modelsx_test_arena_battle_and_vote) {
    Browser b;
    REQUIRE(b.ok());
    open_section(b);
    CHECK(b.click_role("tab", "Arena", false, ".mx-sec .tabs"));
    CHECK(b.click_role("button", "Open the arena", false, ".mx-sec"));
    REQUIRE(b.wait_visible(".mx-arena"));
    CHECK(b.click(".mx-arena .mx-pool button[data-model='ollama::fake-native']"));
    CHECK(b.wait_js("document.querySelector('.mx-arena .mx-pool button[data-model=\"ollama::fake-native\"]')?.getAttribute('aria-pressed') === 'true'", 5s));   // (each chip re-renders the pool)
    CHECK(b.click(".mx-arena .mx-pool button[data-model='lmstudio::fake-tags']"));
    b.wait_ms(300);
    CHECK(b.fill_label("Arena prompt", "Say hello", false, ".mx-arena"));
    CHECK(b.click_role("button", "Battle", false, ".mx-arena"));
    REQUIRE(b.wait_role("button", "A is better", false, ".mx-arena", 30s));
    const std::string heads = jstr(b.eval("[...document.querySelectorAll('.mx-arena .mx-side-head')].map((e) => e.innerText).join('|')"));
    CHECK(!heads.contains("fake-native") && !heads.contains("fake-tags"));
    CHECK(b.eval("[...document.querySelectorAll('.mx-arena .mx-answer')].every((e) => e.innerText.trim())").truthy());
    (void)b.screenshot(shot("modelsx-arena-before-vote.png"));
    CHECK(b.click_role("button", "A is better", false, ".mx-arena"));
    CHECK(b.wait_js("document.querySelector('.mx-arena')?.innerText.includes('A was')"));
    const std::string after = jstr(b.eval("[...document.querySelectorAll('.mx-arena .mx-side-head')].map((e) => e.innerText).join(' ')"));
    CHECK(after.contains("fake-native") && after.contains("fake-tags"));
    REQUIRE(b.wait_visible(".mx-arena .mx-board table"));
    CHECK(uikit::count_is([&] { return b.count(".mx-arena .mx-board tbody tr"); }, 2));
    (void)b.screenshot(shot("modelsx-arena-after-vote.png"));
    CHECK(report(real_errors(b)));
}
#endif
