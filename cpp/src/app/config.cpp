// Python matched: astrala/config.py (sections, defaults, _Section, _check_url, _domains, _roles, _parse_*, _ENV
// overrides, _validate, find_path, load, public_dict, tools_for). C++ addition: database.url other than empty or
// sqlite: is refused (this build supports SQLite only).
#include "astrala/app/config.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <set>

#include "astrala/app/limits.hpp"
#include "astrala/app/pipeline.hpp"
#include "astrala/base/encoding.hpp"
#include "astrala/base/fs.hpp"
#include "astrala/base/text.hpp"
#include "astrala/base/toml.hpp"
#include "internal.hpp"

namespace astrala::app {

namespace {

using text::to_lower_ascii;

constexpr std::array<std::string_view, 2> kModes = {"local", "server"};
constexpr std::array<std::string_view, 3> kRoles = {"user", "builder", "admin"};
constexpr std::array<std::string_view, 3> kRegistration = {"invite", "closed", "open"};
constexpr std::array<std::string_view, 2> kLogFormats = {"text", "json"};
constexpr std::array<std::string_view, 12> kOidcPresets = {"entra", "google", "github", "gitlab", "okta", "auth0",
                                                           "keycloak", "cognito", "apple", "discord", "slack", "generic"};
constexpr std::array<std::string_view, 4> kNeedsIssuer = {"okta", "auth0", "keycloak", "cognito"};
constexpr std::array<std::string_view, 3> kEntraMulti = {"common", "organizations", "consumers"};
constexpr std::array<std::string_view, 5> kPresetHasIssuer = {"entra", "google", "gitlab", "apple", "slack"};

template <std::size_t N>
bool in(const std::array<std::string_view, N>& set, std::string_view v) {
    return std::ranges::find(set, v) != set.end();
}

Error config_error(std::string message) { return Error{"config", std::move(message), 0}; }

// Python str.isspace() over ASCII + the common Unicode spaces we can see as bytes (NBSP, U+2000..U+200A, ...).
bool has_space(std::string_view s) {
    for (std::size_t i = 0; i < s.size();) {
        const auto cp = text::decode_utf8(s, i);
        if (!cp) return true;   // invalid UTF-8 cannot come from TOML; treat as invalid
        const char32_t c = cp->value;
        if (c == ' ' || (c >= 0x09 && c <= 0x0d) || (c >= 0x1c && c <= 0x1f) || c == 0x85 || c == 0xa0 ||
            c == 0x1680 || (c >= 0x2000 && c <= 0x200a) || c == 0x2028 || c == 0x2029 || c == 0x202f ||
            c == 0x205f || c == 0x3000)
            return true;
        i += cp->length;
    }
    return false;
}

std::string choices_text(std::span<const std::string_view> choices) {
    std::string out;
    for (std::size_t i = 0; i < choices.size(); ++i) {
        if (i) out += ", ";
        out += py_repr(choices[i]);
    }
    return out;
}

// Python str.strip() (Unicode whitespace; the ASCII set covers every TOML value seen in practice).
std::string strip(std::string_view s) { return std::string(text::trim(s)); }

class Section {
public:
    Section(const Json* data, std::string where, std::vector<std::string>& warnings)
        : where_(std::move(where)), warnings_(warnings) {
        if (data != nullptr && !data->is_null()) data_ = *data;
    }
    Status check() const {
        if (!data_.is_object()) return std::unexpected(config_error(std::format("[{}] must be a table.", where_)));
        return {};
    }
    std::string label(std::string_view key) const { return where_.empty() ? std::string(key) : std::format("{}.{}", where_, key); }
    const Json* raw(std::string_view key) {
        seen_.insert(std::string(key));
        return data_.find(key);
    }
    bool has(std::string_view key) const { return data_.contains(key); }

    Result<std::string> str(std::string_view key, std::string_view def, std::span<const std::string_view> choices = {},
                            std::size_t max_len = 2048) {
        const Json* v = raw(key);
        std::string value;
        if (v == nullptr) {
            value = std::string(def);
        } else if (!v->is_string()) {
            return std::unexpected(config_error(std::format("{} must be a string.", label(key))));
        } else {
            value = v->str();
        }
        value = strip(value);
        bool control = false;
        for (char ch : value) { const auto c = static_cast<unsigned char>(ch); control = control || c < 32 || c == 127; }
        if (text::utf8_length(value) > max_len || control)
            return std::unexpected(config_error(std::format("{} is too long or contains control characters.", label(key))));
        if (!choices.empty() && std::ranges::find(choices, std::string_view(value)) == choices.end())
            return std::unexpected(config_error(std::format("{} must be one of {} (got {}).", label(key), choices_text(choices), py_repr(value))));
        return value;
    }
    Result<bool> boolean(std::string_view key, bool def) {
        const Json* v = raw(key);
        if (v == nullptr) return def;
        if (!v->is_bool()) return std::unexpected(config_error(std::format("{} must be true or false.", label(key))));
        return v->bool_or(def);
    }
    Result<std::int64_t> integer(std::string_view key, std::int64_t def, std::int64_t lo = 0, std::int64_t hi = 2147483647) {
        const Json* v = raw(key);
        std::int64_t value = def;
        if (v != nullptr) {
            if (!v->is_int()) return std::unexpected(config_error(std::format("{} must be a whole number.", label(key))));
            value = v->int_or(def);
        }
        if (value < lo || value > hi)
            return std::unexpected(config_error(std::format("{} must be between {} and {} (got {}).", label(key), lo, hi, value)));
        return value;
    }
    Result<double> number(std::string_view key, double def, double lo, double hi, const char* lo_text, const char* hi_text) {
        const Json* v = raw(key);
        double value = def;
        std::string shown;
        if (v != nullptr) {
            if (!v->is_number()) return std::unexpected(config_error(std::format("{} must be a number.", label(key))));
            value = v->double_or(def);
            shown = v->is_int() ? std::format("{}", v->int_or(0)) : python_float_repr(value, false);
        } else {
            shown = python_float_repr(value, false);
        }
        if (!(lo <= value && value <= hi))
            return std::unexpected(config_error(std::format("{} must be between {} and {} (got {}).", label(key), lo_text, hi_text, shown)));
        return value;
    }
    Result<std::vector<std::string>> str_list(std::string_view key, const std::vector<std::string>& def = {}, std::size_t max_items = 256) {
        const Json* v = raw(key);
        if (v == nullptr || v->is_null()) return def;
        bool ok = v->is_array();
        if (ok) for (const auto& x : v->items()) ok = ok && x.is_string();
        if (!ok) return std::unexpected(config_error(std::format("{} must be a list of strings.", label(key))));
        if (v->items().size() > max_items) return std::unexpected(config_error(std::format("{} has too many entries.", label(key))));
        std::vector<std::string> out;
        for (const auto& x : v->items()) {
            std::string s = strip(x.str());
            bool bad = s.empty() || text::utf8_length(s) > 512;
            for (char ch : s) bad = bad || static_cast<unsigned char>(ch) < 32;
            if (bad) return std::unexpected(config_error(std::format("{} contains an empty or invalid entry.", label(key))));
            out.push_back(std::move(s));
        }
        return out;
    }
    void done() {
        for (const auto& [k, _] : data_.members()) {
            if (!seen_.contains(k)) warnings_.push_back(std::format("Unknown setting {} ignored.", py_repr(label(k))));
        }
    }

private:
    Json data_ = Json::object();
    std::string where_;
    std::vector<std::string>& warnings_;
    std::set<std::string> seen_;
};

#define TRY_ASSIGN(lhs, expr)                         \
    do {                                              \
        auto _r = (expr);                             \
        if (!_r) return std::unexpected(_r.error());  \
        lhs = std::move(*_r);                         \
    } while (0)

bool regex_full(std::string_view pattern, std::string_view value) {
    auto re = PathPattern::compile(pattern);
    return re && re->fullmatch(value);
}

bool domain_ok(std::string_view d) {
    // ^(?=.{1,253}$)([a-z0-9]([a-z0-9-]{0,61}[a-z0-9])?\.)+[a-z0-9-]{2,63}$
    if (d.empty() || d.size() > 253) return false;
    const auto labels = text::split(d, '.');
    if (labels.size() < 2) return false;
    for (std::size_t i = 0; i < labels.size(); ++i) {
        const auto l = labels[i];
        const bool last = i + 1 == labels.size();
        for (char c : l) {
            if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) return false;
        }
        if (last) {
            if (l.size() < 2 || l.size() > 63) return false;
        } else {
            if (l.empty() || l.size() > 63 || l.front() == '-' || l.back() == '-') return false;
        }
    }
    return true;
}

Result<std::vector<std::string>> domains(const std::vector<std::string>& values, std::string_view label) {
    std::vector<std::string> out;
    for (const auto& v : values) {
        std::string d = to_lower_ascii(v);
        while (!d.empty() && d.front() == '@') d.erase(d.begin());
        if (!domain_ok(d)) return std::unexpected(config_error(std::format("{}: {} is not a domain name.", label, py_repr(v))));
        out.push_back(std::move(d));
    }
    return out;
}

Result<std::vector<std::string>> roles(std::vector<std::string> values, std::string_view label) {
    for (const auto& v : values) {
        if (!in(kRoles, v)) return std::unexpected(config_error(std::format("{}: {} is not a role (use admin, builder or user).", label, py_repr(v))));
    }
    return values;
}

Result<std::string> check_url(const std::string& value, std::string_view label, bool origin_only = false,
                              bool http_loopback_only = false) {
    if (value.empty()) return std::string();
    if (has_space(value) || value.find('\\') != std::string::npos)
        return std::unexpected(config_error(std::format("{} is not a valid URL.", label)));
    auto u = encoding::parse_url(value);
    if (!u) return std::unexpected(config_error(std::format("{} is not a valid URL.", label)));
    if ((u->scheme != "http" && u->scheme != "https") || u->host.empty())
        return std::unexpected(config_error(std::format("{} must be an http:// or https:// URL.", label)));
    if (u->has_userinfo) return std::unexpected(config_error(std::format("{} must not contain credentials.", label)));
    if (u->scheme == "http" && http_loopback_only && !security::is_loopback_host(u->host))
        return std::unexpected(config_error(std::format("{} must use https:// (plain http is accepted for loopback hosts only).", label)));
    if (origin_only) {
        if ((!u->path.empty() && u->path != "/") || !u->query.empty() || !u->fragment.empty())
            return std::unexpected(config_error(std::format(
                "{} must be an origin such as https://ai.example.com (no path, query or fragment).", label)));
        std::string out = std::format("{}://{}", u->scheme, u->netloc);
        while (!out.empty() && out.back() == '/') out.pop_back();
        return out;
    }
    if (!u->fragment.empty()) return std::unexpected(config_error(std::format("{} must not contain a fragment.", label)));
    return value;
}

Result<ServerConfig> parse_server(const Json* data, std::vector<std::string>& w) {
    Section s(data, "server", w);
    if (auto st = s.check(); !st) return std::unexpected(st.error());
    ServerConfig c;
    TRY_ASSIGN(c.host, s.str("host", "127.0.0.1", {}, 255));
    std::int64_t n = 0;
    TRY_ASSIGN(n, s.integer("port", 8080, 1, 65535));
    c.port = static_cast<int>(n);
    TRY_ASSIGN(c.public_url, s.str("public_url", ""));
    TRY_ASSIGN(c.trusted_proxies, s.str_list("trusted_proxies"));
    TRY_ASSIGN(c.tls_cert, s.str("tls_cert", ""));
    TRY_ASSIGN(c.tls_key, s.str("tls_key", ""));
    TRY_ASSIGN(n, s.integer("http_redirect_port", 0, 0, 65535));
    c.http_redirect_port = static_cast<int>(n);
    TRY_ASSIGN(c.log_format, s.str("log_format", "text", kLogFormats));
    TRY_ASSIGN(n, s.integer("max_body_mb", 25, 1, 4096));
    c.max_body_mb = static_cast<int>(n);
    TRY_ASSIGN(n, s.integer("max_upload_mb", 10, 1, 4096));
    c.max_upload_mb = static_cast<int>(n);
    TRY_ASSIGN(c.allow_insecure_http, s.boolean("allow_insecure_http", false));
    s.done();
    return c;
}

Result<OidcProvider> parse_oidc(const Json& data, std::size_t index, std::vector<std::string>& w) {
    if (!data.is_object()) return std::unexpected(config_error("[[auth.oidc]] entries must be tables."));
    const Json* ident = data.find("id");
    const std::string where = std::format("auth.oidc[{}]", ident != nullptr && ident->is_string() && !ident->str().empty()
                                                                ? ident->str() : std::format("{}", index));
    Section s(&data, where, w);
    OidcProvider p;
    TRY_ASSIGN(p.id, s.str("id", ""));
    if (!regex_full("^[a-z0-9][a-z0-9_-]{0,31}$", p.id))
        return std::unexpected(config_error(std::format(
            "{}.id must be 1-32 characters of a-z, 0-9, '-' or '_' (it becomes part of the callback URL).", where)));
    TRY_ASSIGN(p.preset, s.str("preset", in(kOidcPresets, p.id) ? p.id : std::string("generic"), kOidcPresets));
    TRY_ASSIGN(p.name, s.str("name", "", {}, 60));
    TRY_ASSIGN(p.enabled, s.boolean("enabled", true));
    TRY_ASSIGN(p.client_id, s.str("client_id", "", {}, 512));
    TRY_ASSIGN(p.client_secret_env, s.str("client_secret_env", "", {}, 128));
    TRY_ASSIGN(p.client_secret_file, s.str("client_secret_file", ""));
    TRY_ASSIGN(p.issuer, s.str("issuer", ""));
    TRY_ASSIGN(p.tenant, s.str("tenant", "", {}, 253));
    std::vector<std::string> list;
    TRY_ASSIGN(list, s.str_list("allowed_tenants"));
    for (auto& t : list) p.allowed_tenants.push_back(to_lower_ascii(t));
    TRY_ASSIGN(list, s.str_list("allowed_domains"));
    TRY_ASSIGN(p.allowed_domains, domains(list, where + ".allowed_domains"));
    TRY_ASSIGN(p.scopes, s.str_list("scopes"));
    TRY_ASSIGN(p.group_claim, s.str("group_claim", "groups", {}, 128));
    TRY_ASSIGN(p.trust_email, s.boolean("trust_email", false));
    TRY_ASSIGN(p.auth_url, s.str("auth_url", ""));
    TRY_ASSIGN(p.token_url, s.str("token_url", ""));
    TRY_ASSIGN(p.userinfo_url, s.str("userinfo_url", ""));
    TRY_ASSIGN(p.jwks_uri, s.str("jwks_uri", ""));
    const Json* role_map = s.raw("role_map");
    if (role_map != nullptr) {
        if (!role_map->is_object())
            return std::unexpected(config_error(std::format("{}.role_map must be a table of claim value -> role.", where)));
        for (const auto& [k, v] : role_map->members()) {
            if (k.empty() || !v.is_string() || !in(kRoles, v.str()))
                return std::unexpected(config_error(std::format("{}.role_map: {} must map to admin, builder or user.", where, py_repr(k))));
            p.role_map[k] = v.str();
        }
    }
    s.done();
    if (!p.enabled) return p;
    if (p.client_id.empty()) return std::unexpected(config_error(std::format("{}.client_id is required (or set enabled = false).", where)));
    if (!p.client_secret_env.empty() && !p.client_secret_file.empty())
        return std::unexpected(config_error(std::format("{}: set client_secret_env or client_secret_file, not both.", where)));
    if (!p.client_secret_env.empty() && !regex_full("^[A-Za-z_][A-Za-z0-9_]*$", p.client_secret_env))
        return std::unexpected(config_error(std::format(
            "{}.client_secret_env must be the NAME of an environment variable, not the secret itself.", where)));
    for (const auto& scope : p.scopes) {
        if (!regex_full(R"([\x21\x23-\x5b\x5d-\x7e]+)", scope))
            return std::unexpected(config_error(std::format("{}.scopes: {} is not a valid scope.", where, py_repr(scope))));
    }
    TRY_ASSIGN(p.issuer, check_url(p.issuer, where + ".issuer", false, true));
    TRY_ASSIGN(p.auth_url, check_url(p.auth_url, where + ".auth_url", false, true));
    TRY_ASSIGN(p.token_url, check_url(p.token_url, where + ".token_url", false, true));
    TRY_ASSIGN(p.userinfo_url, check_url(p.userinfo_url, where + ".userinfo_url", false, true));
    TRY_ASSIGN(p.jwks_uri, check_url(p.jwks_uri, where + ".jwks_uri", false, true));
    if (!regex_full("[A-Za-z0-9_:./-]+", p.group_claim.empty() ? std::string("x") : p.group_claim))
        return std::unexpected(config_error(std::format("{}.group_claim is not a valid claim name.", where)));
    const bool manual = !p.auth_url.empty() && !p.token_url.empty() && (!p.jwks_uri.empty() || !p.userinfo_url.empty());
    if (in(kNeedsIssuer, p.preset) && p.issuer.empty())
        return std::unexpected(config_error(std::format("{}.issuer is required for the {} preset.", where, py_repr(p.preset))));
    if (p.preset == "generic" && p.issuer.empty() && !manual)
        return std::unexpected(config_error(std::format("{}: set issuer, or auth_url + token_url + (jwks_uri or userinfo_url).", where)));
    if (!p.jwks_uri.empty() && p.issuer.empty() && !in(kPresetHasIssuer, p.preset))
        return std::unexpected(config_error(std::format(
            "{}: jwks_uri without issuer. Set issuer to the exact `iss` value of the provider's ID tokens (or leave "
            "jwks_uri out and set userinfo_url for a plain OAuth 2.0 provider).", where)));
    if (p.preset == "entra") {
        const std::string tenant = to_lower_ascii(p.tenant);
        if (tenant.empty() || !regex_full("^[A-Za-z0-9][A-Za-z0-9.-]{0,252}$", tenant))
            return std::unexpected(config_error(std::format(
                "{}.tenant is required: a tenant id/domain, or 'organizations' / 'common' for multi-tenant.", where)));
        p.tenant = tenant;
        for (const auto& t : p.allowed_tenants) {
            if (t != "*" && !regex_full("^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$", t))
                return std::unexpected(config_error(std::format("{}.allowed_tenants entries must be tenant ids (GUIDs) or \"*\".", where)));
        }
        if (in(kEntraMulti, tenant) && p.allowed_tenants.empty())
            return std::unexpected(config_error(std::format(
                "{}: multi-tenant sign-in ({}) needs allowed_tenants = [\"<tenant id>\", …] (or [\"*\"] to accept every "
                "Microsoft tenant explicitly).", where, py_repr(tenant))));
    }
    if (p.preset == "apple" && p.client_secret_env.empty() && p.client_secret_file.empty())
        return std::unexpected(config_error(std::format(
            "{}: Sign in with Apple needs client_secret_file (or client_secret_env) holding the signed client-secret JWT.", where)));
    if (p.name.empty()) {
        static const std::map<std::string_view, std::string_view> names = {
            {"entra", "Microsoft"}, {"google", "Google"}, {"github", "GitHub"}, {"gitlab", "GitLab"}, {"okta", "Okta"},
            {"auth0", "Auth0"}, {"keycloak", "Keycloak"}, {"cognito", "Amazon Cognito"}, {"apple", "Apple"},
            {"discord", "Discord"}, {"slack", "Slack"}};
        const auto it = names.find(p.preset);
        p.name = it != names.end() ? std::string(it->second) : std::string("Single sign-on");
    }
    return p;
}

Result<AuthConfig> parse_auth(const Json* data, std::vector<std::string>& w) {
    Section s(data, "auth", w);
    if (auto st = s.check(); !st) return std::unexpected(st.error());
    AuthConfig c;
    const Json* cs = s.raw("cookie_secure");
    if (cs == nullptr || (cs->is_string() && cs->str() == "auto")) {
        c.cookie_secure = "auto";
    } else if (cs->is_bool()) {
        c.cookie_secure = cs->bool_or(false) ? "true" : "false";
    } else {
        return std::unexpected(config_error("auth.cookie_secure must be \"auto\", true or false."));
    }
    std::vector<std::string> emails;
    TRY_ASSIGN(emails, s.str_list("admin_emails"));
    for (auto& e : emails) {
        e = to_lower_ascii(e);
        if (!regex_full(R"(^[^@\s]+@[^@\s]+\.[^@\s]+$)", e))
            return std::unexpected(config_error(std::format("auth.admin_emails: {} is not an email address.", py_repr(e))));
    }
    c.admin_emails = std::move(emails);
    TRY_ASSIGN(c.local_accounts, s.boolean("local_accounts", true));
    TRY_ASSIGN(c.registration, s.str("registration", "invite", kRegistration));
    std::vector<std::string> list;
    TRY_ASSIGN(list, s.str_list("allowed_email_domains"));
    TRY_ASSIGN(c.allowed_email_domains, domains(list, "auth.allowed_email_domains"));
    TRY_ASSIGN(c.auto_provision, s.boolean("auto_provision", true));
    TRY_ASSIGN(c.default_role, s.str("default_role", "user", kRoles));
    std::int64_t n = 0;
    TRY_ASSIGN(n, s.integer("session_idle_minutes", 30, 1, 525600));
    c.session_idle_minutes = static_cast<int>(n);
    TRY_ASSIGN(n, s.integer("session_absolute_hours", 12, 1, 8760));
    c.session_absolute_hours = static_cast<int>(n);
    TRY_ASSIGN(c.session_active_while_running, s.boolean("session_active_while_running", true));
    TRY_ASSIGN(n, s.integer("login_max_attempts", 5, 1, 1000));
    c.login_max_attempts = static_cast<int>(n);
    TRY_ASSIGN(n, s.integer("login_window_minutes", 15, 1, 1440));
    c.login_window_minutes = static_cast<int>(n);
    TRY_ASSIGN(n, s.integer("lockout_minutes", 15, 1, 1440));
    c.lockout_minutes = static_cast<int>(n);
    TRY_ASSIGN(n, s.integer("password_min_length", 10, 8, 128));
    c.password_min_length = static_cast<int>(n);
    TRY_ASSIGN(c.totp, s.boolean("totp", true));
    const Json* providers = s.raw("oidc");
    if (providers != nullptr) {
        if (!providers->is_array()) return std::unexpected(config_error("auth.oidc must be written as [[auth.oidc]] tables."));
        for (std::size_t i = 0; i < providers->items().size(); ++i) {
            OidcProvider p;
            TRY_ASSIGN(p, parse_oidc(providers->items()[i], i, w));
            for (const auto& q : c.oidc) {
                if (q.id == p.id) return std::unexpected(config_error(std::format("auth.oidc: duplicate provider id {}.", py_repr(p.id))));
            }
            c.oidc.push_back(std::move(p));
        }
    }
    s.done();
    return c;
}

Result<ToolsConfig> parse_tools(const Json* data, std::vector<std::string>& w) {
    Section s(data, "tools", w);
    if (auto st = s.check(); !st) return std::unexpected(st.error());
    const ToolsConfig d;
    ToolsConfig c;
    TRY_ASSIGN(c.admin, s.str_list("admin", d.admin));
    TRY_ASSIGN(c.builder, s.str_list("builder", d.builder));
    TRY_ASSIGN(c.user, s.str_list("user", d.user));
    TRY_ASSIGN(c.builders_can_author_code, s.boolean("builders_can_author_code", false));
    std::vector<std::string> list;
    TRY_ASSIGN(list, s.str_list("allow_auto_mode", d.allow_auto_mode));
    TRY_ASSIGN(c.allow_auto_mode, roles(list, "tools.allow_auto_mode"));
    TRY_ASSIGN(list, s.str_list("allow_mcp", d.allow_mcp));
    TRY_ASSIGN(c.allow_mcp, roles(list, "tools.allow_mcp"));
    TRY_ASSIGN(c.allow_stdio_mcp, s.boolean("allow_stdio_mcp", false));
    s.done();
    return c;
}

Result<SchedulerConfig> parse_scheduler(const Json* data, std::vector<std::string>& w) {
    Section s(data, "scheduler", w);
    if (auto st = s.check(); !st) return std::unexpected(st.error());
    SchedulerConfig c;
    TRY_ASSIGN(c.memory_budget_gb, s.number("memory_budget_gb", 0, 0, 65536, "0", "65536"));
    std::int64_t n = 0;
    TRY_ASSIGN(n, s.integer("max_concurrent_per_model", 1, 1, 1024));
    c.max_concurrent_per_model = static_cast<int>(n);
    TRY_ASSIGN(n, s.integer("per_user_concurrent", 1, 1, 1024));
    c.per_user_concurrent = static_cast<int>(n);
    TRY_ASSIGN(n, s.integer("queue_max", 64, 0, 100000));
    c.queue_max = static_cast<int>(n);
    TRY_ASSIGN(n, s.integer("requests_per_minute", 30, 0, 1000000));
    c.requests_per_minute = static_cast<int>(n);
    TRY_ASSIGN(c.tokens_per_day, s.integer("tokens_per_day", 0, 0, 9007199254740992LL));
    s.done();
    return c;
}

Result<BrandingConfig> parse_branding(const Json* data, std::vector<std::string>& w) {
    Section s(data, "branding", w);
    if (auto st = s.check(); !st) return std::unexpected(st.error());
    BrandingConfig c;
    TRY_ASSIGN(c.app_name, s.str("app_name", "Astrala", {}, 40));
    if (c.app_name.empty()) c.app_name = "Astrala";
    TRY_ASSIGN(c.logo, s.str("logo", "", {}, 512));
    TRY_ASSIGN(c.accent, s.str("accent", "", {}, 7));
    s.done();
    if (!c.accent.empty() && !regex_full("^#(?:[0-9a-fA-F]{3}|[0-9a-fA-F]{6})$", c.accent))
        return std::unexpected(config_error("branding.accent must be a hex colour such as #5847c8."));
    if (!c.logo.empty() && (c.logo.front() != '/' || c.logo.starts_with("//") ||
                            c.logo.find_first_of("\\\"'<> ") != std::string::npos))
        return std::unexpected(config_error("branding.logo must be a same-origin path such as /static/brand/custom.svg."));
    return c;
}

Result<std::vector<BackendConfig>> parse_backends(const Json* data, std::vector<std::string>& w) {
    std::vector<BackendConfig> out;
    if (data == nullptr || data->is_null()) return out;
    if (!data->is_array()) return std::unexpected(config_error("backends must be written as [[backends]] tables."));
    for (std::size_t i = 0; i < data->items().size(); ++i) {
        Section s(&data->items()[i], std::format("backends[{}]", i), w);
        if (auto st = s.check(); !st) return std::unexpected(st.error());
        BackendConfig b;
        TRY_ASSIGN(b.model, s.str("model", "", {}, 256));
        TRY_ASSIGN(b.urls, s.str_list("urls"));
        TRY_ASSIGN(b.api_key_env, s.str("api_key_env", "", {}, 128));
        s.done();
        if (b.model.empty()) return std::unexpected(config_error(std::format("backends[{}].model is required.", i)));
        if (b.urls.empty()) return std::unexpected(config_error(std::format("backends[{}].urls needs at least one URL.", i)));
        for (auto& u : b.urls) TRY_ASSIGN(u, check_url(u, std::format("backends[{}].urls", i)));
        if (!b.api_key_env.empty() && !regex_full("^[A-Za-z_][A-Za-z0-9_]*$", b.api_key_env))
            return std::unexpected(config_error(std::format("backends[{}].api_key_env must be the NAME of an environment variable.", i)));
        out.push_back(std::move(b));
    }
    return out;
}

struct EnvOverride {
    std::string_view env, section, key;
    bool is_int;
};
constexpr std::array<EnvOverride, 7> kEnvOverrides = {{
    {"ASTRALA_MODE", "", "mode", false},
    {"ASTRALA_HOST", "server", "host", false},
    {"ASTRALA_PORT", "server", "port", true},
    {"ASTRALA_PUBLIC_URL", "server", "public_url", false},
    {"ASTRALA_DATABASE_URL", "database", "url", false},
    {"ASTRALA_TLS_CERT", "server", "tls_cert", false},
    {"ASTRALA_TLS_KEY", "server", "tls_key", false},
}};

Status apply_env(Json& data) {
    for (const auto& o : kEnvOverrides) {
        const char* raw = std::getenv(std::string(o.env).c_str());
        if (raw == nullptr || *raw == '\0') continue;
        Json value{std::string(raw)};
        if (o.is_int) {
            std::string t(text::trim(raw));
            std::erase(t, '_');
            auto n = text::parse_int<std::int64_t>(t);
            if (!n) return std::unexpected(config_error(std::format("{} must be a whole number.", o.env)));
            value = Json(*n);
        }
        if (o.section.empty()) {
            data.set(o.key, std::move(value));
            continue;
        }
        Json* table = data.find_mutable(o.section);
        if (table == nullptr) {
            data.set(o.section, Json::object());
            table = data.find_mutable(o.section);
        }
        if (!table->is_object()) return std::unexpected(config_error(std::format("[{}] must be a table.", o.section)));
        table->set(o.key, std::move(value));
    }
    return {};
}

bool is_file(const std::string& p) {
    std::error_code ec;
    std::string path = p;
    if (path.starts_with("~")) {
        if (const char* home = std::getenv("HOME")) path = std::string(home) + path.substr(1);
    }
    return std::filesystem::is_regular_file(path, ec);
}

Status validate(Config& cfg) {
    auto& srv = cfg.server;
    TRY_ASSIGN(srv.public_url, check_url(srv.public_url, "server.public_url", true));
    if (srv.host.empty() || has_space(srv.host) || srv.host.find_first_of("/@") != std::string::npos)
        return std::unexpected(config_error("server.host must be a host name or IP address."));
    for (const auto& entry : srv.trusted_proxies) {
        if (!security::valid_network(entry))
            return std::unexpected(config_error(std::format("server.trusted_proxies: {} is not an IP address or CIDR range.", py_repr(entry))));
    }
    if (srv.tls_cert.empty() != srv.tls_key.empty())
        return std::unexpected(config_error("server.tls_cert and server.tls_key must be set together."));
    if (!srv.tls_cert.empty() && !is_file(srv.tls_cert)) return std::unexpected(config_error("server.tls_cert: file not found."));
    if (!srv.tls_key.empty() && !is_file(srv.tls_key)) return std::unexpected(config_error("server.tls_key: file not found."));
    if (srv.max_upload_mb > srv.max_body_mb)
        return std::unexpected(config_error("server.max_upload_mb cannot be larger than server.max_body_mb."));
    const std::string& url = cfg.database.url;
    if (!url.empty()) {
        const std::string scheme = to_lower_ascii(url.substr(0, url.find(':')));
        if (scheme != "sqlite" && scheme != "postgresql" && scheme != "postgres")
            return std::unexpected(config_error("database.url must be empty (SQLite in the data folder), sqlite:… or postgresql://…"));
        if (scheme != "sqlite")   // C++ build: SQLite only (ARCHITECTURE §3.2)
            return std::unexpected(config_error(
                "database.url names a PostgreSQL database, but this build of Astrala supports SQLite only: leave "
                "database.url empty (SQLite in the data folder) or use sqlite:…"));
    }
    const bool tls = !srv.tls_cert.empty() && !srv.tls_key.empty();
    if (!cfg.is_server()) {
        if (!security::is_loopback_host(srv.host))
            return std::unexpected(config_error(
                "mode = \"local\" has no login, so server.host must stay on loopback (127.0.0.1). Use mode = \"server\" "
                "to listen on the network."));
        if (!cfg.auth.oidc.empty()) cfg.warnings.emplace_back("auth.oidc providers are ignored in local mode.");
        return {};
    }
    const bool any_oidc = std::ranges::any_of(cfg.auth.oidc, [](const OidcProvider& p) { return p.enabled; });
    if (srv.public_url.empty())
        cfg.warnings.emplace_back("server.public_url is not set: links (invitations, single sign-on) cannot be built and only "
                                  "IP-address or loopback Host headers are accepted.");
    if (any_oidc && srv.public_url.empty())
        return std::unexpected(config_error("server.public_url is required when a sign-in provider ([[auth.oidc]]) is enabled."));
    if (!cfg.auth.local_accounts && !any_oidc)
        return std::unexpected(config_error("Nobody could sign in: auth.local_accounts is false and no [[auth.oidc]] provider is enabled."));
    const bool https = srv.public_url.starts_with("https://");
    if (cfg.auth.cookie_secure == "false" && https)
        cfg.warnings.emplace_back("auth.cookie_secure = false with an https public_url: session cookies will lack Secure.");
    if (cfg.auth.registration == "open" && cfg.auth.allowed_email_domains.empty())
        cfg.warnings.emplace_back("auth.registration = \"open\": anyone who can reach this server can create an account.");
    if (https && !tls && srv.trusted_proxies.empty())
        cfg.warnings.emplace_back(
            "server.public_url is https but this server does not terminate TLS and server.trusted_proxies is empty: list "
            "your reverse proxy there, otherwise every client appears to come from the proxy's address (shared rate "
            "limits) and https cannot be detected.");
    if (!https && !tls && !security::is_loopback_host(srv.host) && srv.trusted_proxies.empty())
        cfg.warnings.emplace_back("Server mode without TLS: passwords and session cookies travel unencrypted. Set "
                                  "server.tls_cert/tls_key or put a TLS reverse proxy in front.");
    return {};
}

}   // namespace

Result<Config> config_from_json(Json data, std::string path) {
    if (!data.is_object()) return std::unexpected(config_error("The configuration must be a TOML table."));
    if (auto st = apply_env(data); !st) return std::unexpected(st.error());
    Config cfg;
    cfg.path = std::move(path);
    Section top(&data, "", cfg.warnings);
    TRY_ASSIGN(cfg.mode, top.str("mode", "local", kModes));
    TRY_ASSIGN(cfg.server, parse_server(top.raw("server"), cfg.warnings));
    {
        Section db(top.raw("database"), "database", cfg.warnings);
        if (auto st = db.check(); !st) return std::unexpected(st.error());
        TRY_ASSIGN(cfg.database.url, db.str("url", ""));
        db.done();
    }
    TRY_ASSIGN(cfg.auth, parse_auth(top.raw("auth"), cfg.warnings));
    TRY_ASSIGN(cfg.tools, parse_tools(top.raw("tools"), cfg.warnings));
    TRY_ASSIGN(cfg.scheduler, parse_scheduler(top.raw("scheduler"), cfg.warnings));
    TRY_ASSIGN(cfg.branding, parse_branding(top.raw("branding"), cfg.warnings));
    {
        Section upd(top.raw("updates"), "updates", cfg.warnings);
        if (auto st = upd.check(); !st) return std::unexpected(st.error());
        TRY_ASSIGN(cfg.updates.allow, upd.boolean("allow", false));
        TRY_ASSIGN(cfg.updates.feed_url, upd.str("feed_url", ""));
        TRY_ASSIGN(cfg.updates.feed_public_key, upd.str("feed_public_key", ""));
        TRY_ASSIGN(cfg.updates.feed_download_hosts, upd.str_list("feed_download_hosts", {}, 16));
        upd.done();
    }
    TRY_ASSIGN(cfg.backends, parse_backends(top.raw("backends"), cfg.warnings));
    top.done();
    if (auto st = validate(cfg); !st) return std::unexpected(st.error());
    return cfg;
}

Result<Config> load_config(std::string_view explicit_path, std::string_view root) {
    std::string source;
    auto expand = [](std::string p) {
        if (p.starts_with("~")) {
            if (const char* home = std::getenv("HOME")) p = std::string(home) + p.substr(1);
        }
        return p;
    };
    if (!explicit_path.empty()) {
        source = expand(std::string(explicit_path));
    } else if (const char* env = std::getenv("ASTRALA_CONFIG"); env != nullptr && *env != '\0') {
        source = expand(env);
    } else if (!root.empty()) {
        const std::string def = std::string(root) + "/astrala.toml";
        std::error_code ec;
        if (std::filesystem::is_regular_file(def, ec)) source = def;
    }
    Json data = Json::object();
    if (!source.empty()) {
        std::error_code ec;
        if (!std::filesystem::exists(source, ec))
            return std::unexpected(config_error(std::format("Configuration file not found: {}", source)));
        auto bytes = fs::read_file(source, kMaxConfigFileBytes);
        if (!bytes) return std::unexpected(config_error(std::format("Cannot read configuration file {}: {}", source, bytes.error().message)));
        auto parsed = toml::parse(*bytes);
        if (!parsed) return std::unexpected(config_error(std::format("{}: invalid TOML: {}", source, parsed.error().message)));
        data = std::move(*parsed);
    }
    return config_from_json(std::move(data), source);
}

const std::vector<std::string>& Config::tools_for(std::string_view role) const noexcept {
    static const std::vector<std::string> none;
    if (role == "admin") return tools.admin;
    if (role == "builder") return tools.builder;
    if (role == "user") return tools.user;
    return none;
}

Json Config::public_json() const {
    const bool srv = is_server();
    Json providers = Json::array();
    if (srv) {
        for (const auto& p : auth.oidc) {
            if (p.enabled) providers.push_back(Json::object({{"id", p.id}, {"name", p.name}, {"preset", p.preset}}));
        }
    }
    return Json::object({
        {"mode", mode},
        {"branding", Json::object({{"app_name", branding.app_name}, {"logo", branding.logo}, {"accent", branding.accent}})},
        {"registration", srv ? auth.registration : std::string("closed")},
        {"local_accounts", srv && auth.local_accounts},
        {"totp", srv && auth.totp},
        {"password_min_length", auth.password_min_length},
        {"session_idle_minutes", srv ? auth.session_idle_minutes : 0},
        {"session_active_while_running", auth.session_active_while_running},
        {"providers", std::move(providers)},
    });
}

std::string py_repr(std::string_view s) {
    const bool has_single = s.find('\'') != std::string_view::npos;
    const bool has_double = s.find('"') != std::string_view::npos;
    const char quote = has_single && !has_double ? '"' : '\'';
    std::string out(1, quote);
    for (char ch : s) { const auto c = static_cast<unsigned char>(ch);
        if (c == '\\') out += "\\\\";
        else if (c == static_cast<unsigned char>(quote)) { out += '\\'; out += static_cast<char>(c); }
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (c < 0x20 || c == 0x7f) out += std::format("\\x{:02x}", static_cast<unsigned>(c));
        else out += static_cast<char>(c);
    }
    out += quote;
    return out;
}

}   // namespace astrala::app
