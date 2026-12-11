// Test support of the chats package: a server-mode TestApp whose stand-in AuthService takes the caller from the
// "X-Test-User: <id>:<role>" header (several accounts against one data folder), and request helpers.
#pragma once

#include <memory>
#include <string>

#include "astrala/app/feature.hpp"
#include "astrala/app/services.hpp"
#include "support.hpp"

astrala::app::FeatureSet astrala_features_chats();

namespace chats_test {

using astrala::Json;
using astrala::testing::HttpReply;
using astrala::testing::TestApp;

class HeaderAuth final : public astrala::app::AuthService {
public:
    astrala::Result<std::optional<astrala::app::Principal>> authenticate(const astrala::app::Context& ctx) override {
        auto h = ctx.header("X-Test-User");
        if (!h) return std::optional<astrala::app::Principal>();
        const auto colon = h->find(':');
        astrala::app::Principal p;
        p.id = std::string(h->substr(0, colon));
        p.role = astrala::app::parse_role(colon == std::string_view::npos ? "user" : h->substr(colon + 1)).value_or(astrala::app::Role::user);
        p.via = astrala::app::Via::session;
        return std::optional<astrala::app::Principal>(p);
    }
    bool credential_checks_out(const astrala::app::Context& ctx) override { return ctx.header("X-Test-User").has_value(); }
    astrala::Status check_csrf(const astrala::app::Context&, const astrala::app::Principal&) override { return {}; }
    std::string login_url(const astrala::app::Context&) const override { return "/login"; }
    Json describe(const astrala::app::Principal& p) const override { return Json::object({{"id", p.id}}); }
    Json quotas_for(const astrala::app::Principal&) const override { return Json::object(); }
    std::pair<bool, double> hit(std::string_view, std::int64_t, double) override { return {true, 0.0}; }
    astrala::Result<Json> api_key(std::string_view) const override { return astrala::fail("not_found", "no"); }
    bool owner_claimed() const override { return true; }
    astrala::Result<Json> create_admin(std::string_view, std::string_view) override { return astrala::fail("unavailable", "no"); }
    Json maintenance() override { return Json::object(); }
    void on_account_off(std::function<void(std::string_view)>) override {}
};

inline const astrala::app::Feature& header_auth_feature() {
    static const astrala::app::Feature f{
        .name = "test_header_auth", .order = -2, .policy = {}, .schema = {},
        .install = [](astrala::app::Routes&, astrala::app::Services& svc) {
            return svc.provide<astrala::app::AuthService>(std::make_shared<HeaderAuth>());
        },
        .startup = {}, .shutdown = {}, .maintenance = {}};
    return f;
}

inline astrala::testing::TestAppOptions options(bool server, std::string name) {
    astrala::testing::TestAppOptions o;
    for (const auto* f : astrala_features_chats()) o.features.push_back(f);
    o.name = std::move(name);
    o.mode = "local";
    if (server) {
        o.features.push_back(&header_auth_feature());
        o.config = Json::object({{"mode", "server"}, {"server", Json::object({{"allow_insecure_http", true}})}});
    }
    return o;
}

// The Authorization header makes the body-limit layer treat the request as carrying a credential (as a session
// cookie would); HeaderAuth then decides who it is.
inline std::string as(std::string_view who) { return "X-Test-User: " + std::string(who) + "\r\nAuthorization: Bearer test\r\n"; }

// One request as `who` ("alice:user"); body as JSON text.
inline HttpReply call(TestApp& app, std::string_view method, std::string_view target, std::string_view body, std::string_view who) {
    std::string head = who.empty() ? std::string() : as(who);
    if (!body.empty()) head += "Content-Type: application/json\r\n";
    return astrala::testing::http_request(app.port(), method, target, body, head);
}

}   // namespace chats_test
