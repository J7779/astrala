// Port of tests/ui/test_ui_smoke.py (Playwright) onto the C++ CDP kit (uikit.hpp).
// Deliberate differences: screenshots are written to .test-data (not tests/artifacts/ui); one browser per test case
// instead of one per module; `page.get_by_text(x).first.wait_for()` is "body.innerText contains x"; the four
// parametrized cases of the first test are four TESTs named after the pytest ids.
#include <algorithm>
#include <array>
#include <format>
#include <fstream>
#include <string>

#include "test.hpp"
#include "uikit.hpp"

using namespace uikit;

namespace {

constexpr std::string_view kPassword = "Corr3ct-horse-battery-staple";
constexpr std::array<std::string_view, 5> kPages{"chat", "agents", "models", "analytics", "sessions"};

std::string join(const std::vector<std::string>& v) {
    std::string out;
    for (const auto& s : v) out += s + " | ";
    return out;
}

Json fake_settings() {
    return Json::object({{"default_model", "ollama::fake-native"}, {"tools_enabled", false}, {"preload_on_open", false}});
}

void every_page_renders(int width, int height, std::string_view scheme) {
    const std::uint16_t po = free_port(), pl = free_port();
    FakeBackend ollama("ollama", po), lmstudio("lmstudio", pl);
    REQUIRE(ollama.ok() && lmstudio.ok());
    const auto data = make_data(std::format("ui-pages-{}-{}", width, scheme), fake_settings(), fake_provider_config(po, pl));
    Server srv(data);
    REQUIRE(srv.start());
    Browser b;
    REQUIRE(b.ok());
    REQUIRE(b.new_page({.width = width, .height = height, .scheme = std::string(scheme), .nosplash_script = false}));
    REQUIRE(b.goto_url(srv.base() + "/?nosplash"));
    REQUIRE(b.wait_visible("#app"));
    CHECK(b.title().find("Astrala") != std::string::npos);
    for (const auto name : kPages) {
        REQUIRE(b.goto_url(std::format("{}/?nosplash#/{}", srv.base(), name)));
        const bool shown = b.wait_visible(std::format("#page-{}:not([hidden])", name), 8s);
        CHECK(shown);
        b.wait_ms(350);
        std::string text = b.inner_text(std::format("#page-{}", name));
        while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) text.pop_back();
        if (text.empty()) std::fputs(std::format("  the {} page is empty\n", name).c_str(), stderr);
        CHECK(!text.empty());
        (void)b.screenshot(scratch_root() / "shots" / std::format("{}-{}-{}.png", name, width, scheme));
    }
    REQUIRE(b.goto_url(srv.base() + "/?nosplash#/chat"));
    if (width > 700) CHECK(b.click("#rail-settings"));
    else b.press("Meta+,");
    b.wait_ms(400);
    (void)b.screenshot(scratch_root() / "shots" / std::format("settings-{}-{}.png", width, scheme));
    const auto errors = b.errors();
    if (!errors.empty()) std::fputs(std::format("  errors: {}\n", join(errors)).c_str(), stderr);
    CHECK(errors.empty());
}

}   // namespace

TEST(test_every_page_renders_without_console_errors_1280_800_light) { every_page_renders(1280, 800, "light"); }
TEST(test_every_page_renders_without_console_errors_1280_800_dark) { every_page_renders(1280, 800, "dark"); }
TEST(test_every_page_renders_without_console_errors_390_844_light) { every_page_renders(390, 844, "light"); }
TEST(test_every_page_renders_without_console_errors_390_844_dark) { every_page_renders(390, 844, "dark"); }

TEST(test_chat_streams_a_reply_and_each_chat_keeps_its_model) {
    const std::uint16_t po = free_port(), pl = free_port();
    FakeBackend ollama("ollama", po), lmstudio("lmstudio", pl);
    REQUIRE(ollama.ok() && lmstudio.ok());
    Server srv(make_data("ui-chat", fake_settings(), fake_provider_config(po, pl)));
    REQUIRE(srv.start());
    Browser b;
    REQUIRE(b.ok());
    REQUIRE(b.new_page({.nosplash_script = false}));
    REQUIRE(b.goto_url(srv.base() + "/?nosplash#/chat"));
    REQUIRE(b.fill("#page-chat textarea", "hello there", 8s));
    b.press("Enter");
    CHECK(b.wait_text("Hello from fake-native on ollama", 20s));
    b.wait_ms(600);
    (void)b.screenshot(scratch_root() / "shots" / "chat-reply.png");
    const Json chats = http(srv.port(), "GET", "/api/chats").json()["chats"];
    CHECK(chats.size() == 1 && chats[0]["model"].str() == "ollama::fake-native");
    // a second conversation on another model, through the API the picker uses; the first keeps its own
    (void)http(srv.port(), "PUT", "/api/chats/second-chat",
               Json::object({{"title", "Second"}, {"model", "ollama::fake-tags"}, {"messages", Json::array()}}).dump());
    b.reload();
    CHECK(b.wait_visible("#page-chat"));
    b.wait_ms(800);
    const std::string side = b.inner_text("#page-chat");
    CHECK(side.find("fake-tags") != std::string::npos && side.find("fake-native") != std::string::npos);
    std::vector<std::string> models;
    for (const auto& c : http(srv.port(), "GET", "/api/chats").json()["chats"].items()) models.push_back(c["model"].str());
    std::ranges::sort(models);
    const std::vector<std::string> want{"ollama::fake-native", "ollama::fake-tags"};
    CHECK(models == want);
    const auto errors = b.errors();
    if (!errors.empty()) std::fputs(std::format("  errors: {}\n", join(errors)).c_str(), stderr);
    CHECK(errors.empty());
}

TEST(test_server_mode_login_roles_and_logout) {
    const std::uint16_t po = free_port(), pl = free_port();
    FakeBackend ollama("ollama", po), lmstudio("lmstudio", pl);
    REQUIRE(ollama.ok() && lmstudio.ok());
    const auto data = make_data("ui-server", fake_settings(), fake_provider_config(po, pl));
    const std::uint16_t port = free_port();
    const auto toml = data / "astrala.toml";
    std::ofstream(toml) << std::format("mode = \"server\"\n[server]\nhost = \"127.0.0.1\"\nport = {}\n", port);
    auto env = base_env(data);
    env.push_back(std::format("ASTRALA_ADMIN_PASSWORD={}", kPassword));
    std::string out;
    const int rc = run_server_once({"--config", toml.string(), "--create-admin", "admin@example.com"}, env, out);
    if (rc != 0) std::fputs(out.c_str(), stderr);
    CHECK(rc == 0 && out.find(kPassword) == std::string::npos);
    Server srv(data, {"--config", toml.string()}, {}, port);
    REQUIRE(srv.start());
    Client admin(srv.port());
    CHECK_EQ(admin.post("/auth/login", Json::object({{"email", "admin@example.com"}, {"password", kPassword}})).status, 200);
    const std::string csrf = admin.get("/api/me").json()["csrf"].str();
    const Reply r = admin.post("/api/admin/users", Json::object({{"email", "user@example.com"}, {"password", kPassword}, {"role", "user"}}),
                               "X-CSRF-Token: " + csrf + "\r\n");
    if (r.status != 200 && r.status != 201) std::fputs(r.body.c_str(), stderr);
    CHECK(r.status == 200 || r.status == 201);

    for (const auto& [who, sees_models] : {std::pair{"admin@example.com", true}, std::pair{"user@example.com", false}}) {
        Browser b;
        REQUIRE(b.ok());
        REQUIRE(b.new_page({.nosplash_script = false}));
        REQUIRE(b.goto_url(srv.base() + "/?nosplash"));
        REQUIRE(b.wait_js("location.href.includes('/login')", 15s));
        CHECK(b.fill("input[name=email]", who));
        CHECK(b.fill("input[name=password]", kPassword));
        CHECK(b.click("form button[type=submit], form input[type=submit]"));
        REQUIRE(b.wait_visible("#app", 10s));
        b.wait_ms(700);
        CHECK_EQ(b.visible(".rail-item[data-page=\"models\"]"), sees_models);
        // Code (host folders) is for admins; everyone else starts on Agents (codetab)
        CHECK_EQ(b.visible(".rail-item[data-page=\"chat\"]"), sees_models);
        CHECK(b.visible(".rail-item[data-page=\"agents\"]"));
        const std::string url = b.url();
        if (!url.ends_with(sees_models ? "#/code" : "#/agents")) std::fputs(std::format("  url {}\n", url).c_str(), stderr);
        CHECK(url.ends_with(sees_models ? "#/code" : "#/agents"));
        CHECK(b.inner_text("#rail").find("Chat") == std::string::npos);
        // a cookie-authenticated change works from the page (the CSRF token is attached by the app)
        const Json status = b.eval("fetch('/api/settings', {method: 'PUT', headers: {'Content-Type': 'application/json'},"
                                   " body: JSON.stringify({theme: 'dark'})}).then(r => r.status)");
        CHECK_EQ(status.int_or(0), 200);
        CHECK(b.click("#rail-logout"));
        CHECK(b.wait_js("location.href.includes('/login')", 15s));
        const Json cookies = b.command("Network.getCookies", Json::object({{"urls", Json(Json::Array{Json(srv.base())})}}));
        std::string jar;
        for (const auto& c : cookies["cookies"].items()) jar += (jar.empty() ? "" : "; ") + c["name"].str() + "=" + c["value"].str();
        CHECK_EQ(http(srv.port(), "GET", "/api/chats", {}, jar.empty() ? std::string() : "Cookie: " + jar + "\r\n").status, 401);
        const auto errors = b.errors();
        if (!errors.empty()) std::fputs(std::format("  errors ({}): {}\n", who, join(errors)).c_str(), stderr);
        CHECK(errors.empty());
    }
}
