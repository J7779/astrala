// Cookie header parsing and Set-Cookie building. The Set-Cookie text matches Starlette's Response.set_cookie /
// delete_cookie byte for byte (attributes in Python SimpleCookie's sorted order: Domain, expires, HttpOnly, Max-Age,
// Path, SameSite, Secure), which astrala/auth/service.py uses for the session, form and OIDC cookies.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/base/result.hpp"
#include "astrala/http/limits.hpp"

namespace astrala::http {

using CookieList = std::vector<std::pair<std::string, std::string>>;

// Parses Cookie header values ("a=b; c=d"). Pairs whose name is not a token are skipped (as browsers send junk);
// a value in double quotes is unquoted. At most `max` pairs are kept.
[[nodiscard]] CookieList parse_cookie_header(std::string_view value, std::size_t max = kMaxCookies);

struct SetCookie {
    std::string name;
    std::string value;
    std::optional<std::int64_t> max_age;      // seconds
    std::optional<std::int64_t> expires;      // Unix time; written as IMF-fixdate
    std::string path = "/";                   // empty = no Path attribute
    std::string domain;                       // empty = no Domain attribute
    bool secure = false;
    bool http_only = false;
    std::string same_site = "lax";            // "lax", "strict", "none" or empty (no attribute); Starlette's default is lax
    bool partitioned = false;
};

// Builds the Set-Cookie value. Refused: a name that is not a token, a value with characters outside cookie-octet,
// attributes with ';' or controls, SameSite other than lax/strict/none, SameSite=none without Secure, "__Host-"
// without Secure or with a Domain or a Path other than "/", "__Secure-" without Secure.
[[nodiscard]] Result<std::string> format_set_cookie(const SetCookie& c);

// The cookie Starlette's delete_cookie sends: value "", Max-Age=0, expires=now, same attributes otherwise.
[[nodiscard]] SetCookie deletion_cookie(std::string name, std::string path = "/", std::string domain = {},
                                        bool secure = false, bool http_only = false, std::string same_site = "lax");

}   // namespace astrala::http
