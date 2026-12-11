// The pages this package renders: astrala/templates/login.html and error.html (both extend base.html), through the
// textlib template engine (WP-03), which renders them byte-identically to the Python app's Jinja environment
// (autoescape, StrictUndefined, trim_blocks, lstrip_blocks). Port of astrala/web.py render / _base_context /
// _on_accent / ERROR_TEXT / error_response. The CSP that goes with the nonce is page_csp() (security.csp).
#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/app/config.hpp"
#include "astrala/base/result.hpp"
#include "astrala/textlib/template.hpp"

namespace astrala::feat_auth::pages {

struct Provider {
    std::string id, name, preset;
};

struct LoginView {
    std::vector<Provider> providers;
    bool local = true;
    bool registration_open = false;
    std::optional<std::string> error;
    std::optional<std::string> notice;
    std::string email;
    bool need_totp = false;
    std::string next = "/";
    std::string form_token;
};

// <root>/astrala/templates, parsed once (Services::paths().root).
[[nodiscard]] Result<textlib::Templates> load(std::string_view root);
// web._on_accent: "#000000" or "#ffffff", whichever reads better on the accent colour.
[[nodiscard]] std::string on_accent(std::string_view accent);
// security.csp(nonce): the strict Content-Security-Policy of a rendered page.
[[nodiscard]] std::string page_csp(std::string_view nonce);

// login.html (routes.login_page's variables).
[[nodiscard]] Result<std::string> render_login(const textlib::Templates& t, const app::BrandingConfig& branding,
                                               std::string_view nonce, const LoginView& view);
// error.html (web.error_response): default title/message from web.ERROR_TEXT when not given.
[[nodiscard]] Result<std::string> render_error(const textlib::Templates& t, const app::BrandingConfig& branding,
                                               std::string_view nonce, int code,
                                               std::optional<std::string_view> message = std::nullopt,
                                               std::optional<std::string_view> title = std::nullopt,
                                               std::string_view action_url = "/", std::string_view action_label = "Back to start");

}   // namespace astrala::feat_auth::pages
