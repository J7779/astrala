// Who is making a request. CONTRACT header (lead): ports astrala/auth/principal.py and the role ranks of
// astrala/access.py. Implementations add nothing here; the auth package (WP-02) creates principals.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace astrala::app {

// Roles in ascending privilege. `public_` is a policy level only (no principal ever has it).
enum class Role : std::uint8_t { public_ = 0, user = 1, builder = 2, admin = 3 };

// "public" | "user" | "builder" | "admin" -> Role; anything else -> nullopt (unknown roles never pass a check).
[[nodiscard]] std::optional<Role> parse_role(std::string_view text) noexcept;
// The Python spelling of a role ("user", ...); `public_` -> "public".
[[nodiscard]] std::string_view role_name(Role role) noexcept;

// How the caller authenticated (Principal.via in Python).
enum class Via : std::uint8_t {
    local,      // local mode: the implicit owner
    session,    // session cookie (server mode)
    api_key,    // personal API key `ak_...` (only /v1/, /ollama/ and the "runs" surface, see ARCHITECTURE §4.2)
    web_key,    // published-agent web key `wk_` / `ws_` (set by the publish package for its own surface)
    // Added 2026-12-09 (item 31; value 4, after web_key, so stored integers stay valid): a background run's
    // principal (Python via="run"). Built in-process only (feat_runs); no request header, cookie, key or token ever
    // yields it, and the pipeline drops one an authenticator returns. Never more privileged than `session`: it has
    // no CSRF token, so every state-changing request with it is refused, and every session-only action
    // (re-authentication, password, sign-out, admin user management, key management) refuses it.
    run,
};

// Added 2026-12-09 (item 31): the Python spelling of `via` ("local", "session", "api_key", "web_key", "run").
// Inline so packages that use only the headers (no astrala_app link) can call it.
[[nodiscard]] constexpr std::string_view via_name(Via via) noexcept {
    switch (via) {
        case Via::local: return "local";
        case Via::session: return "session";
        case Via::api_key: return "api_key";
        case Via::web_key: return "web_key";
        case Via::run: return "run";
    }
    return "session";
}

// Scopes a personal API key or a web key carries. Empty optional = no restriction from the key itself.
struct KeyScope {
    std::string key_id;                               // api_keys.id / web_keys.id
    std::vector<std::string> surfaces;                // e.g. "chat", "runs", "ollama"; empty = all surfaces
    std::vector<std::string> models;                  // allowed model ids; empty = all
    std::optional<std::int64_t> requests_per_minute;  // per-key rate
    std::optional<std::int64_t> tokens_per_day;       // per-key token quota
    std::vector<std::string> origins;                 // web keys: allowed embedding origins
    std::string agent_id;                             // web keys: the published agent this key belongs to
};

// The caller. Value type: copy it into background work; never keep a reference to a request's principal.
// Secrets (raw session token, CSRF token) are never stored here; only the session hash used for revocation.
struct Principal {
    std::string id;                    // account id; "owner" for the local owner
    std::string email;                 // empty when unknown
    std::string name;
    Role role = Role::user;
    Via via = Via::session;
    std::string session_hash;          // auth_sessions key (hash), empty unless via == session
    std::optional<KeyScope> key;       // set when via == api_key or via == web_key

    [[nodiscard]] bool is_admin() const noexcept { return role == Role::admin; }
    [[nodiscard]] bool is_builder() const noexcept { return role == Role::admin || role == Role::builder; }
    // True when this principal's role is `need` or higher (Principal.at_least).
    [[nodiscard]] bool at_least(Role need) const noexcept { return static_cast<int>(role) >= static_cast<int>(need); }
};

// The implicit local-mode owner (LOCAL_OWNER): id "owner", name "Owner", role admin, via local.
[[nodiscard]] const Principal& local_owner() noexcept;

}   // namespace astrala::app
