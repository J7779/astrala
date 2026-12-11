// Port of tests/unit/test_access_policy.py (astrala/access.py) onto astrala::app policy.hpp: the parts that live in the
// app library (allowed, tool_policy, agent visibility). test_required_role needs the feature packages' rules, so it is
// ported against the real server in cpp/tests/ui_suite/access_ported_test.cpp.
#include <algorithm>
#include <string>

#include "astrala/app/policy.hpp"
#include "internal.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::app;

namespace {

Principal P(Role role, std::string id = {}) {
    Principal p;
    p.role = role;
    p.id = id.empty() ? "u-" + std::to_string(static_cast<int>(role)) : id;
    p.via = Via::session;
    return p;
}

Config cfg(const char* json) {
    auto j = Json::parse(json);
    auto c = config_from_json(*j, "");
    if (!c) std::fputs(c.error().message.c_str(), stderr);
    return *c;
}

bool in(std::span<const std::string_view> set, const std::string& name) { return std::ranges::find(set, name) != set.end(); }

}   // namespace

TEST(policy_ported_allowed_ranks) {
    const Principal u = P(Role::user), b = P(Role::builder), a = P(Role::admin);
    CHECK(allowed(nullptr, Role::public_) && !allowed(nullptr, Role::user));
    CHECK(allowed(&u, Role::user) && !allowed(&u, Role::builder));
    CHECK(allowed(&b, Role::builder) && !allowed(&b, Role::admin));
    CHECK(allowed(&a, Role::admin));
    // "root" (an unknown role) is not representable in C++: Role is a closed enum.
}

TEST(policy_ported_tool_policy_per_role) {
    const Config c = cfg(R"({"mode": "server"})");
    const Principal pa = P(Role::admin), pb = P(Role::builder), pu = P(Role::user);
    const ToolPolicy adm = tool_policy(c, &pa), bld = tool_policy(c, &pb), usr = tool_policy(c, &pu);
    CHECK(adm.all && adm.auto_mode && adm.mcp && adm.author_code && !adm.ssrf_guard);
    for (const ToolPolicy* pol : {&bld, &usr}) {
        CHECK(!pol->all && !pol->auto_mode && !pol->mcp && pol->ssrf_guard);
        for (const auto& n : pol->names) {
            CHECK(in(safe_tools(), n));
            CHECK(!in(host_tools(), n));
        }
    }
    CHECK(!bld.author_code && !usr.author_code);
}

TEST(policy_ported_tool_policy_local_mode_is_unrestricted) {
    const Principal pu = P(Role::user);
    const ToolPolicy pol = tool_policy(cfg(R"({"mode": "local"})"), &pu);
    CHECK(pol.all && !pol.ssrf_guard);
    CHECK(tool_policy(cfg(R"({"mode": "server"})"), nullptr).all);   // access.tool_policy(None, None): no principal
}

TEST(policy_ported_builders_can_author_code_switch) {
    const Config c = cfg(R"({"mode": "server", "tools": {"builders_can_author_code": true}})");
    const Principal pb = P(Role::builder), pu = P(Role::user);
    CHECK(tool_policy(c, &pb).author_code && !tool_policy(c, &pu).author_code);
}

TEST(policy_ported_agent_visibility_and_editing) {
    const Principal owner = P(Role::builder, "b1"), other_b = P(Role::builder, "b2"), user = P(Role::user, "u1"), admin = P(Role::admin, "a1");
    const Json priv = *Json::parse(R"({"id": "x", "owner_id": "b1", "visibility": "private"})");
    const Json shared = *Json::parse(R"({"id": "y", "owner_id": "b1", "visibility": "org"})");
    CHECK(can_view_agent(priv, owner) && can_view_agent(priv, admin));
    CHECK(!can_view_agent(priv, other_b) && !can_view_agent(priv, user));
    CHECK(can_view_agent(shared, other_b) && can_view_agent(shared, user));
    CHECK(can_edit_agent(priv, owner) && can_edit_agent(shared, admin));
    CHECK(!can_edit_agent(shared, other_b) && !can_edit_agent(shared, user));
    CHECK(!can_edit_agent(*Json::parse(R"({"owner_id": "u1"})"), user));   // editing is a builder right
    CHECK(!can_view_agent(Json(), admin) && !can_edit_agent(Json(), admin));
    CHECK(!can_view_agent(*Json::parse(R"({"id": "z"})"), user));         // legacy rows belong to "owner"
}

// tests/unit/test_auth_routes.py test_principal_roles (Principal.is_admin / is_builder / at_least). The Python
// repr check has no C++ counterpart (Principal has no string form), and the unknown roles "root" / "weird" are not
// representable: Role is a closed enum.
TEST(policy_ported_principal_roles) {
    const Principal user = P(Role::user, "u"), builder = P(Role::builder, "b"), admin = P(Role::admin, "a");
    CHECK(!user.is_admin() && !user.is_builder());
    CHECK(!builder.is_admin() && builder.is_builder());
    CHECK(admin.is_admin() && admin.is_builder());
    CHECK(user.at_least(Role::user) && !user.at_least(Role::builder) && !user.at_least(Role::admin));
    CHECK(builder.at_least(Role::user) && builder.at_least(Role::builder) && !builder.at_least(Role::admin));
    CHECK(admin.at_least(Role::admin));
}
