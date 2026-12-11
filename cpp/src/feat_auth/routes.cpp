// Port of astrala/auth/routes.py: /login, /auth/login, /auth/logout, /auth/logout-all, /api/me, /api/me/password,
// /api/me/settings, /api/admin/users*. (Invitations, TOTP enrolment, API-key routes, registration and single sign-on
// are WP-18; they use the same helpers through routes.hpp.)
#include "routes.hpp"

#include <algorithm>
#include <cstdint>
#include <format>
#include <limits>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/app/services.hpp"
#include "astrala/crypto/bytes.hpp"
#include "astrala/crypto/totp.hpp"
#include "astrala/http/cookies.hpp"
#include "astrala/http/parser.hpp"
#include "internal.hpp"
#include "pages.hpp"

namespace astrala::feat_auth::routes {

using app::Context;
using app::HandlerResult;
using app::JsonReply;
using app::RawReply;
using app::Reply;

namespace {

constexpr std::string_view kNoStore = "no-store";
constexpr std::string_view kGenericLoginError = "Sign-in failed. Please try again.";

AuthError not_found_error() { return AuthError{"not_found", "Not found.", 404, 0}; }

bool token_shape(std::string_view s) noexcept {   // ^[A-Za-z0-9_-]{20,200}$
    if (s.size() < 20 || s.size() > 200) return false;
    return std::ranges::all_of(s, [](char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
    });
}

std::string ascii_lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

int hexval(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// urllib.parse.unquote_plus(s) (errors="replace"): '+' is a space, valid %XX a byte, anything else literal.
std::string unquote_plus(std::string_view s) {
    std::string bytes;
    bytes.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '+') {
            bytes.push_back(' ');
        } else if (s[i] == '%' && i + 2 < s.size() && hexval(s[i + 1]) >= 0 && hexval(s[i + 2]) >= 0) {
            bytes.push_back(static_cast<char>(hexval(s[i + 1]) * 16 + hexval(s[i + 2])));
            i += 2;
        } else {
            bytes.push_back(s[i]);
        }
    }
    return http::utf8_replace_invalid(bytes);
}

std::size_t count_char(std::string_view s, char c) { return static_cast<std::size_t>(std::ranges::count(s, c)); }

}   // namespace

// ------------------------------------------------------------------------------------------------ body reading
AuthResult<Body> read_body(Context& ctx) {
    const std::string ctype = ascii_lower(py_strip(ctx.header("content-type").value_or("").substr(0, ctx.header("content-type").value_or("").find(';'))));
    const AuthError too_large{"too_large", "That request is too large.", 413, 0};
    if (auto cl = ctx.header("content-length")) {
        const std::string t = py_strip(*cl);
        std::uint64_t declared = 0;
        bool digits = !t.empty() && t.size() <= 19;
        for (char c : t) digits = digits && c >= '0' && c <= '9';
        if (digits) {
            for (char c : t) declared = declared * 10 + static_cast<std::uint64_t>(c - '0');
            if (declared > kMaxRouteBody) return std::unexpected(too_large);
        } else if (t.size() > 19 && std::ranges::all_of(t, [](char c) { return c >= '0' && c <= '9'; })) {
            return std::unexpected(too_large);
        }
    }
    auto raw = ctx.bytes(kMaxRouteBody);
    if (!raw) {
        if (raw.error().status == 413) return std::unexpected(too_large);
        return std::unexpected(AuthError{"bad_request", "The request body could not be read.", 400, 0});
    }
    const std::string& body = *raw;
    if (ctype == "application/json") {
        const bool blank = std::ranges::all_of(body, [](char c) { return c == ' ' || (c >= '\t' && c <= '\r'); });
        if (blank) return Body{Json::object(), "json"};
        auto data = Json::parse(body);
        if (!data) return std::unexpected(AuthError{"bad_request", "The request body is not valid JSON.", 400, 0});
        if (!data->is_object()) return std::unexpected(AuthError{"bad_request", "The request body must be a JSON object.", 400, 0});
        return Body{std::move(*data), "json"};
    }
    if (ctype == "application/x-www-form-urlencoded") {
        const AuthError unreadable{"bad_request", "The form could not be read.", 400, 0};
        if (!http::is_valid_utf8(body)) return std::unexpected(unreadable);
        if (count_char(body, '&') + 1 > kMaxFormFields) return std::unexpected(unreadable);
        Json fields = Json::object();
        std::string_view rest = body;
        while (true) {
            const auto amp = rest.find('&');
            const std::string_view piece = rest.substr(0, amp);
            if (!piece.empty()) {
                const auto eq = piece.find('=');
                const std::string name = unquote_plus(piece.substr(0, eq));
                const std::string value = eq == std::string_view::npos ? std::string() : unquote_plus(piece.substr(eq + 1));
                fields.set(name, Json(value));   // the last value wins, at the first occurrence's position
            }
            if (amp == std::string_view::npos) break;
            rest = rest.substr(amp + 1);
        }
        return Body{std::move(fields), "form"};
    }
    if (body.empty()) return Body{Json::object(), "json"};
    return std::unexpected(AuthError{"unsupported_media_type", "Send JSON or a form.", 415, 0});
}

AuthResult<Json> read_json(Context& ctx) {
    auto b = read_body(ctx);
    if (!b) return std::unexpected(b.error());
    if (b->kind != "json") return std::unexpected(AuthError{"unsupported_media_type", "Send JSON (Content-Type: application/json).", 415, 0});
    return std::move(b->data);
}

// ------------------------------------------------------------------------------------------------ replies
JsonReply json_reply(Json body, int status) {
    return JsonReply{std::move(body), status, {{"Cache-Control", std::string(kNoStore)}}};
}

Reply json_error(const AuthError& e) {
    if (e.code == "internal") return internal_reply();
    JsonReply r = json_reply(Json::object({{"error", Json(e.message)}, {"code", Json(e.code)}}), e.status);
    if (e.retry_after > 0) r.headers.emplace_back("Retry-After", detail::retry_after_header(e.retry_after));
    return r;
}

Reply internal_reply() {
    return RawReply{500, "text/plain; charset=utf-8", {}, std::string("Internal Server Error")};
}

RawReply redirect(std::string_view url, int status) {
    return RawReply{status, "", {{"Location", std::string(url)}, {"Cache-Control", std::string(kNoStore)}}, std::string()};
}

void set_cookie(std::vector<std::pair<std::string, std::string>>& headers, const AuthCore& core, const Context& ctx,
                std::string_view base, std::string_view value, std::int64_t max_age, std::string_view samesite) {
    const bool secure = core.cookie_secure(ctx.is_https());
    std::string same(samesite);
    if (same == "none" && !secure) same = "lax";   // browsers refuse SameSite=None without Secure
    http::SetCookie c;
    c.name = secure ? std::string(kHostPrefix) + std::string(base) : std::string(base);
    c.value = std::string(value);
    c.max_age = max_age;
    c.path = "/";
    c.secure = secure;
    c.http_only = true;
    c.same_site = same;
    if (auto text = http::format_set_cookie(c)) headers.emplace_back("Set-Cookie", std::move(*text));
}

void clear_cookie(std::vector<std::pair<std::string, std::string>>& headers, std::string_view base) {
    // Both spellings: the scheme may have changed since the cookie was set.
    if (auto a = http::format_set_cookie(http::deletion_cookie(std::string(base), "/", {}, false, true, "lax"))) {
        headers.emplace_back("Set-Cookie", std::move(*a));
    }
    if (auto b = http::format_set_cookie(http::deletion_cookie(std::string(kHostPrefix) + std::string(base), "/", {}, true, true, "lax"))) {
        headers.emplace_back("Set-Cookie", std::move(*b));
    }
}

std::string form_token(const AuthCore& core, const Context& ctx, std::vector<std::pair<std::string, std::string>>& headers) {
    const auto current = ctx.cookie(core.cookie_name(ctx.is_https(), kFormCookie));
    if (current && token_shape(*current)) return std::string(*current);
    auto token = crypto::token_urlsafe(32);
    if (!token) return {};
    set_cookie(headers, core, ctx, kFormCookie, *token, kFormCookieMaxAge, "strict");
    return std::move(*token);
}

bool check_form_token(const AuthCore& core, const Context& ctx, const Json& supplied) {
    const auto cookie = ctx.cookie(core.cookie_name(ctx.is_https(), kFormCookie));
    if (!supplied.is_string() || !cookie || !token_shape(*cookie) || supplied.str().empty()) return false;
    return crypto::constant_time_equal(*cookie, std::string_view(supplied.str()));
}

// web.html_response: the rendered page, its CSP nonce and security.apply_headers (the pipeline adds those only to a
// response without a CSP, so a page that sets its own CSP sets them all), Cache-Control: no-store.
Reply page(const AuthCore& core, Context& ctx, int status, Result<std::string> html, HeaderList headers) {
    if (!html) {
        core.log(app::LogLevel::error, std::format("auth: page could not be rendered: {}", html.error().message));
        return internal_reply();
    }
    headers.emplace_back("Content-Security-Policy", pages::page_csp(ctx.csp_nonce()));
    headers.emplace_back("X-Content-Type-Options", "nosniff");
    headers.emplace_back("Referrer-Policy", "same-origin");
    headers.emplace_back("Permissions-Policy", "camera=(), microphone=(self), geolocation=(), payment=(), usb=()");
    headers.emplace_back("Cross-Origin-Opener-Policy", "same-origin");
    headers.emplace_back("X-Frame-Options", "DENY");
    if (ctx.is_https()) headers.emplace_back("Strict-Transport-Security", "max-age=31536000");
    headers.emplace_back("Cache-Control", std::string(kNoStore));
    return RawReply{status, "text/html; charset=utf-8", std::move(headers), std::move(*html)};
}

namespace {
Result<std::string> no_templates() { return fail("unavailable", "the page templates are not loaded", 503); }
}   // namespace

Reply error_page(const AuthCore& core, Context& ctx, int status, std::optional<std::string_view> message) {
    const textlib::Templates* t = core.templates();
    return page(core, ctx, status, t ? pages::render_error(*t, core.config().branding, ctx.csp_nonce(), status, message) : no_templates(), {});
}

Reply login_page(const AuthCore& core, Context& ctx, int status, const LoginPage& p) {
    HeaderList headers;
    pages::LoginView v;
    if (core.config().is_server()) {
        for (const app::OidcProvider& o : core.config().auth.oidc) {
            if (o.enabled) v.providers.push_back({o.id, o.name, o.preset});
        }
    }
    v.local = core.config().auth.local_accounts;
    v.registration_open = core.config().auth.registration == "open";
    v.error = p.error;
    v.notice = p.notice;
    v.email = detail::utf8_prefix(p.email, kMaxEmailChars);
    v.need_totp = p.need_totp;
    v.next = safe_next(p.next_url);
    v.form_token = form_token(core, ctx, headers);
    if (p.retry_after > 0) headers.emplace_back("Retry-After", detail::retry_after_header(p.retry_after));
    const textlib::Templates* t = core.templates();
    return page(core, ctx, status, t ? pages::render_login(*t, core.config().branding, ctx.csp_nonce(), v) : no_templates(),
                std::move(headers));
}

AuthResult<app::Principal> require(AuthCore& core, Context& ctx, bool admin, bool session) {
    const app::Principal* p = ctx.principal();
    if (p == nullptr) return std::unexpected(AuthError{"unauthorized", "Sign in to continue.", 401, 0});
    if (auto c = core.check_csrf(ctx, *p); !c) return std::unexpected(AuthError{"forbidden", c.error().message, 403, 0});
    if (session && p->via != app::Via::session) {
        return std::unexpected(AuthError{"session_required", "This action needs a signed-in browser session, not an API key.", 403, 0});
    }
    if (admin && !p->is_admin()) return std::unexpected(AuthError{"forbidden", "Administrators only.", 403, 0});
    return *p;
}

void log(const AuthCore& core, app::LogLevel level, std::string_view message) { core.log(level, message); }

// ------------------------------------------------------------------------------------------------ handlers
namespace {

AuthStatus server_only(const AuthCore& core) {
    if (!core.config().is_server()) return std::unexpected(not_found_error());
    return {};
}

}   // namespace

// routes.reauthenticate (public since 2026-12-09, routes.hpp): the current password (or, without one, a current
// authenticator code).
AuthStatus reauthenticate(AuthCore& core, const app::Principal& p, const Json& data) {
    // Item 31: confirming "the person at the keyboard" needs a person: a signed-in session (or the local owner).
    // A run or a key never re-authenticates (a single-sign-on account would otherwise pass with nothing to enter).
    if (p.via != app::Via::session && p.via != app::Via::local)
        return std::unexpected(AuthError{"session_required", "This action needs a signed-in browser session, not an API key.", 403, 0});
    auto row = core.users().row(p.id);
    if (!row) return std::unexpected(internal_error(row.error()));
    if (!*row) return std::unexpected(AuthError{"unauthorized", "Sign in to continue.", 401, 0});
    const std::string bucket = rate_bucket("reauth", p.id);
    const double window = core.config().auth.login_window_minutes * 60.0;
    const std::int64_t limit = core.config().auth.login_max_attempts;
    auto slot = core.limiter().reserve(bucket, limit, window);
    if (!slot) return std::unexpected(internal_error(slot.error()));
    if (!*slot) {
        auto wait = core.limiter().retry_after(bucket, limit, window);
        return std::unexpected(AuthError{"rate_limited", "Too many attempts. Please wait and try again.", 429, (wait && *wait > 0) ? *wait : 1.0});
    }
    bool good = false;
    if ((*row)->truthy("password_hash")) {
        std::string pw = detail::json_str(data, "current_password");
        if (pw.empty()) pw = detail::json_str(data, "password");
        good = core.users().check_password(*row, pw);
    } else if ((*row)->truthy("totp_secret")) {
        const auto step = crypto::totp_match_step((*row)->text_or("totp_secret", ""), detail::json_str(data, "code"), 1, core.now());
        good = step && core.limiter().hit(std::format("totp-used:{}:{}", (*row)->text_or("id", ""), *step), 1, kTotpReplayWindowS).first;
    } else {
        good = true;   // single-sign-on account with nothing to re-enter: the session is the proof
    }
    if (!good) return std::unexpected(AuthError{"invalid_credentials", "Your current password (or code) is not right.", 403, 0});
    core.limiter().release(*slot);
    return {};
}

// service.start_session (public since 2026-12-09, routes.hpp): rotate (revoke the request's session), create a new
// one and set its cookie on `headers`. The new session (raw token and CSRF value) is returned; the caller wipes it.
AuthResult<NewSession> start_session(AuthCore& core, const app::Context& ctx, HeaderList& headers, std::string_view user_id) {
    (void)core.sessions().revoke(ctx.cookie(core.cookie_name(ctx.is_https())));
    auto created = core.sessions().create(user_id, ctx.client_ip(), detail::latin1_to_utf8(ctx.header("user-agent").value_or("")));
    if (!created) return std::unexpected(internal_error(created.error()));
    set_cookie(headers, core, ctx, kSessionCookie, created->raw, static_cast<std::int64_t>(core.sessions().absolute_s()), "lax");
    return std::move(*created);
}

namespace {

// Python int(text) for limit/offset (ASCII digits, optional sign, single underscores between digits).
std::optional<std::int64_t> py_int(std::string_view text) {
    std::string t = py_strip(text);
    std::string_view s = t;
    bool neg = false;
    if (!s.empty() && (s.front() == '+' || s.front() == '-')) {
        neg = s.front() == '-';
        s.remove_prefix(1);
    }
    if (s.empty() || s.front() == '_' || s.back() == '_') return std::nullopt;
    std::int64_t v = 0;
    bool saturated = false;
    char prev = 0;
    for (char c : s) {
        if (c == '_') {
            if (prev == '_') return std::nullopt;
        } else if (c >= '0' && c <= '9') {
            if (!saturated && (__builtin_mul_overflow(v, 10, &v) || __builtin_add_overflow(v, c - '0', &v))) saturated = true;
        } else {
            return std::nullopt;
        }
        prev = c;
    }
    if (saturated) return neg ? std::numeric_limits<std::int64_t>::min() : std::numeric_limits<std::int64_t>::max();
    return neg ? -v : v;
}

Json setup_link(const AuthCore& core, const std::string& raw, const Json& info) {
    const std::string path = "/auth/invite/" + raw;
    return Json::object({{"token", Json(raw)}, {"url", Json(core.link(path))}, {"path", Json(path)}, {"expires", info["expires"]}});
}

AuthResult<db::Row> target_user(AuthCore& core, std::string_view user_id) {
    auto row = core.users().row(user_id);
    if (!row) return std::unexpected(internal_error(row.error()));
    if (!*row || (*row)->is_null("email")) return std::unexpected(AuthError{"not_found", "No such user.", 404, 0});   // unclaimed owner too
    return std::move(**row);
}

// The _api wrapper: AuthError -> {"error", "code"}; success -> JSON with Cache-Control: no-store.
HandlerResult api(AuthResult<Reply> r) {
    if (!r) return json_error(r.error());
    return std::move(*r);
}
AuthResult<Reply> ok_json(Json body, int status = 200) { return Reply{json_reply(std::move(body), status)}; }

#define AUTH_TRY(var, expr)                                     \
    auto var = (expr);                                          \
    if (!var) return std::unexpected(std::move(var).error())

HandlerResult login_form(AuthCore& core, Context& ctx) {
    if (!core.config().is_server()) return error_page(core, ctx, 404, std::nullopt);
    const std::string next_url = safe_next(ctx.query("next"));
    if (ctx.principal() != nullptr) return redirect(next_url, 303);
    LoginPage p;
    const auto code = ctx.query("error");
    if (code && !code->empty()) p.error = std::string(login_error(*code).value_or(kGenericLoginError));
    if (auto n = login_notice(ctx.query("notice").value_or(""))) p.notice = std::string(*n);
    p.next_url = next_url;
    return login_page(core, ctx, 200, p);
}

HandlerResult login(AuthCore& core, Context& ctx) {
    std::string kind = ascii_lower(ctx.header("content-type").value_or("")).find("json") != std::string::npos ? "json" : "form";
    Json data = Json::object();
    auto attempt = [&]() -> AuthResult<db::Row> {
        if (auto s = server_only(core); !s) return std::unexpected(s.error());
        if (!core.config().auth.local_accounts) return std::unexpected(not_found_error());
        // origin_guard: the pipeline (ARCHITECTURE §4.2 step 4) refuses unsafe cross-origin requests before routing.
        AUTH_TRY(body, read_body(ctx));
        data = std::move(body->data);
        kind = body->kind;
        if (kind == "form" && !check_form_token(core, ctx, data["form_token"])) {
            return std::unexpected(AuthError{"form_expired", "This page has expired. Please try again.", 403, 0});
        }
        const Json& code = data["totp"].truthy() ? data["totp"] : data["code"];
        return core.password_login(data["email"], data["password"], code, ctx.client_ip());
    };
    auto row = attempt();
    if (!row) {
        const AuthError& e = row.error();
        if (e.code != "totp_required") log(core, app::LogLevel::info, std::format("auth: sign-in refused ({}) from {}", e.code, ctx.client_ip()));
        if (kind == "json") {
            if (e.code == "totp_required") {
                return json_reply(Json::object({{"error", Json(e.message)}, {"code", Json(e.code)}, {"totp_required", Json(true)}}), 401);
            }
            return json_error(e);
        }
        if (e.code == "internal") return internal_reply();
        if (e.status == 404) return error_page(core, ctx, 404, std::nullopt);
        LoginPage p;
        p.error = e.message;
        p.email = detail::json_str(data, "email");
        p.need_totp = e.code == "totp_required" || e.code == "invalid_totp";
        p.next_url = detail::json_str(data, "next", "/");
        p.retry_after = e.retry_after;
        return login_page(core, ctx, e.status, p);
    }
    const std::string next_url = data["next"].is_string() ? safe_next(data["next"].str()) : std::string("/");
    const std::string user_id(row->text_or("id", ""));
    // Rotate: whatever session the request came with is revoked; a brand-new one is created (no fixation).
    (void)core.sessions().revoke(ctx.cookie(core.cookie_name(ctx.is_https())));
    auto created = core.sessions().create(user_id, ctx.client_ip(), detail::latin1_to_utf8(ctx.header("user-agent").value_or("")));
    if (!created) return internal_reply();
    Reply out;
    std::vector<std::pair<std::string, std::string>>* headers = nullptr;
    if (kind == "json") {
        auto user = core.users().get(user_id);
        if (!user) return internal_reply();
        out = json_reply(Json::object({{"ok", Json(true)}, {"next", Json(next_url)}, {"csrf", Json(created->csrf)}, {"user", std::move(*user)}}));
        headers = &std::get<JsonReply>(out).headers;
    } else {
        out = redirect(next_url, 303);
        headers = &std::get<RawReply>(out).headers;
    }
    set_cookie(*headers, core, ctx, kSessionCookie, created->raw, static_cast<std::int64_t>(core.sessions().absolute_s()), "lax");
    crypto::secure_wipe(created->raw);
    return out;
}

HandlerResult logout(AuthCore& core, Context& ctx) {
    const app::Principal* p = ctx.principal();
    if (p != nullptr && p->via == app::Via::run)   // item 31: sign-out is session-only; a run never signs anyone out
        return json_error(AuthError{"session_required", "This action needs a signed-in browser session, not an API key.", 403, 0});
    if (p != nullptr && p->via == app::Via::session) {
        if (auto c = core.check_csrf(ctx, *p); !c) return json_error(AuthError{"forbidden", c.error().message, 403, 0});
        (void)core.sessions().revoke_hash(p->session_hash);
    }
    JsonReply r = json_reply(Json::object({{"ok", Json(true)}}));
    clear_cookie(r.headers, kSessionCookie);
    return r;
}

HandlerResult logout_all(AuthCore& core, Context& ctx) {
    return api([&]() -> AuthResult<Reply> {
        if (auto s = server_only(core); !s) return std::unexpected(s.error());
        AUTH_TRY(p, require(core, ctx, false, true));
        AUTH_TRY(data, read_json(ctx));
        const bool keep = (*data)["keep_current"].is_bool() && (*data)["keep_current"].bool_or(false);
        auto revoked = core.sessions().revoke_all(p->id, keep ? std::optional<std::string_view>(p->session_hash) : std::nullopt);
        if (!revoked) return std::unexpected(internal_error(revoked.error()));
        JsonReply r = json_reply(Json::object({{"ok", Json(true)}, {"revoked", Json(static_cast<long long>(*revoked))}}));
        if (!keep) clear_cookie(r.headers, kSessionCookie);
        return Reply{std::move(r)};
    }());
}

HandlerResult me(AuthCore& core, Context& ctx) {
    return api([&]() -> AuthResult<Reply> {
        AUTH_TRY(p, require(core, ctx, false, false));
        return ok_json(core.describe(*p));
    }());
}

HandlerResult change_password(AuthCore& core, Context& ctx) {
    return api([&]() -> AuthResult<Reply> {
        if (auto s = server_only(core); !s) return std::unexpected(s.error());
        AUTH_TRY(p, require(core, ctx, false, true));
        AUTH_TRY(data, read_json(ctx));
        auto row = core.users().row(p->id);
        if (!row) return std::unexpected(internal_error(row.error()));
        if (!*row || !(*row)->truthy("password_hash") || !core.config().auth.local_accounts) {
            return std::unexpected(AuthError{"no_password", "This account signs in through a provider and has no password to change.", 409, 0});
        }
        if (auto r = reauthenticate(core, *p, *data); !r) return std::unexpected(r.error());
        const Json& fresh = (*data)["new_password"];
        if (!fresh.is_string()) return std::unexpected(AuthError{"weak_password", "Enter a new password.", 400, 0});
        if (auto s = core.users().set_password(p->id, fresh.str()); !s) return std::unexpected(s.error());
        auto revoked = core.sessions().revoke_all(p->id, p->session_hash);   // sign out everywhere else
        if (!revoked) return std::unexpected(internal_error(revoked.error()));
        log(core, app::LogLevel::info, std::format("auth: password changed for {}", p->id));
        return ok_json(Json::object({{"ok", Json(true)}, {"revoked", Json(static_cast<long long>(*revoked))}}));
    }());
}

HandlerResult settings_get(AuthCore& core, Context& ctx) {
    return api([&]() -> AuthResult<Reply> {
        AUTH_TRY(p, require(core, ctx, false, false));
        auto s = core.users().get_settings(p->id);
        if (!s) return std::unexpected(internal_error(s.error()));
        return ok_json(Json::object({{"settings", std::move(*s)}}));
    }());
}

HandlerResult settings_put(AuthCore& core, Context& ctx) {
    return api([&]() -> AuthResult<Reply> {
        AUTH_TRY(p, require(core, ctx, false, false));
        AUTH_TRY(data, read_json(ctx));
        const Json& inner = (*data)["settings"];
        const Json& patch = (inner.is_object() && data->size() == 1) ? inner : *data;
        AUTH_TRY(stored, core.users().put_settings(p->id, patch, true));
        return ok_json(Json::object({{"settings", std::move(*stored)}}));
    }());
}

HandlerResult admin_users(AuthCore& core, Context& ctx) {
    return api([&]() -> AuthResult<Reply> {
        if (auto s = server_only(core); !s) return std::unexpected(s.error());
        AUTH_TRY(p, require(core, ctx, true, true));
        const auto limit = py_int(ctx.query("limit").value_or("50"));
        const auto offset = py_int(ctx.query("offset").value_or("0"));
        if (!limit || !offset) return std::unexpected(AuthError{"bad_request", "limit and offset must be numbers.", 400, 0});
        auto list = core.users().list(ctx.query("q").value_or(""), *limit, *offset);
        if (!list) return std::unexpected(internal_error(list.error()));
        return ok_json(std::move(*list));
    }());
}

HandlerResult admin_user_create(AuthCore& core, Context& ctx) {
    return api([&]() -> AuthResult<Reply> {
        if (auto s = server_only(core); !s) return std::unexpected(s.error());
        AUTH_TRY(p, require(core, ctx, true, true));
        AUTH_TRY(data, read_json(ctx));
        const Json& password = (*data)["password"];
        if (!password.is_null() && !password.is_string()) return std::unexpected(AuthError{"bad_request", "password must be text.", 400, 0});
        Users::CreateOptions o;
        o.name = detail::json_str(*data, "name");
        o.role = (*data)["role"].truthy() ? (*data)["role"] : Json(nullptr);
        if (password.is_string() && !password.str().empty()) o.password = password.str();
        o.email_verified = true;
        AUTH_TRY(user, core.users().create((*data)["email"], o));
        Json out = Json::object({{"user", *user}});
        if (!o.password && core.config().auth.local_accounts) {
            AUTH_TRY(link, core.users().reset_password((*user)["id"].str(), p->id, 72));
            out.set("setup", setup_link(core, link->first, link->second));
        }
        log(core, app::LogLevel::info, std::format("auth: {} created account {} ({})", p->id, (*user)["id"].str(), (*user)["role"].str()));
        return ok_json(std::move(out), 201);
    }());
}

HandlerResult admin_user_update(AuthCore& core, Context& ctx) {
    return api([&]() -> AuthResult<Reply> {
        if (auto s = server_only(core); !s) return std::unexpected(s.error());
        const std::string user_id(ctx.path_param("user_id"));
        AUTH_TRY(p, require(core, ctx, true, true));
        AUTH_TRY(data, read_json(ctx));
        AUTH_TRY(target, target_user(core, user_id));
        static const std::set<std::string_view> kAllowed{"name", "role", "disabled", "quota_tokens_day", "quota_requests_min", "unlock", "email_verified"};
        std::set<std::string> unknown;
        for (const auto& [k, v] : data->members()) {
            if (!kAllowed.contains(k)) unknown.insert(detail::utf8_prefix(k, 40));
        }
        if (!unknown.empty()) {
            std::string list;
            for (const std::string& k : unknown) list += (list.empty() ? "" : ", ") + k;
            return std::unexpected(AuthError{"bad_request", "Unknown field: " + list + ".", 400, 0});
        }
        Json changes = *data;
        changes.erase("unlock");
        AUTH_TRY(user, core.users().update(user_id, changes));
        Json result = std::move(*user);
        if ((*data)["unlock"].is_bool() && (*data)["unlock"].bool_or(false)) {
            if (auto u = core.unlock(user_id); !u) return std::unexpected(internal_error(u.error()));
            auto again = core.users().get(user_id);
            if (!again) return std::unexpected(internal_error(again.error()));
            result = std::move(*again);
        }
        if (data->contains("role") || data->contains("disabled")) {
            log(core, app::LogLevel::info, std::format("auth: {} changed account {} (role={} disabled={})", p->id, user_id,
                                                       result["role"].str(), result["disabled"].bool_or(false) ? "True" : "False"));
        }
        return ok_json(Json::object({{"user", std::move(result)}}));
    }());
}

HandlerResult admin_user_delete(AuthCore& core, Context& ctx) {
    return api([&]() -> AuthResult<Reply> {
        if (auto s = server_only(core); !s) return std::unexpected(s.error());
        const std::string user_id(ctx.path_param("user_id"));
        AUTH_TRY(p, require(core, ctx, true, true));
        AUTH_TRY(target, target_user(core, user_id));
        if (auto d = core.users().remove(user_id); !d) return std::unexpected(d.error());
        log(core, app::LogLevel::info, std::format("auth: {} deleted account {}", p->id, user_id));
        return ok_json(Json::object({{"ok", Json(true)}}));
    }());
}

HandlerResult admin_user_reset(AuthCore& core, Context& ctx) {
    return api([&]() -> AuthResult<Reply> {
        if (auto s = server_only(core); !s) return std::unexpected(s.error());
        const std::string user_id(ctx.path_param("user_id"));
        AUTH_TRY(p, require(core, ctx, true, true));
        AUTH_TRY(data, read_json(ctx));
        AUTH_TRY(target, target_user(core, user_id));
        const bool clear_totp = (*data)["clear_totp"].is_bool() && (*data)["clear_totp"].bool_or(false);
        AUTH_TRY(link, core.users().reset_password(user_id, p->id, 24, clear_totp));
        if (auto u = core.unlock(user_id); !u) return std::unexpected(internal_error(u.error()));
        log(core, app::LogLevel::info, std::format("auth: {} reset the password of {}", p->id, user_id));
        return ok_json(setup_link(core, link->first, link->second));
    }());
}

HandlerResult admin_user_logout(AuthCore& core, Context& ctx) {
    return api([&]() -> AuthResult<Reply> {
        if (auto s = server_only(core); !s) return std::unexpected(s.error());
        const std::string user_id(ctx.path_param("user_id"));
        AUTH_TRY(p, require(core, ctx, true, true));
        AUTH_TRY(target, target_user(core, user_id));
        auto revoked = core.sessions().revoke_all(user_id, user_id == p->id ? std::optional<std::string_view>(p->session_hash) : std::nullopt);
        if (!revoked) return std::unexpected(internal_error(revoked.error()));
        return ok_json(Json::object({{"ok", Json(true)}, {"revoked", Json(static_cast<long long>(*revoked))}}));
    }());
}

#undef AUTH_TRY

}   // namespace

// ------------------------------------------------------------------------------------------------ registration
Status install(app::Routes& r, AuthCore& core) {
    AuthCore* c = &core;   // outlives the router (owned by Services)
    auto bind = [c](HandlerResult (*fn)(AuthCore&, Context&)) { return app::Handler([c, fn](Context& ctx) { return fn(*c, ctx); }); };
    for (Status s : {r.get("/login", bind(login_form)), r.post("/auth/login", bind(login)), r.post("/auth/logout", bind(logout)),
                     r.post("/auth/logout-all", bind(logout_all)), r.get("/api/me", bind(me)),
                     r.put("/api/me/password", bind(change_password)), r.get("/api/me/settings", bind(settings_get)),
                     r.put("/api/me/settings", bind(settings_put)), r.get("/api/admin/users", bind(admin_users)),
                     r.post("/api/admin/users", bind(admin_user_create)), r.put("/api/admin/users/{user_id}", bind(admin_user_update)),
                     r.del("/api/admin/users/{user_id}", bind(admin_user_delete)),
                     r.post("/api/admin/users/{user_id}/reset-password", bind(admin_user_reset)),
                     r.post("/api/admin/users/{user_id}/logout", bind(admin_user_logout))}) {
        if (!s) return s;
    }
    return {};
}

}   // namespace astrala::feat_auth::routes
