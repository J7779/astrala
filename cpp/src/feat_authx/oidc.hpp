// Single sign-on: one generic OpenID Connect / OAuth 2.0 authorization-code client with PKCE (S256) and the
// provider presets of astrala/auth/oidc.py (port of that file; its flow, checks, refusal codes and texts).
//
//   start()     state + nonce + PKCE verifier; state and nonce stored hashed (oidc_states), single use, 10 minutes;
//               returns the provider's authorize URL and the state for the browser-binding cookie
//   callback()  state against the stored hash AND the browser's cookie, code exchange, ID-token validation
//               (signature via the JWKS key named by kid, iss, aud, azp, exp/iat/nbf with 60 s leeway, nonce;
//               RS256 / ES256 / PS256 only), or the userinfo API for plain OAuth2 providers, then the identity is
//               mapped to a local account (linking rule, allowed domains / tenants, role map).
//
// Every failure is an AuthError(code, public message); the message never says which check failed.
//
// Thread model: OIDC is shared by every connection thread. The discovery and JWKS caches are behind `mutex_`
// (held only to read or replace an entry, never across a network request). Everything else lives in the database.
#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/app/config.hpp"
#include "astrala/base/json.hpp"
#include "astrala/crypto/jwt.hpp"
#include "astrala/feat_auth/auth.hpp"
#include "astrala/netclient/client.hpp"

namespace astrala::feat_authx {

using feat_auth::AuthError;
using feat_auth::AuthResult;
using feat_auth::AuthStatus;

// ------------------------------------------------------------------------------------------------ constants (oidc.py)
inline constexpr double kStateTtlS = 600;                       // STATE_TTL_S
inline constexpr double kDiscoveryTtlS = 3600;                  // DISCOVERY_TTL_S
inline constexpr double kJwksTtlS = 6 * 3600;                   // JWKS_TTL_S
inline constexpr double kJwksRefetchCooldownS = 10.0;           // OIDC.jwks_refetch_cooldown
inline constexpr std::int64_t kClockSkewS = 60;                 // CLOCK_SKEW_S (PyJWT leeway)
inline constexpr std::size_t kMaxResponseBytes = 1024 * 1024;   // MAX_RESPONSE_BYTES
inline constexpr std::size_t kMaxJwks = 100;                    // keys[:100]
inline constexpr std::size_t kMaxGroups = 2000;                 // _string_list value[:2000]
inline constexpr std::size_t kMaxStateChars = 200;              // callback: 0 < len(state) <= 200
inline constexpr std::size_t kMaxCodeChars = 4096;              // callback: 0 < len(code) <= 4096
inline constexpr std::size_t kMaxSubjectChars = 255;            // sub / userinfo subject length
inline constexpr std::size_t kMaxProviderJsonDepth = 64;        // provider documents (Python: RecursionError -> 500)
inline constexpr std::size_t kMaxSecretFileBytes = 64 * 1024;   // client_secret_file (Python reads it whole)
inline constexpr std::chrono::milliseconds kProviderTimeout{10'000};   // httpx timeout=10.0
inline constexpr std::string_view kEntraLogin = "https://login.microsoftonline.com";
inline constexpr std::string_view kMsaTenant = "9188040d-6c67-4c5b-b112-36a304b66dad";

inline constexpr std::string_view kGenericFail = "Sign-in failed. Please try again.";
inline constexpr std::string_view kNoAccount = "This sign-in could not be matched to an account here. Ask an administrator for access.";
inline constexpr std::string_view kNotPermitted = "Your account is not permitted to sign in here.";
inline constexpr std::string_view kUnreachable = "The sign-in provider could not be reached. Please try again later.";

// PRESETS[...] (oidc.py Preset dataclass).
struct Preset {
    std::string_view label;
    std::string_view kind = "oidc";   // "oidc" | "oauth2"
    std::string_view issuer;          // "{tenant}" filled from the provider config
    std::vector<std::string_view> scopes{"openid", "email", "profile"};
    std::string_view auth_url, token_url, userinfo_url;
    std::string_view response_mode;
    std::vector<std::string_view> group_claims;
    std::string_view tenant_claim = "tid";
};
// The preset of that name, or nullptr (config.py refuses unknown presets at start).
[[nodiscard]] const Preset* find_preset(std::string_view name) noexcept;
// The preset names in oidc.py order (config.OIDC_PRESETS must equal this).
[[nodiscard]] std::vector<std::string_view> preset_names();

struct Endpoints {
    std::string kind;
    std::string issuer;
    bool templated_issuer = false;
    std::string auth_url, token_url, userinfo_url, jwks_uri;
    std::vector<std::string> token_auth_methods;
    double fetched = 0;
};

struct Identity {
    std::string provider, subject, email;
    bool verified = false;
    std::string name;
    std::vector<std::string> groups;
    std::string tenant, hosted_domain;
};

// ------------------------------------------------------------------------------------------------ pure helpers
// pkce_challenge: base64url(sha256(verifier)) without padding.
[[nodiscard]] std::string pkce_challenge(std::string_view verifier);
// _tristate: a JSON bool, or the strings "true"/"false" (stripped, any case); nullopt otherwise.
[[nodiscard]] std::optional<bool> tristate(const Json& value);
// _claim_path: the literal key, else a dotted walk through objects; nullptr when absent.
[[nodiscard]] const Json* claim_path(const Json& claims, std::string_view path);
// _string_list: a non-empty string as one item, or the non-empty strings among the first 2000 list items.
[[nodiscard]] std::vector<std::string> string_list(const Json* value);
// _check_endpoint: "" for an empty/non-string value; the URL when https with a host or http on loopback;
// provider_misconfigured otherwise.
[[nodiscard]] AuthResult<std::string> check_endpoint(const Json& url);
// urllib.parse.urlencode(pairs) (quote_plus of keys and values).
[[nodiscard]] std::string urlencode(const std::vector<std::pair<std::string, std::string>>& pairs);
// _GUID_RE (lower-case hex GUID).
[[nodiscard]] bool is_guid(std::string_view s) noexcept;

// ------------------------------------------------------------------------------------------------ transport
struct HttpAnswer {
    int status = 0;
    std::string body;
};
// One request to a provider: method, url, headers, form body. Errors become provider_unreachable.
using Transport = std::function<Result<HttpAnswer>(std::string_view method, std::string_view url,
                                                   const std::vector<netclient::Header>& headers, std::string_view body)>;

class OIDC {
public:
    struct Options {
        feat_auth::ClockFn clock;                           // default: the system clock
        std::chrono::milliseconds timeout = kProviderTimeout;
        std::string entra_login = std::string(kEntraLogin); // tests point the Microsoft preset at the fake provider
        netclient::ClientOptions client;                    // tests: TestSeam / resolver
        Transport transport;                                // tests only; default: netclient (see make_transport)
        std::function<std::optional<std::string>(std::string_view)> getenv;   // default std::getenv
    };
    // `cfg`, `db` and `users` must outlive the object.
    OIDC(const app::Config& cfg, db::Database& db, feat_auth::Users& users, Options options);

    using LogFn = std::function<void(app::LogLevel, std::string_view)>;
    void set_logger(LogFn fn) { log_ = std::move(fn); }

    // The enabled provider in server mode, else unknown_provider (404).
    [[nodiscard]] AuthResult<const app::OidcProvider*> provider(std::string_view provider_id) const;
    [[nodiscard]] std::string redirect_uri(std::string_view provider_id) const;
    // PRESETS[provider.preset].response_mode ("" or "form_post"); errors as provider().
    [[nodiscard]] AuthResult<std::string> response_mode(std::string_view provider_id) const;

    // (authorize URL, state). The caller binds the state to the browser with the astrala_oidc cookie.
    [[nodiscard]] AuthResult<std::pair<std::string, std::string>> start(std::string_view provider_id, std::string_view next_url);

    struct CallbackParams {
        std::optional<std::string> state, code, error, user;   // query or form_post fields (last value wins)
    };
    // (public user JSON, next_url). `cookie_state` is the astrala_oidc cookie value.
    [[nodiscard]] AuthResult<std::pair<Json, std::string>> callback(std::string_view provider_id, const CallbackParams& params,
                                                                    std::optional<std::string_view> cookie_state);

    // Pieces exposed for unit tests.
    [[nodiscard]] AuthResult<Endpoints> endpoints(const app::OidcProvider& p);
    [[nodiscard]] AuthResult<Json> validate_id_token(const app::OidcProvider& p, const Endpoints& ep, std::string_view token,
                                                     std::string_view nonce_hash);
    [[nodiscard]] AuthResult<Identity> identity_from_claims(const app::OidcProvider& p, const Endpoints& ep, Json claims,
                                                            const std::optional<std::string>& access_token, const CallbackParams& params);
    [[nodiscard]] AuthResult<Identity> identity_from_api(const app::OidcProvider& p, const Endpoints& ep, const std::string& access_token);
    [[nodiscard]] AuthResult<Json> resolve_user(const app::OidcProvider& p, const Identity& identity);
    [[nodiscard]] std::optional<std::string> mapped_role(const app::OidcProvider& p, const Identity& identity, std::string_view email) const;
    // config.oidc_secret: "" for a public client; error text as ConfigError's.
    [[nodiscard]] Result<std::string> client_secret(const app::OidcProvider& p) const;
    // Drops the cached discovery and keys (tests).
    void forget_caches();

private:
    [[nodiscard]] AuthResult<HttpAnswer> request(std::string_view method, std::string_view url,
                                                 const std::vector<netclient::Header>& headers, std::string_view body = {});
    [[nodiscard]] AuthResult<Json> get_json(std::string_view url, const std::optional<std::string>& token,
                                            std::string_view accept = "application/json");
    [[nodiscard]] AuthResult<std::vector<Json>> keys(const app::OidcProvider& p, const Endpoints& ep, bool force);
    [[nodiscard]] AuthResult<crypto::PublicKey> signing_key(const app::OidcProvider& p, const Endpoints& ep,
                                                            const std::optional<std::string>& kid, crypto::JwsAlg alg);
    [[nodiscard]] AuthResult<Json> exchange(const app::OidcProvider& p, const Endpoints& ep, std::string_view code,
                                            std::string_view verifier);
    [[nodiscard]] AuthStatus check_tenant(const app::OidcProvider& p, std::string_view tenant) const;
    void log(app::LogLevel level, std::string_view message) const {
        if (log_) log_(level, message);
    }

    const app::Config& cfg_;
    db::Database& db_;
    feat_auth::Users& users_;
    Options options_;
    LogFn log_;   // set once at install, read-only afterwards
    std::unique_ptr<netclient::Client> client_;   // made once in the constructor; Client is thread-safe

    mutable std::mutex mutex_;   // guards endpoints_ and jwks_ (the caches only)
    std::map<std::string, Endpoints, std::less<>> endpoints_;
    std::map<std::string, std::pair<std::vector<Json>, double>, std::less<>> jwks_;
};

}   // namespace astrala::feat_authx
