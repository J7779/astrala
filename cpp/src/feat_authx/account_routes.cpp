// Port of astrala/auth/routes.py: /auth/oidc/{id}/start, /auth/oidc/{id}/callback (GET and POST), /auth/invite/{token}
// (GET and POST), /auth/register (GET and POST), /api/me/totp (POST, DELETE), /api/me/keys (GET, POST, DELETE),
// /api/me/keys/{key_id} (DELETE), /api/admin/invitations (GET, POST, DELETE), /api/admin/invitations/{id} (DELETE).
//
// origin_guard (routes.py) is applied by the pipeline (ARCHITECTURE §4.2 step 4) to every unsafe cross-origin
// request before routing, as the sign-in package's routes rely on too.
#include "account_routes.hpp"

#include <algorithm>
#include <format>
#include <string>
#include <utility>

#include "astrala/crypto/bytes.hpp"
#include "astrala/crypto/totp.hpp"
#include "internal.hpp"   // feat_auth::detail
#include "pages.hpp"      // feat_auth::pages
#include "routes.hpp"     // feat_auth::routes (the sign-in package's shared helpers)

namespace astrala::feat_authx {

namespace fr = feat_auth::routes;
namespace detail = feat_auth::detail;
using app::Context;
using app::HandlerResult;
using app::RawReply;
using app::Reply;
using feat_auth::AuthCore;

namespace {

constexpr std::string_view kTooMany = "Too many attempts. Please wait and try again.";

AuthError not_found() { return AuthError{"not_found", "Not found.", 404, 0}; }

#define AX_TRY(var, expr)                                       \
    auto var = (expr);                                          \
    if (!var) return std::unexpected(std::move(var).error())

HandlerResult api(AuthResult<Reply> r) {
    if (!r) return fr::json_error(r.error());
    return std::move(*r);
}
AuthResult<Reply> ok_json(Json body, int status = 200) { return Reply{fr::json_reply(std::move(body), status)}; }

AuthStatus server_only(const AuthCore& core) {
    if (!core.config().is_server()) return std::unexpected(not_found());
    return {};
}

std::string ascii_lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

std::string kind_of(const Context& ctx) {
    return ascii_lower(ctx.header("content-type").value_or("")).find("json") != std::string::npos ? "json" : "form";
}

// routes.throttle: limiter.hit(_bucket(kind, client_ip or "?"), limit, window).
AuthStatus throttle(AuthCore& core, const Context& ctx, std::string_view kind, std::int64_t limit, double window_s) {
    const std::string_view ip = ctx.client_ip();
    const auto [allowed, wait] = core.limiter().hit(feat_auth::rate_bucket(kind, ip.empty() ? std::string_view("?") : ip), limit, window_s);
    if (!allowed) return std::unexpected(AuthError{"rate_limited", std::string(kTooMany), 429, wait});
    return {};
}

// One implementation of each: the sign-in package's public routes::reauthenticate and routes::start_session.
using fr::reauthenticate;

// service.start_session (fr::start_session) without keeping the new session's secrets here.
bool start_session(AuthCore& core, const Context& ctx, fr::HeaderList& headers, std::string_view user_id) {
    auto created = fr::start_session(core, ctx, headers, user_id);
    if (!created) return false;
    crypto::secure_wipe(created->raw);
    crypto::secure_wipe(created->csrf);
    return true;
}

fr::HeaderList* headers_of(Reply& r) {
    if (auto* j = std::get_if<app::JsonReply>(&r)) return &j->headers;
    if (auto* raw = std::get_if<RawReply>(&r)) return &raw->headers;
    return nullptr;
}

Reply page_error(AuthCore& core, Context& ctx, int status, std::optional<std::string_view> message = std::nullopt,
                 std::optional<std::string_view> title = std::nullopt, std::string_view action_url = "/",
                 std::string_view action_label = "Back to start") {
    const textlib::Templates* t = core.templates();
    if (t == nullptr) return fr::internal_reply();
    return fr::page(core, ctx, status,
                    feat_auth::pages::render_error(*t, core.config().branding, ctx.csp_nonce(), status, message, title, action_url, action_label),
                    {});
}

Reply bad_link(AuthCore& core, Context& ctx) {
    return page_error(core, ctx, 404, "This link is invalid or has expired. Ask for a new one.", "Link not valid", "/login", "Go to sign in");
}

// routes.account_form: invite.html.
Reply account_form(AuthCore& core, Context& ctx, int status, const AccountForm& f) {
    const textlib::Templates* t = core.templates();
    if (t == nullptr) return fr::internal_reply();
    fr::HeaderList headers;
    const auto& b = core.config().branding;
    const std::string heading = f.mode == "invite" ? "Set up your account" : f.mode == "reset" ? "Choose a new password" : "Create an account";
    const std::string submit = f.mode == "reset" ? "Save password" : "Create account";
    Json v = Json::object({{"app_name", Json(b.app_name.empty() ? std::string("Astrala") : b.app_name)},
                           {"logo", Json(b.logo)},
                           {"accent", Json(b.accent)},
                           {"on_accent", Json(b.accent.empty() ? std::string() : feat_auth::pages::on_accent(b.accent))},
                           {"nonce", Json(ctx.csp_nonce())},
                           {"title", Json("")}});
    v.set("mode", Json(f.mode));
    v.set("action", Json(f.action));
    v.set("heading", Json(heading));
    v.set("submit", Json(submit));
    v.set("email", Json(f.email));
    v.set("email_fixed", Json(f.email_fixed));
    v.set("name", Json(detail::utf8_prefix(f.name, feat_auth::kMaxNameChars)));
    v.set("error", f.error ? Json(*f.error) : Json(nullptr));
    v.set("min_length", Json(core.config().auth.password_min_length));
    v.set("form_token", Json(fr::form_token(core, ctx, headers)));
    return fr::page(core, ctx, status, t->render("invite.html", v), std::move(headers));
}

std::string sso_error_url(std::string_view code) { return "/login?error=" + detail::quote_all(feat_auth::public_sso_code(code)); }

// ------------------------------------------------------------------------------------------------ single sign-on
HandlerResult oidc_start(AuthCore& core, OIDC& oidc, Context& ctx) {
    if (!core.config().is_server()) return page_error(core, ctx, 404);
    const std::string provider_id(ctx.path_param("provider_id"));
    auto attempt = [&]() -> AuthResult<std::pair<std::pair<std::string, std::string>, bool>> {
        if (auto t = throttle(core, ctx, "oidc-start", 30, 60); !t) return std::unexpected(t.error());
        AX_TRY(started, oidc.start(provider_id, feat_auth::safe_next(ctx.query("next"))));
        AX_TRY(mode, oidc.response_mode(provider_id));
        return std::pair{std::move(*started), *mode == "form_post"};
    };
    auto r = attempt();
    if (!r) {
        const AuthError& e = r.error();
        if (e.code == "internal") return fr::internal_reply();
        if (e.status == 404) return page_error(core, ctx, 404);
        if (e.status == 429) return page_error(core, ctx, 429);
        fr::log(core, app::LogLevel::warning, std::format("auth: single sign-on could not start ({})", e.code));
        return fr::redirect(sso_error_url(e.code), 303);
    }
    auto& [started, form_post] = *r;
    RawReply out = fr::redirect(started.first, 302);
    fr::set_cookie(out.headers, core, ctx, feat_auth::kOidcCookie, started.second, static_cast<std::int64_t>(kStateTtlS),
                   form_post ? "none" : "lax");
    crypto::secure_wipe(started.second);
    out.headers.emplace_back("Referrer-Policy", "no-referrer");
    return out;
}

HandlerResult oidc_finish(AuthCore& core, OIDC& oidc, Context& ctx, const std::string& provider_id, const OIDC::CallbackParams& params) {
    const auto cookie = ctx.cookie(core.cookie_name(ctx.is_https(), feat_auth::kOidcCookie));
    auto r = oidc.callback(provider_id, params, cookie);
    if (!r) {
        const AuthError& e = r.error();
        fr::log(core, app::LogLevel::warning, std::format("auth: single sign-on failed ({}) via {} from {}", e.code,
                                                          feat_auth::loggable(provider_id), ctx.client_ip()));
        if (e.code == "internal") return fr::internal_reply();
        if (e.status == 404) return page_error(core, ctx, 404);
        RawReply out = fr::redirect(sso_error_url(e.code), 303);
        fr::clear_cookie(out.headers, feat_auth::kOidcCookie);
        return out;
    }
    RawReply out = fr::redirect(feat_auth::safe_next(r->second), 303);
    fr::clear_cookie(out.headers, feat_auth::kOidcCookie);
    if (!start_session(core, ctx, out.headers, r->first["id"].str())) return fr::internal_reply();
    return out;
}

HandlerResult oidc_callback(AuthCore& core, OIDC& oidc, Context& ctx) {
    if (!core.config().is_server()) return page_error(core, ctx, 404);
    OIDC::CallbackParams params;
    auto q = [&](std::string_view k) -> std::optional<std::string> {
        if (auto v = ctx.query(k)) return std::string(*v);
        return std::nullopt;
    };
    params.state = q("state");
    params.code = q("code");
    params.error = q("error");
    params.user = q("user");
    return oidc_finish(core, oidc, ctx, std::string(ctx.path_param("provider_id")), params);
}

bool known_error_status(int s) { return s == 400 || s == 401 || s == 403 || s == 404 || s == 405 || s == 413 || s == 429 || s == 500 || s == 502; }

HandlerResult oidc_callback_post(AuthCore& core, OIDC& oidc, Context& ctx) {
    // response_mode=form_post (Sign in with Apple): the provider's page posts the result here.
    if (!core.config().is_server()) return page_error(core, ctx, 404);
    const std::string provider_id(ctx.path_param("provider_id"));
    auto mode = oidc.response_mode(provider_id);
    if (!mode) {
        if (mode.error().code == "internal") return fr::internal_reply();
        return page_error(core, ctx, known_error_status(mode.error().status) ? mode.error().status : 400);
    }
    if (*mode != "form_post") return page_error(core, ctx, 405);
    auto body = fr::read_body(ctx);
    if (!body) return page_error(core, ctx, known_error_status(body.error().status) ? body.error().status : 400);
    if (body->kind != "form") return page_error(core, ctx, 400);
    OIDC::CallbackParams params;
    auto f = [&](std::string_view k) -> std::optional<std::string> {
        if (const Json* v = body->data.find(k); v != nullptr && v->is_string()) return v->str();
        return std::nullopt;
    };
    params.state = f("state");
    params.code = f("code");
    params.error = f("error");
    params.user = f("user");
    return oidc_finish(core, oidc, ctx, provider_id, params);
}

// ------------------------------------------------------------------------------------------------ invitation / register
std::string invite_action(std::string_view token) { return "/auth/invite/" + detail::quote_all(token); }

HandlerResult invite_form(AuthCore& core, Context& ctx) {
    if (!core.config().is_server()) return page_error(core, ctx, 404);
    const std::string token(ctx.path_param("token"));
    auto info = core.users().get_invitation(token);
    if (!info) return fr::internal_reply();
    if (info->is_null()) {
        if (!throttle(core, ctx, "invite-miss", 30, 300)) return page_error(core, ctx, 429);
        return bad_link(core, ctx);
    }
    AccountForm f;
    f.mode = (*info)["kind"].str();
    f.action = invite_action(token);
    f.email = (*info)["email"].is_string() ? (*info)["email"].str() : std::string();
    f.email_fixed = (*info)["email"].truthy();
    return account_form(core, ctx, 200, f);
}

HandlerResult invite_accept(AuthCore& core, Context& ctx) {
    if (!core.config().is_server()) return page_error(core, ctx, 404);
    const std::string token(ctx.path_param("token"));
    std::string kind = kind_of(ctx);
    Json data = Json::object();
    Json info;   // null until the invitation is known
    auto attempt = [&]() -> AuthResult<Json> {
        AX_TRY(body, fr::read_body(ctx));
        data = std::move(body->data);
        kind = body->kind;
        auto found = core.users().get_invitation(token);
        if (!found) return std::unexpected(feat_auth::internal_error(found.error()));
        info = std::move(*found);
        if (info.is_null()) {
            if (auto t = throttle(core, ctx, "invite-miss", 30, 300); !t) return std::unexpected(t.error());
            return std::unexpected(AuthError{"invalid_invitation", "This link is invalid or has expired.", 404, 0});
        }
        if (kind == "form") {
            if (!fr::check_form_token(core, ctx, data["form_token"])) {
                return std::unexpected(AuthError{"form_expired", "This page has expired. Please try again.", 403, 0});
            }
            if (detail::json_str(data, "password") != detail::json_str(data, "confirm")) {
                return std::unexpected(AuthError{"password_mismatch", "The two passwords do not match.", 400, 0});
            }
        }
        const std::string email = detail::json_str(data, "email");
        return core.users().accept_invitation(token, detail::json_str(data, "name"), detail::json_str(data, "password"),
                                              email.empty() ? std::nullopt : std::optional<std::string_view>(email));
    };
    auto user = attempt();
    if (!user) {
        const AuthError& e = user.error();
        if (kind == "json") return fr::json_error(e);
        if (e.code == "internal") return fr::internal_reply();
        if (info.is_null() || e.code == "invalid_invitation") return e.status == 429 ? page_error(core, ctx, 429) : bad_link(core, ctx);
        AccountForm f;
        f.mode = info["kind"].str();
        f.action = invite_action(token);
        f.email = info["email"].truthy() ? info["email"].str() : detail::json_str(data, "email");
        f.email_fixed = info["email"].truthy();
        f.name = detail::json_str(data, "name");
        f.error = e.message;
        const int status = (e.status == 400 || e.status == 403 || e.status == 409) ? e.status : 400;
        return account_form(core, ctx, status, f);
    }
    const std::string uid = (*user)["id"].str();
    fr::log(core, app::LogLevel::info, std::format("auth: {} link used for account {}", info["kind"].str(), uid));
    if (info["kind"].str() == "reset") {
        // No automatic sign-in after a reset: a second factor, if any, must still be passed.
        (void)core.unlock(uid);
        if (kind == "json") return fr::json_reply(Json::object({{"ok", Json(true)}, {"next", Json("/login")}}));
        return fr::redirect("/login?notice=password_set", 303);
    }
    Reply out = kind == "json" ? Reply{fr::json_reply(Json::object({{"ok", Json(true)}, {"next", Json("/")}, {"user", *user}}))}
                               : Reply{fr::redirect("/", 303)};
    if (!start_session(core, ctx, *headers_of(out), uid)) return fr::internal_reply();
    return out;
}

bool registration_open(const AuthCore& core) {
    const auto& c = core.config();
    return c.is_server() && c.auth.registration == "open" && c.auth.local_accounts;
}

HandlerResult register_form(AuthCore& core, Context& ctx) {
    if (!registration_open(core)) return page_error(core, ctx, 404);
    if (ctx.principal() != nullptr) return fr::redirect("/", 303);
    AccountForm f;
    f.mode = "register";
    f.action = "/auth/register";
    return account_form(core, ctx, 200, f);
}

HandlerResult register_post(AuthCore& core, Context& ctx) {
    if (!registration_open(core)) return page_error(core, ctx, 404);
    std::string kind = kind_of(ctx);
    Json data = Json::object();
    auto attempt = [&]() -> AuthResult<Json> {
        AX_TRY(body, fr::read_body(ctx));
        data = std::move(body->data);
        kind = body->kind;
        if (kind == "form") {
            if (!fr::check_form_token(core, ctx, data["form_token"])) {
                return std::unexpected(AuthError{"form_expired", "This page has expired. Please try again.", 403, 0});
            }
            if (detail::json_str(data, "password") != detail::json_str(data, "confirm")) {
                return std::unexpected(AuthError{"password_mismatch", "The two passwords do not match.", 400, 0});
            }
        }
        if (auto t = throttle(core, ctx, "register", 10, 3600); !t) return std::unexpected(t.error());
        const std::string password = detail::json_str(data, "password");
        if (password.empty()) return std::unexpected(AuthError{"weak_password", "Enter a password.", 400, 0});
        // Self-registered addresses are NOT verified: no admin_emails promotion, no SSO linking.
        feat_auth::Users::CreateOptions o;
        o.name = detail::json_str(data, "name");
        o.password = password;
        o.email_verified = false;
        return core.users().create(Json(detail::json_str(data, "email")), o);
    };
    auto user = attempt();
    if (!user) {
        const AuthError& e = user.error();
        if (kind == "json") return fr::json_error(e);
        if (e.code == "internal") return fr::internal_reply();
        if (e.status == 429) return page_error(core, ctx, 429);
        AccountForm f;
        f.mode = "register";
        f.action = "/auth/register";
        f.email = detail::json_str(data, "email");
        f.name = detail::json_str(data, "name");
        f.error = e.message;
        const int status = (e.status == 400 || e.status == 403 || e.status == 409) ? e.status : 400;
        return account_form(core, ctx, status, f);
    }
    const std::string uid = (*user)["id"].str();
    fr::log(core, app::LogLevel::info, std::format("auth: account {} self-registered", uid));
    Reply out = kind == "json" ? Reply{fr::json_reply(Json::object({{"ok", Json(true)}, {"next", Json("/")}, {"user", *user}}))}
                               : Reply{fr::redirect("/", 303)};
    if (!start_session(core, ctx, *headers_of(out), uid)) return fr::internal_reply();
    return out;
}

// ------------------------------------------------------------------------------------------------ me: TOTP, keys
bool secret_shape(std::string_view s) noexcept {   // ^[A-Z2-7]{16,64}$
    if (s.size() < 16 || s.size() > 64) return false;
    return std::ranges::all_of(s, [](char c) { return (c >= 'A' && c <= 'Z') || (c >= '2' && c <= '7'); });
}

HandlerResult totp_enable(AuthCore& core, Context& ctx) {
    return api([&]() -> AuthResult<Reply> {
        if (auto s = server_only(core); !s) return std::unexpected(s.error());
        if (!core.config().auth.totp) return std::unexpected(not_found());
        AX_TRY(p, fr::require(core, ctx, false, true));
        AX_TRY(data, fr::read_json(ctx));
        auto row = core.users().row(p->id);
        if (!row) return std::unexpected(feat_auth::internal_error(row.error()));
        if (!*row) return std::unexpected(AuthError{"unauthorized", "Sign in to continue.", 401, 0});
        if ((*row)->truthy("totp_secret")) {
            return std::unexpected(AuthError{"totp_enabled", "An authenticator is already set up. Remove it first.", 409, 0});
        }
        if (!data->contains("code")) {   // step 1: a fresh secret, nothing stored yet
            auto secret = crypto::totp_new_secret();
            if (!secret) return std::unexpected(feat_auth::internal_error(secret.error()));
            std::string account((*row)->text_or("email", ""));
            if (account.empty()) account = p->id;
            const std::string uri = crypto::totp_uri(*secret, account, core.config().branding.app_name);
            return ok_json(Json::object({{"secret", Json(*secret)}, {"uri", Json(uri)}}));
        }
        // "".join(secret.split()).upper()  (ASCII whitespace and case; see the status file)
        std::string secret;
        for (char c : detail::json_str(*data, "secret")) {
            if (c == ' ' || (c >= '\t' && c <= '\r') || c == '\x1c' || c == '\x1d' || c == '\x1e' || c == '\x1f') continue;
            secret.push_back((c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : c);
        }
        if (!secret_shape(secret)) return std::unexpected(AuthError{"bad_request", "Start the authenticator setup again.", 400, 0});
        if (auto r = reauthenticate(core, *p, *data); !r) return std::unexpected(r.error());
        const auto step = crypto::totp_match_step(secret, detail::json_str(*data, "code"), 1, core.now());
        if (!step) {
            return std::unexpected(AuthError{"invalid_totp", "That code is not right. Check the time on your device and try again.", 400, 0});
        }
        (void)core.limiter().hit(std::format("totp-used:{}:{}", p->id, *step), 1, feat_auth::kTotpReplayWindowS);
        if (auto s = core.users().set_totp(p->id, secret); !s) return std::unexpected(feat_auth::internal_error(s.error()));
        crypto::secure_wipe(secret);
        (void)core.sessions().revoke_all(p->id, p->session_hash);
        fr::log(core, app::LogLevel::info, std::format("auth: authenticator enabled for {}", p->id));
        return ok_json(Json::object({{"ok", Json(true)}, {"totp_enabled", Json(true)}}));
    }());
}

HandlerResult totp_disable(AuthCore& core, Context& ctx) {
    return api([&]() -> AuthResult<Reply> {
        if (auto s = server_only(core); !s) return std::unexpected(s.error());
        AX_TRY(p, fr::require(core, ctx, false, true));
        AX_TRY(data, fr::read_json(ctx));
        auto row = core.users().row(p->id);
        if (!row) return std::unexpected(feat_auth::internal_error(row.error()));
        const Json off = Json::object({{"ok", Json(true)}, {"totp_enabled", Json(false)}});
        if (!*row || !(*row)->truthy("totp_secret")) return ok_json(off);
        if (auto r = reauthenticate(core, *p, *data); !r) return std::unexpected(r.error());
        if (auto s = core.users().set_totp(p->id, std::nullopt); !s) return std::unexpected(feat_auth::internal_error(s.error()));
        fr::log(core, app::LogLevel::info, std::format("auth: authenticator removed for {}", p->id));
        return ok_json(off);
    }());
}

HandlerResult keys_list(AuthCore& core, Context& ctx) {
    return api([&]() -> AuthResult<Reply> {
        if (auto s = server_only(core); !s) return std::unexpected(s.error());
        AX_TRY(p, fr::require(core, ctx, false, false));
        auto keys = core.users().list_api_keys(p->id);
        if (!keys) return std::unexpected(feat_auth::internal_error(keys.error()));
        return ok_json(Json::object({{"keys", std::move(*keys)}}));
    }());
}

HandlerResult keys_create(AuthCore& core, Context& ctx) {
    return api([&]() -> AuthResult<Reply> {
        if (auto s = server_only(core); !s) return std::unexpected(s.error());
        AX_TRY(p, fr::require(core, ctx, false, true));
        AX_TRY(data, fr::read_json(ctx));
        const Json* expires = data->find("expires_days");
        AX_TRY(made, core.users().create_api_key(p->id, Json(detail::json_str(*data, "name")), expires ? *expires : Json(), Json()));
        auto& [raw, info] = *made;
        fr::log(core, app::LogLevel::info, std::format("auth: API key {} created for {}", info["id"].str(), p->id));
        // `key` is shown exactly once; only its hash is stored.
        Json out = Json::object({{"key", Json(raw)}});
        for (const auto& [k, v] : info.members()) out.set(k, v);
        crypto::secure_wipe(raw);
        return ok_json(std::move(out), 201);
    }());
}

AuthResult<Reply> keys_delete_id(AuthCore& core, Context& ctx, std::string_view key_id) {
    if (auto s = server_only(core); !s) return std::unexpected(s.error());
    AX_TRY(p, fr::require(core, ctx, false, true));
    if (!key_id.empty()) {
        auto gone = core.users().revoke_api_key(p->id, key_id);
        if (!gone) return std::unexpected(feat_auth::internal_error(gone.error()));
        if (*gone) return ok_json(Json::object({{"ok", Json(true)}}));
    }
    return std::unexpected(AuthError{"not_found", "No such API key.", 404, 0});
}

HandlerResult keys_delete(AuthCore& core, Context& ctx) { return api(keys_delete_id(core, ctx, ctx.path_param("key_id"))); }
HandlerResult keys_delete_query(AuthCore& core, Context& ctx) { return api(keys_delete_id(core, ctx, ctx.query("id").value_or(""))); }

// ------------------------------------------------------------------------------------------------ admin: invitations
HandlerResult admin_invitations(AuthCore& core, Context& ctx) {
    return api([&]() -> AuthResult<Reply> {
        if (auto s = server_only(core); !s) return std::unexpected(s.error());
        AX_TRY(p, fr::require(core, ctx, true, true));
        auto list = core.users().list_invitations(ctx.query("all").value_or("") == "1");
        if (!list) return std::unexpected(feat_auth::internal_error(list.error()));
        return ok_json(Json::object({{"invitations", std::move(*list)}}));
    }());
}

HandlerResult admin_invitation_create(AuthCore& core, Context& ctx) {
    return api([&]() -> AuthResult<Reply> {
        if (auto s = server_only(core); !s) return std::unexpected(s.error());
        AX_TRY(p, fr::require(core, ctx, true, true));
        AX_TRY(data, fr::read_json(ctx));
        const Json& email = (*data)["email"];
        if (!email.is_null() && !email.is_string()) return std::unexpected(AuthError{"invalid_email", "Enter a valid email address.", 400, 0});
        const Json role = (*data)["role"].truthy() ? (*data)["role"] : Json();
        const Json* ttl = data->find("ttl_hours");
        AX_TRY(made, core.users().create_invitation(email.truthy() ? email : Json(), role, p->id, ttl ? *ttl : Json(72)));
        auto& [raw, info] = *made;
        fr::log(core, app::LogLevel::info, std::format("auth: {} created an invitation ({})", p->id, info["role"].str()));
        const std::string path = "/auth/invite/" + raw;
        Json out = Json::object({{"invitation", info}, {"token", Json(raw)}, {"url", Json(core.link(path))}, {"path", Json(path)},
                                 {"expires", info["expires"]}});
        crypto::secure_wipe(raw);
        return ok_json(std::move(out), 201);
    }());
}

AuthResult<Reply> invitation_delete_id(AuthCore& core, Context& ctx, std::string_view invitation_id) {
    if (auto s = server_only(core); !s) return std::unexpected(s.error());
    AX_TRY(p, fr::require(core, ctx, true, true));
    if (!invitation_id.empty()) {
        auto gone = core.users().revoke_invitation(invitation_id);
        if (!gone) return std::unexpected(feat_auth::internal_error(gone.error()));
        if (*gone) return ok_json(Json::object({{"ok", Json(true)}}));
    }
    return std::unexpected(AuthError{"not_found", "No such invitation.", 404, 0});
}

HandlerResult admin_invitation_delete(AuthCore& core, Context& ctx) {
    return api(invitation_delete_id(core, ctx, ctx.path_param("invitation_id")));
}
HandlerResult admin_invitation_delete_query(AuthCore& core, Context& ctx) {
    return api(invitation_delete_id(core, ctx, ctx.query("id").value_or("")));
}

#undef AX_TRY

}   // namespace

Status install_routes(app::Routes& r, AuthCore& core, OIDC& oidc) {
    AuthCore* c = &core;
    OIDC* o = &oidc;
    auto bind = [c](HandlerResult (*fn)(AuthCore&, Context&)) { return app::Handler([c, fn](Context& ctx) { return fn(*c, ctx); }); };
    auto bind_o = [c, o](HandlerResult (*fn)(AuthCore&, OIDC&, Context&)) {
        return app::Handler([c, o, fn](Context& ctx) { return fn(*c, *o, ctx); });
    };
    for (Status s : {r.get("/auth/oidc/{provider_id}/start", bind_o(oidc_start)),
                     r.get("/auth/oidc/{provider_id}/callback", bind_o(oidc_callback)),
                     r.post("/auth/oidc/{provider_id}/callback", bind_o(oidc_callback_post)),
                     r.get("/auth/invite/{token}", bind(invite_form)), r.post("/auth/invite/{token}", bind(invite_accept)),
                     r.get("/auth/register", bind(register_form)), r.post("/auth/register", bind(register_post)),
                     r.post("/api/me/totp", bind(totp_enable)), r.del("/api/me/totp", bind(totp_disable)),
                     r.get("/api/me/keys", bind(keys_list)), r.post("/api/me/keys", bind(keys_create)),
                     r.del("/api/me/keys/{key_id}", bind(keys_delete)), r.del("/api/me/keys", bind(keys_delete_query)),
                     r.get("/api/admin/invitations", bind(admin_invitations)),
                     r.post("/api/admin/invitations", bind(admin_invitation_create)),
                     r.del("/api/admin/invitations/{invitation_id}", bind(admin_invitation_delete)),
                     r.del("/api/admin/invitations", bind(admin_invitation_delete_query))}) {
        if (!s) return s;
    }
    return {};
}

}   // namespace astrala::feat_authx
