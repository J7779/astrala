// Simple and Advanced mode (static/js/mode.js, prefs.js) and the reasoning levels a model offers. New tests, not ports.
//
// The rest of the suite runs in Advanced mode (uikit.hpp, AccountMode); these servers ask for AccountMode::fresh, so
// their accounts are what a new user gets. Only stable hooks are used: roles and labels, the page ids, data-page,
// <html data-mode>, #rail-settings, the switch labelled "Advanced mode", and the documented exports of mode.js/app.js.
#include <algorithm>
#include <array>
#include <format>
#include <fstream>
#include <string>
#include <vector>

#include "port_ui1_kit.hpp"
#include "test.hpp"

using namespace ui1;

namespace {

constexpr std::string_view kSwitch = "Advanced mode";
// Every page of the router (static/js/app.js PAGES); Code keeps the page name `chat`.
constexpr std::array<std::string_view, 12> kPages{"chat", "agents", "models", "projects", "create", "runs",
                                                  "analytics", "sessions", "compare", "workbench", "api", "admin"};

Json quiet_settings(std::string_view model = kFake) {
    return Json::object({{"default_model", model}, {"tools_enabled", false}, {"preload_on_open", false}});
}

// A local-mode server whose owner has never opened Astrala, with the two fake model servers.
struct FreshSite {
    std::uint16_t po = free_port(), pl = free_port();
    FakeBackend ollama{"ollama", po}, lmstudio{"lmstudio", pl};
    fs::path data;
    Server srv;
    explicit FreshSite(std::string_view name)
        : data(make_data(name, quiet_settings(), fake_provider_config(po, pl))), srv(data, {}, engines_env(data)) {
        srv.set_accounts(AccountMode::fresh);
    }
    bool start() { return ollama.ok() && lmstudio.ok() && srv.start(); }
    [[nodiscard]] Json get(std::string_view path) const { return http(srv.port(), "GET", path).json(); }
};

std::string page_url(std::string_view base, std::string_view page) {
    return std::format("{}/?nosplash#/{}", base, page == "chat" ? "code" : page);
}

bool wait_mode(Browser& b, std::string_view mode, std::chrono::milliseconds timeout = 10s) {
    return b.wait_js(std::format("document.documentElement.dataset.mode === {}", js(mode)), timeout);
}

// The shell has applied the account's preferences and drawn its first page.
bool wait_shell(Browser& b) {
    return b.wait_js("document.querySelector('#pages > .page:not([hidden]):not(.page-loading)')?.innerText.trim()", 15s);
}

bool page_shown(Browser& b, std::string_view page) {
    return b.wait_js(std::format("document.querySelector('#page-{}:not([hidden]):not(.page-loading)')?.innerText.trim()", page), 15s);
}

bool switch_is(Browser& b, bool on) {
    return b.wait_js(std::format("((e) => !!e && (e.checked ?? e.getAttribute('aria-checked') === 'true') === {})({})", on,
                                 Browser::role_js("checkbox", kSwitch)),
                     10s);
}

// Settings through the shell's own button, then the switch.
bool open_settings(Browser& b) {
    return b.click("#rail-settings") && b.wait_role("dialog", "Settings") && b.wait_role("checkbox", kSwitch);
}
bool click_switch(Browser& b) { return b.click_role("checkbox", kSwitch); }

bool stored_mode(const FreshSite& s, bool on) {
    return wait_for([&] { return s.get("/api/appx/prefs")["advanced"] == Json(on); });
}

Json without(const Json& object, std::string_view key) {
    Json out = object;
    out.erase(key);
    return out;
}

std::int64_t overflow(Browser& b) {
    return b.eval("Math.max(document.documentElement.scrollWidth, document.body.scrollWidth) - innerWidth").int_or(999);
}

void no_errors(Browser& b, std::string_view where) {
    const auto errors = b.errors();
    if (!errors.empty()) note(std::format("console errors: {}", where));
    report(errors);
    CHECK(errors.empty());
    b.clear_errors();
}

void fits(Browser& b, std::string_view where) {
    const auto over = overflow(b);
    if (over > 0) note(std::format("{} is {} px too wide", where, over));
    CHECK(over <= 0);
}

// Every page and the Settings dialog, once: each is drawn, none is empty, wider than the window or logs an error.
void visit_everything(Browser& b, std::string_view base, std::string_view mode, std::string_view step) {
    for (const auto page : kPages) {
        const std::string where = std::format("{} ({})", page, step);
        REQUIRE(b.goto_url(page_url(base, page)));
        const bool shown = page_shown(b, page);
        if (!shown) note(where + " did not appear");
        CHECK(shown);
        b.wait_ms(350);   // what the page loads after its first paint
        CHECK_EQ(S(b.eval("document.documentElement.dataset.mode")), std::string(mode));
        fits(b, where);
        no_errors(b, where);
    }
    const std::string where = std::format("settings ({})", step);
    CHECK(open_settings(b));
    b.wait_ms(350);
    fits(b, where);
    b.press("Escape");
    CHECK(b.wait_js(std::format("!({})", Browser::role_js("dialog", "Settings")), 5s));
    no_errors(b, where);
}

void every_page_in_both_modes(int width, int height) {
    FreshSite s(std::format("mode-ui-pages-{}", width));
    REQUIRE(s.start());
    Browser b;
    REQUIRE(b.ok() && b.new_page({.width = width, .height = height, .nosplash_script = false}));
    REQUIRE(b.goto_url(page_url(s.srv.base(), "chat")));
    REQUIRE(wait_shell(b));
    visit_everything(b, s.srv.base(), "simple", "simple");
    // every page is mounted now: switching redraws them where they stand
    const auto live = [&](bool on) {
        (void)b.eval(std::format("import('/static/js/mode.js').then((m) => m.setAdvanced({})).then(() => 1)", on));
        CHECK(wait_mode(b, on ? "advanced" : "simple"));
        CHECK(stored_mode(s, on));
    };
    live(true);
    visit_everything(b, s.srv.base(), "advanced", "switched to advanced");
    b.reload();
    REQUIRE(wait_shell(b));
    visit_everything(b, s.srv.base(), "advanced", "advanced");
    live(false);
    visit_everything(b, s.srv.base(), "simple", "switched back to simple");
}

}   // namespace

TEST(mode_ui__every_page_in_both_modes_1440) { every_page_in_both_modes(1440, 900); }
TEST(mode_ui__every_page_in_both_modes_390) { every_page_in_both_modes(390, 844); }

TEST(mode_ui__fresh_account_is_simple_with_the_main_pages_in_the_navigation) {
    FreshSite s("mode-ui-fresh");
    REQUIRE(s.start());
    CHECK(s.get("/api/appx/prefs")["advanced"] == Json(false));
    for (const auto& [width, height] : {std::pair{1440, 900}, std::pair{390, 844}}) {
        Browser b;
        REQUIRE(b.ok() && b.new_page({.width = width, .height = height, .nosplash_script = false}));
        REQUIRE(b.goto_url(s.srv.base() + "/?nosplash"));
        REQUIRE(wait_shell(b));
        CHECK(wait_mode(b, "simple"));
        for (const auto page : {"chat", "agents", "models"}) {
            const bool shown = b.wait_visible(std::format("#rail .rail-item[data-page=\"{}\"]", page), 5s);
            if (!shown) note(std::format("{} is not in the navigation at {} px", page, width));
            CHECK(shown);
        }
        CHECK(b.visible("#rail-settings"));
        CHECK(!b.visible("#rail .rail-item[data-page=\"analytics\"]"));
        // a page the navigation leaves out still opens by its link, here and after a reload
        REQUIRE(b.goto_url(page_url(s.srv.base(), "analytics")));
        CHECK(page_shown(b, "analytics"));
        b.reload();
        CHECK(page_shown(b, "analytics"));
        CHECK(b.url().ends_with("#/analytics"));
        CHECK(wait_mode(b, "simple"));
        no_errors(b, std::format("navigation at {} px", width));
    }
}

TEST(mode_ui__switch_is_stored_survives_a_reload_and_changes_nothing_else) {
    FreshSite s("mode-ui-switch");
    REQUIRE(s.start());
    // settings most people never touch, as an Advanced user would have left them
    const auto put = [&](std::string_view path, const Json& body) { return http(s.srv.port(), "PUT", path, body.dump()).status; };
    REQUIRE(put("/api/settings", Json::object({{"temperature", 0.35}, {"top_k", 7}, {"max_steps", 12}, {"reasoning", "low"},
                                               {"idle_unload_seconds", 300}, {"compact_threshold", 0.7}})) == 200);
    REQUIRE(put("/api/appx/prefs", Json::object({{"density", "compact"}, {"nav_pinned", Json(Json::Array{Json("api")})}, {"tour_done", true}})) == 200);
    Browser b;
    REQUIRE(b.ok() && b.new_page({.width = 1440, .height = 900, .nosplash_script = false}));
    REQUIRE(b.goto_url(s.srv.base() + "/?nosplash"));
    REQUIRE(wait_shell(b));
    b.wait_ms(600);   // longer than the app's save delay: nothing it saves at start may look like the switch's doing
    const Json settings = s.get("/api/settings");
    const Json prefs = without(s.get("/api/appx/prefs"), "advanced");
    CHECK_EQ(settings["top_k"].int_or(0), 7);
    const auto unchanged = [&](std::string_view when) {
        b.wait_ms(600);
        const Json now = s.get("/api/settings"), p = without(s.get("/api/appx/prefs"), "advanced");
        if (now != settings) note(std::format("settings {}: {} instead of {}", when, now.dump(), settings.dump()));
        if (p != prefs) note(std::format("preferences {}: {} instead of {}", when, p.dump(), prefs.dump()));
        CHECK(now == settings);
        CHECK(p == prefs);
    };

    REQUIRE(open_settings(b));
    CHECK(switch_is(b, false));
    CHECK(click_switch(b));
    CHECK(wait_mode(b, "advanced"));
    CHECK(switch_is(b, true));
    CHECK(stored_mode(s, true));
    unchanged("after switching on");

    b.reload();
    REQUIRE(wait_shell(b));
    CHECK(wait_mode(b, "advanced"));
    // from the account, not from this browser: without the cached copy it is still Advanced
    (void)b.eval("localStorage.removeItem('astrala.appx'); 1");
    b.reload();
    REQUIRE(wait_shell(b));
    CHECK(wait_mode(b, "advanced"));

    REQUIRE(open_settings(b));
    CHECK(switch_is(b, true));
    CHECK(click_switch(b));
    CHECK(wait_mode(b, "simple"));
    CHECK(switch_is(b, false));
    CHECK(stored_mode(s, false));
    unchanged("after switching off");
    b.reload();
    REQUIRE(wait_shell(b));
    CHECK(wait_mode(b, "simple"));
    no_errors(b, "switch");
}

TEST(mode_ui__subagents_page_sets_how_many_work_at_once) {
    FreshSite s("mode-ui-subagents");
    REQUIRE(s.start());
    Browser b;
    REQUIRE(b.ok() && b.new_page({.width = 1440, .height = 900, .nosplash_script = false}));
    const auto open_list = [&] {
        return b.click_js("[...document.querySelectorAll('button')].find((e) => /^(account_tree)?\\s*Subagents/.test(e.textContent.trim()) && e.getClientRects().length)") &&
               b.wait_visible(".subagent-parallel", 5s);
    };
    // Simple mode: how it works, no numbers to set.
    REQUIRE(b.goto_url(page_url(s.srv.base(), "agents")));
    REQUIRE(wait_shell(b));
    b.wait_ms(500);
    REQUIRE(open_list());
    CHECK(b.wait_js("document.querySelector('.subagent-parallel').innerText.includes('when a local model loads')", 5s));   // fetched
    CHECK(!b.visible(".subagent-parallel select"));
    // Advanced mode: both numbers, saved at once.
    REQUIRE(http(s.srv.port(), "PUT", "/api/appx/prefs", Json::object({{"advanced", true}}).dump()).status == 200);
    b.reload();
    REQUIRE(wait_shell(b));
    CHECK(wait_mode(b, "advanced"));
    b.wait_ms(500);
    REQUIRE(open_list());
    CHECK(b.visible(".subagent-parallel select"));
    (void)b.eval("(() => { const [n, c] = document.querySelectorAll('.subagent-parallel select');"
                 " n.value = '3'; n.dispatchEvent(new Event('change', { bubbles: true }));"
                 " c.value = '100000'; c.dispatchEvent(new Event('change', { bubbles: true })); return 1; })()");
    Json now;
    for (int i = 0; i < 50; ++i) {
        now = s.get("/api/settings");
        if (now["subagent_parallel"] == Json(3) && now["subagent_context"] == Json(100000)) break;   // two saves
        b.wait_ms(100);
    }
    CHECK_EQ(now["subagent_parallel"].int_or(0), 3);
    CHECK_EQ(now["subagent_context"].int_or(0), 100000);
    no_errors(b, "subagents page");
}

TEST(mode_ui__mode_is_per_account_in_server_mode) {
    const std::uint16_t po = free_port(), pl = free_port();
    FakeBackend ollama("ollama", po), lmstudio("lmstudio", pl);
    REQUIRE(ollama.ok() && lmstudio.ok());
    ServerMode sm("mode-ui-accounts", fake_provider_config(po, pl), quiet_settings(), AccountMode::fresh);
    REQUIRE(sm.start());
    const auto advanced = [](Api& who) { return who.r("GET", "/api/appx/prefs").json()["advanced"] == Json(true); };
    CHECK(!advanced(sm.admin) && !advanced(sm.user_a));
    Browser b;
    REQUIRE(b.ok() && b.new_page({.width = 1440, .height = 900, .nosplash_script = false}));
    REQUIRE(sign_in(b, sm.base(), "admin@example.com", kAdminPw));
    REQUIRE(wait_shell(b));
    CHECK(wait_mode(b, "simple"));
    REQUIRE(open_settings(b));
    CHECK(click_switch(b));
    CHECK(wait_mode(b, "advanced"));
    CHECK(wait_for([&] { return advanced(sm.admin); }));
    CHECK(!advanced(sm.user_a) && !advanced(sm.builder));
    // the next person at the same browser gets their own mode, whatever this browser remembers
    b.press("Escape");
    CHECK(b.click("#rail-logout"));
    REQUIRE(b.wait_js("location.pathname.includes('/login')", 15s));
    REQUIRE(sign_in(b, sm.base(), "user-a@example.com", kUserPw));
    REQUIRE(wait_shell(b));
    CHECK(wait_mode(b, "simple"));
    b.wait_ms(600);
    CHECK(advanced(sm.admin) && !advanced(sm.user_a));
    REQUIRE(open_settings(b));
    CHECK(switch_is(b, false));
    no_errors(b, "two accounts");
}

// The kit's own promise to the rest of the suite: accounts made before and while the server runs are in Advanced mode.
TEST(mode_ui__suite_accounts_are_in_advanced_mode) {
    const std::uint16_t po = free_port();
    FakeBackend ollama("ollama", po);
    REQUIRE(ollama.ok());
    ServerMode sm("mode-ui-kit", fake_provider_config(po, 0), quiet_settings());
    REQUIRE(sm.start());
    for (Api* who : {&sm.admin, &sm.builder, &sm.builder_b, &sm.user_a, &sm.user_b})
        CHECK(who->r("GET", "/api/appx/prefs").json()["advanced"] == Json(true));
    Browser b;
    REQUIRE(b.ok() && b.new_page({.width = 1280, .height = 800, .nosplash_script = false}));
    REQUIRE(sign_in(b, sm.base(), "user-b@example.com", kUserPw));
    CHECK(wait_mode(b, "advanced"));
}

// ---------------------------------------------------------------- reasoning levels

namespace {

std::string le(std::uint64_t v, int bytes) {
    std::string out;
    for (int i = 0; i < bytes; ++i) out.push_back(static_cast<char>((v >> (8 * i)) & 0xFFU));
    return out;
}
std::string gguf_text(std::string_view s) { return le(s.size(), 8) + std::string(s); }

// The header of a GGUF file (no tensors, a few hundred bytes): enough for the server to read the chat template.
void write_gguf_header(const fs::path& file, std::string_view chat_template) {
    std::string out = "GGUF" + le(3, 4) + le(0, 8) + le(3, 8);
    out += gguf_text("general.architecture") + le(8, 4) + gguf_text("llama");
    out += gguf_text("llama.context_length") + le(4, 4) + le(8192, 4);
    out += gguf_text("tokenizer.chat_template") + le(8, 4) + gguf_text(chat_template);
    std::ofstream(file, std::ios::binary) << out;
}

// Opens the reasoning menu of the Code page's composer and returns its labels.
Json reasoning_menu(Browser& b) {
    CHECK(b.click("#page-chat button", "Reasoning:"));
    CHECK(b.wait_visible(".menu [role=menuitem]"));
    return b.eval("[...document.querySelectorAll('.menu [role=menuitem]')].map((e) => (e.querySelector('.h') || e).textContent.trim())");
}

bool pick_medium(Browser& b) {
    return b.click_js("[...document.querySelectorAll('.menu [role=menuitem]')].find((e) => (e.querySelector('.h') || e).textContent.trim() === 'Medium')")
        && b.wait_js("[...document.querySelectorAll('#page-chat button')].some((e) => /Reasoning:\\s*Medium/.test(e.innerText))", 5s);
}

}   // namespace

TEST(mode_ui__medium_reasoning_can_be_chosen_when_the_template_has_it) {
    const auto data = make_data("mode-ui-levels", quiet_settings("llamacpp::levels-test"));
    write_gguf_header(data / "models" / "levels.gguf",
                      "{% if reasoning_effort in ['low', 'medium', 'high', 'xhigh'] %}<think>{{ reasoning_effort }}{% endif %}{{ messages }}");
    std::ofstream(data / "models.ini", std::ios::app) << "[levels-test]\nmodel = " << (data / "models" / "levels.gguf").string() << "\n";
    Server srv(data, {}, engines_env(data));
    REQUIRE(srv.start());
    Browser b;
    REQUIRE(b.ok() && b.new_page({.width = 1440, .height = 900, .nosplash_script = false}));
    REQUIRE(b.goto_url(page_url(srv.base(), "chat")));
    REQUIRE(wait_shell(b));
    const Json levels = b.eval("fetch('/api/models').then((r) => r.json()).then((j) => j.models.find((m) => m.id === 'llamacpp::levels-test')?.capabilities?.reasoning?.levels)");
    CHECK_EQ(levels.dump(), std::string("[\"low\",\"medium\",\"high\",\"xhigh\"]"));
    const Json menu = reasoning_menu(b);
    note("reasoning menu: " + menu.dump());
    std::vector<std::string> labels;
    for (const auto& x : menu.items()) labels.push_back(S(x));
    const auto at = [&](std::string_view label) { return std::ranges::find(labels, label) - labels.begin(); };
    CHECK(at("Low") < at("Medium") && at("Medium") < at("High"));
    CHECK(labels.size() >= 5);   // Off (shown as not available), Low, Medium, High and the highest level
    CHECK(pick_medium(b));
    CHECK(wait_for([&] { return http(srv.port(), "GET", "/api/settings").json()["reasoning"] == Json("medium"); }));
    b.reload();
    REQUIRE(wait_shell(b));
    CHECK(b.wait_js("[...document.querySelectorAll('#page-chat button')].some((e) => /Reasoning:\\s*Medium/.test(e.innerText))", 10s));
    no_errors(b, "reasoning levels");
}

TEST(mode_ui__medium_reasoning_reaches_the_model) {
    const std::uint16_t po = free_port();
    FakeBackend ollama("ollama", po, true);
    REQUIRE(ollama.ok());
    const auto data = make_data("mode-ui-medium", quiet_settings("ollama::fake-effort"), fake_provider_config(po, 0));
    Server srv(data, {}, engines_env(data));
    REQUIRE(srv.start());
    Browser b;
    REQUIRE(b.ok() && b.new_page({.width = 1440, .height = 900, .nosplash_script = false}));
    REQUIRE(b.goto_url(page_url(srv.base(), "chat")));
    REQUIRE(wait_shell(b));
    (void)reasoning_menu(b);
    CHECK(pick_medium(b));
    REQUIRE(b.fill("#composer-input", "hello there"));
    b.press("Enter");
    CHECK(b.wait_text("Hello from fake-effort on ollama", 20s));
    const auto sent = ollama.thinks();
    for (const auto& t : sent) note("think: " + t.dump());
    CHECK(std::ranges::any_of(sent, [](const Json& t) { return t == Json("medium"); }));
    CHECK(std::ranges::none_of(sent, [](const Json& t) { return t == Json("high") || t == Json("low"); }));
    no_errors(b, "medium reasoning");
}
