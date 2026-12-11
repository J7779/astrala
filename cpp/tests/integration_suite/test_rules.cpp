// Port of tests/integration/test_rules.py (slice I5).
// Permission rules and the audit log in server mode: routes, per-account isolation, admin-only global rules and
// scope=all, and a deployment-wide deny refusing a tool without asking.
// Rule ids are JSON integers on this server: they stay Json values (to_text() in paths), never .str().
#include <memory>
#include <string>
#include <vector>

#include "i5_util.hpp"

using namespace astrala::kit;
using namespace i5;

namespace {

struct World {
    Fakes fakes;
    std::unique_ptr<ServerMode> sm;
    std::string org;
    Json gid;
    ~World() {
        if (sm) sm->stop();
        fakes.shutdown();
    }
};

World& W() {
    return fixture<World>("W", [] {
        auto w = std::make_shared<World>();
        w->fakes = start_fakes();
        w->sm = std::make_unique<ServerMode>("rules-server", w->fakes.ports);
        w->sm->start();
        auto o = w->sm->builder->r("POST", "/api/agents",
                                   J(R"({"name": "Fetcher", "instructions": "x", "visibility": "org", "tools": ["web_fetch"]})"));
        ASSERT_MSG(o.status_code == 200, o.text);
        w->org = to_text(key(o.json(), "id"));
        return w;
    });
}

TEST(test_rules_crud_and_isolation) {
    auto& w = W();
    auto& a = *w.sm->user_a;
    auto& b = *w.sm->user_b;
    auto& admin = *w.sm->admin;
    auto r = a.r("POST", "/api/rules", J(R"({"effect": "allow", "tool": "run_command", "pattern": "git status*"})"));
    ASSERT_MSG(r.status_code == 200, r.text);
    const Json rid = key(r.json(), "id");
    PY_ASSERT(a.r("POST", "/api/rules", J(R"({"effect": "allow", "tool": "web_fetch", "pattern": "https://*"})")).status_code == 400);
    PY_ASSERT(a.r("POST", "/api/rules", J(R"({"effect": "maybe", "tool": "web_fetch", "pattern": "*"})")).status_code == 400);
    const Json mine = a.r("GET", "/api/rules").json();
    ASSERT_MSG(pluck(key(mine, "rules"), "id") == arr({rid}) && key(mine, "can_global") == Json(false), mine.dump());
    PY_ASSERT(key(b.r("GET", "/api/rules").json(), "rules") == J("[]"));
    PY_ASSERT(b.r("DELETE", "/api/rules/" + to_text(rid)).status_code == 404);
    PY_ASSERT(admin.r("DELETE", "/api/rules/" + to_text(rid)).status_code == 404);   // not even an admin deletes an account's rule
    // global rules: admin only
    PY_ASSERT(a.r("POST", "/api/rules", J(R"({"effect": "deny", "tool": "web_fetch", "pattern": "*", "scope": "global"})")).status_code == 403);
    auto g = admin.r("POST", "/api/rules", J(R"({"effect": "deny", "tool": "web_fetch", "pattern": "*", "scope": "global"})"));
    ASSERT_MSG(g.status_code == 200, g.text);
    const Json gid = key(g.json(), "id");
    bool found = false;
    for (const auto& x : key(b.r("GET", "/api/rules").json(), "rules").items())
        if (x["id"] == gid && x["scope"] == Json("global")) found = true;
    PY_ASSERT(found);
    PY_ASSERT(a.r("DELETE", "/api/rules/" + to_text(gid), std::nullopt, {.params = {{"scope", "global"}}}).status_code == 404);
    PY_ASSERT(a.r("DELETE", "/api/rules/" + to_text(rid)).status_code == 200);
    PY_ASSERT(key(nth(key(a.r("GET", "/api/rules").json(), "rules"), 0), "id") == gid);
    w.gid = gid;
}

TEST(test_global_deny_refuses_without_asking_and_audit_is_per_account) {
    auto& w = W();
    auto& a = *w.sm->user_a;
    auto& b = *w.sm->user_b;
    auto& admin = *w.sm->admin;
    std::vector<Json> asked;
    auto r = a.chat(user_msg("fetch it"),
                    obj({{"agent_id", Json(w.org)}, {"model", Json(FAKE)}, {"session_id", Json("rules-a1")}}),
                    {.decide = [&](const Json& ev) {
                        asked.push_back(ev);
                        return std::string("allow");
                    }});
    ASSERT_MSG(asked.empty(), "a deployment-wide deny must not prompt");
    bool rule = false;
    for (const auto& x : r.results)
        if (has(content_of(x), "permission rule")) rule = true;
    ASSERT_MSG(rule, Json(Json::Array(r.results.begin(), r.results.end())).dump());
    const Json rows = a.r("GET", "/api/audit").json();
    PY_ASSERT(key(rows, "rows").truthy() && key(nth(rows["rows"], 0), "tool") == Json("web_fetch") &&
              key(rows["rows"][0], "how") == Json("deny_rule"));
    PY_ASSERT(key(a.r("GET", "/api/audit", std::nullopt, {.params = {{"decision", "deny_rule"}, {"session", "rules-a1"}}}).json(), "rows")
                  .truthy());
    PY_ASSERT(key(a.r("GET", "/api/audit", std::nullopt, {.params = {{"tool", "nothing"}}}).json(), "rows") == J("[]"));
    PY_ASSERT(key(b.r("GET", "/api/audit").json(), "rows") == J("[]"));
    PY_ASSERT(b.r("GET", "/api/audit", std::nullopt, {.params = {{"scope", "all"}}}).status_code == 403);
    const Json me = key(a.r("GET", "/api/me").json(), "id");
    bool any = false;
    for (const auto& x : key(admin.r("GET", "/api/audit", std::nullopt, {.params = {{"scope", "all"}}}).json(), "rows").items())
        if (x["user_id"] == me) any = true;
    PY_ASSERT(any);
    auto csv = a.r("GET", "/api/audit/export");
    PY_ASSERT(csv.status_code == 200 && csv.text.starts_with("id,ts,user_id") && has(csv.text, "web_fetch"));
    PY_ASSERT(!has(b.r("GET", "/api/audit/export").text, "web_fetch"));
    // the admin removes the global rule; the user is asked again
    PY_ASSERT(admin.r("DELETE", "/api/rules/" + to_text(w.gid)).status_code == 400);
    PY_ASSERT(admin.r("DELETE", "/api/rules/" + to_text(w.gid), std::nullopt, {.params = {{"scope", "global"}}}).status_code == 200);
    r = a.chat(user_msg("fetch it"), obj({{"agent_id", Json(w.org)}, {"model", Json(FAKE)}, {"session_id", Json("rules-a2")}}),
               {.decide = [&](const Json& ev) {
                   asked.push_back(ev);
                   return std::string("deny");
               }});
    PY_ASSERT(!asked.empty() && asked[0]["suggest"].is_array());
}

TEST(test_offline_is_admin_only) {
    auto& w = W();
    PY_ASSERT(w.sm->user_a->r("PUT", "/api/settings", J(R"({"offline": true})")).status_code == 403);
    PY_ASSERT(w.sm->admin->r("PUT", "/api/settings", J(R"({"offline": true})")).status_code == 200);
    PY_ASSERT(w.sm->admin->r("PUT", "/api/settings", J(R"({"offline": false})")).status_code == 200);
}

}   // namespace

KIT_MAIN
