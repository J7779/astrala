// Cookie parsing and Set-Cookie building. Python reference: starlette.requests.cookie_parser (Cookie header),
// starlette.responses.Response.set_cookie / delete_cookie via http.cookies.Morsel (Set-Cookie text), and
// astrala/auth/service.py _set_cookie/_clear_cookie (the attributes the app uses).
#include "astrala/http/cookies.hpp"

#include <chrono>
#include <format>

#include "astrala/http/headers.hpp"
#include "astrala/http/parser.hpp"

namespace astrala::http {

namespace {

std::string_view trim_sp(std::string_view s) noexcept {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
    return s;
}

// cookie-octet = %x21 / %x23-2B / %x2D-3A / %x3C-5B / %x5D-7E
bool is_cookie_octets(std::string_view v) noexcept {
    for (char ch : v) {
        const auto c = static_cast<unsigned char>(ch);
        if (c < 0x21 || c > 0x7e || c == '"' || c == ',' || c == ';' || c == '\\') return false;
    }
    return true;
}

bool is_attr_value(std::string_view v) noexcept {
    for (char ch : v) {
        const auto c = static_cast<unsigned char>(ch);
        if (c < 0x20 || c == 0x7f || c == ';') return false;
    }
    return true;
}

}   // namespace

CookieList parse_cookie_header(std::string_view value, std::size_t max) {
    CookieList out;
    while (!value.empty() && out.size() < max) {
        const auto semi = value.find(';');
        auto piece = trim_sp(value.substr(0, semi));
        if (!piece.empty()) {
            const auto eq = piece.find('=');
            // Starlette: a chunk without '=' is a value with an empty name; we skip it (no name to look up).
            if (eq != std::string_view::npos) {
                const auto name = trim_sp(piece.substr(0, eq));
                auto val = trim_sp(piece.substr(eq + 1));
                if (val.size() >= 2 && val.front() == '"' && val.back() == '"') val = val.substr(1, val.size() - 2);
                if (is_token(name) && is_field_value(val)) out.emplace_back(std::string(name), std::string(val));
            }
        }
        if (semi == std::string_view::npos) break;
        value.remove_prefix(semi + 1);
    }
    return out;
}

Result<std::string> format_set_cookie(const SetCookie& c) {
    if (!is_token(c.name)) return fail("invalid", "Invalid cookie name.", 500);
    if (!is_cookie_octets(c.value)) return fail("invalid", "Invalid cookie value.", 500);
    if (!is_attr_value(c.path) || !is_attr_value(c.domain)) return fail("invalid", "Invalid cookie attribute.", 500);
    std::string same_site;
    if (!c.same_site.empty()) {
        if (iequals(c.same_site, "lax")) same_site = "lax";
        else if (iequals(c.same_site, "strict")) same_site = "strict";
        else if (iequals(c.same_site, "none")) same_site = "none";
        else return fail("invalid", "Invalid SameSite value.", 500);
        if (same_site == "none" && !c.secure) return fail("invalid", "SameSite=None needs Secure.", 500);
    }
    if (c.name.starts_with("__Host-") && (!c.secure || !c.domain.empty() || c.path != "/")) {
        return fail("invalid", "__Host- cookies need Secure, Path=/ and no Domain.", 500);
    }
    if (c.name.starts_with("__Secure-") && !c.secure) return fail("invalid", "__Secure- cookies need Secure.", 500);

    std::string out = c.name;
    out += '=';
    out += c.value.empty() ? std::string("\"\"") : c.value;   // SimpleCookie writes an empty value as ""
    if (!c.domain.empty()) out += std::format("; Domain={}", c.domain);
    if (c.expires) out += std::format("; expires={}", http_date(*c.expires));
    if (c.http_only) out += "; HttpOnly";
    if (c.max_age) out += std::format("; Max-Age={}", *c.max_age);
    if (c.partitioned) out += "; Partitioned";
    if (!c.path.empty()) out += std::format("; Path={}", c.path);
    if (!same_site.empty()) out += std::format("; SameSite={}", same_site);
    if (c.secure) out += "; Secure";
    return out;
}

SetCookie deletion_cookie(std::string name, std::string path, std::string domain, bool secure, bool http_only,
                          std::string same_site) {
    SetCookie c;
    c.name = std::move(name);
    c.max_age = 0;
    c.expires = std::chrono::duration_cast<std::chrono::seconds>(
                    std::chrono::system_clock::now().time_since_epoch()).count();
    c.path = std::move(path);
    c.domain = std::move(domain);
    c.secure = secure;
    c.http_only = http_only;
    c.same_site = std::move(same_site);
    return c;
}

}   // namespace astrala::http
