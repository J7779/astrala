// astrala-test-authx-fake-idp: the fake identity provider of the single sign-on tests (WP-18), started as a process by
// harness.cpp (Idp). C++ replacement (2026-12-10) of fake_idp.py: the kit's MockOIDC behaviour (port of
// tests/mock_oidc.py: discovery, /authorize, /token with PKCE + client secret, RS256 ID tokens, /jwks, /userinfo,
// GitHub- and Discord-shaped APIs) plus the misbehaviours these tests need:
//
//     POST /_knobs   {"reset": true?, ...knobs}   merge knobs (after an optional reset of both listeners)
//     GET  /_stats   {"jwks_fetches", "calls", "other_calls"}
//
// Extra knobs: "oversize" (a path that answers 2 MiB of JSON), "slow" ({path: seconds}), "redirect" (a path that
// answers 302 to http://10.255.255.1/...), "deep_discovery" (discovery JSON nested 5000 levels), "jwks_other_origin"
// (discovery names the jwks_uri on the second listener, port + 1), "nbf_future" / "iat_future" (claims an hour
// ahead), "es256" (sign with an EC P-256 key listed in the JWKS), "extra_claims" as in mock_oidc.
//
// Usage: astrala-test-authx-fake-idp <port>      (second listener on <port> + 1, the "other origin" with the same
// signing key, never trusted by the app; both on 127.0.0.1). Prints "ready"; stops when stdin closes.
// The client id / secret are fixed TEST values (mock_oidc.py), not credentials.
#include <unistd.h>

#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "astrala/crypto/bytes.hpp"
#include "astrala/crypto/codec.hpp"
#include "astrala/crypto/signature.hpp"
#include "binary_stdio.hpp"
#include "kit/env.hpp"
#include "kit/fake_http.hpp"
#include "kit/http.hpp"
#include "kit/mock_oidc.hpp"
#include "kit/test_crypto.hpp"

using namespace astrala;
using namespace astrala::kit;

namespace {

constexpr std::size_t kOversizeBytes = 2 * 1024 * 1024;
constexpr int kDeepNesting = 5000;
constexpr std::string_view kWellKnown = "/.well-known/openid-configuration";

// The keys both listeners sign with (the other origin shares the main key, as fake_idp.py did).
struct Keys {
    RsaKey key = RsaKey::generate(), other_key = RsaKey::generate();
    crypto::EcPrivateKey ec = *crypto::EcPrivateKey::generate_p256();
    std::string ec_x, ec_y;   // affine coordinates (JWK)
};

Json extra_knobs() {
    return J(R"({"oversize": null, "slow": {}, "redirect": null, "deep_discovery": false, "jwks_other_origin": false,
                 "nbf_future": false, "iat_future": false, "es256": false})");
}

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

http::Response send(int status, const Json& body) {
    auto r = json_reply(body, status);
    r.header("Cache-Control", "no-store");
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

std::string bytes_to_string(crypto::ByteView b) { return std::string(crypto::to_string(b)); }

// One listener: mock_oidc.py's MockOIDC with fake_idp.py's Fake overrides.
class Fake {
public:
    Fake(std::uint16_t port, std::shared_ptr<const Keys> keys) : keys_(std::move(keys)), port_(port) { reset(); }

    void start() {
        server_ = std::make_unique<FakeHttpServer>(std::format("fake-idp-{}", port_), [this](http::Request& q) { return handle(q); }, port_);
    }
    void stop() {
        if (server_) server_->shutdown();
        server_.reset();
    }
    void reset() {
        std::scoped_lock lock(mu_);
        knobs_ = default_oidc_knobs();
        for (const auto& [k, v] : extra_knobs().members()) knobs_.set(k, v);
        codes_.clear();
        tokens_.clear();
        calls_.clear();
        jwks_fetches_ = 0;
    }
    void merge(const Json& body) {
        std::scoped_lock lock(mu_);
        for (const auto& [k, v] : body.members()) knobs_.set(k, v);
    }
    [[nodiscard]] Json calls() const {
        std::scoped_lock lock(mu_);
        Json out = Json::array();
        for (const auto& [m, p] : calls_) out.push_back(arr({m, p}));
        return out;
    }
    [[nodiscard]] int jwks_fetches() const {
        std::scoped_lock lock(mu_);
        return jwks_fetches_;
    }
    Fake* other = nullptr;   // the second origin (main listener only)

private:
    [[nodiscard]] std::string issuer() const { return std::format("http://127.0.0.1:{}", port_); }
    [[nodiscard]] Json knobs() const {
        std::scoped_lock lock(mu_);
        return knobs_;
    }
    void record(const std::string& method, const std::string& path) {
        std::scoped_lock lock(mu_);
        calls_.emplace_back(method, path);
    }

    [[nodiscard]] Json jwks(const Json& k) const {
        Json keys = arr({k["rotate_key"].truthy() ? jwk_of(keys_->other_key, "mock-key-2") : jwk_of(keys_->key, "mock-key-1")});
        if (k["es256"].truthy())
            keys.push_back(obj({{"kty", "EC"}, {"crv", "P-256"}, {"x", keys_->ec_x}, {"y", keys_->ec_y}, {"kid", "ec-key-1"},
                                {"use", "sig"}, {"alg", "ES256"}}));
        return obj({{"keys", keys}});
    }

    [[nodiscard]] Json discovery(const Json& k, const std::string& issuer_override) const {
        const std::string base = issuer();
        const Json di = k["discovery_issuer"];
        Json doc = obj({{"issuer", di.truthy() ? di : Json(issuer_override.empty() ? base : issuer_override)},
                        {"authorization_endpoint", base + "/authorize"}, {"token_endpoint", base + "/token"},
                        {"userinfo_endpoint", base + "/userinfo"}, {"jwks_uri", base + "/jwks"},
                        {"response_types_supported", arr({"code"})}, {"subject_types_supported", arr({"public"})},
                        {"id_token_signing_alg_values_supported", arr({"RS256"})},
                        {"token_endpoint_auth_methods_supported", arr({"client_secret_post", "client_secret_basic"})},
                        {"code_challenge_methods_supported", arr({"S256"})}});
        if (k["jwks_other_origin"].truthy()) doc.set("jwks_uri", std::format("http://127.0.0.1:{}/jwks", port_ + 1));
        return doc;
    }

    [[nodiscard]] std::string id_token(const Json& k, const Json& nonce) const {
        const auto now = static_cast<std::int64_t>(wall_s());
        const auto compact = PythonDumpOptions{.separators = std::pair{",", ":"}};
        if (k["nbf_future"].truthy() || k["iat_future"].truthy() || k["es256"].truthy()) {   // fake_idp.py Fake.id_token
            Json claims = identity_claims(k, false);
            claims.set("iss", k["issuer"].truthy() ? k["issuer"] : Json(issuer()));
            claims.set("aud", k["audience"].truthy() ? k["audience"] : Json(std::string(OIDC_CLIENT_ID)));
            claims.set("iat", now + (k["iat_future"].truthy() ? 3600 : 0));
            claims.set("exp", now + 7200);
            if (k["nbf_future"].truthy()) claims.set("nbf", now + 3600);
            if (nonce.truthy()) claims.set("nonce", nonce);
            const bool ec = k["es256"].truthy();
            const std::string head = b64url(python_json_dumps(
                obj({{"alg", ec ? "ES256" : "RS256"}, {"kid", ec ? "ec-key-1" : "mock-key-1"}, {"typ", "JWT"}}), compact));
            const std::string signing = head + "." + b64url(python_json_dumps(claims, compact));
            if (ec) {
                auto sig = keys_->ec.sign_ecdsa_sha256_raw(crypto::as_bytes(signing));
                return signing + "." + b64url(sig ? bytes_to_string(*sig) : std::string());
            }
            return signing + "." + b64url(keys_->key.sign_rs256(signing));
        }
        const bool expired = k["expired"].truthy();
        Json claims = identity_claims(k, false);
        claims.set("iss", k["issuer"].truthy() ? k["issuer"] : Json(issuer()));
        claims.set("aud", k["audience"].truthy() ? k["audience"] : Json(std::string(OIDC_CLIENT_ID)));
        claims.set("iat", now - (expired ? 7200 : 0));
        claims.set("exp", expired ? now - 3600 : now + 300);
        if (k["azp"].truthy()) claims.set("azp", k["azp"]);
        const Json token_nonce = k["nonce"].is_null() ? nonce : k["nonce"];
        if (token_nonce.truthy()) claims.set("nonce", token_nonce);
        const std::string alg = k["alg"].str();
        const std::string payload = b64url(python_json_dumps(claims));
        if (alg == "none") return b64url(python_json_dumps(obj({{"alg", "none"}, {"typ", "JWT"}}))) + "." + payload + ".";
        if (alg == "HS256") {   // classic key confusion: HMAC keyed with the PUBLIC key in PEM form
            const std::string head = b64url(python_json_dumps(obj({{"alg", "HS256"}, {"typ", "JWT"}, {"kid", "mock-key-1"}})));
            const std::string signing = head + "." + payload;
            return signing + "." + b64url(hmac_sha256_raw(keys_->key.public_pem(), signing));
        }
        const RsaKey* key = &keys_->key;
        std::string use_kid = "mock-key-1";
        if (k["rotate_key"].truthy()) {
            key = &keys_->other_key;
            use_kid = "mock-key-2";
        }
        if (k["wrong_signature"].truthy()) key = key == &keys_->key ? &keys_->other_key : &keys_->key;
        if (k["unknown_kid"].truthy()) {
            key = &keys_->other_key;
            use_kid = "not-in-jwks";
        }
        const std::string head = b64url(python_json_dumps(obj({{"alg", "RS256"}, {"kid", use_kid}, {"typ", "JWT"}}), compact));
        const std::string signing = head + "." + b64url(python_json_dumps(claims, compact));
        return signing + "." + b64url(key->sign_rs256(signing));
    }

    http::Response handle(http::Request& q) {
        const std::string path = path_of(q);
        const std::string method(q.method());
        if (path == "/_knobs" && method == "POST") {
            auto body = Json::parse(body_of(q)).value_or(Json::object());
            if (!body.is_object()) body = Json::object();
            if (body["reset"].truthy()) {
                reset();
                if (other) other->reset();
            }
            body.erase("reset");
            merge(body);
            return send(200, obj({{"ok", true}}));
        }
        if (path == "/_stats") {
            return send(200, obj({{"jwks_fetches", jwks_fetches()}, {"calls", calls()},
                                  {"other_calls", other ? other->calls() : Json::array()}}));
        }
        const Json k = knobs();
        if (const Json delay = k["slow"][path]; delay.is_number() && delay.double_or(0) > 0)
            std::this_thread::sleep_for(std::chrono::duration<double>(delay.double_or(0)));
        if (k["oversize"].is_string() && k["oversize"].str() == path) {
            record(method, path);
            return raw_reply("{\"pad\": \"" + std::string(kOversizeBytes, 'x') + "\"}", "application/json");
        }
        if (k["redirect"].is_string() && k["redirect"].str() == path) {
            record(method, path);
            auto r = raw_reply("", "application/json", 302);
            r.header("Location", "http://10.255.255.1" + path);
            return r;
        }
        if (k["deep_discovery"].truthy() && path.ends_with(kWellKnown)) {
            record(method, path);
            return raw_reply(std::string(kDeepNesting, '[') + std::string(kDeepNesting, ']'), "application/json");
        }
        return mock(q, path, method, k);
    }

    // mock_oidc.py MockOIDC._handle (the kit's MockOIDC::handle).
    http::Response mock(http::Request& q, const std::string& path, const std::string& method, const Json& knobs) {
        const auto query = parse_form(q.raw_query());
        std::map<std::string, std::string> form;
        if (method == "POST") form = parse_form(body_of(q));
        record(method, path);
        auto bearer = [&]() -> bool {
            const std::string auth(q.header("authorization").value_or(""));
            if (auth.size() < 7 || (auth.substr(0, 7) != "Bearer " && auth.substr(0, 7) != "bearer ")) return false;
            std::scoped_lock lock(mu_);
            return tokens_.contains(auth.substr(7));
        };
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
            return send(200, discovery(knobs, iss));
        }
        if (method == "GET" && path == "/jwks") {
            {
                std::scoped_lock lock(mu_);
                ++jwks_fetches_;
            }
            return send(200, jwks(knobs));
        }
        if (method == "GET" && path == "/authorize") {
            const std::string redirect_uri = get(query, "redirect_uri");
            std::vector<std::string> problems;
            if (get(query, "client_id") != OIDC_CLIENT_ID) problems.emplace_back("unknown client_id");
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
                    std::scoped_lock lock(mu_);
                    codes_[code] = obj({{"redirect_uri", redirect_uri}, {"challenge", get(query, "code_challenge")},
                                        {"nonce", query.contains("nonce") ? Json(get(query, "nonce")) : Json()},
                                        {"scope", get(query, "scope")}});
                }
                fields = {{"code", code}, {"state", get(query, "state")}};
            }
            if (get(query, "response_mode") == "form_post") {
                std::string inputs;
                Json f = Json::object();
                for (const auto& [name, v] : fields) {
                    inputs += std::format("<input type=\"hidden\" name=\"{}\" value=\"{}\">", html_escape(name), html_escape(v));
                    f.set(name, v);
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
                if (auto dec = crypto::codec::base64_decode(basic.substr(6))) {
                    const std::string s = bytes_to_string(*dec);
                    if (auto c = s.find(':'); c != std::string::npos) {
                        cid = s.substr(0, c);
                        secret = s.substr(c + 1);
                    }
                }
            }
            if (cid != OIDC_CLIENT_ID || !crypto::constant_time_equal(secret, OIDC_CLIENT_SECRET))
                return send(401, obj({{"error", "invalid_client"}}));
            Json grant;
            {
                std::scoped_lock lock(mu_);   // single use
                auto it = codes_.find(get(form, "code"));
                if (it != codes_.end()) {
                    grant = it->second;
                    codes_.erase(it);
                }
            }
            if (get(form, "grant_type") != "authorization_code" || grant.is_null()) return send(400, obj({{"error", "invalid_grant"}}));
            if (get(form, "redirect_uri") != grant["redirect_uri"].str())
                return send(400, obj({{"error", "invalid_grant"}, {"error_description", "redirect_uri mismatch"}}));
            if (b64url(sha256_raw(get(form, "code_verifier"))) != grant["challenge"].str())
                return send(400, obj({{"error", "invalid_grant"}, {"error_description", "PKCE verification failed"}}));
            const std::string access = b64url(random_hex(18));
            {
                std::scoped_lock lock(mu_);
                tokens_[access] = grant;
            }
            Json body = obj({{"access_token", access}, {"token_type", "Bearer"}, {"expires_in", 300}});
            if (!knobs["omit_id_token"].truthy()) body.set("id_token", id_token(knobs, grant["nonce"]));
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

    std::shared_ptr<const Keys> keys_;
    std::uint16_t port_ = 0;
    mutable std::mutex mu_;
    // Guarded by mu_: the knobs, the issued codes and access tokens, the request log and the JWKS counter.
    Json knobs_;
    std::map<std::string, Json> codes_, tokens_;
    std::vector<std::pair<std::string, std::string>> calls_;
    int jwks_fetches_ = 0;
    std::unique_ptr<FakeHttpServer> server_;
};

}   // namespace

int main(int argc, char** argv) {
    astrala::testing::binary_stdio();   // "ready\n" as it is
    if (argc != 2) {
        std::fputs("usage: astrala-test-authx-fake-idp <port>\n", stderr);
        return 2;
    }
    const unsigned long port = std::strtoul(argv[1], nullptr, 10);
    if (port == 0 || port >= 65535) return 2;
    try {
        auto keys = std::make_shared<Keys>();
        auto der = keys->ec.public_key()->spki_der();
        if (!der || der->size() < 64) return 1;
        const auto point = crypto::ByteView(*der).last(64);   // X || Y of the uncompressed point
        keys->ec_x = b64url(bytes_to_string(point.first(32)));
        keys->ec_y = b64url(bytes_to_string(point.last(32)));
        Fake main_listener(static_cast<std::uint16_t>(port), keys);
        Fake other_listener(static_cast<std::uint16_t>(port + 1), keys);
        main_listener.other = &other_listener;
        main_listener.start();
        other_listener.start();
        std::fputs("ready\n", stdout);
        std::fflush(stdout);
        std::array<char, 256> buf{};
        while (::read(0, buf.data(), buf.size()) > 0) {
        }
        main_listener.stop();
        other_listener.stop();
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 1;
    }
}
