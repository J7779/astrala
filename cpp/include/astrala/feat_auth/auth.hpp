// Accounts, sessions, passwords, TOTP check, rate limiter and the auth service (WP-02 "auth").
// Ports astrala/auth/{errors,principal,passwords,sessions,ratelimit,schema,service,users,totp}.py and the helpers of
// astrala/auth/routes.py (safe_next, public_sso_code, _loggable, LOGIN_NOTICES, LOGIN_ERRORS).
//
// The data folder is shared with the Python app: same tables (schema.sql.inc is auth/schema.py verbatim), the same
// password hash format (crypto::hash_password), sessions stored only as SHA-256 of the cookie value, the same
// rate-limit buckets ("login-ip:<sha256[:32]>" ...), the same JSON text in users.settings.
//
// Thread model: every class here is safe for concurrent use. State lives in the database (one connection, its own
// mutex); RateLimiter keeps two numbers behind its own mutex; Users keeps a lazily made dummy hash behind a once-flag.
// Other packages (WP-18: invitations, TOTP enrolment, API-key routes, OIDC) reach these classes through
// AuthCore::users() / sessions() / limiter().
#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/app/config.hpp"
#include "astrala/app/principal.hpp"
#include "astrala/app/services.hpp"
#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"
#include "astrala/crypto/kdf.hpp"
#include "astrala/crypto/password.hpp"
#include "astrala/db/database.hpp"
#include "astrala/textlib/template.hpp"

namespace astrala::feat_auth {

// ------------------------------------------------------------------------------------------------ constants
inline constexpr std::string_view kOwnerId = "owner";                     // schema.OWNER_ID
inline constexpr std::string_view kSessionCookie = "astrala_session";     // service.SESSION_COOKIE
inline constexpr std::string_view kFormCookie = "astrala_form";           // service.FORM_COOKIE
inline constexpr std::string_view kOidcCookie = "astrala_oidc";           // service.OIDC_COOKIE
inline constexpr std::string_view kHostPrefix = "__Host-";                // service.HOST_PREFIX
inline constexpr std::string_view kCsrfHeader = "x-csrf-token";           // service.CSRF_HEADER
inline constexpr std::string_view kIdleHeader = "x-astrala-idle";         // service._passive
inline constexpr std::string_view kApiKeyPrefix = "ak_";                  // users.API_KEY_PREFIX
inline constexpr std::int64_t kPassiveAfterS = 60;                        // service.PASSIVE_AFTER_S
inline constexpr std::size_t kIdleHeaderMaxChars = 12;                    // service._passive: len(value) > 12 = activity
inline constexpr double kTouchIntervalS = 60.0;                           // sessions.TOUCH_INTERVAL_S
inline constexpr std::size_t kMaxSessionsPerUser = 50;                    // sessions.MAX_SESSIONS_PER_USER
inline constexpr std::size_t kMaxSessionTokenChars = 200;                 // sessions.get: longer = unknown
inline constexpr std::size_t kMaxApiKeys = 20;                            // users.MAX_API_KEYS
inline constexpr std::size_t kMaxSettingsBytes = 64 * 1024;               // users.MAX_SETTINGS_BYTES
inline constexpr std::size_t kMaxNameChars = 80;                          // users._clean_name
inline constexpr std::size_t kMaxEmailChars = 254;                        // users.normalize_email
inline constexpr std::size_t kMaxNextChars = 2000;                        // service.safe_next
inline constexpr std::size_t kMaxRouteBody = 64 * 1024;                   // routes.MAX_BODY
inline constexpr std::size_t kMaxFormFields = 40;                         // routes._read parse_qs(max_num_fields=40)
inline constexpr std::size_t kMaxCredentialChars = 700;                   // server._credential_checks_out
inline constexpr std::size_t kMaxCookieHeaderBytes = 8192;                // server._credential_checks_out
inline constexpr double kRatePruneEveryS = 300.0;                         // RateLimiter.PRUNE_EVERY_S
inline constexpr double kRateMinLongestWindowS = 86400.0;                 // RateLimiter._longest_window start
inline constexpr std::int64_t kFormCookieMaxAge = 12 * 3600;              // service.form_token
inline constexpr double kTotpReplayWindowS = 300.0;                       // "totp-used:<id>:<step>" bucket window
inline constexpr double kOidcStateMaxAgeS = 600.0;                        // service.maintenance
inline constexpr double kInvitationKeepDays = 30.0;                       // users.purge_invitations

// ------------------------------------------------------------------------------------------------ errors
// errors.AuthError: a stable code, a message safe to show anybody, an HTTP status and an optional Retry-After.
struct AuthError {
    std::string code;
    std::string message = "Sign-in failed. Please try again.";
    int status = 400;
    double retry_after = 0;   // seconds; 0 = none
};
template <class T>
using AuthResult = std::expected<T, AuthError>;
using AuthStatus = std::expected<void, AuthError>;

// An internal failure (database error, random source) as the 500 the Python app would produce.
[[nodiscard]] AuthError internal_error(const Error& error);

using ClockFn = std::function<double()>;   // seconds since the epoch (time.time)

// ------------------------------------------------------------------------------------------------ pure helpers
// service.safe_next: `value` when it is a same-site absolute path, else `fallback`.
[[nodiscard]] std::string safe_next(std::optional<std::string_view> value, std::string_view fallback = "/");
// service._passive: true when the X-Astrala-Idle value is 1..12 ASCII digits and >= 60.
[[nodiscard]] bool idle_header_is_passive(std::optional<std::string_view> value) noexcept;
// sessions.hash_token: lower-case hex SHA-256 of the token bytes.
[[nodiscard]] std::string hash_token(std::string_view raw);
// service._bucket: "<kind>:<first 32 hex chars of sha256(value)>".
[[nodiscard]] std::string rate_bucket(std::string_view kind, std::string_view value);
// users.normalize_email: trimmed, lower-cased, checked address; AuthError "invalid_email" otherwise.
[[nodiscard]] AuthResult<std::string> normalize_email(const Json& email);
// users._clean_name: printable characters only, trimmed, at most 80 characters; `fallback` when empty / not text.
[[nodiscard]] std::string clean_name(const Json& name, std::string_view fallback = {});
// routes.public_sso_code: the closed set of codes /login?error= may carry.
[[nodiscard]] std::string_view public_sso_code(std::string_view code) noexcept;
// routes._loggable: Python ascii(str(value)[:limit]) (quoted, every non-printable / non-ASCII escaped).
[[nodiscard]] std::string loggable(std::string_view value, std::size_t limit = 32);
// routes.LOGIN_NOTICES / LOGIN_ERRORS lookups (nullopt for an unknown key).
[[nodiscard]] std::optional<std::string_view> login_notice(std::string_view key) noexcept;
[[nodiscard]] std::optional<std::string_view> login_error(std::string_view key) noexcept;
// Python str.lower() / str.strip() on UTF-8 text (full Unicode case mapping through CoreFoundation).
[[nodiscard]] std::string py_lower(std::string_view text);
[[nodiscard]] std::string py_strip(std::string_view text);

// ------------------------------------------------------------------------------------------------ schema
// auth/schema.py STATEMENTS (each one statement) and ADDED_COLUMNS, verbatim.
struct AddedColumn {
    std::string_view table, column, type;
};
[[nodiscard]] const std::vector<std::string_view>& schema_statements() noexcept;
[[nodiscard]] const std::vector<AddedColumn>& added_columns() noexcept;
// ensure_schema(db): the statements, then the missing columns. Idempotent.
[[nodiscard]] Status ensure_schema(db::Database& db);
// ensure_owner(db): the implicit owner account (admin, no email, no password); returns its row.
[[nodiscard]] Result<db::Row> ensure_owner(db::Database& db, double now);

// ------------------------------------------------------------------------------------------------ rate limiter
// ratelimit.RateLimiter: sliding-window counters in rate_events, shared by every instance on the database.
class RateLimiter {
public:
    RateLimiter(db::Database& db, ClockFn clock);
    // Events of `bucket` in the last `window_s` seconds.
    [[nodiscard]] Result<std::int64_t> count(std::string_view bucket, double window_s);
    // 0 when another event fits now, else seconds until one does.
    [[nodiscard]] Result<double> retry_after(std::string_view bucket, std::int64_t limit, double window_s);
    // Records one event if there is room (test and insert are ONE statement) and returns its handle (rowid).
    [[nodiscard]] Result<std::optional<std::int64_t>> reserve(std::string_view bucket, std::int64_t limit, double window_s);
    // Takes back an event recorded by reserve().
    void release(std::optional<std::int64_t> handle) noexcept;
    // (allowed, retry_after); a refused event is not recorded. A database error refuses (fails closed).
    [[nodiscard]] std::pair<bool, double> hit(std::string_view bucket, std::int64_t limit, double window_s);
    // Like hit() but records nothing. A database error refuses.
    [[nodiscard]] std::pair<bool, double> check(std::string_view bucket, std::int64_t limit, double window_s);
    [[nodiscard]] Status reset(std::string_view bucket);
    // Drops events older than the longest window seen (at least a day), or `older_than_s`.
    [[nodiscard]] Result<std::int64_t> prune(std::optional<double> older_than_s = std::nullopt);

private:
    db::Database& db_;
    ClockFn clock_;
    std::mutex mutex_;                 // guards the two values below (bookkeeping only; counts live in the database)
    double longest_window_ = kRateMinLongestWindowS;
    double last_prune_ = 0.0;
};

// ------------------------------------------------------------------------------------------------ sessions
struct SessionRow {
    std::string id_hash, user_id, csrf, ip, user_agent;
    double created = 0, last_seen = 0, expires = 0;
};
struct NewSession {
    std::string raw;    // the cookie value; never stored
    std::string csrf;
};

// sessions.Sessions: server-side sessions with an idle timeout and an absolute lifetime.
class Sessions {
public:
    Sessions(db::Database& db, const app::AuthConfig& auth, ClockFn clock, std::size_t max_per_user = kMaxSessionsPerUser);
    [[nodiscard]] double idle_s() const noexcept;
    [[nodiscard]] double absolute_s() const noexcept;
    // Starts a session (256-bit token, its SHA-256 stored) and drops the stalest beyond the per-user cap.
    [[nodiscard]] Result<NewSession> create(std::string_view user_id, std::string_view ip = {}, std::string_view user_agent = {});
    // The live session for a cookie value, or nullopt (unknown, idle too long, past its lifetime: deleted on sight).
    // touch=false (passive requests) answers without recording activity.
    [[nodiscard]] Result<std::optional<SessionRow>> get(std::optional<std::string_view> raw, bool touch = true);
    // The session by its stored hash (no expiry check, no touch): CSRF and describe() of an authenticated principal.
    [[nodiscard]] Result<std::optional<SessionRow>> by_hash(std::string_view id_hash);
    [[nodiscard]] bool revoke(std::optional<std::string_view> raw);
    [[nodiscard]] bool revoke_hash(std::string_view id_hash);
    // Ends every session of `user_id` except `except_hash`; returns how many ended.
    [[nodiscard]] Result<std::int64_t> revoke_all(std::string_view user_id, std::optional<std::string_view> except_hash = std::nullopt);
    // A user's live sessions without hashes or CSRF tokens (id = first 16 hex chars).
    [[nodiscard]] Result<Json> list(std::string_view user_id);
    [[nodiscard]] Result<std::int64_t> purge_expired();

private:
    db::Database& db_;
    const app::AuthConfig& auth_;
    ClockFn clock_;
    std::size_t max_per_user_;
};

// ------------------------------------------------------------------------------------------------ users
// users.Users: accounts, invitations, personal API keys and per-user settings.
class Users {
public:
    using AccountOff = std::function<void(std::string_view user_id, bool deleted)>;

    Users(db::Database& db, const app::Config& cfg, ClockFn clock, crypto::ScryptParams params);
    // Raw row INCLUDING password_hash and totp_secret (internal use), or nullopt.
    [[nodiscard]] Result<std::optional<db::Row>> row(std::string_view user_id);
    [[nodiscard]] Result<std::optional<db::Row>> row_by_email(const Json& email);
    // A user as it may be sent to a browser (no hash, no TOTP secret, no settings); null for no row.
    [[nodiscard]] Result<Json> public_json(const db::Row& row, const std::vector<std::string>* providers = nullptr);
    [[nodiscard]] Result<Json> get(std::string_view user_id);   // null when absent
    [[nodiscard]] Result<Json> by_email(const Json& email);     // null when absent
    // {"users", "total", "limit", "offset"}: newest first, only accounts with an email address.
    [[nodiscard]] Result<Json> list(std::string_view q, std::int64_t limit, std::int64_t offset);
    [[nodiscard]] Result<std::int64_t> count_admins(std::optional<std::string_view> exclude_id = std::nullopt);

    struct CreateOptions {
        std::string name;
        Json role;                           // null = auth.default_role
        std::optional<std::string> password; // nullopt = no password
        bool email_verified = false;
        std::string user_id;                 // empty = "u_" + 20 hex
    };
    [[nodiscard]] AuthResult<Json> create(const Json& email, const CreateOptions& options);
    // Fields absent from `changes` are not touched (Python UNSET); present ones are validated as users.update.
    [[nodiscard]] AuthResult<Json> update(std::string_view user_id, const Json& changes);
    [[nodiscard]] AuthStatus set_aside(std::string_view user_id);
    [[nodiscard]] AuthStatus set_password(std::string_view user_id, std::string_view password, bool check = true);
    // Verifies against a row (nullopt = unknown account: the same scrypt work, false). Rehashes weaker hashes.
    [[nodiscard]] bool check_password(const std::optional<db::Row>& row, std::string_view password);
    [[nodiscard]] Status set_totp(std::string_view user_id, std::optional<std::string_view> secret);
    // Admin reset: password and sessions gone, one-time link token returned with its invitation info.
    [[nodiscard]] AuthResult<std::pair<std::string, Json>> reset_password(std::string_view user_id,
                                                                          std::optional<std::string_view> created_by,
                                                                          double ttl_hours = 24, bool clear_totp = false);
    [[nodiscard]] AuthStatus remove(std::string_view user_id);   // users.delete

    [[nodiscard]] double lock_remaining(const std::optional<db::Row>& row) const;
    [[nodiscard]] Status lock(std::string_view user_id, std::optional<double> seconds = std::nullopt);
    [[nodiscard]] Status unlock(std::string_view user_id);
    [[nodiscard]] Status record_login_success(std::string_view user_id);

    // Invitations (routes are WP-18's; the reset link of the admin routes uses them).
    [[nodiscard]] AuthResult<std::pair<std::string, Json>> create_invitation(const Json& email, const Json& role,
                                                                             std::optional<std::string_view> created_by,
                                                                             const Json& ttl_hours);
    [[nodiscard]] Result<Json> get_invitation(std::optional<std::string_view> raw_token);   // null when not usable
    [[nodiscard]] AuthResult<Json> accept_invitation(std::string_view raw_token, std::string_view name,
                                                     std::string_view password, std::optional<std::string_view> email);
    [[nodiscard]] Result<Json> list_invitations(bool include_used);
    [[nodiscard]] Result<bool> revoke_invitation(std::string_view invitation_id);
    [[nodiscard]] Result<std::int64_t> purge_invitations(double keep_days = kInvitationKeepDays);

    // Personal API keys.
    [[nodiscard]] AuthResult<std::pair<std::string, Json>> create_api_key(std::string_view user_id, const Json& name,
                                                                          const Json& expires_days, const Json& limits);
    [[nodiscard]] Result<Json> get_api_key(std::string_view key_id);          // null when absent
    [[nodiscard]] Result<Json> list_api_keys(std::string_view user_id);
    [[nodiscard]] Result<bool> revoke_api_key(std::string_view user_id, std::string_view key_id);
    // Added 2026-12-09 (users.update_api_key): the name (nullopt = unchanged, Python UNSET) and the limits object
    // (rpm, tokens_day, models, surfaces; validated as at creation, null / empty clears one) of one of `user_id`'s
    // keys; never its secret. 404 "No such API key." when the key is not that user's. Returns the key info.
    [[nodiscard]] AuthResult<Json> update_api_key(std::string_view user_id, std::string_view key_id,
                                                  const std::optional<Json>& name, const Json& limits);
    // Added 2026-12-09 (users.count_api_key_use): requests += 1 (unless count_request is false) and tokens +=
    // max(tokens, 0) on the key's row. A missing key is not an error (no row changes), as Python.
    [[nodiscard]] Status count_api_key_use(std::string_view key_id, std::int64_t tokens = 0, bool count_request = true);
    // (key info, raw user row) for a valid key of an enabled owner, else nullopt. Records last_used (once a minute).
    [[nodiscard]] Result<std::optional<std::pair<Json, db::Row>>> find_api_key(std::string_view raw_key);

    // Per-user settings (users.settings JSON text).
    [[nodiscard]] Result<Json> get_settings(std::string_view user_id);
    [[nodiscard]] AuthResult<Json> put_settings(std::string_view user_id, const Json& settings, bool merge);

    // --create-admin: give the implicit owner an address and a password (users.claim_owner).
    [[nodiscard]] AuthResult<Json> claim_owner(const Json& email, std::string_view password, std::string_view name = {});

    // users.on_account_off (fn(user_id, deleted)); called after an account is disabled, set aside or deleted.
    void add_account_off(AccountOff fn);
    // WP-01 seat hook (licence seats; Python license._wrap_users): consulted first in create(), and in update() when a
    // disabled account is re-enabled. A refusal is returned as is and nothing is written.
    using SeatCheck = std::function<std::optional<AuthError>(const Json& account)>;
    void set_seat_check(SeatCheck fn) { seat_check_ = std::move(fn); }

    [[nodiscard]] const crypto::ScryptParams& scrypt_params() const noexcept { return params_; }

private:
    [[nodiscard]] AuthResult<std::string> check_role(const Json& role) const;
    [[nodiscard]] AuthStatus check_policy(std::string_view password, std::string_view email, std::string_view name) const;
    [[nodiscard]] AuthStatus check_domain(std::string_view email) const;
    [[nodiscard]] AuthStatus guard_last_admin(const db::Row& row, std::optional<std::string_view> new_role, bool losing);
    [[nodiscard]] AuthResult<std::pair<std::string, Json>> new_invitation(std::optional<std::string_view> email, std::string_view role,
                                                                          std::optional<std::string_view> created_by, double ttl_hours,
                                                                          std::optional<std::string_view> user_id);
    [[nodiscard]] Result<bool> consume(std::string_view token_hash);
    [[nodiscard]] AuthResult<std::string> hash(std::string_view password) const;
    [[nodiscard]] bool needs_rehash(std::string_view stored) const;
    [[nodiscard]] std::string_view dummy_hash();
    void account_off(std::string_view user_id, bool deleted) noexcept;

    db::Database& db_;
    const app::Config& cfg_;
    ClockFn clock_;
    crypto::ScryptParams params_;
    std::once_flag dummy_once_;
    std::string dummy_;                               // written once under dummy_once_, read-only afterwards
    std::mutex callbacks_mutex_;                      // guards callbacks_
    std::vector<AccountOff> callbacks_;
    SeatCheck seat_check_;   // set once in install, before any request
};

// ------------------------------------------------------------------------------------------------ the service
// service.AuthService, implementing the app contract. Create with AuthCore::create (ensures schema and owner).
class AuthCore final : public app::AuthService {
public:
    struct Options {
        ClockFn clock;                                          // default: the system clock
        crypto::ScryptParams scrypt = crypto::kPasswordScrypt;
        std::size_t max_sessions_per_user = kMaxSessionsPerUser;
    };
    // The Config and Database must outlive the service.
    [[nodiscard]] static Result<std::unique_ptr<AuthCore>> create(const app::Config& cfg, db::Database& db, Options options);

    // ---- app::AuthService
    [[nodiscard]] Result<std::optional<app::Principal>> authenticate(const app::Context& ctx) override;
    // Item 32 (Services::dispatch): the principal re-read from the store; nullopt when the account is gone or
    // disabled, its role unknown, its session ended (expired, idle, revoked) or its key revoked, disabled, expired
    // or moved. Server mode: session, api_key and run principals; local mode: the owner (local, run, api_key).
    [[nodiscard]] Result<std::optional<app::Principal>> refresh(const app::Principal& principal) override;
    [[nodiscard]] bool credential_checks_out(const app::Context& ctx) override;
    [[nodiscard]] Status check_csrf(const app::Context& ctx, const app::Principal& principal) override;
    [[nodiscard]] std::string login_url(const app::Context& ctx) const override;
    [[nodiscard]] Json describe(const app::Principal& principal) const override;
    [[nodiscard]] Json quotas_for(const app::Principal& principal) const override;
    [[nodiscard]] std::pair<bool, double> hit(std::string_view bucket, std::int64_t limit, double window_seconds) override;
    [[nodiscard]] Result<Json> api_key(std::string_view key_id) const override;
    [[nodiscard]] bool owner_claimed() const override;
    [[nodiscard]] Result<Json> create_admin(std::string_view email, std::string_view password) override;
    [[nodiscard]] Json maintenance() override;
    void on_account_off(std::function<void(std::string_view account_id)> callback) override;

    // ---- the rest of service.AuthService (routes and WP-18 use these)
    // Session-cookie authentication from parts (what authenticate() does after the API-key checks).
    [[nodiscard]] Result<std::optional<app::Principal>> principal_for_session(std::optional<std::string_view> raw, bool passive);
    [[nodiscard]] Result<std::optional<app::Principal>> principal_for_headers(std::optional<std::string_view> authorization,
                                                                              std::optional<std::string_view> x_api_key,
                                                                              std::optional<std::string_view> session_cookie,
                                                                              bool passive);
    // check_csrf from parts (method, path, X-CSRF-Token value).
    [[nodiscard]] Status check_csrf_parts(std::string_view method, std::string_view path,
                                          std::optional<std::string_view> supplied, const app::Principal& principal);
    // password_login: the raw user row, or invalid_credentials / rate_limited / locked / totp_required / invalid_totp.
    [[nodiscard]] AuthResult<db::Row> password_login(const Json& email, const Json& password, const Json& code, std::string_view ip);
    [[nodiscard]] Status unlock(std::string_view user_id);
    [[nodiscard]] bool is_public_path(std::string_view path) const noexcept;
    [[nodiscard]] std::string link(std::string_view path) const;
    [[nodiscard]] bool cookie_secure(bool request_is_https) const noexcept;
    [[nodiscard]] std::string cookie_name(bool request_is_https, std::string_view base = kSessionCookie) const;
    // The CSRF token of a principal's session (empty unless via == session and the session exists).
    [[nodiscard]] std::string csrf_of(const app::Principal& principal) const;
    [[nodiscard]] Json tools_for(app::Role role) const;   // sorted names, ["*"] for everything

    [[nodiscard]] const app::Config& config() const noexcept { return cfg_; }
    [[nodiscard]] db::Database& db() const noexcept { return db_; }
    [[nodiscard]] Users& users() noexcept { return *users_; }
    [[nodiscard]] Sessions& sessions() noexcept { return *sessions_; }
    [[nodiscard]] RateLimiter& limiter() noexcept { return *limiter_; }
    [[nodiscard]] double now() const { return clock_(); }

    using LogFn = std::function<void(app::LogLevel, std::string_view)>;
    // Where "astrala.auth" log lines go (startup only; nothing is logged until set). Never receives secrets.
    void set_logger(LogFn fn) { log_ = std::move(fn); }
    // The page templates (astrala/templates through textlib), set once at install; null until then.
    void set_templates(std::shared_ptr<const textlib::Templates> t) { templates_ = std::move(t); }
    [[nodiscard]] const textlib::Templates* templates() const noexcept { return templates_.get(); }
    void log(app::LogLevel level, std::string_view message) const {
        if (log_) log_(level, message);
    }

    // Only create() can make the key, so only create() constructs (it runs the schema first).
    class Key {
        friend class AuthCore;
        Key() = default;
    };
    AuthCore(Key, const app::Config& cfg, db::Database& db, Options options);

private:
    [[nodiscard]] std::optional<app::Principal> principal_from(const db::Row& user, app::Via via) const;

    const app::Config& cfg_;
    db::Database& db_;
    ClockFn clock_;
    std::unique_ptr<Users> users_;
    std::unique_ptr<Sessions> sessions_;
    std::unique_ptr<RateLimiter> limiter_;
    LogFn log_;   // set once at startup, read-only afterwards
    std::shared_ptr<const textlib::Templates> templates_;   // likewise
};

}   // namespace astrala::feat_auth
