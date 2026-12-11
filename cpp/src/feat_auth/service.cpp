// Port of astrala/auth/service.py (AuthService) and server.py _create_admin / _credential_checks_out.
#include <algorithm>
#include <array>
#include <chrono>
#include <format>
#include <set>
#include <string>
#include <string_view>
#include <utility>

#include "astrala/app/context.hpp"
#include "astrala/crypto/bytes.hpp"
#include "astrala/crypto/totp.hpp"
#include "astrala/feat_auth/auth.hpp"
#include "internal.hpp"

namespace astrala::feat_auth {

namespace {

constexpr std::string_view kTooMany = "Too many attempts. Please wait and try again.";
constexpr std::string_view kBadLogin = "Incorrect email or password.";

double system_now() {
    return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
}

std::optional<app::Role> role_of(std::string_view s) noexcept {
    if (s == "user") return app::Role::user;
    if (s == "builder") return app::Role::builder;
    if (s == "admin") return app::Role::admin;
    return std::nullopt;
}

std::string_view role_text(app::Role r) noexcept {
    switch (r) {
        case app::Role::admin: return "admin";
        case app::Role::builder: return "builder";
        case app::Role::user: return "user";
        case app::Role::public_: break;
    }
    return "public";
}

std::string_view via_text(app::Via v) noexcept {
    switch (v) {
        case app::Via::local: return "local";
        case app::Via::session: return "session";
        case app::Via::api_key: return "api_key";
        case app::Via::web_key: return "web_key";
        case app::Via::run: return "run";
    }
    return "local";
}

// Python str.strip() of a header value decoded as Latin-1 (what Starlette hands the app), kept as bytes.
std::string_view header_strip(std::string_view s) noexcept {
    auto space = [](char c) {
        const auto b = static_cast<unsigned char>(c);
        return (b >= 0x09 && b <= 0x0D) || (b >= 0x1C && b <= 0x20) || b == 0x85 || b == 0xA0;
    };
    while (!s.empty() && space(s.front())) s.remove_prefix(1);
    while (!s.empty() && space(s.back())) s.remove_suffix(1);
    return s;
}

bool ieq(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        char x = a[i], y = b[i];
        if (x >= 'A' && x <= 'Z') x = static_cast<char>(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z') y = static_cast<char>(y - 'A' + 'a');
        if (x != y) return false;
    }
    return true;
}

bool safe_method(std::string_view m) noexcept { return ieq(m, "GET") || ieq(m, "HEAD") || ieq(m, "OPTIONS"); }

// ^/auth/(invite/[^/]+|oidc/[^/]+/callback)$
bool csrf_exempt(std::string_view path) noexcept {
    if (path == "/auth/login" || path == "/auth/register") return true;
    if (path.starts_with("/auth/invite/")) {
        const std::string_view rest = path.substr(13);
        return !rest.empty() && rest.find('/') == std::string_view::npos;
    }
    if (path.starts_with("/auth/oidc/") && path.ends_with("/callback")) {
        const std::string_view mid = path.substr(11, path.size() - 11 - 9);
        return path.size() > 11 + 9 && !mid.empty() && mid.find('/') == std::string_view::npos;
    }
    return false;
}

app::KeyScope scope_from(const Json& info) {
    app::KeyScope k;
    k.key_id = info["id"].str();
    for (const Json& s : info["surfaces"].items()) k.surfaces.push_back(s.str());
    for (const Json& m : info["models"].items()) k.models.push_back(m.str());
    if (info["rpm"].is_int()) k.requests_per_minute = info["rpm"].int_or(0);
    if (info["tokens_day"].is_int()) k.tokens_per_day = info["tokens_day"].int_or(0);
    return k;
}

}   // namespace

AuthCore::AuthCore(Key, const app::Config& cfg, db::Database& db, Options options)
    : cfg_(cfg), db_(db), clock_(options.clock ? std::move(options.clock) : ClockFn(system_now)) {
    users_ = std::make_unique<Users>(db_, cfg_, clock_, options.scrypt);
    sessions_ = std::make_unique<Sessions>(db_, cfg_.auth, clock_, options.max_sessions_per_user);
    limiter_ = std::make_unique<RateLimiter>(db_, clock_);
    users_->add_account_off([this](std::string_view id, bool deleted) { if (deleted) account_deleted(id); });   // WP-01: AuthService::on_account_deleted
}

Result<std::unique_ptr<AuthCore>> AuthCore::create(const app::Config& cfg, db::Database& db, Options options) {
    auto core = std::make_unique<AuthCore>(Key{}, cfg, db, std::move(options));
    if (auto s = ensure_schema(db); !s) return std::unexpected(s.error());
    if (auto o = ensure_owner(db, core->clock_()); !o) return std::unexpected(o.error());
    return core;
}

// ------------------------------------------------------------------------------------------------ request facts
bool AuthCore::cookie_secure(bool request_is_https) const noexcept {
    const std::string& setting = cfg_.auth.cookie_secure;
    if (setting == "true") return true;
    if (setting == "false") return false;
    if (request_is_https) return true;
    const std::string& url = cfg_.server.public_url;
    return url.size() >= 8 && ieq(std::string_view(url).substr(0, 8), "https://");
}

std::string AuthCore::cookie_name(bool request_is_https, std::string_view base) const {
    return cookie_secure(request_is_https) ? std::string(kHostPrefix) + std::string(base) : std::string(base);
}

bool AuthCore::is_public_path(std::string_view path) const noexcept {
    return path == "/login" || path == "/auth/login" || path == "/auth/logout" || path == "/auth/register" ||
           path == "/favicon.ico" || path.starts_with("/auth/oidc/") || path.starts_with("/auth/invite/") || path.starts_with("/static/");
}

std::string AuthCore::link(std::string_view path) const {
    std::string_view base = cfg_.server.public_url;
    while (!base.empty() && base.back() == '/') base.remove_suffix(1);
    return base.empty() ? std::string(path) : std::string(base) + std::string(path);
}

// ------------------------------------------------------------------------------------------------ authentication
std::optional<app::Principal> AuthCore::principal_from(const db::Row& user, app::Via via) const {
    const auto role = role_of(user.text_or("role", ""));
    if (!role) return std::nullopt;   // an unknown role never passes any check: treated as not signed in
    app::Principal p;
    p.id = std::string(user.text_or("id", ""));
    p.email = std::string(user.text_or("email", ""));
    p.name = user.truthy("name") ? std::string(user.text_or("name", "")) : std::string();
    p.role = *role;
    p.via = via;
    return p;
}

Result<std::optional<app::Principal>> AuthCore::principal_for_session(std::optional<std::string_view> raw, bool passive) {
    using Out = std::optional<app::Principal>;
    auto session = sessions_->get(raw, !passive);
    if (!session) return std::unexpected(session.error());
    if (!*session) return Out{};
    auto user = users_->row((*session)->user_id);
    if (!user) return std::unexpected(user.error());
    if (!*user || (*user)->truthy("disabled")) {
        (void)sessions_->revoke_hash((*session)->id_hash);
        return Out{};
    }
    auto p = principal_from(**user, app::Via::session);
    if (p) p->session_hash = (*session)->id_hash;
    return p;
}

Result<std::optional<app::Principal>> AuthCore::principal_for_headers(std::optional<std::string_view> authorization,
                                                                      std::optional<std::string_view> x_api_key,
                                                                      std::optional<std::string_view> session_cookie, bool passive) {
    using Out = std::optional<app::Principal>;
    const std::string_view auth_value = authorization.value_or("");
    const auto space = auth_value.find(' ');
    const std::string_view scheme = auth_value.substr(0, space);
    std::string_view credential = space == std::string_view::npos ? std::string_view() : header_strip(auth_value.substr(space + 1));
    if (!(ieq(scheme, "bearer") && credential.starts_with(kApiKeyPrefix))) credential = {};
    const std::string_view x_key = header_strip(x_api_key.value_or(""));
    if (!cfg_.is_server()) {
        const std::string_view raw = !credential.empty() ? credential : (x_key.starts_with(kApiKeyPrefix) ? x_key : std::string_view());
        if (raw.empty()) {
            app::Principal owner;
            owner.id = std::string(kOwnerId);
            owner.name = "Owner";
            owner.role = app::Role::admin;
            owner.via = app::Via::local;
            return Out{std::move(owner)};
        }
        auto found = users_->find_api_key(raw);
        if (!found) return std::unexpected(found.error());
        if (!*found || (*found)->first["user_id"].str() != kOwnerId) return Out{};
        app::Principal p;
        p.id = std::string(kOwnerId);
        p.name = "Owner";
        p.role = app::Role::admin;
        p.via = app::Via::api_key;
        p.key = scope_from((*found)->first);
        return Out{std::move(p)};
    }
    if (credential.empty() && !x_key.empty()) {
        credential = x_key;
        if (!x_key.starts_with(kApiKeyPrefix)) return Out{};   // an x-api-key that is not a personal key never falls back
    }
    if (!credential.empty()) {
        auto found = users_->find_api_key(credential);
        if (!found) return std::unexpected(found.error());
        if (!*found) return Out{};                              // a bad key never falls back to the cookie
        auto p = principal_from((*found)->second, app::Via::api_key);
        if (p) p->key = scope_from((*found)->first);
        return p;
    }
    return principal_for_session(session_cookie, passive);
}

Result<std::optional<app::Principal>> AuthCore::authenticate(const app::Context& ctx) {
    const bool https = ctx.is_https();
    return principal_for_headers(ctx.header("authorization"), ctx.header("x-api-key"), ctx.cookie(cookie_name(https)),
                                 idle_header_is_passive(ctx.header(kIdleHeader)));
}

Result<std::optional<app::Principal>> AuthCore::refresh(const app::Principal& principal) {
    using Out = std::optional<app::Principal>;
    const double now = clock_();
    // A key principal: the key must still be there, enabled, unexpired and the caller's.
    std::optional<app::KeyScope> scope;
    if (principal.via == app::Via::api_key) {
        if (!principal.key || principal.key->key_id.empty()) return Out{};
        auto info = users_->get_api_key(principal.key->key_id);
        if (!info) return std::unexpected(info.error());
        if (!info->is_object() || (*info)["disabled"].truthy() || (*info)["user_id"].str() != principal.id) return Out{};
        if (const Json& exp = (*info)["expires"]; exp.is_number() && exp.double_or(0) <= now) return Out{};
        scope = scope_from(*info);
    }
    if (!cfg_.is_server()) {   // local mode: only the owner exists
        if (principal.id != kOwnerId) return Out{};
        if (principal.via != app::Via::local && principal.via != app::Via::run && principal.via != app::Via::api_key) return Out{};
        app::Principal p = principal;
        if (scope) p.key = std::move(scope);
        return Out{std::move(p)};
    }
    if (principal.via != app::Via::session && principal.via != app::Via::run && principal.via != app::Via::api_key) return Out{};
    auto user = users_->row(principal.id);
    if (!user) return std::unexpected(user.error());
    if (!*user || (*user)->truthy("disabled")) return Out{};
    auto p = principal_from(**user, principal.via);   // the current role
    if (!p) return Out{};
    if (principal.via == app::Via::session) {
        auto s = sessions_->by_hash(principal.session_hash);
        if (!s) return std::unexpected(s.error());
        if (!*s || (*s)->user_id != principal.id || now >= (*s)->expires || now - (*s)->last_seen > sessions_->idle_s()) return Out{};
        p->session_hash = principal.session_hash;
    }
    if (scope) p->key = std::move(scope);
    return p;
}

bool AuthCore::credential_checks_out(const app::Context& ctx) {
    std::string_view bearer = ctx.header("authorization").value_or("");
    const std::array<std::string_view, 3> candidates{
        (bearer.size() >= 7 && ieq(bearer.substr(0, 7), "bearer ")) ? header_strip(bearer.substr(7)) : std::string_view(),
        header_strip(ctx.header("x-api-key").value_or("")), header_strip(ctx.header("x-astrala-key").value_or(""))};
    for (std::string_view token : candidates) {
        if (token.empty() || token.size() > kMaxCredentialChars) continue;
        if (token.starts_with(kApiKeyPrefix)) {
            auto found = users_->find_api_key(token);
            if (found && *found) return true;
        } else if (token.starts_with("wk_") || token.starts_with("ws_")) {
            if (ctx.services().publisher().authenticate(token)) return true;
        }
    }
    const auto cookie_header = ctx.header("cookie");
    if (cookie_header && !cookie_header->empty() && cookie_header->size() <= kMaxCookieHeaderBytes) {
        const bool passive = idle_header_is_passive(ctx.header(kIdleHeader));
        for (std::string_view base : {std::string(kHostPrefix) + std::string(kSessionCookie), std::string(kSessionCookie)}) {
            auto value = ctx.cookie(base);
            if (!value) continue;
            auto s = sessions_->get(value, !passive);
            if (s && *s) return true;
        }
    }
    return false;
}

std::string AuthCore::csrf_of(const app::Principal& principal) const {
    if (principal.via != app::Via::session || principal.session_hash.empty()) return {};
    auto s = sessions_->by_hash(principal.session_hash);
    return (s && *s) ? (*s)->csrf : std::string();
}

Status AuthCore::check_csrf_parts(std::string_view method, std::string_view path, std::optional<std::string_view> supplied,
                                  const app::Principal& principal) {
    if (safe_method(method)) return {};
    // Item 31: a run has no session and so no CSRF token; it never changes state through a request (a session
    // without the token is refused too). API keys and the local owner stay exempt, as Python.
    if (principal.via == app::Via::run) return fail("forbidden", "CSRF token missing or invalid.", 403);
    if (principal.via != app::Via::session) return {};
    if (csrf_exempt(path)) return {};
    const std::string expected = csrf_of(principal);
    const std::string_view given = supplied.value_or("");
    if (given.empty() || expected.empty() || !crypto::constant_time_equal(given, std::string_view(expected))) {
        return fail("forbidden", "CSRF token missing or invalid.", 403);
    }
    return {};
}

Status AuthCore::check_csrf(const app::Context& ctx, const app::Principal& principal) {
    return check_csrf_parts(ctx.method(), ctx.path(), ctx.header(kCsrfHeader), principal);
}

std::string AuthCore::login_url(const app::Context& ctx) const {
    std::string target(ctx.path());
    if (!ctx.raw_query().empty()) target += "?" + std::string(ctx.raw_query());
    target = safe_next(target);
    return target == "/" ? std::string("/login") : "/login?next=" + detail::quote_all(target);
}

// ------------------------------------------------------------------------------------------------ password login
AuthResult<db::Row> AuthCore::password_login(const Json& email, const Json& password_in, const Json& code, std::string_view ip) {
    const app::AuthConfig& a = cfg_.auth;
    const double window = a.login_window_minutes * 60.0;
    const double lock_s = a.lockout_minutes * 60.0;
    const std::string address = email.is_string() ? detail::utf8_prefix(py_lower(py_strip(email.str())), kMaxEmailChars) : std::string();
    const std::string password = password_in.is_string() ? password_in.str() : std::string();
    const std::string ip_bucket = rate_bucket("login-ip", ip.empty() ? std::string_view("?") : ip);
    const std::int64_t ip_limit = std::max<std::int64_t>(std::int64_t{a.login_max_attempts} * 4, 20);
    const std::string fail_bucket = rate_bucket("login-fail", address);
    const std::string lock_bucket = rate_bucket("login-lock", address);
    auto too_many = [](std::string_view code_name, double wait) {
        return std::unexpected(AuthError{std::string(code_name), std::string(kTooMany), 429, wait});
    };

    if (auto [ok, wait] = limiter_->check(ip_bucket, ip_limit, window); !ok) return too_many("rate_limited", wait);
    auto row = users_->row_by_email(Json(address));
    if (!row) return std::unexpected(internal_error(row.error()));
    {
        auto [ok, wait] = limiter_->check(lock_bucket, 1, lock_s);
        (void)ok;
        wait = std::max(wait, users_->lock_remaining(*row));
        if (wait > 0) return too_many("locked", wait);
    }
    // Every attempt takes its slot BEFORE the (slow) password check and gives it back only when it succeeds.
    auto ip_slot = limiter_->reserve(ip_bucket, ip_limit, window);
    if (!ip_slot) return std::unexpected(internal_error(ip_slot.error()));
    if (!*ip_slot) {
        auto wait = limiter_->retry_after(ip_bucket, ip_limit, window);
        return too_many("rate_limited", (wait && *wait > 0) ? *wait : 1.0);
    }
    auto fail_slot = limiter_->reserve(fail_bucket, a.login_max_attempts, window);
    if (!fail_slot || !*fail_slot) {
        limiter_->release(*ip_slot);
        if (!fail_slot) return std::unexpected(internal_error(fail_slot.error()));
        return too_many("rate_limited", 2.0);
    }

    std::string failure = "invalid_credentials";
    bool password_ok = users_->check_password(*row, password);   // same work when the account is unknown
    const bool usable = *row && !(*row)->truthy("disabled") && (*row)->truthy("password_hash");
    if (password_ok && usable && a.totp && (*row)->truthy("totp_secret")) {
        const std::string given = code.is_null() ? std::string() : detail::py_str(code);
        if (code.is_null() || py_strip(given).empty()) {
            // Not a failed attempt: the password was right, the form now asks for the code.
            limiter_->release(*ip_slot);
            limiter_->release(*fail_slot);
            return std::unexpected(AuthError{"totp_required", "Enter the 6-digit code from your authenticator app.", 401, 0});
        }
        const auto step = crypto::totp_match_step((*row)->text_or("totp_secret", ""), given, 1, clock_());
        // A code is good for one sign-in only, even inside its validity window.
        if (!step || !limiter_->hit(std::format("totp-used:{}:{}", (*row)->text_or("id", ""), *step), 1, kTotpReplayWindowS).first) {
            password_ok = false;
            failure = "invalid_totp";
        }
    }
    if (!(password_ok && usable)) {
        auto failures = limiter_->count(fail_bucket, window);   // includes this attempt and any still in flight
        const std::int64_t n = failures ? *failures : a.login_max_attempts;   // database trouble counts as the limit
        if (n >= a.login_max_attempts) {
            (void)limiter_->reset(fail_bucket);
            (void)limiter_->hit(lock_bucket, 1, lock_s);
            if (*row) (void)users_->lock((*row)->text_or("id", ""), lock_s);
            if (log_) log_(app::LogLevel::warning, std::format("auth: sign-in locked for an address after {} failures (ip {})", n, ip.empty() ? "?" : ip));
        } else if (*row) {
            (void)db_.execute("UPDATE users SET failed_logins=? WHERE id=?", {db::Value(static_cast<long long>(n)), (**row)["id"]});
        }
        if (failure == "invalid_totp") return std::unexpected(AuthError{"invalid_totp", "That code is not right. Try again.", 401, 0});
        return std::unexpected(AuthError{"invalid_credentials", std::string(kBadLogin), 401, 0});
    }
    limiter_->release(*ip_slot);
    (void)limiter_->reset(fail_bucket);
    if (auto s = users_->record_login_success((*row)->text_or("id", "")); !s) return std::unexpected(internal_error(s.error()));
    return std::move(**row);
}

Status AuthCore::unlock(std::string_view user_id) {
    auto row = users_->row(user_id);
    if (!row) return std::unexpected(row.error());
    if (!*row) return {};
    if (auto u = users_->unlock(user_id); !u) return u;
    if ((*row)->truthy("email")) {
        const std::string address = py_lower((*row)->text_or("email", ""));
        if (auto r = limiter_->reset(rate_bucket("login-lock", address)); !r) return r;
        if (auto r = limiter_->reset(rate_bucket("login-fail", address)); !r) return r;
    }
    return {};
}

// ------------------------------------------------------------------------------------------------ descriptions
Json AuthCore::tools_for(app::Role role) const {
    const std::vector<std::string>* names = nullptr;
    switch (role) {
        case app::Role::admin: names = &cfg_.tools.admin; break;
        case app::Role::builder: names = &cfg_.tools.builder; break;
        case app::Role::user: names = &cfg_.tools.user; break;
        case app::Role::public_: break;
    }
    Json out = Json::array();
    if (names == nullptr) return out;
    if (std::ranges::find(*names, "*") != names->end()) {
        out.push_back(Json("*"));
        return out;
    }
    const std::set<std::string> sorted(names->begin(), names->end());
    for (const std::string& n : sorted) out.push_back(Json(n));
    return out;
}

Json AuthCore::quotas_for(const app::Principal& principal) const {
    auto row = users_->row(principal.id);
    const bool have = row && *row;
    const bool tokens_set = have && !(*row)->is_null("quota_tokens_day");
    const bool requests_set = have && !(*row)->is_null("quota_requests_min");
    return Json::object({{"tokens_day", tokens_set ? detail::value_json((**row)["quota_tokens_day"])
                                                   : Json(static_cast<long long>(cfg_.scheduler.tokens_per_day))},
                         {"requests_min", requests_set ? detail::value_json((**row)["quota_requests_min"])
                                                       : Json(cfg_.scheduler.requests_per_minute)}});
}

Json AuthCore::describe(const app::Principal& principal) const {
    auto row = users_->row(principal.id);
    const bool have = row && *row;
    const auto& tools = cfg_.tools;
    const std::string_view role = role_text(principal.role);
    auto listed = [&](const std::vector<std::string>& v) { return std::ranges::find(v, role) != v.end(); };
    const std::string csrf = principal.via == app::Via::session ? csrf_of(principal) : std::string();
    return Json::object({
        {"id", Json(principal.id)},
        {"email", principal.email.empty() ? Json(nullptr) : Json(principal.email)},
        {"name", Json(principal.name)},
        {"role", Json(role)},
        {"via", Json(via_text(principal.via))},
        {"csrf", principal.via == app::Via::session && !csrf.empty() ? Json(csrf) : Json(nullptr)},
        {"mode", Json(cfg_.mode)},
        {"is_admin", Json(principal.is_admin())},
        {"is_builder", Json(principal.is_builder())},
        {"tools", tools_for(principal.role)},
        {"allow_auto_mode", Json(listed(tools.allow_auto_mode))},
        {"allow_mcp", Json(listed(tools.allow_mcp))},
        {"can_author_code", Json(principal.is_admin() || (principal.role == app::Role::builder && tools.builders_can_author_code))},
        {"quotas", quotas_for(principal)},
        {"has_password", Json(have && (*row)->truthy("password_hash"))},
        {"totp_enabled", Json(have && (*row)->truthy("totp_secret"))},
        {"totp_available", Json(cfg_.is_server() && cfg_.auth.totp)},
    });
}

// ------------------------------------------------------------------------------------------------ the rest of the contract
std::pair<bool, double> AuthCore::hit(std::string_view bucket, std::int64_t limit, double window_seconds) {
    return limiter_->hit(bucket, limit, window_seconds);
}

Result<Json> AuthCore::api_key(std::string_view key_id) const {
    auto info = users_->get_api_key(key_id);
    if (!info) return info;
    if (info->is_null()) return fail("not_found", "No such API key.", 404);
    return info;
}

bool AuthCore::owner_claimed() const {
    auto row = users_->row(kOwnerId);
    return row && *row && (*row)->truthy("email");
}

Result<Json> AuthCore::create_admin(std::string_view email, std::string_view password) {
    auto as_error = [](const AuthError& e) { return std::unexpected(Error{e.code, e.message, e.status}); };
    if (!owner_claimed()) {
        auto user = users_->claim_owner(Json(email), password);
        if (!user) return as_error(user.error());
        return std::move(*user);
    }
    auto existing = users_->by_email(Json(email));
    if (!existing) return std::unexpected(existing.error());
    if (!existing->is_null()) {
        // A recovery path as much as a promotion: whoever holds a session of this account is signed out.
        const std::string id = (*existing)["id"].str();
        if (auto s = users_->set_password(id, password); !s) return as_error(s.error());
        if (auto r = sessions_->revoke_all(id); !r) return std::unexpected(r.error());
        auto user = users_->update(id, Json::object({{"role", Json("admin")}, {"disabled", Json(false)}, {"email_verified", Json(true)}}));
        if (!user) return as_error(user.error());
        return std::move(*user);
    }
    Users::CreateOptions o;
    o.role = Json("admin");
    o.password = std::string(password);
    o.email_verified = true;   // the operator at the terminal vouches for the address
    auto user = users_->create(Json(email), o);
    if (!user) return as_error(user.error());
    return std::move(*user);
}

Json AuthCore::maintenance() {
    const double now = clock_();
    auto count = [](const Result<std::int64_t>& r) { return r ? Json(static_cast<long long>(*r)) : Json(nullptr); };
    auto oidc = db_.execute("DELETE FROM oidc_states WHERE created<?", {db::Value(now - kOidcStateMaxAgeS)});
    return Json::object({{"sessions", count(sessions_->purge_expired())},
                         {"oidc_states", oidc ? Json(static_cast<long long>(oidc->rowcount)) : Json(nullptr)},
                         {"rate_events", count(limiter_->prune())},
                         {"invitations", count(users_->purge_invitations())}});
}

void AuthCore::on_account_off(std::function<void(std::string_view account_id)> callback) {
    users_->add_account_off([cb = std::move(callback)](std::string_view id, bool) { cb(id); });
}

}   // namespace astrala::feat_auth
