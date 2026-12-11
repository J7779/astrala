// Feature "selftools" (ARCHITECTURE §5, order 125). Python reference: astrala/features/selftools.py (POLICY, SCHEMA,
// the five /api/selftools routes, startup registration of the agent tools) and the MCP face of astrala/selftools.py
// (mcp_tools, execute) as feat_mcp::ManagementTools.
#include <format>
#include <memory>

#include "astrala/app/feature.hpp"
#include "astrala/app/policy.hpp"
#include "astrala/app/services.hpp"
#include "astrala/db/database.hpp"
#include "astrala/feat_mcp/mcp.hpp"
#include "selftools.hpp"

namespace {

using namespace astrala;
using namespace astrala::app;
namespace st = astrala::feat_selftools;

constexpr PolicyRule kPolicy[] = {   // features/selftools.POLICY, verbatim and in order
    {kAnyMethod, R"(^/api/selftools/admin$)", Role::admin},
    {kAnyMethod, R"(^/api/selftools(/|$))", Role::user},
};

constexpr SchemaStep kSchema[] = {
#include "schema.sql.inc"
};

// The management tools as /v1/mcp exposes them (selftools.mcp_tools / execute with Caller(svc, p, "mcp")).
class Management final : public feat_mcp::ManagementTools {
public:
    explicit Management(Services& svc) : svc_(svc) {}
    Json mcp_tools(const Principal& principal) override { return st::mcp_tools(svc_, principal); }
    bool known(std::string_view name) const override { return st::find_tool(name) != nullptr; }
    std::pair<bool, std::string> execute(const feat_mcp::McpCaller& caller, std::string_view tool, const Json& args,
                                         std::stop_token stop) override {
        st::Caller c{.svc = &svc_, .p = caller.principal, .via = "mcp", .key_id = caller.key_id, .key_models = caller.key_models, .stop = stop};
        return st::execute(c, tool, args);
    }

private:
    Services& svc_;
};

// The production RouteCaller: Python's call_route dispatch on Services::dispatch (core item 32). The caller's own
// principal is passed as is; dispatch re-checks the account and runs the same guard as HTTP.
class DispatchCaller final : public st::RouteCaller {
public:
    explicit DispatchCaller(Services& svc) : svc_(svc) {}
    std::expected<Json, st::RouteFailure> call(const Principal& principal, std::string_view method, std::string_view path, const Json& body,
                                               const Json& query, const st::RouteCallOptions& options) override {
        auto r = svc_.dispatch(principal, method, path, query.is_object() ? query : Json::object(), body,
                               st::dispatch_options_for(principal, options));
        if (!r) return std::unexpected(st::RouteFailure{r.error().status ? r.error().status : 500, Json(r.error().message), false});
        if (r->status >= 200 && r->status < 300) return r->json();
        const Json j = r->json();
        const Json detail = j.is_object() ? j["detail"] : j;
        // Python's "no matching route" is the router's own 404 "Not Found" / 405; a handler's 404 keeps its text.
        const bool no_route = r->status == 405 || (r->status == 404 && detail == Json("Not Found"));
        return std::unexpected(st::RouteFailure{r->status, detail, no_route});
    }

private:
    Services& svc_;
};

// _interactive: a person signed in (local owner or a session), never an API key or a web key.
std::optional<HttpError> not_interactive(const Context& ctx) {
    if (!st::management_allowed(ctx.me())) return http_error(403, "Sign in to change management tools.");
    return std::nullopt;
}
HandlerResult json(Json body) { return Reply(JsonReply{std::move(body), 200, {}}); }
HttpError from(const Error& e) { return http_error(e.status ? e.status : 400, e.message); }

Status install(Routes& routes, Services& svc) {
    auto state = std::make_shared<st::State>(svc);
    if (auto s = svc.provide<st::State>(state); !s) return s;
    if (auto s = svc.provide<feat_mcp::ManagementTools>(std::make_shared<Management>(svc)); !s) return s;
    if (!svc.find<st::RouteCaller>())   // a unit test may have provided its own first
        if (auto s = svc.provide<st::RouteCaller>(std::make_shared<DispatchCaller>(svc)); !s) return s;

    if (auto s = routes.get("/api/selftools/state", [&svc](Context& ctx) -> HandlerResult {
            const Principal& p = ctx.me();
            st::Caller c{.svc = &svc, .p = p, .via = "try"};
            const bool server = svc.config().is_server();
            const Json caps = st::role_caps(svc.db());
            Json mine = Json::object();
            if (server) mine = caps[role_name(p.role)];
            else
                for (const auto& a : st::kAreas) mine.set(a.key, "write");
            Json tools = Json::array();
            for (const auto& t : st::catalogue()) {
                Json o = t.pub();
                o.set("role_ok", st::role_allows(c, t));
                o.set("available", st::feature_ok(c, t));
                o.set("mcp_ok", !st::mcp_allows(svc, p, t).has_value());
                tools.push_back(std::move(o));
            }
            Json areas = Json::object();
            for (const auto& a : st::kAreas) areas.set(a.key, a.label);
            Json levels = Json::array();
            for (auto l : st::kLevels) levels.push_back(l);
            return json(Json::object({{"areas", areas}, {"levels", levels}, {"tools", tools}, {"prefs", st::prefs(svc.db(), p.id)},
                                      {"limits", st::limits(svc.db())}, {"my_caps", mine},
                                      {"roles", (!server || p.is_admin()) ? caps : Json()}, {"server", server}, {"admin", p.is_admin()},
                                      {"defaults", Json::object({{"app", st::default_app()}, {"mcp", st::default_mcp()}})}}));
        }); !s)
        return s;

    if (auto s = routes.put("/api/selftools/prefs", [&svc](Context& ctx) -> HandlerResult {
            if (auto e = not_interactive(ctx)) return std::unexpected(*e);
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            const Principal& p = ctx.me();
            const Json& b = *body;
            if (svc.config().is_server()) {
                const Json caps = st::role_caps(svc.db());
                const Json cap = caps[role_name(p.role)].is_object() ? caps[role_name(p.role)] : Json::object();
                for (std::string_view key : {"app", "mcp"}) {
                    if (!b[key].is_object()) continue;
                    for (const auto& [area, lv] : b[key].members()) {
                        auto want = st::level_of(lv);
                        const Json have_j = cap.contains(area) ? cap[area] : Json("off");
                        auto have = st::level_of(have_j).value_or(st::Level::off);
                        if (want && st::is_area(area) && *want > have)
                            return std::unexpected(http_error(
                                403, std::format("Your role may use '{}' at most as '{}'.", st::area_label(area), st::py_str(have_j))));
                    }
                }
                if (b["mcp_destructive"].truthy() && !p.is_admin())
                    return std::unexpected(http_error(403, "Only an administrator can allow destructive tools over MCP."));
            }
            std::optional<bool> destructive;
            if (b.contains("mcp_destructive") && !b["mcp_destructive"].is_null()) destructive = b["mcp_destructive"].truthy();
            auto r = st::save_prefs(svc.db(), p.id, b.contains("app") ? &b["app"] : nullptr, b.contains("mcp") ? &b["mcp"] : nullptr,
                                    destructive, svc.clock().now());
            if (!r) return std::unexpected(from(r.error()));
            return json(std::move(*r));
        }); !s)
        return s;

    if (auto s = routes.get("/api/selftools/audit", [&svc](Context& ctx) -> HandlerResult {
            auto limit = ctx.query_int("limit");
            if (!limit) return std::unexpected(limit.error());
            auto offset = ctx.query_int("offset");
            if (!offset) return std::unexpected(offset.error());
            const Principal& p = ctx.me();
            const bool everyone = !svc.config().is_server() || p.is_admin();
            const std::string user(ctx.query("user").value_or(""));
            std::optional<std::string> who;
            if (everyone) {
                if (!user.empty()) who = user;
            } else {
                who = p.id;
            }
            auto rows = st::audit_rows(svc.db(), who, st::cp_head(ctx.query("tool").value_or(""), 80),
                                       st::cp_head(ctx.query("outcome").value_or(""), 20), st::cp_head(ctx.query("via").value_or(""), 10),
                                       limit->value_or(100), offset->value_or(0));
            if (!rows) return std::unexpected(http_error(500, "Internal Server Error"));
            return json(Json::object({{"rows", std::move(*rows)}, {"all_accounts", everyone && svc.config().is_server()}}));
        }); !s)
        return s;

    if (auto s = routes.put("/api/selftools/admin", [&svc](Context& ctx) -> HandlerResult {
            if (auto e = not_interactive(ctx)) return std::unexpected(*e);
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            Json out = Json::object();
            if (body->contains("roles")) {
                auto r = st::save_role_caps(svc.db(), (*body)["roles"]);
                if (!r) return std::unexpected(from(r.error()));
                out.set("roles", std::move(*r));
            }
            if (body->contains("limits")) {
                auto r = st::save_limits(svc.db(), (*body)["limits"]);
                if (!r) return std::unexpected(from(r.error()));
                out.set("limits", std::move(*r));
            }
            return json(std::move(out));
        }); !s)
        return s;

    if (auto s = routes.post("/api/selftools/try", [&svc](Context& ctx) -> HandlerResult {
            if (auto e = not_interactive(ctx)) return std::unexpected(*e);
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            const Json& tool = (*body)["tool"];
            const std::string name = tool.truthy() ? st::py_str(tool) : std::string();
            if (st::find_tool(name) == nullptr) return std::unexpected(http_error(404, "No such management tool."));
            const Json args = (*body)["args"].is_object() ? (*body)["args"] : Json::object();
            const Json& confirm = (*body)["confirm"];
            st::Caller c{.svc = &svc, .p = ctx.me(), .via = "try", .confirmed = confirm.is_bool() && confirm.bool_or(false)};
            auto [ok, text] = st::execute(c, name, args);
            return json(Json::object({{"ok", ok}, {"result", text}}));
        }); !s)
        return s;
    return {};
}

Status startup(Services& svc) {
    // Python: `if svc.agent is None: return`. Without the agent package the registry refuses every add.
    if (!svc.find<st::State>()) return {};
    if (svc.tools().find("delegate") == nullptr && svc.tools().describe(Json::array()).size() == 0) return {};
    return st::register_agent_tools(svc);
}

}   // namespace

const astrala::app::Feature& astrala_feature_selftools();
const astrala::app::Feature& astrala_feature_selftools() {
    static const astrala::app::Feature f{
        .name = "selftools", .order = 125, .policy = kPolicy, .schema = kSchema, .install = install,
        .startup = startup, .shutdown = {}, .maintenance = {},
    };
    return f;
}
