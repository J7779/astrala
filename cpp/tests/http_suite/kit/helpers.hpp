// Test kit (NP-08): tests/helpers.py — server mode with real accounts, fake model backends, SSE parsing.
//
//   auto fakes = start_fakes();                                  // ports, fakes = start_fakes()
//   ServerMode sm("rules-server", fakes.ports);                  // ServerMode("rules-server", ports)
//   sm.start();
//   sm.user_a->r("POST", "/api/rules", J(R"({"effect": "allow"})")).status_code
//   sm.admin->r("DELETE", "/api/rules/x", {}, {.params = {{"scope", "global"}}})
//   sm.without_csrf(*sm.user_a)->r(...);  sm.with_key(key)->r(...);  sm.anon->r(...)
//   sm.stop();   (also when destroyed)
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "kit/client.hpp"
#include "kit/fake_openai.hpp"
#include "kit/server.hpp"

namespace astrala::kit {

inline constexpr std::string_view ADMIN_PW = "admin-password-123456";
inline constexpr std::string_view USER_PW = "user-password-123456";
inline constexpr std::string_view FAKE = "ollama::fake-native";        // native thinking + tool calls; honours num_ctx
inline constexpr std::string_view FAKE_TAGS = "lmstudio::fake-tags";   // <think> / <tool_call> tags inside plain content

// Fake Ollama / LM Studio / strict OpenAI servers in this process (helpers.start_fakes).
struct Fakes {
    std::map<std::string, std::uint16_t> ports;
    std::vector<std::unique_ptr<FakeHttpServer>> servers;
    void shutdown();   // for s in fakes: s.shutdown()
};
[[nodiscard]] Fakes start_fakes();

// tests/client.Client on an already configured client (cookies, CSRF header or API key) (helpers.Api).
class Api : public Client {
public:
    explicit Api(Http http) : Client(std::move(http)) {}
    // Raw request: returns the response whatever its status (Api.r). `body` is sent as JSON when given.
    Response r(std::string_view method, std::string_view path, const std::optional<Json>& body = std::nullopt,
               RequestOptions o = {});
    Json me;          // GET /api/me after login
    std::string id;   // me["id"] or me["user"]["id"]
};

class ServerMode {
public:
    // One server-mode Astrala on scratch data with an admin, two builders and two ordinary users.
    ServerMode(std::string name, const std::map<std::string, std::uint16_t>& ports = {}, Json settings = Json::object(),
               std::string toml_extra = {});
    ServerMode(const ServerMode&) = delete;
    ServerMode& operator=(const ServerMode&) = delete;
    ~ServerMode();

    // --create-admin, start, sign in every role (ServerMode.start).
    ServerMode& start();
    // Signs in and returns a client with the session cookie and the CSRF header (ServerMode.login).
    std::shared_ptr<Api> login(std::string_view email, std::string_view password);
    // Same session cookie, no CSRF header (what a forged cross-site form would send).
    std::shared_ptr<Api> without_csrf(const Api& api);
    // A client that sends Authorization: Bearer <key>.
    std::shared_ptr<Api> with_key(std::string_view key);
    void stop();

    [[nodiscard]] std::string base() const { return server.base(); }
    // The CLI child environment (ServerMode.env()).
    [[nodiscard]] std::vector<std::pair<std::string, std::string>> env() const;

    std::string name;
    stdfs::path data, toml;
    Server server;
    std::map<std::string, Json> users;   // email -> /api/me
    std::shared_ptr<Api> admin, builder, builder_b, user_a, user_b, anon;
    // ROLES: attribute -> role
    static inline const std::vector<std::pair<std::string, std::string>> ROLES{
        {"builder", "builder"}, {"builder_b", "builder"}, {"user_a", "user"}, {"user_b", "user"}};

private:
    std::shared_ptr<Api> make_api(Http http);
};

// f"{prefix}-{uuid4().hex[:10]}" (helpers.new_id).
[[nodiscard]] std::string new_id(std::string_view prefix = "t");

}   // namespace astrala::kit
