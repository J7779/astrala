// Test kit: port of tests/mock_oidc.py (OpenID Connect provider with misbehaviour knobs).
#include "kit/mock_oidc.hpp"

#include <format>
#include <map>
#include <mutex>

#include "astrala/crypto/bytes.hpp"
#include "astrala/crypto/codec.hpp"
#include "kit/env.hpp"
#include "kit/http.hpp"
#include "kit/test_crypto.hpp"

namespace astrala::kit {

Json default_oidc_knobs() {
    return J(R"({
      "sub": "mock-subject-1", "email": "alice@example.com", "email_verified": true, "name": "Alice Example",
      "groups": null, "roles": null, "tid": null, "hd": null, "extra_claims": {}, "email_in_id_token": true,
      "groups_in_id_token": true, "userinfo_sub": null,
      "wrong_signature": false, "unknown_kid": false, "alg": "RS256", "audience": null, "azp": null, "issuer": null,
      "nonce": null, "expired": false, "omit_id_token": false, "token_error": false,
      "discovery_issuer": null, "authorize_error": null, "rotate_key": false,
      "github_emails": null, "discord_verified": true})");
}

struct MockOIDC::State {
    mutable std::mutex mu;
    RsaKey key = RsaKey::generate(), other_key = RsaKey::generate();
    Json knobs;                                   // guarded by mu
    std::map<std::string, Json> codes, tokens;    // guarded by mu
    std::vector<std::pair<std::string, std::string>> calls;   // guarded by mu
    int jwks_fetches = 0;                         // guarded by mu
};

namespace {
std::map<std::string, std::string> parse_form(std::string_view s) {
    std::map<std::string, std::string> out;   // last value wins ({k: v[-1]})
    std::size_t pos = 0;
    while (pos <= s.size() && !s.empty()) {
        auto amp = s.find('&', pos);
        std::string_view kv = s.substr(pos, amp == std::string_view::npos ? std::string_view::npos : amp - pos);
        if (!kv.empty()) {
            auto eq = kv.find('=');
            out[url_unquote(kv.substr(0, eq))] = eq == std::string_view::npos ? "" : url_unquote(kv.substr(eq + 1));
        }
        if (amp == std::string_view::npos) break;
        pos = amp + 1;
    }
    return out;
}
std::string html_escape(std::string_view s) {
    std::string o;
    for (char c : s) {
        switch (c) {
            case '&': o += "&amp;"; break;
            case '<': o += "&lt;"; break;
            case '>': o += "&gt;"; break;
            case '"': o += "&quot;"; break;
            case '\'': o += "&#x27;"; break;
            default: o.push_back(c);
        }
    }
    return o;
}
http::Response send(int status, const Json& body, std::vector<std::pair<std::string, std::string>> headers = {}) {
    auto r = json_reply(body, status);
    r.header("Cache-Control", "no-store");
    for (auto& [k, v] : headers) r.header(k, v);
    return r;
}
std::string get(const std::map<std::string, std::string>& m, const std::string& k) {
    auto it = m.find(k);
    return it == m.end() ? std::string() : it->second;
}
Json jwk_of(const RsaKey& k, std::string_view kid) {
    return obj({{"kty", "RSA"}, {"n", b64url(k.modulus())}, {"e", b64url(k.exponent())}, {"kid", std::string(kid)},
                {"use", "sig"}, {"alg", "RS256"}});
}
}   // namespace

MockOIDC::MockOIDC(std::uint16_t port) : st_(std::make_unique<State>()), want_port_(port) { reset(); }
MockOIDC::~MockOIDC() { stop(); }

MockOIDC& MockOIDC::start() {
    server_ = std::make_unique<FakeHttpServer>("mock-oidc", [this](http::Request& q) { return handle(q); }, want_port_);
    port_ = server_->port();
    return *this;
}
void MockOIDC::stop() {
    if (server_) server_->shutdown();
    server_.reset();
}
void MockOIDC::reset() {
    std::scoped_lock lock(st_->mu);
    st_->knobs = default_oidc_knobs();
    st_->codes.clear();
    st_->tokens.clear();
    st_->calls.clear();
    st_->jwks_fetches = 0;
}
std::string MockOIDC::issuer() const { return std::format("http://127.0.0.1:{}", port_); }
void MockOIDC::set_knob(std::string_view name, Json value) {
    std::scoped_lock lock(st_->mu);
    st_->knobs.set(name, std::move(value));
}
Json MockOIDC::knob(std::string_view name) const {
    std::scoped_lock lock(st_->mu);
    return st_->knobs[name];
}
std::vector<std::pair<std::string, std::string>> MockOIDC::calls() const {
    std::scoped_lock lock(st_->mu);
    return st_->calls;
}
int MockOIDC::jwks_fetches() const {
    std::scoped_lock lock(st_->mu);
    return st_->jwks_fetches;
}

Json MockOIDC::jwks() const {
    const bool rotate = knob("rotate_key").truthy();
    return obj({{"keys", arr({rotate ? jwk_of(st_->other_key, rotated_kid) : jwk_of(st_->key, kid)})}});
}

Json MockOIDC::discovery(const std::string& issuer_override) const {
    const std::string base = issuer();
    const Json di = knob("discovery_issuer");
    return obj({{"issuer", di.truthy() ? di : Json(issuer_override.empty() ? base : issuer_override)},
                {"authorization_endpoint", base + "/authorize"}, {"token_endpoint", base + "/token"},
                {"userinfo_endpoint", base + "/userinfo"}, {"jwks_uri", base + "/jwks"},
                {"response_types_supported", arr({"code"})}, {"subject_types_supported", arr({"public"})},
                {"id_token_signing_alg_values_supported", arr({"RS256"})},
                {"token_endpoint_auth_methods_supported", arr({"client_secret_post", "client_secret_basic"})},
                {"code_challenge_methods_supported", arr({"S256"})}});
}

namespace {
Json identity_claims(const Json& k, bool for_userinfo) {
    Json c = obj({{"sub", k["sub"]}, {"name", k["name"]}});
    if (for_userinfo && k["userinfo_sub"].truthy()) c.set("sub", k["userinfo_sub"]);
    if (for_userinfo || k["email_in_id_token"].truthy()) {
        if (!k["email"].is_null()) c.set("email", k["email"]);
        if (!k["email_verified"].is_null()) c.set("email_verified", k["email_verified"]);
    }
    if (!k["groups"].is_null() && (for_userinfo || k["groups_in_id_token"].truthy())) c.set("groups", k["groups"]);
    if (!k["roles"].is_null()) c.set("roles", k["roles"]);
    for (const char* n : {"tid", "hd"})
        if (!k[n].is_null()) c.set(n, k[n]);
    for (const auto& [name, v] : k["extra_claims"].members()) c.set(name, v);
    return c;
}
}   // namespace

std::string MockOIDC::id_token(const Json& nonce) const {
    Json k;
    {
        std::scoped_lock lock(st_->mu);
        k = st_->knobs;
    }
    const auto now = static_cast<std::int64_t>(wall_s());
    const bool expired = k["expired"].truthy();
    Json claims = identity_claims(k, false);
    claims.set("iss", k["issuer"].truthy() ? k["issuer"] : Json(issuer()));
    claims.set("aud", k["audience"].truthy() ? k["audience"] : Json(client_id));
    claims.set("iat", now - (expired ? 7200 : 0));
    claims.set("exp", expired ? now - 3600 : now + 300);
    if (k["azp"].truthy()) claims.set("azp", k["azp"]);
    const Json token_nonce = k["nonce"].is_null() ? nonce : k["nonce"];
    if (token_nonce.truthy()) claims.set("nonce", token_nonce);
    const std::string alg = k["alg"].str();
    const std::string payload = b64url(python_json_dumps(claims));
    if (alg == "none") return b64url(python_json_dumps(obj({{"alg", "none"}, {"typ", "JWT"}}))) + "." + payload + ".";
    if (alg == "HS256") {   // classic key confusion: HMAC keyed with the PUBLIC key in PEM form
        const std::string head = b64url(python_json_dumps(obj({{"alg", "HS256"}, {"typ", "JWT"}, {"kid", kid}})));
        const std::string signing = head + "." + payload;
        return signing + "." + b64url(hmac_sha256_raw(st_->key.public_pem(), signing));
    }
    const RsaKey* key = &st_->key;
    std::string use_kid = kid;
    if (k["rotate_key"].truthy()) {
        key = &st_->other_key;
        use_kid = rotated_kid;
    }
    if (k["wrong_signature"].truthy()) key = key == &st_->key ? &st_->other_key : &st_->key;
    if (k["unknown_kid"].truthy()) {
        key = &st_->other_key;
        use_kid = "not-in-jwks";
    }
    // PyJWT header order: alg, kid, typ
    const std::string head = b64url(python_json_dumps(obj({{"alg", "RS256"}, {"kid", use_kid}, {"typ", "JWT"}}), {.separators = std::pair{",", ":"}}));
    const std::string signing = head + "." + b64url(python_json_dumps(claims, {.separators = std::pair{",", ":"}}));
    return signing + "." + b64url(key->sign_rs256(signing));
}

http::Response MockOIDC::handle(http::Request& q) {
    const std::string path = path_of(q);
    const std::string method(q.method());
    const auto query = parse_form(q.raw_query());
    std::map<std::string, std::string> form;
    if (method == "POST") form = parse_form(body_of(q));
    Json knobs;
    {
        std::scoped_lock lock(st_->mu);
        st_->calls.emplace_back(method, path);
        knobs = st_->knobs;
    }
    auto bearer = [&]() -> std::optional<Json> {
        const std::string auth(q.header("authorization").value_or(""));
        if (auth.size() < 7 || (auth.substr(0, 7) != "Bearer " && auth.substr(0, 7) != "bearer ")) return std::nullopt;
        std::scoped_lock lock(st_->mu);
        auto it = st_->tokens.find(auth.substr(7));
        if (it == st_->tokens.end()) return std::nullopt;
        return it->second;
    };
    static constexpr std::string_view kWellKnown = "/.well-known/openid-configuration";
    if (method == "GET" && path.ends_with(kWellKnown)) {
        const std::string prefix = path.substr(0, path.size() - kWellKnown.size());
        std::string iss;
        if (!prefix.empty()) {   // Entra-style: /<tenant>/v2.0
            std::string_view p(prefix);
            while (p.starts_with('/')) p.remove_prefix(1);
            const std::string tenant(p.substr(0, p.find('/')));
            const bool templated = tenant == "common" || tenant == "organizations" || tenant == "consumers";
            iss = std::format("{}/{}/v2.0", issuer(), templated ? "{tenantid}" : tenant);
        }
        return send(200, discovery(iss));
    }
    if (method == "GET" && path == "/jwks") {
        {
            std::scoped_lock lock(st_->mu);
            ++st_->jwks_fetches;
        }
        return send(200, jwks());
    }
    if (method == "GET" && path == "/authorize") {
        const std::string redirect_uri = get(query, "redirect_uri");
        std::vector<std::string> problems;
        if (get(query, "client_id") != client_id) problems.emplace_back("unknown client_id");
        if (get(query, "response_type") != "code") problems.emplace_back("response_type must be code");
        if (!redirect_uri.starts_with("http://") && !redirect_uri.starts_with("https://")) problems.emplace_back("bad redirect_uri");
        if (get(query, "code_challenge_method") != "S256" || get(query, "code_challenge").empty())
            problems.emplace_back("PKCE (S256) is required");
        if (get(query, "state").empty()) problems.emplace_back("state is required");
        if (!problems.empty()) {
            std::string d;
            for (const auto& p : problems) d += (d.empty() ? "" : "; ") + p;
            return send(400, obj({{"error", "invalid_request"}, {"error_description", d}}));
        }
        Params fields;
        if (knobs["authorize_error"].truthy()) {
            fields = {{"error", py_str(knobs["authorize_error"])}, {"error_description", "<b>denied</b> by mock"}, {"state", get(query, "state")}};
        } else {
            const std::string code = b64url(random_hex(18));
            {
                std::scoped_lock lock(st_->mu);
                st_->codes[code] = obj({{"redirect_uri", redirect_uri}, {"challenge", get(query, "code_challenge")},
                                        {"nonce", query.contains("nonce") ? Json(get(query, "nonce")) : Json()},
                                        {"scope", get(query, "scope")}});
            }
            fields = {{"code", code}, {"state", get(query, "state")}};
        }
        if (get(query, "response_mode") == "form_post") {
            std::string inputs;
            Json f = Json::object();
            for (const auto& [k, v] : fields) {
                inputs += std::format("<input type=\"hidden\" name=\"{}\" value=\"{}\">", html_escape(k), html_escape(v));
                f.set(k, v);
            }
            std::string page = std::format("<!doctype html><title>mock</title><form id=\"f\" method=\"post\" action=\"{}\">{}"
                                           "<button>Continue</button></form><script>document.getElementById(\"f\").submit()</script>",
                                           html_escape(redirect_uri), inputs);
            auto r = raw_reply(std::move(page), "text/html; charset=utf-8");
            r.header("Cache-Control", "no-store");
            r.header("X-Mock-Form-Fields", python_json_dumps(f));
            return r;
        }
        const char sep = redirect_uri.find('?') != std::string::npos ? '&' : '?';
        auto r = raw_reply("", "application/json", 302);
        r.header("Cache-Control", "no-store");
        r.header("Location", redirect_uri + sep + urlencode(fields));
        return r;
    }
    if (method == "POST" && path == "/token") {
        if (knobs["token_error"].truthy()) return send(400, obj({{"error", "invalid_grant"}, {"error_description", "mock says no"}}));
        std::string cid = get(form, "client_id"), secret = get(form, "client_secret");
        const std::string basic(q.header("authorization").value_or(""));
        if (basic.size() > 6 && (basic.substr(0, 6) == "Basic " || basic.substr(0, 6) == "basic ")) {
            auto dec = crypto::codec::base64_decode(basic.substr(6));
            if (dec) {
                const std::string s(reinterpret_cast<const char*>(dec->data()), dec->size());
                if (auto c = s.find(':'); c != std::string::npos) {
                    cid = s.substr(0, c);
                    secret = s.substr(c + 1);
                }
            }
        }
        if (cid != client_id || !crypto::constant_time_equal(secret, client_secret)) return send(401, obj({{"error", "invalid_client"}}));
        Json grant;
        {
            std::scoped_lock lock(st_->mu);   // single use
            auto it = st_->codes.find(get(form, "code"));
            if (it != st_->codes.end()) {
                grant = it->second;
                st_->codes.erase(it);
            }
        }
        if (get(form, "grant_type") != "authorization_code" || grant.is_null()) return send(400, obj({{"error", "invalid_grant"}}));
        if (get(form, "redirect_uri") != grant["redirect_uri"].str())
            return send(400, obj({{"error", "invalid_grant"}, {"error_description", "redirect_uri mismatch"}}));
        if (b64url(sha256_raw(get(form, "code_verifier"))) != grant["challenge"].str())
            return send(400, obj({{"error", "invalid_grant"}, {"error_description", "PKCE verification failed"}}));
        const std::string access = b64url(random_hex(18));
        {
            std::scoped_lock lock(st_->mu);
            st_->tokens[access] = grant;
        }
        Json body = obj({{"access_token", access}, {"token_type", "Bearer"}, {"expires_in", 300}});
        if (!knobs["omit_id_token"].truthy()) body.set("id_token", id_token(grant["nonce"]));
        return send(200, body);
    }
    if (method == "GET" && path == "/userinfo") {
        if (!bearer()) return send(401, obj({{"error", "invalid_token"}}));
        return send(200, identity_claims(knobs, true));
    }
    if (method == "GET" && path == "/github/user") {
        if (!bearer()) return send(401, obj({{"message", "Bad credentials"}}));
        return send(200, obj({{"id", 424242}, {"login", "octo-alice"}, {"name", knobs["name"]}}));
    }
    if (method == "GET" && path == "/github/user/emails") {
        if (!bearer()) return send(401, obj({{"message", "Bad credentials"}}));
        Json emails = knobs["github_emails"];
        if (emails.is_null())
            emails = arr({obj({{"email", "old@example.com"}, {"primary", false}, {"verified", true}}),
                          obj({{"email", knobs["email"]}, {"primary", true}, {"verified", true}})});
        return send(200, emails);
    }
    if (method == "GET" && path == "/discord/users/@me") {
        if (!bearer()) return send(401, obj({{"message", "401: Unauthorized"}}));
        return send(200, obj({{"id", "80351110224678912"}, {"username", "alice"}, {"global_name", knobs["name"]},
                              {"email", knobs["email"]}, {"verified", knobs["discord_verified"]}}));
    }
    return send(404, obj({{"error", "not_found"}}));
}

}   // namespace astrala::kit
