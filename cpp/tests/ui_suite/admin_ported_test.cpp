// Port of tests/ui/test_ui_admin.py (Playwright) onto the C++ CDP kit: the Admin page and the Account settings
// section in server mode. The admin creates an invitation, changes a role, sets quotas, disables and re-enables an
// account (each change checked through the API); an ordinary user has no Admin rail entry and gets 403 from the admin
// API; the Account section enrols an authenticator (code from astrala::crypto::totp_code_at) and changes the password.
// The pages render at 1280 and 390 px without console errors; local mode explains and never calls the admin API.
// Screenshots go to the scratch folder (Python: tests/artifacts/ui/).
#include <ctime>

#include "astrala/crypto/totp.hpp"
#include "port_ui1_kit.hpp"
#include "test.hpp"

using namespace ui1;

namespace {

constexpr std::string_view kNewPw = "brand-new-password-98765";

struct AdminSite {
    std::unique_ptr<ServerMode> sm;
    bool ok = false;
    AdminSite() {
        const std::uint16_t po = free_port(), pl = free_port();
        fo = std::make_unique<FakeBackend>("ollama", po);
        fl = std::make_unique<FakeBackend>("lmstudio", pl);
        sm = std::make_unique<ServerMode>("admin-ui", fake_provider_config(po, pl),
                                          Json::object({{"tools_enabled", false}, {"preload_on_open", false}}));
        ok = sm->start();
    }
    std::unique_ptr<FakeBackend> fo, fl;
};

AdminSite& site() {
    static AdminSite s;
    return s;
}

// Settings loads optional sections (static/js/settings/<name>.js) that other packages provide; one that is not in
// this tree answers 404, which is expected and not an error of these pages (Python sibling_missing).
std::vector<std::string> page_errors(Browser& b) {
    std::vector<std::string> out;
    for (auto& e : b.errors()) {
        const auto p = e.find("/static/js/settings/");
        if (p != std::string::npos) {
            const auto end = e.find_first_of(" \"'?)", p);
            const std::string path = e.substr(p + 1, end == std::string::npos ? std::string::npos : end - p - 1);
            if (!fs::exists(fs::path(UI_REPO) / path)) continue;
        }
        out.push_back(std::move(e));
    }
    return out;
}

Json user(std::string_view email) {
    for (const auto& u : site().sm->admin.r("GET", std::format("/api/admin/users?q={}", email)).json()["users"].items())
        if (S(u["email"]) == email) return u;
    return Json();
}

void open_settings(Browser& b, std::string_view section) {
    (void)b.eval(std::format("import('/static/js/app.js').then((m) => m.openSettings({}))", js(section)));
    (void)b.wait_visible(".settings-nav");
}

// Admin has a button in the side bar, or a tile in the More sheet when there are many destinations. Just after a sign-in
// the side bar can still move it from one to the other, so a click that found nothing is tried the other way.
bool open_admin(Browser& b) {
    for (int i = 0; i < 6; ++i) {
        if (b.visible(".rail-item[data-page=\"admin\"]")) {
            (void)b.click(".rail-item[data-page=\"admin\"]", "", 2s);
        } else if (b.visible("a.nav-tile[href=\"#/admin\"]") || b.click("#rail-more", "", 2s)) {
            (void)b.click("a.nav-tile[href=\"#/admin\"]", "", 2s);
        }
        if (b.wait_js("location.hash === '#/admin'", 2s)) return true;
    }
    return false;
}

bool wait_has(Browser& b, std::string_view css, std::string_view text, std::chrono::milliseconds timeout = 15s) {
    return b.wait_js(std::format("[...document.querySelectorAll({})].some((e) => e.offsetParent && e.innerText.includes({}))", js(css), js(text)), timeout);
}

std::string totp_now(const std::string& secret, double offset = 0) {
    const auto c = astrala::crypto::totp_code_at(secret, static_cast<double>(std::time(nullptr)) + offset);
    return c ? *c : std::string();
}

}   // namespace

TEST(ui_admin__admin_manages_invitations_roles_quotas_and_disabling) {
    REQUIRE(site().ok);
    ServerMode& sm = *site().sm;
    Browser b;
    REQUIRE(b.ok() && b.new_page({.width = 1280, .height = 800}));
    REQUIRE(sign_in(b, sm.base(), "admin@example.com", kAdminPw));
    CHECK(open_admin(b));
    REQUIRE(b.wait_visible(".admin-user[data-email=\"user-a@example.com\"]"));
    // the admin cannot change their own role or disable themselves from here
    CHECK(b.eval("document.querySelector('.admin-user[data-email=\"admin@example.com\"] select').disabled").bool_or(false));

    // invitation: created, link shown once, listed
    CHECK(b.click(".tab[data-id=\"invites\"]"));
    CHECK(b.fill("input[aria-label=\"Invitation email\"]", "newcomer@example.com"));
    CHECK(b.select_option("select[aria-label=\"Invitation role\"]", "builder"));
    CHECK(b.select_option("select[aria-label=\"Invitation expires after\"]", "168"));
    CHECK(b.click_role("button", "Create invitation"));
    CHECK(b.wait_visible(".dialog input[aria-label=\"One-time link\"]"));
    const std::string link(b.eval("document.querySelector('.dialog input[aria-label=\"One-time link\"]').value").string_or(""));
    CHECK(link.contains("/auth/invite/"));
    CHECK(link.starts_with(sm.base()));
    (void)b.screenshot(sm.data() / "admin-invite.png");
    CHECK(b.click_role("button", "Done", false, ".dialog"));
    Json inv;
    for (const auto& i : sm.admin.r("GET", "/api/admin/invitations").json()["invitations"].items())
        if (S(i["email"]) == "newcomer@example.com") inv = i;
    REQUIRE(inv.is_object());
    CHECK_EQ(S(inv["role"]), std::string("builder"));
    const double life = inv["expires"].double_or(0) - inv["created"].double_or(0);
    CHECK(life > 167 * 3600 && life <= 168 * 3600);
    CHECK_EQ(http(sm.port(), "GET", link.substr(sm.base().size())).status, 200);   // the link opens the set-up page
    const std::string inv_css = std::format(".admin-invite[data-invitation-id=\"{}\"]", S(inv["id"]));
    CHECK(b.wait_visible(inv_css));

    // revoke it
    CHECK(b.click_role("button", "Revoke invitation", false, inv_css));
    CHECK(b.click_role("button", "Revoke", false, ".dialog"));
    CHECK(b.wait_detached(inv_css));
    bool still = false;
    for (const auto& i : sm.admin.r("GET", "/api/admin/invitations").json()["invitations"].items()) still = still || i["id"] == inv["id"];
    CHECK(!still);

    // role
    const std::string card = ".admin-user[data-email=\"user-a@example.com\"]";
    CHECK(b.click(".tab[data-id=\"users\"]"));
    CHECK(b.wait_visible(card + " select"));
    CHECK(b.select_option(card + " select", "builder"));
    CHECK(wait_for([&] { return S(user("user-a@example.com")["role"]) == "builder"; }));

    // quotas
    CHECK(b.click(card + " .admin-quota"));
    // the dialog focuses its first field on the next frame; wait for that so typing cannot land in the wrong field
    CHECK(b.wait_js("document.activeElement && document.activeElement.matches('.dialog input[aria-label=\"Requests per minute\"]')", 5s));
    CHECK(b.fill(".dialog input[aria-label=\"Requests per minute\"]", "7"));
    CHECK(b.fill(".dialog input[aria-label=\"Tokens per day\"]", "12345"));
    CHECK(b.click_role("button", "Save", false, ".dialog"));
    CHECK(wait_has(b, card + " .admin-quota", "7 req/min"));
    const Json u = user("user-a@example.com");
    CHECK_EQ(u["quota_requests_min"].int_or(-1), 7);
    CHECK_EQ(u["quota_tokens_day"].int_or(-1), 12345);

    // disable, then enable again
    CHECK(b.click(card + " .switch"));
    CHECK(wait_has(b, card + " .chip", "Disabled"));
    CHECK(user("user-a@example.com")["disabled"] == Json(true));
    CHECK_EQ(sm.user_a.r("GET", "/api/me").status, 401);   // disabling ended the session
    CHECK(b.click(card + " .switch"));
    CHECK(b.wait_js(std::format("![...document.querySelectorAll({})].some((e) => e.innerText.includes('Disabled'))", js(card + " .chip"))));
    CHECK(user("user-a@example.com")["disabled"] == Json(false));

    // search narrows the list
    CHECK(b.fill("input[aria-label=\"Search users\"]", "builder-b"));
    CHECK(b.wait_js("document.querySelectorAll('.admin-user').length === 1", 5s));
    (void)b.screenshot(sm.data() / "admin-users.png");
    const auto errors = page_errors(b);
    report(errors);
    CHECK(errors.empty());
}

TEST(ui_admin__ordinary_user_has_no_admin_access) {
    REQUIRE(site().ok);
    ServerMode& sm = *site().sm;
    Browser b;
    REQUIRE(b.ok() && b.new_page({.width = 1280, .height = 800}));
    REQUIRE(sign_in(b, sm.base(), "user-b@example.com", kUserPw));
    CHECK(!b.visible(".rail-item[data-page=\"admin\"]"));
    CHECK_EQ(b.eval("fetch('/api/admin/users').then((r) => r.status)").int_or(0), 403);
    CHECK_EQ(b.eval("fetch('/api/admin/invitations', {method: 'POST', headers: {'Content-Type': 'application/json'}, body: '{}'}).then((r) => r.status)").int_or(0), 403);
    CHECK_EQ(sm.user_b.r("GET", "/api/admin/users").status, 403);
    CHECK_EQ(sm.builder.r("PUT", "/api/admin/users/" + sm.user_b.id, Json::object({{"role", "admin"}})).status, 403);
    REQUIRE(b.goto_url(sm.base() + "/?nosplash#/admin"));
    CHECK(b.wait_visible("#page-admin .empty"));
    CHECK(b.inner_text("#page-admin").contains("Administrators only"));
    // Chrome reports the refused requests themselves as console errors; nothing else may appear
    std::vector<std::string> other;
    for (auto& e : page_errors(b)) if (!e.contains("403")) other.push_back(e);
    report(other);
    CHECK(other.empty());
}

TEST(ui_admin__account_section_enrols_totp_and_changes_password) {
    REQUIRE(site().ok);
    ServerMode& sm = *site().sm;
    Browser b;
    REQUIRE(b.ok() && b.new_page({.width = 1280, .height = 800}));
    REQUIRE(sign_in(b, sm.base(), "builder-b@example.com", kUserPw));
    open_settings(b, "account");
    REQUIRE(b.wait_visible(".acct-totp"));
    CHECK(b.inner_text(".acct").contains("builder-b@example.com"));
    CHECK(b.click_role("button", "Set up authenticator"));
    REQUIRE(b.wait_visible(".acct-secret"));
    std::string secret = b.inner_text(".acct-secret");
    std::erase(secret, ' ');
    const std::string uri(b.eval("document.querySelector('input[aria-label=\"Setup link\"]').value").string_or(""));
    CHECK(uri.starts_with("otpauth://totp/"));
    CHECK(uri.contains("secret=" + secret));
    CHECK(b.fill("input[aria-label=\"Code from the app\"]", totp_now(secret)));
    CHECK(b.fill(".acct-totp input[aria-label=\"Password\"]", kUserPw));
    CHECK(b.click_role("button", "Verify and turn on"));
    CHECK(wait_has(b, ".acct-totp", "An authenticator app is set up"));
    CHECK(b.eval("fetch('/api/me').then((r) => r.json()).then((j) => j.totp_enabled)") == Json(true));
    (void)b.screenshot(sm.data() / "account-totp.png");

    CHECK(b.fill("input[aria-label=\"Current password\"]", kUserPw));
    CHECK(b.fill("input[aria-label=\"New password\"]", kNewPw));
    CHECK(b.fill("input[aria-label=\"Repeat new password\"]", kNewPw));
    CHECK(b.click_role("button", "Change password"));
    CHECK(wait_has(b, ".snackbar:not(.err)", "Password changed"));
    // the new password (plus a fresh code: the one just used is spent) signs in; the old one does not
    {
        Client c(sm.port());
        CHECK(c.post("/auth/login", Json::object({{"email", "builder-b@example.com"}, {"password", kUserPw}, {"totp", totp_now(secret, 30)}})).status != 200);
    }
    {
        Client c(sm.port());
        const Reply r = c.post("/auth/login", Json::object({{"email", "builder-b@example.com"}, {"password", kNewPw}, {"totp", totp_now(secret, 30)}}));
        if (r.status != 200) note(r.body);
        CHECK_EQ(r.status, 200);
    }
    const auto errors = page_errors(b);
    report(errors);
    CHECK(errors.empty());
}

namespace {
void admin_and_account_render(int width, int height) {
    REQUIRE(site().ok);
    ServerMode& sm = *site().sm;
    Browser b;
    REQUIRE(b.ok() && b.new_page({.width = width, .height = height}));
    REQUIRE(sign_in(b, sm.base(), "admin@example.com", kAdminPw));
    REQUIRE(b.goto_url(sm.base() + "/?nosplash#/admin"));
    CHECK(b.wait_visible(".admin-user"));
    CHECK(b.eval("document.querySelector('#page-admin').scrollWidth <= document.querySelector('#page-admin').clientWidth + 1").bool_or(false));
    (void)b.screenshot(sm.data() / std::format("admin-{}.png", width));
    CHECK(b.click(".tab[data-id=\"invites\"]"));
    CHECK(b.wait_visible(".admin-invite-form"));
    open_settings(b, "account");
    CHECK(b.wait_visible(".acct-password"));
    b.wait_ms(400);   // let the dialog finish fading in
    (void)b.screenshot(sm.data() / std::format("account-{}.png", width));
    const auto errors = page_errors(b);
    report(errors);
    CHECK(errors.empty());
}
}   // namespace

TEST(ui_admin__admin_and_account_render_without_console_errors_1280) { admin_and_account_render(1280, 800); }
TEST(ui_admin__admin_and_account_render_without_console_errors_390) { admin_and_account_render(390, 844); }

TEST(ui_admin__local_mode_explains_and_does_not_call_the_admin_api) {
    const std::uint16_t po = free_port(), pl = free_port();
    FakeBackend fo("ollama", po), fl("lmstudio", pl);
    const auto data = make_data("admin-ui-local", Json::object({{"default_model", kFake}, {"tools_enabled", false}, {"preload_on_open", false}}),
                         fake_provider_config(po, pl));
    Server srv(data, {}, engines_env(data));
    REQUIRE(srv.start());
    Browser b;
    REQUIRE(b.ok() && b.new_page({.width = 1280, .height = 800, .nosplash_script = false}));
    b.enable_network();
    REQUIRE(b.goto_url(srv.base() + "/?nosplash#/admin"));
    CHECK(b.wait_visible("#page-admin .empty"));
    const std::string text = b.inner_text("#page-admin");
    CHECK(text.contains("server-mode feature"));
    CHECK(text.contains("docs/DEPLOYMENT.md"));
    b.wait_ms(300);
    std::vector<std::string> admin_calls;
    for (const auto& [url, headers] : b.requests()) if (url.contains("/api/admin")) admin_calls.push_back(url);
    report(admin_calls);
    CHECK(admin_calls.empty());
    const auto errors = b.errors();
    report(errors);
    CHECK(errors.empty());
}
