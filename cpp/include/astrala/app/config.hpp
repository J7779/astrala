// astrala.toml. CONTRACT header (lead): ports the dataclasses of astrala/config.py (fields, defaults). WP-01 implements
// loading, environment overrides, validation (same messages) and public_json(). Read-only after startup.
#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::app {

struct ServerConfig {
    std::string host = "127.0.0.1";
    int port = 8080;
    std::string public_url;
    std::vector<std::string> trusted_proxies;
    std::string tls_cert;
    std::string tls_key;
    int http_redirect_port = 0;                // 0..65535; with built-in TLS: plain-HTTP listener answering 308 only
    std::string log_format = "text";           // "text" | "json"
    int max_body_mb = 25;
    int max_upload_mb = 10;
    bool allow_insecure_http = false;
};

struct DatabaseConfig {
    std::string url;                           // may embed a password: never logged verbatim
};

struct OidcProvider {
    std::string id, preset = "generic", name;
    bool enabled = true;
    std::string client_id, client_secret_env, client_secret_file, issuer, tenant;
    std::vector<std::string> allowed_tenants, allowed_domains, scopes;
    std::string group_claim = "groups";
    std::map<std::string, std::string> role_map;
    bool trust_email = false;
    std::string auth_url, token_url, userinfo_url, jwks_uri;
};

struct AuthConfig {
    bool local_accounts = true;
    std::string registration = "invite";       // "open" | "invite" | "closed"
    std::vector<std::string> admin_emails, allowed_email_domains;
    bool auto_provision = true;
    std::string default_role = "user";
    int session_idle_minutes = 30;             // 1..525600; idle = no request without a passive X-Astrala-Idle >= 60
    int session_absolute_hours = 12;           // 1..8760
    bool session_active_while_running = true;  // public_json(); read by static/js/core.js only
    int login_max_attempts = 5;
    int login_window_minutes = 15;
    int lockout_minutes = 15;
    int password_min_length = 10;
    bool totp = true;
    std::string cookie_secure = "auto";        // "auto" | "true" | "false" (Python: "auto" or bool)
    std::vector<OidcProvider> oidc;
};

struct ToolsConfig {
    std::vector<std::string> admin{"*"};
    std::vector<std::string> builder{"web_search", "web_fetch", "knowledge", "todo_write"};
    std::vector<std::string> user{"web_search", "web_fetch", "knowledge", "todo_write"};
    bool builders_can_author_code = false;
    std::vector<std::string> allow_auto_mode{"admin"};
    std::vector<std::string> allow_mcp{"admin"};
    bool allow_stdio_mcp = false;
};

struct SchedulerConfig {
    double memory_budget_gb = 0;
    int max_concurrent_per_model = 1;
    int per_user_concurrent = 1;
    int queue_max = 64;
    int requests_per_minute = 30;
    std::int64_t tokens_per_day = 0;
};

struct BrandingConfig {
    std::string app_name = "Astrala";
    std::string logo;
    std::string accent;
};

struct BackendConfig {
    std::string model;
    std::vector<std::string> urls;
    std::string api_key_env;
};

struct UpdatesConfig {
    bool allow = false;
    std::string feed_url;
    std::string feed_public_key;
    std::vector<std::string> feed_download_hosts;
};

struct Config {
    std::string mode = "local";                // "local" | "server"
    ServerConfig server;
    DatabaseConfig database;
    AuthConfig auth;
    ToolsConfig tools;
    SchedulerConfig scheduler;
    BrandingConfig branding;
    UpdatesConfig updates;
    std::vector<BackendConfig> backends;
    std::vector<std::string> warnings;         // non-fatal findings printed at start
    std::string path;                          // the file it was loaded from ("" = defaults)

    [[nodiscard]] bool is_server() const noexcept { return mode == "server"; }
    // Tool names configured for a role ("*" = all), as Config.tools_for(role).
    [[nodiscard]] const std::vector<std::string>& tools_for(std::string_view role) const noexcept;
    // CFG.public_dict(): what the browser may see (no secrets, no file paths). Includes "session_idle_minutes"
    // (auth value in server mode, 0 in local mode) and "session_active_while_running" (bool).
    [[nodiscard]] Json public_json() const;
};

// Resolves the file (explicit path -> $ASTRALA_CONFIG -> <root>/astrala.toml -> none), parses it, applies the
// ASTRALA_MODE/HOST/PORT/PUBLIC_URL/DATABASE_URL/TLS_CERT/TLS_KEY overrides, validates. Errors: code "config",
// message as config.ConfigError's text.
[[nodiscard]] Result<Config> load_config(std::string_view explicit_path, std::string_view root);

}   // namespace astrala::app
