// Port of the three template tests of tests/unit/test_security_headers.py (builder port-u3, see
// cpp/tests/PORTED_UNIT_UI.md (ledger of port-u3)): autoescaping of everything a sign-in / invite / error page shows, no inline script or
// event handler in any template, and an HTML error response with its own nonce CSP, no-store and the brand colours.
// The templates are the app's own (resources/templates, rendered by render_page); Python's web.render built the brand
// variables from cfg, here they are passed in the context as render_page expects (see fixtures/*.ctx.json).
#include <filesystem>
#include <regex>

#include "astrala/base/fs.hpp"
#include "internal.hpp"
#include "support.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::app;
namespace stdfs = std::filesystem;

namespace {

std::string templates() { return testing::repo_root() + "/resources/templates"; }

Json brand(Json ctx) {
    ctx.set("app_name", "<b>Lab</b> & Co");
    ctx.set("logo", "");
    ctx.set("accent", "");
    ctx.set("on_accent", "");
    ctx.set("nonce", "abcDEF0123456789");
    if (!ctx.contains("title")) ctx.set("title", "Sign in");
    return ctx;
}

}   // namespace

TEST(security_ported_templates_autoescape_everything) {
    const std::string evil = "\"><script>alert(1)</script>";
    Json providers = Json::array();
    providers.push_back(Json::object({{"id", "sso"}, {"name", evil}, {"preset", "generic"}}));
    auto html = render_page(templates(), "login.html",
                            brand(Json::object({{"providers", providers}, {"local", true}, {"registration_open", true}, {"error", evil},
                                                {"notice", Json()}, {"email", evil}, {"need_totp", true}, {"next", "/x?a=1&b=" + evil},
                                                {"form_token", "tok"}})));
    REQUIRE(html.has_value());
    CHECK(html->find("<script") == std::string::npos);
    CHECK(html->find("&lt;script&gt;") != std::string::npos);
    CHECK(html->find("&lt;b&gt;Lab&lt;/b&gt; &amp; Co") != std::string::npos);
    CHECK(html->find("name=\"totp\"") != std::string::npos);
    CHECK(html->find("name=\"form_token\" value=\"tok\"") != std::string::npos);
    CHECK(html->find("/auth/register") != std::string::npos);
    CHECK(html->find("href=\"/auth/oidc/sso/start?next=/x%3Fa%3D1%26b%3D") != std::string::npos);
    auto invite = render_page(templates(), "invite.html",
                              brand(Json::object({{"mode", "invite"}, {"action", "/auth/invite/t"}, {"heading", "Set up"}, {"submit", "Go"},
                                                  {"email", evil}, {"email_fixed", true}, {"name", evil}, {"error", Json()}, {"min_length", 10},
                                                  {"form_token", "tok"}, {"title", "Set up"}})));
    REQUIRE(invite.has_value());
    CHECK(invite->find("<script") == std::string::npos);
    CHECK(invite->find("minlength=\"10\"") != std::string::npos);
    auto err = render_page(templates(), "error.html",
                           brand(Json::object({{"code", 404}, {"title", "Not found"}, {"message", evil}, {"action_url", "/"}, {"action_label", "Back"}})));
    REQUIRE(err.has_value());
    CHECK(err->find("<script") == std::string::npos);
    CHECK(err->find("404") != std::string::npos);
}

TEST(security_ported_templates_have_no_inline_script_or_handlers) {
    const std::regex handler(R"(\son[a-z]+\s*=)");
    const std::regex script_tag(R"(<script[^>]*>)");
    std::size_t n = 0;
    for (const auto& e : stdfs::directory_iterator(templates())) {
        if (e.path().extension() != ".html") continue;
        ++n;
        auto text = fs::read_file(e.path(), 1 << 22);
        REQUIRE(text.has_value());
        const std::string name = e.path().filename().string();
        CHECK(!std::regex_search(*text, handler));
        std::string lower = *text;
        for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        CHECK(lower.find("javascript:") == std::string::npos);
        for (auto it = std::sregex_iterator(text->begin(), text->end(), script_tag); it != std::sregex_iterator(); ++it) {
            CHECK(it->str().find("nonce=\"{{ nonce }}\"") != std::string::npos);
            if (it->str().find("nonce=\"{{ nonce }}\"") == std::string::npos) std::fprintf(stderr, "  %s: %s\n", name.c_str(), it->str().c_str());
        }
        CHECK(text->find("http://") == std::string::npos && text->find("https://") == std::string::npos);
        if (text->find("http://") != std::string::npos || text->find("https://") != std::string::npos) std::fprintf(stderr, "  external URL in %s\n", name.c_str());
    }
    CHECK(n >= 5u);
}

TEST(security_ported_html_response_sets_csp_nonce_and_no_store) {
    testing::TestApp app({.mode = "local",
                          .config = Json::object({
                                                  {"branding", Json::object({{"accent", "#ffcc00"}, {"logo", "/static/brand/custom.svg"}})}}),
                          .name = "sec-templates"});
    REQUIRE(app.ok());
    const std::string head = "Accept: text/html\r\n";
    auto r1 = app.get("/no-such-page", head);
    auto r2 = app.get("/no-such-page", head);
    CHECK_EQ(r1.status, 404);
    const std::string csp1 = r1.header("content-security-policy"), csp2 = r2.header("content-security-policy");
    CHECK(csp1 != csp2);
    CHECK(csp1.find("'nonce-") != std::string::npos);
    CHECK(csp1.find("frame-ancestors 'none'") != std::string::npos);
    CHECK_EQ(r1.header("cache-control"), std::string("no-store"));
    CHECK_EQ(r1.header("x-frame-options"), std::string("DENY"));
    CHECK_EQ(r1.header("x-content-type-options"), std::string("nosniff"));
    CHECK(r1.body.find("Not found") != std::string::npos);
    CHECK(r1.body.find("Traceback") == std::string::npos);
    CHECK(r1.body.find("--brand-accent: #ffcc00") != std::string::npos);
    CHECK(r1.body.find("--brand-on-accent: #000000") != std::string::npos);
    CHECK(r1.body.find("src=\"/static/brand/custom.svg\"") != std::string::npos);
    CHECK(r1.header("strict-transport-security").empty());
    if (r1.body.find("--brand-accent") == std::string::npos) std::fprintf(stderr, "  404 page (%d): %s\n", r1.status, r1.body.substr(0, 600).c_str());
    testing::TestApp plain({.mode = "local", .name = "sec-templates-default"});
    REQUIRE(plain.ok());
    auto d = plain.get("/no-such-page", "Accept: text/html\r\n");
    CHECK(d.body.find("src=\"/static/brand/mark.svg\"") != std::string::npos);
    const auto head_end = d.body.find("<head>");
    CHECK(d.body.substr(0, head_end == std::string::npos ? 0 : head_end).find("style=") == std::string::npos);
}
