// HTTP helpers and handlers of the auth package (astrala/auth/routes.py). Shared with WP-18 (invitations, TOTP
// enrolment, API keys, registration, single sign-on), which builds its routes from the same helpers.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/app/context.hpp"
#include "astrala/app/feature.hpp"
#include "astrala/feat_auth/auth.hpp"

namespace astrala::feat_auth::routes {

// routes._read: (fields, kind) from a JSON object or an urlencoded form; kind is "json" | "form".
struct Body {
    Json data;
    std::string kind;
};
[[nodiscard]] AuthResult<Body> read_body(app::Context& ctx);
// routes._read_json: the JSON object, or 415 for a form.
[[nodiscard]] AuthResult<Json> read_json(app::Context& ctx);

// JSON with Cache-Control: no-store.
[[nodiscard]] app::JsonReply json_reply(Json body, int status = 200);
// routes._json_error: {"error", "code"} (+ Retry-After); "internal" becomes the plain 500.
[[nodiscard]] app::Reply json_error(const AuthError& e);
[[nodiscard]] app::Reply internal_reply();
[[nodiscard]] app::RawReply redirect(std::string_view url, int status = 303);

using HeaderList = std::vector<std::pair<std::string, std::string>>;
// service._set_cookie / _clear_cookie (Set-Cookie text from http::format_set_cookie, Starlette's bytes).
void set_cookie(HeaderList& headers, const AuthCore& core, const app::Context& ctx, std::string_view base, std::string_view value,
                std::int64_t max_age, std::string_view samesite);
void clear_cookie(HeaderList& headers, std::string_view base);
// service.form_token / check_form_token: the double-submit token of the pre-login forms.
[[nodiscard]] std::string form_token(const AuthCore& core, const app::Context& ctx, HeaderList& headers);
[[nodiscard]] bool check_form_token(const AuthCore& core, const app::Context& ctx, const Json& supplied);

// Rendered pages (web.html_response / web.error_response): text/html, CSP with the request's nonce, the security
// headers, Cache-Control: no-store. A template that fails to render gives the plain 500.
[[nodiscard]] app::Reply page(const AuthCore& core, app::Context& ctx, int status, Result<std::string> html, HeaderList headers);
[[nodiscard]] app::Reply error_page(const AuthCore& core, app::Context& ctx, int status, std::optional<std::string_view> message);
struct LoginPage {
    std::optional<std::string> error, notice;
    std::string email;
    bool need_totp = false;
    std::string next_url = "/";
    double retry_after = 0;
};
[[nodiscard]] app::Reply login_page(const AuthCore& core, app::Context& ctx, int status, const LoginPage& p);

// routes.require: the principal, with the CSRF check; `session` refuses API keys, `admin` non-admins.
[[nodiscard]] AuthResult<app::Principal> require(AuthCore& core, app::Context& ctx, bool admin, bool session);
void log(const AuthCore& core, app::LogLevel level, std::string_view message);
// routes.reauthenticate: the current password (or, for an account without one, a current authenticator code; an SSO
// account with neither passes). Rate limited per account (429), 403 "Your current password (or code) is not right.".
[[nodiscard]] AuthStatus reauthenticate(AuthCore& core, const app::Principal& p, const Json& data);
// service.start_session: revokes the request's session, creates a new one and adds its Set-Cookie to `headers`.
// Returns the new session (raw cookie value and CSRF token); wipe it with crypto::secure_wipe when done.
[[nodiscard]] AuthResult<NewSession> start_session(AuthCore& core, const app::Context& ctx, HeaderList& headers, std::string_view user_id);

// Adds the 14 routes of this package.
[[nodiscard]] Status install(app::Routes& routes, AuthCore& core);

}   // namespace astrala::feat_auth::routes
