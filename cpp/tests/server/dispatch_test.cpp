// WP-01 item 32: Services::dispatch over REAL routes with the real sign-in package (feat_auth's AuthCore re-checks
// every principal against the user store), in the server built from this configure's feature table.
#include <format>
#include <string>
#include <tuple>
#include <vector>

#include "astrala/app/feature.hpp"
#include "support.hpp"
#include "test.hpp"

#if ASTRALA_HAVE_AUTH
#include "astrala/feat_auth/auth.hpp"
#endif

namespace astrala::server {
std::vector<const astrala::app::Feature*> linked_features();
}

using astrala::Json;
using astrala::app::Principal;
using astrala::app::Role;
using astrala::app::Via;
using astrala::testing::TestApp;

#if ASTRALA_HAVE_AUTH
TEST(dispatch_real_routes_role_table) {
    const Json cfg = Json::object({{"mode", "server"}, {"server", Json::object({{"allow_insecure_http", true}})}});
    TestApp app({.features = astrala::server::linked_features(), .mode = "server", .config = cfg, .name = "dispatch-real"});
    REQUIRE(app.ok());
    auto& svc = app.services();
    auto core = svc.find<astrala::feat_auth::AuthCore>();
    REQUIRE(core != nullptr);
    REQUIRE(&svc.auth() == static_cast<astrala::app::AuthService*>(core.get()));
    auto& users = core->users();
    auto make = [&](std::string_view email, std::string_view role) {
        astrala::feat_auth::Users::CreateOptions o;
        o.name = "N";
        o.role = Json(std::string(role));
        o.password = "Long-enough-pw-1";
        auto u = users.create(Json(std::string(email)), o);
        if (!u) std::abort();
        return (*u)["id"].str();
    };
    const std::string uid = make("u@example.com", "user"), bid = make("b@example.com", "builder"),
                      aid = make("a@example.com", "admin"), did = make("d@example.com", "admin");
    auto session_of = [&](const std::string& id, Role role) {
        auto made = core->sessions().create(id);
        auto row = core->sessions().get(made->raw, false);
        Principal p;
        p.id = id;
        p.role = role;
        p.via = Via::session;
        p.session_hash = (*row)->id_hash;
        return p;
    };
    const Principal user = session_of(uid, Role::user), builder = session_of(bid, Role::builder), admin = session_of(aid, Role::admin);
    Principal disabled = session_of(did, Role::admin);
    auto key_made = users.create_api_key(uid, Json("k"), Json(nullptr), Json::object());
    REQUIRE(key_made.has_value());
    Principal key = user;
    key.via = Via::api_key;
    key.session_hash.clear();
    key.key = astrala::app::KeyScope{};
    key.key->key_id = key_made->second["id"].str();
    Principal run = admin;   // a run started by an administrator
    run.via = Via::run;
    run.session_hash.clear();
    Principal promoted_in_token = user;   // a stale principal claiming more than the store says
    promoted_in_token.role = Role::admin;
    REQUIRE(users.update(did, Json::object({{"disabled", Json(true)}})).has_value());

    auto code = [&](const Principal& p, std::string_view m, std::string_view path, const Json& body = Json()) {
        auto r = svc.dispatch(p, m, path, Json::object(), body);
        return r ? r->status : -r.error().status;
    };
    struct Row { const char* m; const char* path; Json body; int user, builder, admin, key, run, stale, disabled; };
    const Row rows[] = {
        {"GET", "/api/me", Json(), 200, 200, 200, 403, 200, 200, -403},
        {"GET", "/api/status", Json(), 200, 200, 200, 403, 200, 200, -403},
        {"GET", "/api/me/settings", Json(), 200, 200, 200, 403, 200, 200, -403},
        // feat_auth's own handlers check CSRF again (routes::require), as Python's do: no in-process writes there.
        {"PUT", "/api/me/settings", Json::object({{"theme", "dark"}}), 403, 403, 403, 403, 403, 403, -403},
        {"GET", "/api/admin/users", Json(), 403, 403, 200, 403, 403, 403, -403},   // run: session-only route
        {"POST", "/api/admin/users", Json::object({{"email", "x@example.com"}}), 403, 403, 403, 403, 403, 403, -403},
        {"PUT", "/api/settings", Json::object({{"audiogen_daily_seconds", 120}}), 403, 403, 200, 403, 403, 403, -403},
        {"GET", "/api/admin/security", Json(), 403, 403, 200, 403, 200, 403, -403},
        {"POST", "/auth/logout-all", Json::object(), 403, 403, 403, 403, 403, 403, -403},
    };
    std::string table = "\n  route | user builder admin key run(admin) stale-admin-claim disabled\n";
    for (const Row& r : rows) {
        const int got[] = {code(user, r.m, r.path, r.body), code(builder, r.m, r.path, r.body), code(admin, r.m, r.path, r.body),
                           code(key, r.m, r.path, r.body), code(run, r.m, r.path, r.body),
                           code(promoted_in_token, r.m, r.path, r.body), code(disabled, r.m, r.path, r.body)};
        const int want[] = {r.user, r.builder, r.admin, r.key, r.run, r.stale, r.disabled};
        table += std::format("  {} {} |", r.m, r.path);
        for (std::size_t i = 0; i < std::size(got); ++i) {
            table += std::format(" {}", got[i]);
            if (got[i] != want[i])
                ::astrala::test::report("real route", std::format("{} {} column {}: got {} want {}", r.m, r.path, i, got[i], want[i]),
                                        std::source_location::current());
        }
        table += "\n";
    }
    std::fputs(table.c_str(), stderr);
    // /api/me through dispatch shows the caller and its current role.
    auto me = svc.dispatch(promoted_in_token, "GET", "/api/me");
    REQUIRE(me.has_value());
    CHECK_EQ(me->json()["role"].str(), std::string("user"));
    CHECK_EQ(me->json()["via"].str(), std::string("session"));
    CHECK(svc.feature_loaded("auth"));
}

// Item 34: DispatchOptions::key_may_use_app_routes against the real sign-in package.
TEST(dispatch_key_opt_in_real_routes) {
    const Json cfg = Json::object({{"mode", "server"}, {"server", Json::object({{"allow_insecure_http", true}})}});
    TestApp app({.features = astrala::server::linked_features(), .mode = "server", .config = cfg, .name = "dispatch-keyopt"});
    REQUIRE(app.ok());
    auto& svc = app.services();
    auto core = svc.find<astrala::feat_auth::AuthCore>();
    REQUIRE(core != nullptr);
    auto& users = core->users();
    auto make = [&](std::string_view email, std::string_view role) {
        astrala::feat_auth::Users::CreateOptions o;
        o.name = "N";
        o.role = Json(std::string(role));
        o.password = "Long-enough-pw-1";
        auto u = users.create(Json(std::string(email)), o);
        if (!u) std::abort();
        return (*u)["id"].str();
    };
    auto key_of = [&](const std::string& id, Role role) {
        auto made = users.create_api_key(id, Json("k"), Json(nullptr), Json::object());
        if (!made) std::abort();
        Principal p;
        p.id = id;
        p.role = role;
        p.via = Via::api_key;
        p.key = astrala::app::KeyScope{};
        p.key->key_id = made->second["id"].str();
        return p;
    };
    const std::string uid = make("ku@example.com", "user"), aid = make("ka@example.com", "admin");
    const Principal user_key = key_of(uid, Role::user), admin_key = key_of(aid, Role::admin);
    const astrala::app::DispatchOptions opt_in{.key_may_use_app_routes = true};
    auto call = [&](const Principal& p, std::string_view m, std::string_view path, const astrala::app::DispatchOptions& o,
                    const Json& body = Json()) { return svc.dispatch(p, m, path, Json::object(), body, o); };
    auto code = [&](auto r) { return r ? r->status : -r.error().status; };

    // Default: today's 403.
    CHECK_EQ(code(call(user_key, "GET", "/api/me/settings", {})), 403);
    // Opted in: an ordinary app route the account's role allows, and the handler sees the key.
    CHECK_EQ(code(call(user_key, "GET", "/api/me/settings", opt_in)), 200);
    auto me = call(user_key, "GET", "/api/me", opt_in);
    REQUIRE(me.has_value());
    CHECK_EQ(me->status, 200);
    CHECK_EQ(me->json()["via"].str(), std::string("api_key"));
    // Not an admin route as a non-admin.
    CHECK_EQ(code(call(user_key, "GET", "/api/admin/users", opt_in)), 403);
    // Not a route that itself refuses keys (the admin route needs a browser session: the handler still sees a key).
    auto admin_users = call(admin_key, "GET", "/api/admin/users", opt_in);
    REQUIRE(admin_users.has_value());
    CHECK_EQ(admin_users->status, 403);
    CHECK(admin_users->body.find("not an API key") != std::string::npos);
    // Not a sign-in package write.
    // (A key is exempt from CSRF, so the handlers would let it through: dispatch refuses it on the route's owner.)
    for (const auto& [p, m, path] : {std::tuple{&user_key, "PUT", "/api/me/settings"}, std::tuple{&admin_key, "POST", "/auth/logout-all"},
                                     std::tuple{&user_key, "PUT", "/api/me/password"}, std::tuple{&admin_key, "POST", "/api/admin/users"}}) {
        auto r = call(*p, m, path, opt_in, Json::object({{"theme", "dark"}}));
        if (r || r.error().status != 403 || r.error().message != "This action needs a signed-in browser session, not an API key.")
            ::astrala::test::report("sign-in write", std::format("{} {} -> {}", m, path, code(std::move(r))), std::source_location::current());
    }
    auto settings_now = call(user_key, "GET", "/api/me/settings", opt_in);
    REQUIRE(settings_now.has_value());
    CHECK(settings_now->body.find("\"dark\"") == std::string::npos);   // nothing was written
    // Nothing once the key is revoked, a moment ago.
    REQUIRE(users.revoke_api_key(uid, user_key.key->key_id).value_or(false));
    CHECK_EQ(code(call(user_key, "GET", "/api/me", opt_in)), -403);
    CHECK_EQ(code(call(user_key, "GET", "/api/me/settings", opt_in)), -403);
}
#endif

