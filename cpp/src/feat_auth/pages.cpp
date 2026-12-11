// Port of astrala/web.py (render, _base_context, _on_accent, ERROR_TEXT, error_response) and security.csp, rendering
// resources/templates/{login,error,base}.html with the textlib template engine.
#include "pages.hpp"

#include <array>
#include <cmath>
#include <filesystem>
#include <string>
#include <utility>

namespace astrala::feat_auth::pages {

namespace {

struct ErrorText {
    int code;
    std::string_view title, message;
};
constexpr std::array<ErrorText, 9> kErrorText{{
    {400, "Bad request", "That request could not be understood."},
    {401, "Sign in required", "Sign in to continue."},
    {403, "Not allowed", "You do not have permission to do that."},
    {404, "Not found", "There is nothing at this address."},
    {405, "Not allowed", "That action is not available here."},
    {413, "Too large", "That request is too large."},
    {429, "Too many requests", "Please wait a moment and try again."},
    {500, "Something went wrong", "The server ran into a problem. Please try again."},
    {502, "Service unavailable", "A service this page depends on could not be reached. Please try again later."},
}};

int hex_digit(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// web._base_context(cfg) + the page's own variables (ctx.update).
Json base_context(const app::BrandingConfig& b, std::string_view nonce) {
    return Json::object({{"app_name", Json(b.app_name.empty() ? std::string("Astrala") : b.app_name)},
                         {"logo", Json(b.logo)},
                         {"accent", Json(b.accent)},
                         {"on_accent", Json(b.accent.empty() ? std::string() : on_accent(b.accent))},
                         {"nonce", Json(nonce)},
                         {"title", Json("")}});
}

Json opt(const std::optional<std::string>& v) { return v ? Json(*v) : Json(nullptr); }

}   // namespace

Result<textlib::Templates> load(std::string_view root) {
    return textlib::Templates::load_directory(std::filesystem::path(root) / "resources" / "templates");
}

std::string on_accent(std::string_view accent) {
    std::string h(accent);
    while (!h.empty() && h.front() == '#') h.erase(0, 1);
    if (h.size() == 3) h = std::string{h[0], h[0], h[1], h[1], h[2], h[2]};
    std::array<double, 3> lin{};
    for (std::size_t i = 0; i < 3; ++i) {
        // Python int(h[i:i+2], 16): both characters must be hex digits (a short string fails the same way).
        if (h.size() < 2 * i + 2) return "#ffffff";
        const int hi = hex_digit(h[2 * i]), lo = hex_digit(h[2 * i + 1]);
        if (hi < 0 || lo < 0) return "#ffffff";
        const double c = (hi * 16 + lo) / 255.0;
        lin[i] = c <= 0.04045 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4);
    }
    return 0.2126 * lin[0] + 0.7152 * lin[1] + 0.0722 * lin[2] > 0.4 ? "#000000" : "#ffffff";
}

std::string page_csp(std::string_view nonce) {
    std::string out = "default-src 'self'; script-src 'self' 'nonce-";
    out += nonce;
    out += "'; style-src 'self' 'unsafe-inline'; img-src 'self' data: blob:; font-src 'self'; media-src 'self' blob:; "
           "frame-src 'self'; connect-src 'self'; object-src 'none'; base-uri 'none'; form-action 'self'; "
           "frame-ancestors 'none'";
    return out;
}

Result<std::string> render_login(const textlib::Templates& t, const app::BrandingConfig& branding, std::string_view nonce,
                                 const LoginView& v) {
    Json ctx = base_context(branding, nonce);
    Json providers = Json::array();
    for (const Provider& p : v.providers) {
        providers.push_back(Json::object({{"id", Json(p.id)}, {"name", Json(p.name)}, {"preset", Json(p.preset)}}));
    }
    ctx.set("providers", std::move(providers));
    ctx.set("local", Json(v.local));
    ctx.set("registration_open", Json(v.registration_open));
    ctx.set("error", opt(v.error));
    ctx.set("notice", opt(v.notice));
    ctx.set("email", Json(v.email));
    ctx.set("need_totp", Json(v.need_totp));
    ctx.set("next", Json(v.next));
    ctx.set("form_token", Json(v.form_token));
    return t.render("login.html", ctx);
}

Result<std::string> render_error(const textlib::Templates& t, const app::BrandingConfig& branding, std::string_view nonce, int code,
                                 std::optional<std::string_view> message, std::optional<std::string_view> title,
                                 std::string_view action_url, std::string_view action_label) {
    const ErrorText* text = &kErrorText[7];   // ERROR_TEXT.get(status, ERROR_TEXT[500])
    for (const ErrorText& e : kErrorText) {
        if (e.code == code) text = &e;
    }
    Json ctx = base_context(branding, nonce);
    ctx.set("code", Json(code));
    ctx.set("title", Json(title && !title->empty() ? *title : text->title));
    ctx.set("message", Json(message && !message->empty() ? *message : text->message));
    ctx.set("action_url", Json(action_url));
    ctx.set("action_label", Json(action_label));
    return t.render("error.html", ctx);
}

}   // namespace astrala::feat_auth::pages
