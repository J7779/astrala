// Test kit (NP-08): a small but real OpenID Connect provider for tests — the C++ port of tests/mock_oidc.py.
//
//   MockOIDC m;  m.start();                    // 127.0.0.1, any free port (MockOIDC(port).start())
//   m.issuer(), m.client_id, m.client_secret
//   m.set_knob("groups", arr({"staff"}));      // mock.knobs["groups"] = ["staff"]; m.knob("sub")
//   m.reset();  m.calls();  m.jwks_fetches();  m.stop();
//
// Discovery (also Entra-style /<tenant>/v2.0/.well-known/openid-configuration), /authorize (auto-approves, PKCE S256
// and state required, query or form_post response mode), /token (client_secret_post or basic, single-use codes,
// redirect_uri and PKCE checks, RS256 ID token with the nonce), /jwks, /userinfo, /github/user, /github/user/emails,
// /discord/users/@me. The knobs and their defaults are DEFAULT_KNOBS of the Python file, with the same effects
// (wrong_signature, unknown_kid, alg none / HS256 key confusion, audience, azp, issuer, nonce, expired,
// omit_id_token, token_error, discovery_issuer, authorize_error, rotate_key, github_emails, discord_verified, ...).
// Standalone: astrala-mock-oidc [--port 8095] [--email x] [--groups a,b].
#pragma once

#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "kit/fake_http.hpp"

namespace astrala::kit {

inline constexpr std::string_view OIDC_CLIENT_ID = "astrala-test-client";
inline constexpr std::string_view OIDC_CLIENT_SECRET = "mock-client-secret-not-a-real-secret";   // fixed TEST value

// DEFAULT_KNOBS of mock_oidc.py.
[[nodiscard]] Json default_oidc_knobs();

class MockOIDC {
public:
    explicit MockOIDC(std::uint16_t port = 0);
    MockOIDC(const MockOIDC&) = delete;
    MockOIDC& operator=(const MockOIDC&) = delete;
    ~MockOIDC();

    MockOIDC& start();
    void stop();
    void reset();   // knobs back to the defaults; codes, tokens, calls and the JWKS counter cleared

    [[nodiscard]] std::string issuer() const;
    [[nodiscard]] std::uint16_t port() const noexcept { return port_; }
    void set_knob(std::string_view name, Json value);
    [[nodiscard]] Json knob(std::string_view name) const;
    [[nodiscard]] std::vector<std::pair<std::string, std::string>> calls() const;   // (method, path)
    [[nodiscard]] int jwks_fetches() const;
    // The pieces, as the Python object offers them.
    [[nodiscard]] Json jwks() const;
    [[nodiscard]] Json discovery(const std::string& issuer_override = {}) const;
    [[nodiscard]] std::string id_token(const Json& nonce) const;

    const std::string client_id{OIDC_CLIENT_ID};
    const std::string client_secret{OIDC_CLIENT_SECRET};
    const std::string kid = "mock-key-1", rotated_kid = "mock-key-2";

private:
    struct State;
    http::Response handle(http::Request& q);
    std::unique_ptr<State> st_;
    std::unique_ptr<FakeHttpServer> server_;
    std::uint16_t want_port_ = 0, port_ = 0;
};

}   // namespace astrala::kit
