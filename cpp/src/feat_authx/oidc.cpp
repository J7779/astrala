// Port of astrala/auth/oidc.py (and config.Config.oidc_secret). Every check, refusal code and public text of the
// Python module is kept; see oidc.hpp for the flow and the thread model.
#include "oidc.hpp"

#include <algorithm>
#include <cstdlib>
#include <format>
#include <utility>

#include "astrala/base/fs.hpp"
#include "astrala/crypto/bytes.hpp"
#include "astrala/crypto/codec.hpp"
#include "astrala/crypto/hash.hpp"
#include "internal.hpp"   // feat_auth::detail (utf8_len, quote_all)

namespace astrala::feat_authx {

namespace {

using app::OidcProvider;
using feat_auth::py_lower;
using feat_auth::py_strip;

AuthError unreachable(std::string_view code = "provider_unreachable") { return AuthError{std::string(code), std::string(kUnreachable), 502, 0}; }
AuthError misconfigured() { return unreachable("provider_misconfigured"); }
AuthError generic(std::string_view code) { return AuthError{std::string(code), std::string(kGenericFail), 400, 0}; }
AuthError internal(const Error& e) { return feat_auth::internal_error(e); }

const std::vector<std::pair<std::string_view, Preset>>& presets() {
    static const std::vector<std::pair<std::string_view, Preset>> table = [] {
        std::vector<std::pair<std::string_view, Preset>> t;
        t.push_back({"entra", Preset{.label = "Microsoft", .issuer = "https://login.microsoftonline.com/{tenant}/v2.0", .group_claims = {"roles"}}});
        t.push_back({"google", Preset{.label = "Google", .issuer = "https://accounts.google.com", .tenant_claim = "hd"}});
        t.push_back({"github", Preset{.label = "GitHub", .kind = "oauth2", .scopes = {"read:user", "user:email"},
                                      .auth_url = "https://github.com/login/oauth/authorize",
                                      .token_url = "https://github.com/login/oauth/access_token",
                                      .userinfo_url = "https://api.github.com/user"}});
        t.push_back({"gitlab", Preset{.label = "GitLab", .issuer = "https://gitlab.com", .group_claims = {"groups_direct"}}});
        t.push_back({"okta", Preset{.label = "Okta"}});
        t.push_back({"auth0", Preset{.label = "Auth0"}});
        t.push_back({"keycloak", Preset{.label = "Keycloak"}});
        t.push_back({"cognito", Preset{.label = "Amazon Cognito", .group_claims = {"cognito:groups"}}});
        t.push_back({"apple", Preset{.label = "Apple", .issuer = "https://appleid.apple.com", .scopes = {"openid", "email", "name"},
                                     .response_mode = "form_post"}});
        t.push_back({"discord", Preset{.label = "Discord", .kind = "oauth2", .scopes = {"identify", "email"},
                                       .auth_url = "https://discord.com/oauth2/authorize",
                                       .token_url = "https://discord.com/api/oauth2/token",
                                       .userinfo_url = "https://discord.com/api/users/@me"}});
        t.push_back({"slack", Preset{.label = "Slack", .issuer = "https://slack.com", .tenant_claim = "https://slack.com/team_id"}});
        t.push_back({"generic", Preset{.label = "Single sign-on"}});
        return t;
    }();
    return table;
}

constexpr std::string_view kEntraMulti[] = {"common", "organizations", "consumers"};   // config.ENTRA_MULTI
bool entra_multi(std::string_view tenant) { return std::ranges::find(kEntraMulti, tenant) != std::end(kEntraMulti); }

int role_rank(std::string_view role) {   // config.ROLE_RANK
    if (role == "user") return 0;
    if (role == "builder") return 1;
    if (role == "admin") return 2;
    return -1;
}

std::string rstrip_slash(std::string_view s) {
    while (!s.empty() && s.back() == '/') s.remove_suffix(1);
    return std::string(s);
}

std::string replace_all(std::string s, std::string_view what, std::string_view with) {
    for (std::size_t at = s.find(what); at != std::string::npos; at = s.find(what, at + with.size())) s.replace(at, what.size(), with);
    return s;
}

std::string ascii_lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

struct SplitUrl {
    std::string scheme, hostname, origin;   // origin = scheme://netloc (for the trusted-origin list)
};
// urllib.parse.urlsplit: scheme (lower-cased) and hostname (lower-cased, without userinfo, port, brackets).
SplitUrl split_url(std::string_view url) {
    SplitUrl out;
    const auto colon = url.find(':');
    if (colon == std::string_view::npos || colon == 0) return out;
    const std::string_view scheme = url.substr(0, colon);
    if (!std::ranges::all_of(scheme, [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.'; })) return out;
    out.scheme = ascii_lower(scheme);
    std::string_view rest = url.substr(colon + 1);
    if (!rest.starts_with("//")) return out;
    rest.remove_prefix(2);
    const std::string_view netloc = rest.substr(0, rest.find_first_of("/?#"));
    out.origin = out.scheme + "://" + std::string(netloc);
    std::string_view host = netloc;
    if (const auto at = host.rfind('@'); at != std::string_view::npos) host.remove_prefix(at + 1);
    if (host.starts_with('[')) {
        const auto end = host.find(']');
        host = end == std::string_view::npos ? host.substr(1) : host.substr(1, end - 1);
    } else if (const auto c = host.find(':'); c != std::string_view::npos) {
        host = host.substr(0, c);
    }
    out.hostname = ascii_lower(host);
    return out;
}

bool is_loopback(std::string_view host) { return host == "localhost" || host == "127.0.0.1" || host == "::1"; }

std::string json_text(const Json& v) { return v.is_string() ? v.str() : std::string(); }

Json::ParseOptions provider_parse() {
    Json::ParseOptions o;
    o.max_depth = kMaxProviderJsonDepth;
    o.max_bytes = kMaxResponseBytes;
    return o;
}

}   // namespace

// ------------------------------------------------------------------------------------------------ pure helpers
const Preset* find_preset(std::string_view name) noexcept {
    for (const auto& [n, p] : presets()) {
        if (n == name) return &p;
    }
    return nullptr;
}

std::vector<std::string_view> preset_names() {
    std::vector<std::string_view> out;
    for (const auto& [n, p] : presets()) out.push_back(n);
    return out;
}

std::string pkce_challenge(std::string_view verifier) {
    const auto digest = crypto::sha256(verifier);
    return crypto::codec::base64url_encode(digest);
}

std::optional<bool> tristate(const Json& value) {
    if (value.is_bool()) return value.bool_or(false);
    if (value.is_string()) {
        const std::string v = py_lower(py_strip(value.str()));
        if (v == "true") return true;
        if (v == "false") return false;
    }
    return std::nullopt;
}

const Json* claim_path(const Json& claims, std::string_view path) {
    if (const Json* direct = claims.find(path)) return direct;
    const Json* node = &claims;
    std::string_view rest = path;
    while (true) {
        const auto dot = rest.find('.');
        const std::string_view part = rest.substr(0, dot);
        if (!node->is_object()) return nullptr;
        node = node->find(part);
        if (node == nullptr) return nullptr;
        if (dot == std::string_view::npos) return node;
        rest = rest.substr(dot + 1);
    }
}

std::vector<std::string> string_list(const Json* value) {
    std::vector<std::string> out;
    if (value == nullptr) return out;
    if (value->is_string()) {
        if (!value->str().empty()) out.push_back(value->str());
        return out;
    }
    if (value->is_array()) {
        const auto& items = value->items();
        const std::size_t n = std::min(items.size(), kMaxGroups);
        for (std::size_t i = 0; i < n; ++i) {
            if (items[i].is_string() && !items[i].str().empty()) out.push_back(items[i].str());
        }
    }
    return out;
}

AuthResult<std::string> check_endpoint(const Json& url) {
    if (!url.is_string() || url.str().empty()) return std::string();
    const SplitUrl u = split_url(url.str());
    if (u.scheme == "https" && !u.hostname.empty()) return url.str();
    if (u.scheme == "http" && is_loopback(u.hostname)) return url.str();
    return std::unexpected(misconfigured());
}

std::string urlencode(const std::vector<std::pair<std::string, std::string>>& pairs) {
    auto plus = [](std::string_view s) { return replace_all(feat_auth::detail::quote_all(s), "%20", "+"); };
    std::string out;
    for (const auto& [k, v] : pairs) {
        if (!out.empty()) out.push_back('&');
        out += plus(k);
        out.push_back('=');
        out += plus(v);
    }
    return out;
}

bool is_guid(std::string_view s) noexcept {
    if (s.size() != 36) return false;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (c != '-') return false;
        } else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
            return false;
        }
    }
    return true;
}

// ------------------------------------------------------------------------------------------------ OIDC
OIDC::OIDC(const app::Config& cfg, db::Database& db, feat_auth::Users& users, Options options)
    : cfg_(cfg), db_(db), users_(users), options_(std::move(options)) {
    if (!options_.clock) options_.clock = [] {
        return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
    };
    if (!options_.getenv) options_.getenv = [](std::string_view name) -> std::optional<std::string> {
        const char* v = std::getenv(std::string(name).c_str());
        if (v == nullptr) return std::nullopt;
        return std::string(v);
    };
    // Outbound policy (deliberately stricter than httpx, which had none): methods GET/POST, any port, redirects not
    // followed (oidc.py follow_redirects=False), environment proxies never used (netclient), and only the origins the
    // operator configured (issuer, manual endpoints) may be private or loopback addresses; an endpoint a discovery
    // document names on any other origin must resolve to public addresses.
    netclient::Policy policy = netclient::Policy::public_only();
    policy.allowed_ports.clear();
    policy.allowed_methods = {"GET", "POST"};
    for (const OidcProvider& p : cfg_.auth.oidc) {
        const Preset* preset = find_preset(p.preset);
        std::string issuer = p.issuer;
        if (issuer.empty() && preset != nullptr && !preset->issuer.empty()) {
            issuer = replace_all(replace_all(std::string(preset->issuer), kEntraLogin, options_.entra_login), "{tenant}", p.tenant);
        }
        for (const std::string* url : {static_cast<const std::string*>(&issuer), &p.auth_url, &p.token_url, &p.userinfo_url, &p.jwks_uri}) {
            if (url->empty()) continue;
            const SplitUrl u = split_url(*url);
            if (u.origin.empty()) continue;
            if (auto o = netclient::parse_origin(u.origin)) policy.trusted_origins.push_back(*o);
        }
    }
    client_ = std::make_unique<netclient::Client>(std::move(policy), options_.client);
}

void OIDC::forget_caches() {
    std::scoped_lock lock(mutex_);
    endpoints_.clear();
    jwks_.clear();
}

AuthResult<const OidcProvider*> OIDC::provider(std::string_view provider_id) const {
    if (cfg_.is_server()) {
        for (const OidcProvider& p : cfg_.auth.oidc) {
            if (p.id == provider_id) {
                if (!p.enabled || find_preset(p.preset) == nullptr) break;
                return &p;
            }
        }
    }
    return std::unexpected(AuthError{"unknown_provider", "Unknown sign-in provider.", 404, 0});
}

std::string OIDC::redirect_uri(std::string_view provider_id) const {
    return std::format("{}/auth/oidc/{}/callback", rstrip_slash(cfg_.server.public_url), provider_id);
}

AuthResult<std::string> OIDC::response_mode(std::string_view provider_id) const {
    auto p = provider(provider_id);
    if (!p) return std::unexpected(p.error());
    return std::string(find_preset((*p)->preset)->response_mode);
}

Result<std::string> OIDC::client_secret(const OidcProvider& p) const {
    if (!p.client_secret_env.empty()) {
        const auto value = options_.getenv(p.client_secret_env).value_or("");
        if (value.empty()) return fail("config", std::format("auth.oidc[{}]: environment variable {} is not set.", p.id, p.client_secret_env));
        return py_strip(value);
    }
    if (!p.client_secret_file.empty()) {
        std::string path = p.client_secret_file;
        if (path.starts_with("~/") || path == "~") {
            if (const auto home = options_.getenv("HOME")) path = *home + path.substr(1);
        }
        auto text = fs::read_file(path, kMaxSecretFileBytes);
        if (!text) return fail("config", std::format("auth.oidc[{}]: cannot read client_secret_file ({}).", p.id, text.error().message));
        std::string value = py_strip(*text);
        crypto::secure_wipe(*text);
        if (value.empty()) return fail("config", std::format("auth.oidc[{}]: client_secret_file is empty.", p.id));
        return value;
    }
    return std::string();
}

// ---------------------------------------------------------------- http
AuthResult<HttpAnswer> OIDC::request(std::string_view method, std::string_view url, const std::vector<netclient::Header>& headers,
                                     std::string_view body) {
    Result<HttpAnswer> answer;
    if (options_.transport) {
        answer = options_.transport(method, url, headers, body);
    } else {
        netclient::Request req;
        req.method = std::string(method);
        req.url = std::string(url);
        req.headers = headers;
        req.body = std::string(body);
        netclient::Limits limits;
        limits.max_body = kMaxResponseBytes;
        limits.truncate_oversize = false;   // larger than MAX_RESPONSE_BYTES: refused
        limits.follow_redirects = false;
        limits.connect_timeout = options_.timeout;
        limits.total_timeout = options_.timeout;
        auto r = client_->fetch(req, limits);
        if (r) answer = HttpAnswer{r->status, std::move(r->body)};
        else answer = std::unexpected(r.error());
    }
    if (!answer) {
        log(app::LogLevel::warning, std::format("oidc: {} to provider failed: {}", method, answer.error().code));
        return std::unexpected(unreachable());
    }
    if (answer->body.size() > kMaxResponseBytes) return std::unexpected(unreachable());
    return std::move(*answer);
}

AuthResult<Json> OIDC::get_json(std::string_view url, const std::optional<std::string>& token, std::string_view accept) {
    std::vector<netclient::Header> headers{{"Accept", std::string(accept)}};
    if (token && !token->empty()) headers.push_back({"Authorization", "Bearer " + *token});
    auto r = request("GET", url, headers);
    if (!r) return std::unexpected(r.error());
    if (r->status != 200) {
        log(app::LogLevel::warning, std::format("oidc: provider answered {}", r->status));
        return std::unexpected(unreachable());
    }
    auto doc = Json::parse(r->body, provider_parse());
    if (!doc) return std::unexpected(unreachable());
    return std::move(*doc);
}

// ---------------------------------------------------------------- discovery
AuthResult<Endpoints> OIDC::endpoints(const OidcProvider& p) {
    const double now = options_.clock();
    {
        std::scoped_lock lock(mutex_);
        if (auto it = endpoints_.find(p.id); it != endpoints_.end() && now - it->second.fetched < kDiscoveryTtlS) return it->second;
    }
    const Preset& preset = *find_preset(p.preset);
    std::string issuer_cfg = p.issuer;
    if (issuer_cfg.empty() && !preset.issuer.empty()) {
        issuer_cfg = replace_all(replace_all(std::string(preset.issuer), kEntraLogin, options_.entra_login), "{tenant}", p.tenant);
    }
    const bool oauth2 = preset.kind == "oauth2" || (issuer_cfg.empty() && p.jwks_uri.empty());
    Endpoints ep;
    ep.kind = oauth2 ? "oauth2" : "oidc";
    ep.fetched = now;
    Json doc_auth, doc_token, doc_userinfo, doc_jwks;
    if (!oauth2 && !issuer_cfg.empty() && !(!p.auth_url.empty() && !p.token_url.empty() && !p.jwks_uri.empty())) {
        auto doc = get_json(rstrip_slash(issuer_cfg) + "/.well-known/openid-configuration", std::nullopt);
        if (!doc) return std::unexpected(doc.error());
        if (!doc->is_object() || !(*doc)["issuer"].is_string()) return std::unexpected(misconfigured());
        const std::string found = (*doc)["issuer"].str();
        if (p.preset == "entra" && p.issuer.empty()) {
            // re.fullmatch(ENTRA_LOGIN + r"/([0-9a-f-]{36})/v2\.0", found)
            std::optional<std::string> tenant_in_issuer;
            const std::string prefix = options_.entra_login + "/";
            if (found.starts_with(prefix) && found.size() == prefix.size() + 36 + 5 && found.ends_with("/v2.0")) {
                const std::string mid = found.substr(prefix.size(), 36);
                if (std::ranges::all_of(mid, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || c == '-'; })) tenant_in_issuer = mid;
            }
            if (entra_multi(p.tenant) && found == options_.entra_login + "/{tenantid}/v2.0") {
                ep.templated_issuer = true;   // the real issuer is checked per token against its own tid claim
            } else if (tenant_in_issuer && is_guid(*tenant_in_issuer) && (!is_guid(p.tenant) || *tenant_in_issuer == p.tenant)) {
                ep.issuer = found;
            } else {
                log(app::LogLevel::error, std::format("oidc[{}]: unexpected issuer in Microsoft metadata", p.id));
                return std::unexpected(misconfigured());
            }
        } else {
            // OIDC Discovery 4.3: the issuer in the metadata must be the one we asked for.
            if (rstrip_slash(found) != rstrip_slash(issuer_cfg)) {
                log(app::LogLevel::error, std::format("oidc[{}]: discovery issuer does not match the configured issuer", p.id));
                return std::unexpected(misconfigured());
            }
            ep.issuer = found;
        }
        doc_auth = (*doc)["authorization_endpoint"];
        doc_token = (*doc)["token_endpoint"];
        doc_userinfo = (*doc)["userinfo_endpoint"];
        doc_jwks = (*doc)["jwks_uri"];
        for (const Json& m : (*doc)["token_endpoint_auth_methods_supported"].items()) {
            if (m.is_string()) ep.token_auth_methods.push_back(m.str());
        }
    } else if (!oauth2) {
        ep.issuer = issuer_cfg;
    }
    // Manual settings win over the preset, which wins over nothing (Python `or` chains: truthiness).
    auto pick = [](const std::string& manual, const Json& found, std::string_view preset_value) -> Json {
        if (!manual.empty()) return Json(manual);
        if (found.truthy()) return found;
        return Json(preset_value);
    };
    auto a = check_endpoint(pick(p.auth_url, doc_auth, preset.auth_url));
    auto t = check_endpoint(pick(p.token_url, doc_token, preset.token_url));
    auto u = check_endpoint(pick(p.userinfo_url, doc_userinfo, preset.userinfo_url));
    auto j = check_endpoint(pick(p.jwks_uri, doc_jwks, ""));
    for (const auto* r : {&a, &t, &u, &j}) {
        if (!*r) {
            log(app::LogLevel::error, "oidc: refusing non-https endpoint");
            return std::unexpected(r->error());
        }
    }
    ep.auth_url = *a;
    ep.token_url = *t;
    ep.userinfo_url = *u;
    ep.jwks_uri = *j;
    const bool missing = ep.auth_url.empty() || ep.token_url.empty() || (ep.kind == "oidc" && ep.jwks_uri.empty()) ||
                         (ep.kind == "oauth2" && ep.userinfo_url.empty());
    if (missing) {
        log(app::LogLevel::error, std::format("oidc[{}]: provider endpoints are incomplete", p.id));
        return std::unexpected(misconfigured());
    }
    if (ep.kind == "oidc" && !ep.templated_issuer && ep.issuer.empty()) {
        log(app::LogLevel::error, std::format("oidc[{}]: an ID-token provider needs `issuer` (the exact iss of its tokens)", p.id));
        return std::unexpected(misconfigured());
    }
    std::scoped_lock lock(mutex_);
    endpoints_[p.id] = ep;
    return ep;
}

AuthResult<std::vector<Json>> OIDC::keys(const OidcProvider& p, const Endpoints& ep, bool force) {
    const double now = options_.clock();
    {
        std::scoped_lock lock(mutex_);
        if (auto it = jwks_.find(p.id); it != jwks_.end()) {
            const double age = now - it->second.second;
            if (!force && age < kJwksTtlS) return it->second.first;
            if (force && age < kJwksRefetchCooldownS) return it->second.first;
        }
    }
    auto doc = get_json(ep.jwks_uri, std::nullopt, "application/json, application/jwk-set+json");
    if (!doc) return std::unexpected(doc.error());
    const Json* list = doc->is_object() ? doc->find("keys") : nullptr;
    if (list == nullptr || !list->is_array()) return std::unexpected(unreachable());
    std::vector<Json> out;
    const auto& items = list->items();
    for (std::size_t i = 0; i < items.size() && i < kMaxJwks; ++i) {
        if (items[i].is_object()) out.push_back(items[i]);
    }
    std::scoped_lock lock(mutex_);
    jwks_[p.id] = {out, now};
    return out;
}

// ---------------------------------------------------------------- start
AuthResult<std::pair<std::string, std::string>> OIDC::start(std::string_view provider_id, std::string_view next_url) {
    auto pp = provider(provider_id);
    if (!pp) return std::unexpected(pp.error());
    const OidcProvider& p = **pp;
    auto ep = endpoints(p);
    if (!ep) return std::unexpected(ep.error());
    const double now = options_.clock();
    if (auto d = db_.execute("DELETE FROM oidc_states WHERE created<?", {db::Value(now - kStateTtlS)}); !d) return std::unexpected(internal(d.error()));
    auto state = crypto::token_urlsafe(32);
    auto nonce = crypto::token_urlsafe(32);
    auto verifier = crypto::token_urlsafe(64);
    if (!state || !nonce || !verifier) return std::unexpected(internal(Error{"random", "random source failed", 500}));
    auto ins = db_.insert("oidc_states", {{"state_hash", db::Value(crypto::sha256_hex(*state))},
                                          {"provider", db::Value(p.id)},
                                          {"nonce", db::Value(crypto::sha256_hex(*nonce))},
                                          {"code_verifier", db::Value(*verifier)},
                                          {"next_url", db::Value(next_url.empty() ? std::string("/") : std::string(next_url))},
                                          {"created", db::Value(now)}});
    if (!ins) return std::unexpected(internal(ins.error()));
    const Preset& preset = *find_preset(p.preset);
    std::string scope;
    if (!p.scopes.empty()) {
        for (const auto& s : p.scopes) scope += (scope.empty() ? "" : " ") + s;
    } else {
        for (const auto s : preset.scopes) scope += std::string(scope.empty() ? "" : " ") + std::string(s);
    }
    std::vector<std::pair<std::string, std::string>> params{
        {"response_type", "code"}, {"client_id", p.client_id}, {"redirect_uri", redirect_uri(p.id)}, {"scope", scope},
        {"state", *state}, {"code_challenge", pkce_challenge(*verifier)}, {"code_challenge_method", "S256"}};
    if (ep->kind == "oidc") params.emplace_back("nonce", *nonce);
    if (!preset.response_mode.empty()) params.emplace_back("response_mode", std::string(preset.response_mode));
    const char sep = ep->auth_url.find('?') != std::string::npos ? '&' : '?';
    std::string url = ep->auth_url + sep + urlencode(params);
    crypto::secure_wipe(*nonce);
    crypto::secure_wipe(*verifier);
    return std::pair{std::move(url), std::move(*state)};
}

// ---------------------------------------------------------------- callback
AuthResult<std::pair<Json, std::string>> OIDC::callback(std::string_view provider_id, const CallbackParams& params,
                                                        std::optional<std::string_view> cookie_state) {
    auto pp = provider(provider_id);
    if (!pp) return std::unexpected(pp.error());
    const OidcProvider& p = **pp;
    std::optional<db::Row> row;
    const std::size_t state_len = params.state ? feat_auth::detail::utf8_len(*params.state) : 0;
    if (params.state && state_len > 0 && state_len <= kMaxStateChars) {
        const std::string state_hash = crypto::sha256_hex(*params.state);
        auto found = db_.one("SELECT * FROM oidc_states WHERE state_hash=?", {db::Value(state_hash)});
        if (!found) return std::unexpected(internal(found.error()));
        row = std::move(*found);
        // Single use, whatever happens next: only the request that deletes the row may proceed.
        if (row) {
            auto del = db_.execute("DELETE FROM oidc_states WHERE state_hash=?", {db::Value(state_hash)});
            if (!del) return std::unexpected(internal(del.error()));
            if (del->rowcount != 1) row.reset();
        }
    }
    if (!row || row->text_or("provider", "") != p.id || options_.clock() - row->double_or("created", 0) > kStateTtlS) {
        return std::unexpected(generic("bad_state"));
    }
    if (!cookie_state || !crypto::constant_time_equal(*cookie_state, *params.state)) return std::unexpected(generic("bad_state"));
    if (params.error && !params.error->empty()) {
        // Never echo error_description: it is attacker-controllable text.
        log(app::LogLevel::info, std::format("oidc[{}]: provider returned error {}", p.id, feat_auth::loggable(*params.error, 60)));
        return std::unexpected(AuthError{"provider_error", "Sign-in was cancelled or refused by the provider.", 400, 0});
    }
    const std::size_t code_len = params.code ? feat_auth::detail::utf8_len(*params.code) : 0;
    if (!params.code || code_len == 0 || code_len > kMaxCodeChars) return std::unexpected(generic("bad_callback"));

    auto ep = endpoints(p);
    if (!ep) return std::unexpected(ep.error());
    auto tokens = exchange(p, *ep, *params.code, row->text_or("code_verifier", ""));
    if (!tokens) return std::unexpected(tokens.error());
    std::optional<std::string> access_token;
    if ((*tokens)["access_token"].is_string()) access_token = (*tokens)["access_token"].str();
    AuthResult<Identity> identity = std::unexpected(generic("bad_id_token"));
    if (ep->kind == "oidc") {
        const Json& id_token = (*tokens)["id_token"];
        if (!id_token.is_string() || id_token.str().empty()) return std::unexpected(generic("bad_id_token"));
        auto claims = validate_id_token(p, *ep, id_token.str(), row->text_or("nonce", ""));
        if (!claims) return std::unexpected(claims.error());
        identity = identity_from_claims(p, *ep, std::move(*claims), access_token, params);
    } else {
        if (!access_token || access_token->empty()) return std::unexpected(generic("token_exchange_failed"));
        identity = identity_from_api(p, *ep, *access_token);
    }
    if (!identity) return std::unexpected(identity.error());
    auto user = resolve_user(p, *identity);
    if (!user) return std::unexpected(user.error());
    std::string next(row->text_or("next_url", ""));
    if (next.empty()) next = "/";
    return std::pair{std::move(*user), std::move(next)};
}

AuthResult<Json> OIDC::exchange(const OidcProvider& p, const Endpoints& ep, std::string_view code, std::string_view verifier) {
    auto secret = client_secret(p);
    if (!secret) {
        log(app::LogLevel::error, std::format("oidc[{}]: {}", p.id, secret.error().message));
        return std::unexpected(misconfigured());
    }
    std::vector<std::pair<std::string, std::string>> data{{"grant_type", "authorization_code"}, {"code", std::string(code)},
                                                         {"redirect_uri", redirect_uri(p.id)}, {"client_id", p.client_id},
                                                         {"code_verifier", std::string(verifier)}};
    std::vector<netclient::Header> headers{{"Accept", "application/json"}, {"Content-Type", "application/x-www-form-urlencoded"}};
    if (!secret->empty()) {
        const auto& m = ep.token_auth_methods;
        const bool has_post = std::ranges::find(m, "client_secret_post") != m.end();
        const bool has_basic = std::ranges::find(m, "client_secret_basic") != m.end();
        if (!m.empty() && !has_post && has_basic) {   // RFC 6749 section 2.3.1
            std::string userpass = feat_auth::detail::quote_all(p.client_id) + ":" + feat_auth::detail::quote_all(*secret);
            headers.push_back({"Authorization", "Basic " + crypto::codec::base64_encode(crypto::as_bytes(userpass))});
            crypto::secure_wipe(userpass);
        } else {
            data.emplace_back("client_secret", *secret);
        }
    }
    std::string body = urlencode(data);
    crypto::secure_wipe(*secret);
    auto r = request("POST", ep.token_url, headers, body);
    crypto::secure_wipe(body);
    for (auto& h : headers) crypto::secure_wipe(h.value);
    if (!r) return std::unexpected(r.error());
    auto parsed = Json::parse(r->body, provider_parse());
    const Json doc = parsed ? std::move(*parsed) : Json();
    if (r->status != 200 || !doc.is_object() || doc["error"].truthy()) {
        const std::string err = doc.is_object() && doc["error"].is_string() ? feat_auth::loggable(doc["error"].str(), 60) : "None";
        log(app::LogLevel::warning, std::format("oidc[{}]: token exchange failed ({}, {})", p.id, r->status, err));
        return std::unexpected(generic("token_exchange_failed"));
    }
    return doc;
}

// ---------------------------------------------------------------- ID token
AuthResult<crypto::PublicKey> OIDC::signing_key(const OidcProvider& p, const Endpoints& ep, const std::optional<std::string>& kid,
                                                crypto::JwsAlg alg) {
    for (int attempt = 0; attempt < 2; ++attempt) {
        auto ks = keys(p, ep, attempt == 1);
        if (!ks) return std::unexpected(ks.error());
        std::vector<const Json*> candidates;
        if (kid) {
            for (const Json& k : *ks) {
                if (k["kid"].is_string() && k["kid"].str() == *kid) candidates.push_back(&k);
            }
        } else if (ks->size() == 1) {
            candidates.push_back(&ks->front());
        }
        for (const Json* jwk : candidates) {
            if (auto key = crypto::jwk_public_key(*jwk, alg)) return std::move(*key);
        }
        if (!kid) break;   // refetching cannot help a token that names no key
    }
    return std::unexpected(generic("bad_id_token"));
}

AuthResult<Json> OIDC::validate_id_token(const OidcProvider& p, const Endpoints& ep, std::string_view token, std::string_view nonce_hash) {
    auto parts = crypto::jwt_decode_unverified(token);
    if (!parts) return std::unexpected(generic("bad_id_token"));
    const auto alg = crypto::jws_alg_from_name(parts->alg);   // RS256 / ES256 / PS256 only: never none, never HS*
    if (!alg || !parts->header["alg"].is_string()) {
        log(app::LogLevel::warning, std::format("oidc[{}]: ID token with refused algorithm {}", p.id, feat_auth::loggable(parts->alg, 20)));
        return std::unexpected(generic("bad_id_token"));
    }
    auto key = signing_key(p, ep, parts->kid, *alg);
    if (!key) return std::unexpected(key.error());
    crypto::JwtVerifyOptions o;
    o.algorithms = {*alg};
    o.audience = p.client_id;
    if (!ep.templated_issuer) o.issuer = ep.issuer;
    o.leeway = kClockSkewS;
    o.now = options_.clock();
    auto verified = crypto::jwt_verify(token, *key, o);
    if (!verified) {
        log(app::LogLevel::warning, std::format("oidc[{}]: ID token rejected ({})", p.id, verified.error().message));
        return std::unexpected(generic("bad_id_token"));
    }
    Json claims = std::move(*verified);
    if (!ep.templated_issuer && (ep.issuer.empty() || !claims["iss"].is_string() || claims["iss"].str() != ep.issuer)) {
        return std::unexpected(generic("bad_id_token"));   // never accept without an exact issuer
    }
    if (ep.templated_issuer) {
        // Entra multi-tenant: the issuer names the user's home tenant.
        const Json& tid = claims["tid"];
        if (!tid.is_string() || !is_guid(py_lower(tid.str())) || !claims["iss"].is_string() ||
            claims["iss"].str() != std::format("{}/{}/v2.0", options_.entra_login, tid.str())) {
            return std::unexpected(generic("bad_id_token"));
        }
    }
    // azp: required when the token has several audiences, and must be us whenever present.
    const Json* aud = claims.find("aud");
    const Json* azp = claims.find("azp");
    const bool has_azp = azp != nullptr && !azp->is_null();
    if (aud != nullptr && aud->is_array() && aud->size() > 1 && !has_azp) return std::unexpected(generic("bad_id_token"));
    if (has_azp && !(azp->is_string() && azp->str() == p.client_id)) return std::unexpected(generic("bad_id_token"));
    const Json& nonce = claims["nonce"];
    if (!nonce.is_string() || !crypto::constant_time_equal(crypto::sha256_hex(nonce.str()), nonce_hash)) {
        return std::unexpected(generic("bad_nonce"));
    }
    const Json& sub = claims["sub"];
    if (!sub.is_string() || sub.str().empty() || feat_auth::detail::utf8_len(sub.str()) > kMaxSubjectChars) {
        return std::unexpected(generic("bad_id_token"));
    }
    return claims;
}

// ---------------------------------------------------------------- identity
AuthStatus OIDC::check_tenant(const OidcProvider& p, std::string_view tenant) const {
    const auto& allowed = p.allowed_tenants;
    if (!allowed.empty() && std::ranges::find(allowed, "*") == allowed.end() && std::ranges::find(allowed, py_lower(tenant)) == allowed.end()) {
        log(app::LogLevel::warning, std::format("oidc[{}]: tenant not in allowed_tenants", p.id));
        return std::unexpected(AuthError{"tenant_not_allowed", std::string(kNotPermitted), 403, 0});
    }
    return {};
}

AuthResult<Identity> OIDC::identity_from_claims(const OidcProvider& p, const Endpoints& ep, Json claims,
                                                const std::optional<std::string>& access_token, const CallbackParams& params) {
    const Preset& preset = *find_preset(p.preset);
    std::vector<std::string> group_paths;
    if (!p.group_claim.empty()) group_paths.push_back(p.group_claim);
    for (const auto g : preset.group_claims) group_paths.emplace_back(g);
    bool any_group = false;
    for (const auto& g : group_paths) {
        const Json* v = claim_path(claims, g);
        any_group = any_group || (v != nullptr && !v->is_null());
    }
    const bool wants_groups = !p.role_map.empty() && !any_group;
    const bool entra_has_username = p.preset == "entra" && claims["preferred_username"].truthy() && !wants_groups;
    if ((!claims["email"].truthy() || wants_groups) && !ep.userinfo_url.empty() && access_token && !access_token->empty() && !entra_has_username) {
        auto info = get_json(ep.userinfo_url, access_token);
        if (!info) return std::unexpected(info.error());
        // OIDC Core 5.3.2: userinfo must be about the same subject as the ID token.
        if (!info->is_object() || !(info->contains("sub") && (*info)["sub"] == claims["sub"])) return std::unexpected(generic("bad_userinfo"));
        for (const auto& [k, v] : info->members()) {
            if (!claims.contains(k)) claims.set(k, v);
        }
    }
    const Json& tenant_claim = claims[preset.tenant_claim];
    const std::string tenant = json_text(tenant_claim);
    if (auto t = check_tenant(p, tenant); !t) return std::unexpected(t.error());

    Json email = claims["email"];
    if (p.preset == "entra" && !email.truthy()) {
        for (const std::string_view alt : {"preferred_username", "upn"}) {
            if (claims[alt].is_string() && claims[alt].str().find('@') != std::string::npos) {
                email = claims[alt];
                break;
            }
        }
    }
    const auto reported = tristate(claims["email_verified"]);
    if (reported == false) {
        return std::unexpected(AuthError{"email_unverified", "Verify your email address with the provider, then try again.", 403, 0});
    }
    bool verified = false;
    if (reported == true) {
        verified = true;
    } else if (p.preset == "entra") {
        // Believe the tenant's addresses only for tenants the operator chose, never the consumer tenant, or when
        // Microsoft says the domain owner is verified (xms_edov).
        const bool explicit_list = !p.allowed_tenants.empty() && std::ranges::find(p.allowed_tenants, "*") == p.allowed_tenants.end();
        const bool chosen = (!entra_multi(p.tenant) || explicit_list) && py_lower(tenant) != kMsaTenant;
        verified = chosen || tristate(claims["xms_edov"]) == true || p.trust_email;
    } else {
        verified = p.trust_email;
    }

    std::string name;
    if (claims["name"].is_string() && !py_strip(claims["name"].str()).empty()) {
        name = claims["name"].str();
    } else {
        std::string joined;
        bool first = true;
        for (const std::string_view k : {"given_name", "family_name"}) {
            if (claims[k].is_string() && !claims[k].str().empty()) {
                if (!first) joined += " ";
                joined += claims[k].str();
                first = false;
            }
        }
        name = py_strip(joined);
    }
    if (name.empty() && p.preset == "apple") {
        // Apple sends the name once, in a `user` form field (unsigned: display only).
        const std::string raw = params.user && !params.user->empty() ? *params.user : std::string("{}");
        auto who = Json::parse(raw, provider_parse());
        if (who && who->is_object()) {
            const Json n = (*who)["name"].truthy() ? (*who)["name"] : Json::object();
            if (n.is_object()) {
                std::string joined;
                bool first = true;
                for (const std::string_view k : {"firstName", "lastName"}) {
                    if (n[k].is_string()) {
                        if (!first) joined += " ";
                        joined += n[k].str();
                        first = false;
                    }
                }
                name = py_strip(joined);
            }
        }
    }
    std::vector<std::string> groups;
    for (const auto& path : group_paths) {
        auto more = string_list(claim_path(claims, path));
        groups.insert(groups.end(), more.begin(), more.end());
    }
    Identity id;
    id.provider = p.id;
    id.subject = claims["sub"].str();
    id.email = json_text(email);
    id.verified = verified;
    id.name = name;
    id.groups = std::move(groups);
    id.tenant = tenant;
    id.hosted_domain = claims["hd"].is_string() ? py_lower(claims["hd"].str()) : std::string();
    return id;
}

AuthResult<Identity> OIDC::identity_from_api(const OidcProvider& p, const Endpoints& ep, const std::string& access_token) {
    const AuthError unverified{"email_unverified", "Verify your email address with the provider, then try again.", 403, 0};
    Identity id;
    id.provider = p.id;
    if (p.preset == "github") {
        constexpr std::string_view accept = "application/vnd.github+json";
        auto user = get_json(ep.userinfo_url, access_token, accept);
        if (!user) return std::unexpected(user.error());
        const Json& uid = (*user)["id"];
        if (!user->is_object() || !(uid.is_int() || uid.is_string())) return std::unexpected(generic("bad_userinfo"));
        auto emails = get_json(rstrip_slash(ep.userinfo_url) + "/emails", access_token, accept);
        if (!emails) return std::unexpected(emails.error());
        std::string email;
        for (const Json& item : emails->items()) {
            if (item.is_object() && item["primary"].is_bool() && item["primary"].bool_or(false) && item["verified"].is_bool() &&
                item["verified"].bool_or(false) && item["email"].is_string()) {
                email = item["email"].str();
                break;
            }
        }
        if (email.empty()) {
            return std::unexpected(AuthError{"email_unverified", "Verify your primary email address with the provider, then try again.", 403, 0});
        }
        const Json& n = (*user)["name"].truthy() ? (*user)["name"] : (*user)["login"];
        id.subject = uid.is_string() ? uid.str() : std::to_string(uid.int_or(0));
        id.email = email;
        id.verified = true;
        id.name = n.truthy() ? json_text(n) : std::string();
        return id;
    }
    auto info = get_json(ep.userinfo_url, access_token);
    if (!info) return std::unexpected(info.error());
    if (!info->is_object()) return std::unexpected(generic("bad_userinfo"));
    if (p.preset == "discord") {
        if (!(*info)["id"].is_string() || (*info)["id"].str().empty()) return std::unexpected(generic("bad_userinfo"));
        const Json& v = (*info)["verified"];
        if (!(v.is_bool() && v.bool_or(false)) || !(*info)["email"].is_string() || (*info)["email"].str().empty()) {
            return std::unexpected(unverified);
        }
        const Json& n = (*info)["global_name"].truthy() ? (*info)["global_name"] : (*info)["username"];
        id.subject = (*info)["id"].str();
        id.email = (*info)["email"].str();
        id.verified = true;
        id.name = n.truthy() ? json_text(n) : std::string();
        return id;
    }
    // Generic OAuth2 userinfo: info.get("sub", info.get("id")).
    const Json& subject = info->contains("sub") ? (*info)["sub"] : (*info)["id"];
    std::string subject_text;
    if (subject.is_string()) subject_text = subject.str();
    else if (subject.is_int()) subject_text = std::to_string(subject.int_or(0));
    else return std::unexpected(generic("bad_userinfo"));
    if (subject_text.empty() || feat_auth::detail::utf8_len(subject_text) > kMaxSubjectChars) return std::unexpected(generic("bad_userinfo"));
    const auto reported = tristate((*info)["email_verified"]);
    if (reported == false) return std::unexpected(unverified);
    if (!p.group_claim.empty()) id.groups = string_list(claim_path(*info, p.group_claim));
    id.tenant = json_text((*info)[find_preset(p.preset)->tenant_claim]);
    if (auto t = check_tenant(p, id.tenant); !t) return std::unexpected(t.error());
    id.subject = subject_text;
    id.name = json_text((*info)["name"]);
    id.email = json_text((*info)["email"]);
    id.verified = reported.value_or(false) || p.trust_email;
    return id;
}

// ---------------------------------------------------------------- mapping
std::optional<std::string> OIDC::mapped_role(const OidcProvider& p, const Identity& identity, std::string_view email) const {
    const auto& admins = cfg_.auth.admin_emails;
    if (identity.verified && std::ranges::find(admins, email) != admins.end()) return "admin";
    if (p.role_map.empty()) return std::nullopt;
    std::optional<std::string> best;
    for (const auto& group : identity.groups) {
        auto it = p.role_map.find(group);
        if (it == p.role_map.end() || it->second.empty()) continue;
        if (!best || role_rank(it->second) > role_rank(*best)) best = it->second;
    }
    return best ? best : std::optional<std::string>(cfg_.auth.default_role);
}

AuthResult<Json> OIDC::resolve_user(const OidcProvider& p, const Identity& identity) {
    auto normalized = feat_auth::normalize_email(Json(identity.email));
    if (!normalized) return std::unexpected(AuthError{"email_required", "The provider did not share a usable email address.", 403, 0});
    const std::string email = *normalized;
    const std::string domain = py_lower(email.substr(email.rfind('@') + 1));
    const AuthError not_permitted{"domain_not_allowed", std::string(kNotPermitted), 403, 0};
    std::vector<const std::vector<std::string>*> restrictions;
    for (const auto* d : {&p.allowed_domains, &cfg_.auth.allowed_email_domains}) {
        if (!d->empty()) restrictions.push_back(d);
    }
    if (!restrictions.empty()) {
        bool outside = !identity.verified;
        for (const auto* allowed : restrictions) outside = outside || std::ranges::find(*allowed, domain) == allowed->end();
        if (outside) {
            log(app::LogLevel::warning, std::format("oidc[{}]: email domain not allowed", p.id));
            return std::unexpected(not_permitted);
        }
        if (p.preset == "google" && !p.allowed_domains.empty() &&
            std::ranges::find(p.allowed_domains, identity.hosted_domain) == p.allowed_domains.end()) {
            return std::unexpected(not_permitted);
        }
    }

    const auto role = mapped_role(p, identity, email);
    const double now = options_.clock();
    auto link = db_.one("SELECT * FROM identities WHERE provider=? AND subject=?", {db::Value(p.id), db::Value(identity.subject)});
    if (!link) return std::unexpected(internal(link.error()));
    std::optional<db::Row> user;
    if (*link) {
        auto r = users_.row((*link)->text_or("user_id", ""));
        if (!r) return std::unexpected(internal(r.error()));
        user = std::move(*r);
        if (!user) {   // account was deleted: forget the stale link
            auto d = db_.execute("DELETE FROM identities WHERE provider=? AND subject=?", {db::Value(p.id), db::Value(identity.subject)});
            if (!d) return std::unexpected(internal(d.error()));
        }
    }
    if (!user) {
        const AuthError refused{"link_refused", std::string(kNoAccount), 403, 0};
        auto existing = users_.row_by_email(Json(email));
        if (!existing) return std::unexpected(internal(existing.error()));
        if (*existing) {
            // Link by email only when BOTH sides are trustworthy: the provider verified the address and the local
            // account's address was verified too. Otherwise someone could pre-register a victim's address.
            if (!identity.verified) {
                log(app::LogLevel::warning, std::format("oidc[{}]: refused to link an unverified email to an existing account", p.id));
                return std::unexpected(refused);
            }
            if ((*existing)->truthy("email_verified")) {
                user = std::move(*existing);
            } else if ((*existing)->text_or("role", "") == "admin" || !cfg_.auth.auto_provision) {
                // Never set an administrator aside automatically; without auto-provisioning an admin decides.
                log(app::LogLevel::warning, std::format("oidc[{}]: refused to link to an account whose address was never verified", p.id));
                return std::unexpected(refused);
            } else {
                // The provider proves who owns this address; the local account only claimed it. That account is
                // disabled and loses the address; the owner gets a NEW, empty account. Nothing is merged.
                const std::string aside((*existing)->text_or("id", ""));
                if (auto s = users_.set_aside(aside); !s) return std::unexpected(s.error());
                log(app::LogLevel::warning, std::format("oidc[{}]: account {} held an unverified address now proven by the provider; "
                                                        "it was set aside (disabled)", p.id, aside));
            }
        }
        if (!user) {
            if (!cfg_.auth.auto_provision) return std::unexpected(AuthError{"not_provisioned", std::string(kNoAccount), 403, 0});
            feat_auth::Users::CreateOptions o;
            o.name = identity.name;
            o.role = Json(role ? *role : cfg_.auth.default_role);
            o.email_verified = identity.verified;
            auto created = users_.create(Json(email), o);
            if (!created) {
                if (created.error().code == "internal") return std::unexpected(created.error());
                if (created.error().code == "domain_not_allowed") return std::unexpected(not_permitted);
                return std::unexpected(AuthError{"not_provisioned", std::string(kNoAccount), 403, 0});
            }
            auto r = users_.row((*created)["id"].str());
            if (!r) return std::unexpected(internal(r.error()));
            if (!*r) return std::unexpected(AuthError{"not_provisioned", std::string(kNoAccount), 403, 0});
            user = std::move(*r);
        }
        auto ins = db_.execute("INSERT INTO identities (provider, subject, user_id, email, created) VALUES (?,?,?,?,?) "
                               "ON CONFLICT (provider, subject) DO NOTHING",
                               {db::Value(p.id), db::Value(identity.subject), db::Value(user->text_or("id", "")), db::Value(email), db::Value(now)});
        if (!ins) return std::unexpected(internal(ins.error()));
    }
    const std::string uid(user->text_or("id", ""));
    if (user->truthy("disabled")) {
        return std::unexpected(AuthError{"account_disabled", "This account has been disabled. Contact an administrator.", 403, 0});
    }
    if (role && *role != user->text_or("role", "")) {
        (void)users_.update(uid, Json::object({{"role", Json(*role)}}));   // would remove the last admin: keep the role
    }
    if (user->text_or("name", "").empty() && !identity.name.empty()) {
        (void)users_.update(uid, Json::object({{"name", Json(identity.name)}}));
    }
    if (auto s = users_.record_login_success(uid); !s) return std::unexpected(internal(s.error()));
    auto out = users_.get(uid);
    if (!out) return std::unexpected(internal(out.error()));
    return std::move(*out);
}

}   // namespace astrala::feat_authx
