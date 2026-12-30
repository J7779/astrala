// Ports of tests/ui/test_ui_chat_commands.py, tests/ui/test_ui_dataops.py, tests/ui/test_ui_api.py and
// tests/ui/test_ui_idle.py (Playwright) onto the C++ CDP kit (uikit.hpp).
// Deliberate differences: get_by_role / get_by_text are approximated by Browser::click_role / count_text (accessible
// name = aria-label, aria-labelledby, label, else text; case-insensitive substring unless exact); screenshots go to
// .test-data; one browser per test case. test_ui_idle runs a server-mode instance with only the admin account
// (helpers.ServerMode also creates builders and users the test never uses).
#include <algorithm>
#include <cctype>
#include <format>
#include <fstream>
#include <string>

#include "test.hpp"
#include "uikit.hpp"

using namespace uikit;

namespace {

std::string trim(std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.erase(0, 1);
    return s;
}

void report_errors(const std::vector<std::string>& errors) {
    for (const auto& e : errors) std::fputs(std::format("  error: {}\n", e).c_str(), stderr);
}

Json fake_settings() {
    return Json::object({{"default_model", "ollama::fake-native"}, {"tools_enabled", false}, {"preload_on_open", false}});
}

std::vector<std::string> page_errors_only(const std::vector<std::string>& all) {   // page.on("pageerror") only
    std::vector<std::string> out;
    for (const auto& e : all)
        if (e.starts_with("pageerror: ")) out.push_back(e);
    return out;
}

}   // namespace

// ---------------------------------------------------------------- tests/ui/test_ui_chat_commands.py

TEST(test_custom_command_in_slash_menu_and_sent) {
    const std::uint16_t po = free_port();
    FakeBackend ollama("ollama", po);
    REQUIRE(ollama.ok());
    Server srv(make_data("ui-chat-commands", fake_settings(), fake_provider_config(po, 0)));
    REQUIRE(srv.start());
    const Reply r = http(srv.port(), "POST", "/api/workspace/commands",
                         Json::object({{"name", "haiku"}, {"description", "Write a haiku"}, {"body", "Write a haiku about $ARGUMENTS."}}).dump(),
                         "Origin: " + srv.base() + "\r\n");
    if (r.status != 200) std::fputs(r.body.c_str(), stderr);
    CHECK_EQ(r.status, 200);
    Browser b;
    REQUIRE(b.ok());
    REQUIRE(b.new_page({.width = 1280, .height = 860, .nosplash_script = false}));
    REQUIRE(b.goto_url(srv.base() + "/?nosplash#/chat"));
    REQUIRE(b.wait_visible("#composer-input"));
    CHECK(b.fill("#composer-input", "/hai"));
    (void)b.eval("document.querySelector('#composer-input').dispatchEvent(new Event('input', {bubbles: true}))");
    CHECK(b.wait_js("[...document.querySelectorAll('.sug-item')].some((e) => e.innerText.includes('/haiku') && e.getClientRects().length)"));
    CHECK(b.fill("#composer-input", "/haiku the tide"));
    b.press("Enter");
    CHECK(b.wait_js("[...document.querySelectorAll('.msg.user')].some((e) => e.innerText.includes('Write a haiku about the tide.'))"));
    const auto errors = page_errors_only(b.errors());
    report_errors(errors);
    CHECK(errors.empty());
}

// ---------------------------------------------------------------- tests/ui/test_ui_dataops.py

namespace {

Server& dataops_server() {   // module fixture
    static Server srv(make_data("dataops-ui", Json::object({{"preload_on_open", false}})));
    static const bool started = srv.start();
    (void)started;
    return srv;
}

void backup_section(int width, std::string_view scheme) {
    Server& srv = dataops_server();
    REQUIRE(http(srv.port(), "GET", "/healthz").status == 200);
    Browser b;
    REQUIRE(b.ok());
    REQUIRE(b.new_page({.width = width, .height = 860, .scheme = std::string(scheme), .nosplash_script = false}));
    REQUIRE(b.goto_url(srv.base() + "/?nosplash#/chat"));
    REQUIRE(b.wait_visible("#page-chat:not([hidden])"));
    (void)b.eval("import('/static/js/app.js').then((m) => m.openSettings('dataops'))");
    REQUIRE(b.wait_visible(".dops .dops-card"));
    CHECK(uikit::count_is([&] { return b.count_text(".settings-nav", "Backup & restore"); }, 1));
    const auto before = http(srv.port(), "GET", "/api/dataops/backups").json()["backups"].size();
    CHECK(b.click_role("button", "Back up now"));
    CHECK(b.wait_js(std::format("document.querySelectorAll('.dops-row').length > {}", before), 30s));
    const Json items = http(srv.port(), "GET", "/api/dataops/backups").json()["backups"];
    CHECK(items.size() == before + 1 && items[0]["kind"].str() == "manual");
    // schedule
    CHECK(b.click_role("radio", "Weekly", false, ".dops-sched"));
    CHECK(b.wait_js("fetch('/api/dataops/backups').then(r => r.json()).then(j => j.schedule.frequency === 'weekly')"));
    (void)b.screenshot(scratch_root() / "shots" / std::format("dataops-{}-{}.png", width, scheme));
    // restore preview for the newest backup, then cancel
    CHECK(b.click_role("button", "Restore " + items[0]["name"].str()));
    CHECK(b.wait_role("dialog", "Restore this backup?", false, {}, 30s));
    CHECK(b.count_text(".dops-table", "sessions") >= 1);
    b.wait_ms(600);   // the dialog's entry animation
    CHECK(b.wait_role("dialog", "Restore this backup?", false, {}, 1s));
    (void)b.screenshot(scratch_root() / "shots" / std::format("dataops-preview-{}-{}.png", width, scheme));
    CHECK(b.click_role("button", "Cancel", false, "[role=dialog],[role=alertdialog],dialog"));
    CHECK(uikit::count_is([&] { return b.count_role("button", "Export my data (ZIP)"); }, 1));
    // the section fits a phone screen: no horizontal overflow
    const auto over = b.eval("(() => { const p = document.querySelector('.settings-pane'); return p.scrollWidth - p.clientWidth; })()").int_or(999);
    CHECK(over <= 1);
    (void)http(srv.port(), "PUT", "/api/dataops/schedule", Json::object({{"frequency", "off"}, {"keep", 7}}).dump());
    const auto errors = b.errors();
    report_errors(errors);
    CHECK(errors.empty());
}

}   // namespace

TEST(test_backup_section_1280_light) { backup_section(1280, "light"); }
TEST(test_backup_section_390_dark) { backup_section(390, "dark"); }

// ---------------------------------------------------------------- tests/ui/test_ui_api.py

namespace {

struct ApiWorld {
    std::uint16_t po = free_port(), pl = free_port();
    FakeBackend ollama{"ollama", po}, lmstudio{"lmstudio", pl};
    Server srv{make_data("apicompat-ui", fake_settings(), fake_provider_config(po, pl))};
    bool started = srv.start();
};

ApiWorld& api_world() {   // module fixture
    static ApiWorld w;
    return w;
}

}   // namespace

TEST(test_create_key_use_it_and_see_it_in_the_log) {
    ApiWorld& w = api_world();
    REQUIRE(w.started);
    Browser b;
    REQUIRE(b.ok());
    REQUIRE(b.new_page({.nosplash_script = false}));
    REQUIRE(b.goto_url(w.srv.base() + "/?nosplash#/api"));
    REQUIRE(b.wait_visible("#page-api:not([hidden]) .api-body"));
    CHECK(b.click_role("button", "Create key"));
    CHECK(b.fill(".dialog input[type=text]", "ui-key"));
    CHECK(b.click_role("button", "Create", false, ".dialog"));
    REQUIRE(b.wait_visible(".api-secret"));
    const std::string secret = trim(b.inner_text(".api-secret"));
    CHECK(secret.starts_with("ak_") && secret.size() > 30);
    CHECK(b.click_role("button", "Done", false, ".dialog"));
    CHECK(b.wait_visible(".api-key"));
    CHECK(!b.eval("document.documentElement.outerHTML").string_or("").contains(secret));   // shown once, never again
    CHECK_EQ(b.inner_text(".api-key .title-s"), std::string("ui-key"));
    const Reply r = http(w.srv.port(), "POST", "/v1/messages",
                         Json::object({{"model", "claude-x"}, {"max_tokens", 20},
                                       {"messages", Json(Json::Array{Json::object({{"role", "user"}, {"content", "hi"}})})}}).dump(),
                         "x-api-key: " + secret + "\r\n", 60s);
    if (r.status != 200) std::fputs(r.body.c_str(), stderr);
    CHECK_EQ(r.status, 200);
    CHECK(b.click_role("tab", "Request log"));
    REQUIRE(b.wait_visible(".api-log-row"));
    const std::string text = b.inner_text(".api-log-row");
    CHECK(text.contains("/v1/messages") && text.contains(secret.substr(0, 9)) && text.contains("anthropic"));
    (void)b.screenshot(scratch_root() / "shots" / "api-log-1280-light.png");
    for (const auto tab : {"Usage", "Connect", "Keys"}) {
        CHECK(b.click_role("tab", tab));
        b.wait_ms(300);
    }
    const auto errors = b.errors();
    report_errors(errors);
    CHECK(errors.empty());
}

namespace {
void every_tab_renders(int width, int height, std::string_view scheme) {
    ApiWorld& w = api_world();
    REQUIRE(w.started);
    Browser b;
    REQUIRE(b.ok());
    REQUIRE(b.new_page({.width = width, .height = height, .scheme = std::string(scheme), .nosplash_script = false}));
    REQUIRE(b.goto_url(w.srv.base() + "/?nosplash#/api"));
    REQUIRE(b.wait_visible("#page-api:not([hidden]) .api-body"));
    for (const auto tab : {"Keys", "Usage", "Request log", "Connect"}) {
        CHECK(b.click_role("tab", tab));
        b.wait_ms(300);
        const bool has_text = !trim(b.inner_text(".api-body")).empty();
        if (!has_text) std::fputs(std::format("  empty tab {}\n", tab).c_str(), stderr);
        CHECK(has_text);
    }
    CHECK(b.inner_text(".api-body").contains(w.srv.base() + "/ollama"));
    const auto errors = b.errors();
    report_errors(errors);
    CHECK(errors.empty());
}
}   // namespace

TEST(test_every_tab_renders_390_844_dark) { every_tab_renders(390, 844, "dark"); }
TEST(test_every_tab_renders_1280_800_dark) { every_tab_renders(1280, 800, "dark"); }

// ---------------------------------------------------------------- tests/ui/test_ui_idle.py (about two minutes)

TEST(test_idle_notice_then_sign_out) {
    constexpr std::string_view kAdminPw = "admin-password-123456";   // tests/helpers.py ADMIN_PW
    const std::uint16_t po = free_port(), pl = free_port();
    FakeBackend ollama("ollama", po), lmstudio("lmstudio", pl);
    REQUIRE(ollama.ok() && lmstudio.ok());
    const auto data = make_data("idle-ui", Json::object({{"default_model", "ollama::fake-native"}, {"tools_enabled", false},
                                                         {"preload_on_open", false}}), fake_provider_config(po, pl));
    const std::uint16_t port = free_port();
    const auto toml = data / "astrala.toml";
    std::ofstream(toml) << std::format("mode = \"server\"\n[server]\nhost = \"127.0.0.1\"\nport = {}\n"
                                       "[scheduler]\nrequests_per_minute = 0\nper_user_concurrent = 4\nmax_concurrent_per_model = 4\n"
                                       "[auth]\nsession_idle_minutes = 1\n", port);
    auto env = base_env(data);
    env.push_back(std::format("ASTRALA_ADMIN_PASSWORD={}", kAdminPw));
    std::string out;
    REQUIRE(run_server_once({"--config", toml.string(), "--create-admin", "admin@example.com"}, env, out) == 0);
    Server srv(data, {"--config", toml.string()}, {}, port);
    REQUIRE(srv.start());
    Browser b;
    REQUIRE(b.ok());
    REQUIRE(b.new_page({.nosplash_script = false}));
    b.enable_network();
    REQUIRE(b.goto_url(srv.base() + "/?nosplash"));
    REQUIRE(b.wait_js("location.href.includes('/login')"));
    CHECK(b.fill("input[name=email]", "admin@example.com"));
    CHECK(b.fill("input[name=password]", kAdminPw));
    CHECK(b.click("form button[type=submit], form input[type=submit]"));
    REQUIRE(b.wait_visible("#app", 10s));
    // Nobody touches the page: the notice appears after half the timeout.
    REQUIRE(b.wait_visible(".idle-notice", 45s));
    CHECK(b.inner_text(".idle-notice").contains("signed out soon"));
    (void)b.screenshot(scratch_root() / "shots" / "idle-notice.png");
    // A key press keeps the session and removes the notice.
    b.press("Shift");
    CHECK(b.wait_detached(".idle-notice", 10s));
    CHECK_EQ(b.eval("fetch('/api/me').then(r => r.status)").int_or(0), 200);
    // Then a full minute without input: sign-in page, with the reason.
    CHECK(b.wait_js("location.href.includes('/login')", 80s));
    const std::string url = b.url();
    if (!url.ends_with("/login?notice=idle")) std::fputs(std::format("  url {}\n", url).c_str(), stderr);
    CHECK(url.ends_with("/login?notice=idle"));
    CHECK(b.inner_text("body").contains("nothing happened for a while"));
    (void)b.screenshot(scratch_root() / "shots" / "idle-signed-out.png");
    // The session is gone on the server too: going back does not revive it.
    CHECK(b.goto_url(srv.base() + "/"));
    CHECK(b.wait_js("location.href.includes('/login')"));
    const auto errors = page_errors_only(b.errors());
    report_errors(errors);
    CHECK(errors.empty());
    bool digit_header = false;
    for (const auto& [u, headers] : b.requests()) {
        if (!u.contains("/api/")) continue;
        for (const auto& [k, v] : headers.members()) {
            std::string lk = k;
            std::ranges::transform(lk, lk.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            const std::string& s = v.str();
            if (lk == "x-astrala-idle" && !s.empty() && std::ranges::all_of(s, [](unsigned char c) { return std::isdigit(c) != 0; }))
                digit_header = true;
        }
    }
    CHECK(digit_header);   // the page sends X-Astrala-Idle with its requests
}
