// HTTP routes. Python reference: astrala/features/actions.py install() (secrets, audit, connections, agent actions,
// items, test, OpenAPI parse/import, handoffs, triggers, runs, inbound webhook) and _agent_for_edit, _own_action,
// _own_trigger, _check_refs.
#include <algorithm>
#include <format>
#include <set>

#include "astrala/app/policy.hpp"
#include "astrala/base/encoding.hpp"
#include "common.hpp"
#include "state.hpp"

namespace astrala::feat_actions {

namespace {

using app::Context;
using app::HandlerResult;
using app::http_error;
using app::JsonReply;
using app::Reply;

HandlerResult json(Json body, int status = 200) { return Reply(JsonReply{std::move(body), status, {}}); }
HandlerResult ok() { return json(Json::object({{"ok", true}})); }
std::unexpected<app::HttpError> err(int status, std::string message) { return std::unexpected(http_error(status, std::move(message))); }
std::unexpected<app::HttpError> err(const Error& e) {
    if (e.code == "action" || e.code == "vault") return err(e.status != 0 ? e.status : 400, e.message);
    return std::unexpected(app::to_http_error(e));
}
Json arr2(std::string_view a, std::optional<long long> b = std::nullopt) {
    Json out = Json::array();
    out.push_back(std::string(a));
    if (b) out.push_back(*b);
    return out;
}
HandlerResult too_many(std::string_view message) {
    return Reply(JsonReply{Json::object({{"error", std::string(message)}}), 429, {{"Retry-After", "60"}}});
}

// Builds one host name for the audit line (urlsplit(url).hostname).
std::string host_of(std::string_view url) {
    auto u = encoding::parse_url(url);
    return u ? to_lower_ascii(u->host) : std::string();
}

class Routes : public std::enable_shared_from_this<Routes> {
public:
    explicit Routes(std::shared_ptr<State> s) : st_(std::move(s)) {}

    [[nodiscard]] Status install(app::Routes& r) {
        auto bind = [this](HandlerResult (Routes::*fn)(Context&)) {
            return [self = shared_from_this(), fn](Context& ctx) { return ((*self).*fn)(ctx); };
        };
        for (const auto& [prefix, scope] : {std::pair{std::string_view("/api/actions/secrets"), std::string_view("user")},
                                            std::pair{std::string_view("/api/actions/deployment/secrets"), std::string_view("deployment")}}) {
            const std::string sc(scope);
            auto self = shared_from_this();
            if (auto s = r.get(prefix, [self, sc](Context& c) { return self->list_secrets(c, sc); }); !s) return s;
            if (auto s = r.put(std::string(prefix) + "/{name}", [self, sc](Context& c) { return self->put_secret(c, sc); }); !s) return s;
            if (auto s = r.del(std::string(prefix) + "/{name}", [self, sc](Context& c) { return self->delete_secret(c, sc); }); !s) return s;
        }
        const std::pair<std::string_view, HandlerResult (Routes::*)(Context&)> gets[] = {
            {"/api/actions/audit", &Routes::audit},
            {"/api/actions/connections", &Routes::list_connections},
            {"/api/actions/agents/{agent_id}", &Routes::agent_actions},
            {"/api/actions/triggers/{tid}/runs", &Routes::trigger_runs},
        };
        for (const auto& [p, fn] : gets)
            if (auto s = r.get(p, bind(fn)); !s) return s;
        const std::pair<std::string_view, HandlerResult (Routes::*)(Context&)> posts[] = {
            {"/api/actions/connections", &Routes::create_connection},
            {"/api/actions/agents/{agent_id}/actions", &Routes::create_action},
            {"/api/actions/items/{aid}/test", &Routes::test_action},
            {"/api/actions/agents/{agent_id}/import", &Routes::openapi_import},
            {"/api/actions/agents/{agent_id}/triggers", &Routes::create_trigger},
            {"/api/actions/triggers/{tid}/token", &Routes::regenerate_token},
            {"/api/actions/triggers/{tid}/run", &Routes::run_now},
        };
        for (const auto& [p, fn] : posts)
            if (auto s = r.post(p, bind(fn)); !s) return s;
        if (auto s = r.post("/api/actions/openapi/parse", bind(&Routes::openapi_parse), app::RouteOptions{.max_body = kOpenapiBodyBytes}); !s)
            return s;
        if (auto s = r.post("/api/pub/hooks/{tid}/{token}", bind(&Routes::webhook), app::RouteOptions{.max_body = kWebhookMaxBytes}); !s)
            return s;
        const std::pair<std::string_view, HandlerResult (Routes::*)(Context&)> puts[] = {
            {"/api/actions/connections/{cid}", &Routes::update_connection},
            {"/api/actions/items/{aid}", &Routes::update_action},
            {"/api/actions/agents/{agent_id}/handoffs", &Routes::set_handoffs},
            {"/api/actions/triggers/{tid}", &Routes::update_trigger},
        };
        for (const auto& [p, fn] : puts)
            if (auto s = r.put(p, bind(fn)); !s) return s;
        const std::pair<std::string_view, HandlerResult (Routes::*)(Context&)> dels[] = {
            {"/api/actions/connections/{cid}", &Routes::delete_connection},
            {"/api/actions/items/{aid}", &Routes::delete_action},
            {"/api/actions/triggers/{tid}", &Routes::delete_trigger},
        };
        for (const auto& [p, fn] : dels)
            if (auto s = r.del(p, bind(fn)); !s) return s;
        return {};
    }

private:
    std::shared_ptr<State> st_;
    State& S() { return *st_; }
    bool server() { return st_->server(); }

    // ---------------------------------------------------------------- ownership helpers
    std::expected<Json, app::HttpError> agent_for_edit(Context& ctx, std::string_view agent_id) {
        if (!id_ok(agent_id) || agent_id == "default") return err(404, "No such agent");
        auto a = S().svc.studio().get(agent_id);
        if (!a || !a->is_object()) return err(404, "No such agent");
        if (server() && !app::can_edit_agent(*a, ctx.me())) return err(404, "No such agent");
        return *a;
    }
    std::expected<std::pair<Json, Json>, app::HttpError> own_action(Context& ctx, std::string_view aid) {
        std::optional<Json> a;
        if (id_ok(aid)) {
            auto r = S().store.action(aid);
            if (!r) return err(r.error());
            a = *r;
        }
        if (!a) return err(404, "No such action");
        auto agent = agent_for_edit(ctx, (*a)["agent_id"].string_or(""));
        if (!agent) return std::unexpected(agent.error());
        if (server() && (*a)["user_id"] != Json(ctx.me().id) && !ctx.me().is_admin()) return err(404, "No such action");
        return std::pair{std::move(*a), std::move(*agent)};
    }
    std::expected<Json, app::HttpError> own_trigger(Context& ctx, std::string_view tid) {
        std::optional<db::Row> row;
        if (id_ok(tid)) {
            auto r = S().svc.db().one("SELECT * FROM act_triggers WHERE id=?", {db::Value(tid)});
            if (!r) return err(r.error());
            row = std::move(*r);
        }
        if (!row || ((*row).text_or("user_id", "") != ctx.me().id && !(server() && ctx.me().is_admin()))) return err(404, "No such trigger");
        return trigger_row_json(*row);
    }
    std::optional<app::HttpError> check_refs(const Json& clean, std::string_view scope, std::string_view user) {
        for (const auto& name : connection_refs(clean)) {
            auto e = S().vault().exists(scope, user, name);
            if (!e) return app::to_http_error(e.error());
            if (!*e)
                return http_error(400, std::format("There is no secret named {} in {}.", name,
                                                   scope == "deployment" ? "deployment secrets" : "your secrets"));
        }
        return std::nullopt;
    }

    // ---------------------------------------------------------------- secrets
    HandlerResult list_secrets(Context& ctx, const std::string& scope) {
        auto l = S().vault().list(scope, ctx.me().id);
        if (!l) return err(l.error());
        return json(Json::object({{"secrets", *l}}));
    }
    HandlerResult put_secret(Context& ctx, const std::string& scope) {
        auto body = ctx.json_object();
        if (!body) return std::unexpected(body.error());
        const Json* v = body->find("value");
        auto r = S().vault().put(scope, ctx.me().id, ctx.path_param("name"), v != nullptr ? *v : Json(), ctx.me().id);
        // The request body held the value: wipe our copy.
        if (Json* mv = body->find_mutable("value"); mv != nullptr && mv->is_string()) {
            std::string tmp = mv->str();
            wipe_string(tmp);
        }
        if (!r) return err(r.error());
        return json(*r);
    }
    HandlerResult delete_secret(Context& ctx, const std::string& scope) {
        auto r = S().vault().remove(scope, ctx.me().id, ctx.path_param("name"), ctx.me().id);
        if (!r) return err(r.error());
        if (!*r) return err(404, "No such secret");
        return ok();
    }

    HandlerResult audit(Context& ctx) {
        auto lim = ctx.query_int("limit");
        if (!lim) return std::unexpected(lim.error());
        const std::int64_t n = std::max<std::int64_t>(1, std::min<std::int64_t>(lim->value_or(100), 500));
        auto rows = S().svc.db().query("SELECT ts, kind, target, detail FROM act_audit WHERE user_id=? ORDER BY id DESC LIMIT ?",
                                       {db::Value(ctx.me().id), db::Value(static_cast<long long>(n))});
        if (!rows) return err(rows.error());
        Json out = Json::array();
        for (const auto& r : *rows) out.push_back(row_json(r));
        return json(Json::object({{"entries", out}}));
    }

    // ---------------------------------------------------------------- connections
    HandlerResult list_connections(Context& ctx) {
        auto c = S().store.connections(ctx.me().id);
        if (!c) return err(c.error());
        return json(Json::object({{"connections", *c}, {"server", server()}, {"admin", ctx.me().is_admin()}}));
    }
    HandlerResult save_conn(Context& ctx, std::string_view cid) {
        auto body = ctx.json_object();
        if (!body) return std::unexpected(body.error());
        const app::Principal& p = ctx.me();
        std::string scope = (*body)["scope"] == Json("deployment") ? "deployment" : "user";
        if (!cid.empty()) {
            auto row = S().store.connection(p.id, cid, true, p.is_admin());
            if (!row) return err(row.error());
            if (!*row) return err(404, "No such connection");
            scope = (**row)["scope"].string_or("user");
        }
        if (scope == "deployment" && !p.is_admin()) return err(403, "Only an admin can add connections for everyone.");
        auto clean = clean_connection(*body, server());
        if (!clean) return err(clean.error());
        if (auto e = check_refs(*clean, scope, p.id)) return std::unexpected(*e);
        auto out = S().store.save_connection(p.id, *clean, cid, scope, S().now());
        if (!out) return err(out.error());
        token_cache().drop((*out)["id"].string_or(""));
        S().vault().audit(p.id, "connection.save", (*out)["id"].string_or(""),
                          std::format("{} {}", (*clean)["name"].str(), host_of((*clean)["base_url"].str())));
        return json(*out);
    }
    HandlerResult create_connection(Context& ctx) { return save_conn(ctx, {}); }
    HandlerResult update_connection(Context& ctx) { return save_conn(ctx, ctx.path_param("cid")); }
    HandlerResult delete_connection(Context& ctx) {
        const app::Principal& p = ctx.me();
        const std::string cid(ctx.path_param("cid"));
        auto row = S().store.connection(p.id, cid, true, p.is_admin());
        if (!row) return err(row.error());
        if (!*row) return err(404, "No such connection");
        if (auto e = S().store.delete_connection(cid); !e) return err(e.error());
        S().vault().audit(p.id, "connection.delete", cid);
        return ok();
    }

    // ---------------------------------------------------------------- actions of an agent
    HandlerResult agent_actions(Context& ctx) {
        auto agent = agent_for_edit(ctx, ctx.path_param("agent_id"));
        if (!agent) return std::unexpected(agent.error());
        const app::Principal& p = ctx.me();
        const std::string aid = (*agent)["id"].str();
        Json targets = Json::array();
        for (const auto& t : S().handoff_targets(aid, &p).items()) targets.push_back(t["id"]);
        Json candidates = Json::array();
        if (auto list = S().svc.studio().list(p)) {
            for (const auto& a : list->items()) {
                if (a["id"] == Json(aid)) continue;
                if (candidates.size() >= kMaxCandidates) break;
                candidates.push_back(Json::object({{"id", a["id"]}, {"name", a["name"]},
                                                   {"description", cp_head(py_str_or_empty(a["description"]), 200)}}));
            }
        }
        Json trig = Json::array();
        auto rows = S().svc.db().query("SELECT * FROM act_triggers WHERE agent_id=? AND user_id=? ORDER BY created", {db::Value(aid), db::Value(p.id)});
        if (!rows) return err(rows.error());
        for (const auto& r : *rows) trig.push_back(public_trigger(trigger_row_json(r)));
        const bool can_host = S().may_grant_host(&p);
        Json offer = Json::array();
        for (const auto& [n, label, needs] : kBuiltinTools) {
            const bool host = std::ranges::find(app::host_tools(), n) != app::host_tools().end();
            if ((host || needs) && (can_host || !host)) offer.push_back(Json::object({{"name", n}, {"label", label}, {"host", host}}));
        }
        std::optional<std::string_view> mine;
        if (server() && !p.is_admin()) mine = p.id;
        auto acts = S().store.actions(aid, mine);
        if (!acts) return err(acts.error());
        auto conns = S().store.connections(p.id);
        if (!conns) return err(conns.error());
        return json(Json::object({{"actions", *acts}, {"connections", *conns}, {"handoffs", targets}, {"candidates", candidates},
                                  {"triggers", trig}, {"trigger_tools", offer}, {"can_grant_host", can_host}, {"server", server()},
                                  {"admin", p.is_admin()}}));
    }
    std::expected<Json, app::HttpError> clean_for(Context& ctx, const Json& body) {
        auto clean = clean_action(body);
        if (!clean) return err(clean.error());
        const app::Principal& p = ctx.me();
        auto conn = S().store.connection(p.id, (*clean)["connection_id"].string_or(""));
        if (!conn) return err(conn.error());
        if (!*conn) return err(400, "Pick one of your connections.");
        if ((**conn)["scope"] == Json("deployment") && !p.is_admin())
            return err(403, "Only an admin can define actions on a connection shared with everyone. "
                            "Ask an admin to add the action, or use a connection of your own.");
        return *clean;
    }
    HandlerResult create_action(Context& ctx) {
        auto agent = agent_for_edit(ctx, ctx.path_param("agent_id"));
        if (!agent) return std::unexpected(agent.error());
        auto body = ctx.json_object();
        if (!body) return std::unexpected(body.error());
        auto clean = clean_for(ctx, *body);
        if (!clean) return std::unexpected(clean.error());
        auto out = S().store.save_action(ctx.me().id, (*agent)["id"].str(), *clean, {}, S().now());
        if (!out) return err(out.error());
        return json(*out);
    }
    HandlerResult update_action(Context& ctx) {
        auto own = own_action(ctx, ctx.path_param("aid"));
        if (!own) return std::unexpected(own.error());
        auto body = ctx.json_object();
        if (!body) return std::unexpected(body.error());
        auto clean = clean_for(ctx, *body);
        if (!clean) return std::unexpected(clean.error());
        auto out = S().store.save_action(own->first["user_id"].str(), own->second["id"].str(), *clean, own->first["id"].str(), S().now());
        if (!out) return err(out.error());
        return json(*out);
    }
    HandlerResult delete_action(Context& ctx) {
        auto own = own_action(ctx, ctx.path_param("aid"));
        if (!own) return std::unexpected(own.error());
        if (auto e = S().store.delete_action(own->first["id"].str()); !e) return err(e.error());
        return ok();
    }
    HandlerResult test_action(Context& ctx) {
        auto own = own_action(ctx, ctx.path_param("aid"));
        if (!own) return std::unexpected(own.error());
        auto body = ctx.json_object();
        if (!body) return std::unexpected(body.error());
        const Json& a = own->first;
        const app::Principal& p = ctx.me();
        auto conn = S().store.connection(a["user_id"].str(), a["connection_id"].string_or(""));
        if (!conn) return err(conn.error());
        if (!*conn) return err(400, "The action's connection no longer exists.");
        if ((**conn)["scope"] == Json("deployment") && !p.is_admin())
            return err(403, "Only an admin can test an action on a connection shared with everyone.");
        const Json args = (*body)["arguments"].truthy() ? (*body)["arguments"] : Json::object();
        auto out = execute(S().vault(), S().net, **conn, a, args, p.id, server(), {});
        if (!out) {
            S().vault().audit(p.id, "action.test", a["name"].str(), out.error().message);
            return json(Json::object({{"ok", false}, {"error", out.error().message}}));
        }
        S().vault().audit(p.id, "action.test", a["name"].str(), std::format("HTTP {}", (*out)["status"].int_or(0)));
        return json(*out);
    }

    // ---------------------------------------------------------------- OpenAPI
    HandlerResult openapi_parse(Context& ctx) {
        auto raw = ctx.bytes(kOpenapiBodyBytes);
        if (!raw) return std::unexpected(raw.error());
        auto body = Json::parse(raw->empty() ? std::string_view("{}") : std::string_view(*raw));
        if (!body) return err(400, "Bad request body.");
        Json text = body->is_object() ? (*body)["text"] : Json();
        if (!text.truthy()) text = Json("");
        auto doc = load_spec(text);
        if (!doc) return err(doc.error());
        auto ops = operations(*doc);
        if (!ops) return err(ops.error());
        return json(*ops);
    }
    HandlerResult openapi_import(Context& ctx) {
        auto agent = agent_for_edit(ctx, ctx.path_param("agent_id"));
        if (!agent) return std::unexpected(agent.error());
        auto body = ctx.json_object();
        if (!body) return std::unexpected(body.error());
        const Json ops = (*body)["operations"].truthy() ? (*body)["operations"] : Json::array();
        if (!ops.is_array() || ops.size() < 1 || ops.size() > kMaxImportOps) return err(400, "Pick 1 to 50 operations.");
        Json made = Json::array(), errors = Json::array();
        for (const auto& op : ops.items()) {
            if (!op.is_object()) continue;
            const Json desc = op["summary"].truthy() ? op["summary"] : op["description"];
            const Json spec = Json::object({{"name", op["name"]}, {"description", desc}, {"method", op["method"]}, {"path", op["path"]},
                                            {"params", op["params"]}, {"connection_id", (*body)["connection_id"]},
                                            {"needs_approval", op["needs_approval"]}});
            auto clean = clean_for(ctx, spec);
            std::string msg;
            if (!clean) {
                const Json& d = clean.error().detail;
                msg = d.is_string() ? d.str() : py_repr(d);
            } else {
                auto out = S().store.save_action(ctx.me().id, (*agent)["id"].str(), *clean, {}, S().now());
                if (out) {
                    made.push_back(*out);
                    continue;
                }
                msg = out.error().message;
            }
            errors.push_back(std::format("{}: {}", py_str(op["name"]), msg));
        }
        return json(Json::object({{"created", made}, {"errors", errors}}));
    }

    // ---------------------------------------------------------------- handoffs
    HandlerResult set_handoffs(Context& ctx) {
        auto agent = agent_for_edit(ctx, ctx.path_param("agent_id"));
        if (!agent) return std::unexpected(agent.error());
        auto body = ctx.json_object();
        if (!body) return std::unexpected(body.error());
        const app::Principal& p = ctx.me();
        const Json ids_in = (*body)["targets"].truthy() ? (*body)["targets"] : Json::array();
        if (!ids_in.is_array() || ids_in.size() > kMaxHandoffTargets) return err(400, std::format("At most {} agents.", kMaxHandoffTargets));
        const std::string aid = (*agent)["id"].str();
        std::vector<std::string> ids_out;
        for (const auto& tid : ids_in.items()) {
            const std::string s = py_str(tid);
            Json t;
            if (id_ok(s))
                if (auto r = S().svc.studio().get(s)) t = std::move(*r);
            if (!t.is_object() || t["id"] == Json(aid) || (server() && !app::can_view_agent(t, p)))
                return err(400, "Pick agents you own or that are shared with you.");
            if (std::ranges::find(ids_out, s) == ids_out.end()) ids_out.push_back(s);
        }
        auto& db = S().svc.db();
        {
            auto lock = db.hold();
            if (auto e = db.execute("DELETE FROM act_handoffs WHERE agent_id=?", {db::Value(aid)}); !e) return err(e.error());
            for (const auto& tid : ids_out)
                if (auto e = db.insert("act_handoffs", {{"agent_id", db::Value(aid)}, {"target_id", db::Value(tid)}, {"user_id", db::Value(p.id)}}); !e)
                    return err(e.error());
        }
        Json out = Json::array();
        for (const auto& t : S().handoff_targets(aid, &p).items()) out.push_back(t["id"]);
        return json(Json::object({{"handoffs", out}}));
    }

    // ---------------------------------------------------------------- triggers
    std::expected<db::NamedParams, app::HttpError> trigger_row(const Json& clean) {
        db::NamedParams row{{"name", db::Value(clean["name"].str())},
                            {"prompt", db::Value(clean["prompt"].str())},
                            {"enabled", db::Value(static_cast<long long>(clean["enabled"].truthy() ? 1 : 0))},
                            {"schedule", clean["schedule"].is_string() ? db::Value(clean["schedule"].str()) : db::Value()},
                            {"folder", clean["folder"].is_string() ? db::Value(clean["folder"].str()) : db::Value()},
                            {"preapproved", db::Value(pack_preapproved(clean["preapproved"], clean["tools"]))},
                            {"updated", db::Value(S().now())}};
        if (clean["kind"] == Json("schedule")) {
            auto n = next_run_ts(clean["schedule"].str(), S().now());
            if (!n) return err(n.error());
            row.emplace_back("next_run", db::Value(*n));
        } else {
            row.emplace_back("next_run", db::Value());
        }
        if (clean["enabled"].truthy()) row.emplace_back("paused_reason", db::Value());
        return row;
    }
    std::optional<app::HttpError> check_folder_role(Context& ctx, const Json& kind) {
        if (kind == Json("folder") && server() && !ctx.me().is_admin())
            return http_error(403, "Folder triggers watch a folder on the server: admin only.");
        return std::nullopt;
    }
    std::optional<app::HttpError> check_trigger_tools(Context& ctx, const Json& tools, std::string_view owner_id) {
        const app::Principal& p = ctx.me();
        std::vector<std::string> host;
        for (const auto& t : tools.items())
            if (S().tool_is_host(t.str())) host.push_back(t.str());
        std::ranges::sort(host);
        if (!host.empty() && !(S().may_grant_host(&p) && (!server() || owner_id == p.id))) {
            std::string list;
            for (const auto& h : host) list += (list.empty() ? "" : ", ") + h;
            return http_error(403, std::format("Only an admin can pre-approve tools that act on the server ({}), "
                                               "and only for their own trigger.", list));
        }
        return std::nullopt;
    }
    std::expected<Json, app::HttpError> usable_trigger(Context& ctx, std::string_view tid) {
        auto r = own_trigger(ctx, tid);
        if (!r) return r;
        const std::vector<std::string> none;
        if (auto why = S().trigger_block(*r, nullptr, nullptr, &none)) {
            if ((*r)["enabled"].truthy()) S().pause((*r)["id"].str(), *why);
            return err(403, "This trigger is paused: " + *why);
        }
        return r;
    }
    std::expected<Json, app::HttpError> trigger_by_id(std::string_view tid) {
        auto r = S().svc.db().one("SELECT * FROM act_triggers WHERE id=?", {db::Value(tid)});
        if (!r) return err(r.error());
        if (!*r) return err(404, "No such trigger");
        return public_trigger(trigger_row_json(**r));
    }
    HandlerResult create_trigger(Context& ctx) {
        auto agent = agent_for_edit(ctx, ctx.path_param("agent_id"));
        if (!agent) return std::unexpected(agent.error());
        auto body = ctx.json_object();
        if (!body) return std::unexpected(body.error());
        const app::Principal& p = ctx.me();
        if (auto e = check_folder_role(ctx, Json(py_str((*body)["kind"])))) return std::unexpected(*e);
        auto clean = clean_trigger(*body, std::nullopt);
        if (!clean) return err(clean.error());
        if (auto e = check_trigger_tools(ctx, (*clean)["tools"], p.id)) return std::unexpected(*e);
        auto& db = S().svc.db();
        auto lock = db.hold();
        auto n = db.one("SELECT COUNT(*) n, SUM(kind='schedule') s FROM act_triggers WHERE user_id=?", {db::Value(p.id)});
        if (!n) return err(n.error());
        const std::int64_t total = *n ? (**n).int_or("n", 0) : 0, sched = *n ? (**n).int_or("s", 0) : 0;
        if (total >= static_cast<std::int64_t>(kMaxTriggersPerUser) ||
            ((*clean)["kind"] == Json("schedule") && sched >= static_cast<std::int64_t>(kMaxSchedulesPerUser)))
            return err(400, "You have reached the limit on triggers.");
        const std::string tid = "trg_" + ids::token_hex(6);
        auto row = trigger_row(*clean);
        if (!row) return std::unexpected(row.error());
        db::NamedParams ins{{"id", db::Value(tid)}, {"user_id", db::Value(p.id)}, {"agent_id", db::Value((*agent)["id"].str())},
                            {"kind", db::Value((*clean)["kind"].str())}, {"created", db::Value(S().now())}};
        for (auto& kv : *row) ins.push_back(kv);
        Json extra = Json::object();
        std::string secret;
        if ((*clean)["kind"] == Json("webhook")) {
            std::string token = new_token();
            ins.emplace_back("token_hash", db::Value(token_hash(token)));
            extra.set("url", std::format("/api/pub/hooks/{}/{}", tid, token));
            wipe_string(token);
            if ((*body)["hmac"].truthy()) {
                secret = ids::token_urlsafe(32);
                auto blob = S().vault().encrypt(secret, "astrala-trigger-hmac:" + tid);
                if (!blob) {
                    wipe_string(secret);
                    return err(blob.error());
                }
                ins.emplace_back("hmac_blob", db::Value::blob(std::span(reinterpret_cast<const std::uint8_t*>(blob->data()), blob->size())));
                extra.set("hmac_secret", secret);
                wipe_string(secret);
            }
        }
        if (auto e = db.insert("act_triggers", ins); !e) return err(e.error());
        std::string tools_text;
        for (const auto& t : (*clean)["tools"].items()) tools_text += (tools_text.empty() ? "" : ", ") + t.str();
        S().vault().audit(p.id, "trigger.create", tid, (*clean)["kind"].str() + (tools_text.empty() ? "" : " tools: " + tools_text));
        auto out = trigger_by_id(tid);
        if (!out) return std::unexpected(out.error());
        for (const auto& [k, v] : extra.members()) out->set(k, v);
        out->set("shown_once", extra.size() > 0);
        return json(*out);
    }
    HandlerResult update_trigger(Context& ctx) {
        const std::string tid(ctx.path_param("tid"));
        auto r = usable_trigger(ctx, tid);
        if (!r) return std::unexpected(r.error());
        if (auto e = check_folder_role(ctx, (*r)["kind"])) return std::unexpected(*e);
        auto body = ctx.json_object();
        if (!body) return std::unexpected(body.error());
        Json merged = public_trigger(*r);
        for (auto k : {"name", "prompt", "enabled", "schedule", "folder", "preapproved", "tools"})
            if (const Json* v = body->find(k)) merged.set(k, *v);
        auto clean = clean_trigger(merged, (*r)["kind"].str());
        if (!clean) return err(clean.error());
        if (auto e = check_trigger_tools(ctx, (*clean)["tools"], (*r)["user_id"].str())) return std::unexpected(*e);
        auto row = trigger_row(*clean);
        if (!row) return std::unexpected(row.error());
        if ((*r)["kind"] == Json("folder") && !((*clean)["folder"] == (*r)["folder"])) row->emplace_back("state", db::Value());
        std::string sets;
        db::Params params;
        for (const auto& [k, v] : *row) {
            sets += (sets.empty() ? "" : ", ") + k + "=?";
            params.push_back(v);
        }
        params.emplace_back(tid);
        if (auto e = S().svc.db().execute("UPDATE act_triggers SET " + sets + " WHERE id=?", params); !e) return err(e.error());
        const auto old_tools = split_preapproved((*r)["preapproved"]).second;
        std::vector<std::string> new_tools;
        for (const auto& t : (*clean)["tools"].items()) new_tools.push_back(t.str());
        if (new_tools != old_tools) {
            std::string list;
            for (const auto& t : new_tools) list += (list.empty() ? "" : ", ") + t;
            S().vault().audit(ctx.me().id, "trigger.tools", tid, list.empty() ? "none" : list);
        }
        auto out = trigger_by_id(tid);
        if (!out) return std::unexpected(out.error());
        return json(*out);
    }
    HandlerResult delete_trigger(Context& ctx) {
        const std::string tid(ctx.path_param("tid"));
        auto r = own_trigger(ctx, tid);
        if (!r) return std::unexpected(r.error());
        (void)S().svc.db().execute("DELETE FROM act_triggers WHERE id=?", {db::Value(tid)});
        (void)S().svc.db().execute("DELETE FROM act_runs WHERE trigger_id=?", {db::Value(tid)});
        return ok();
    }
    HandlerResult regenerate_token(Context& ctx) {
        const std::string tid(ctx.path_param("tid"));
        auto r = usable_trigger(ctx, tid);
        if (!r) return std::unexpected(r.error());
        // `body: dict | None = None`: no body (or JSON null) is None; anything else must be an object (422).
        Json body = Json::object();
        auto raw = ctx.bytes(kWebhookMaxBytes);
        if (!raw) return std::unexpected(raw.error());
        if (!py_strip(*raw).empty()) {
            auto b = Json::parse(*raw);
            if (!b) return std::unexpected(app::HttpError{422, jarr({Json::object({{"type", "json_invalid"}, {"loc", arr2("body", 0)},
                                                                                           {"msg", "JSON decode error"}})}), {}});
            if (!b->is_null() && !b->is_object())
                return std::unexpected(app::HttpError{422, jarr({Json::object({{"type", "dict_type"}, {"loc", arr2("body")},
                                                                                       {"msg", "Input should be a valid dictionary"}})}), {}});
            if (b->is_object()) body = std::move(*b);
        }
        if ((*r)["kind"] != Json("webhook")) return err(400, "Only webhook triggers have a URL.");
        std::string token = new_token();
        Json out = Json::object({{"url", std::format("/api/pub/hooks/{}/{}", tid, token)}, {"shown_once", true}});
        db::NamedParams sets{{"token_hash", db::Value(token_hash(token))}};
        wipe_string(token);
        if (body["hmac"].truthy()) {
            std::string secret = ids::token_urlsafe(32);
            auto blob = S().vault().encrypt(secret, "astrala-trigger-hmac:" + tid);
            if (!blob) {
                wipe_string(secret);
                return err(blob.error());
            }
            sets.emplace_back("hmac_blob", db::Value::blob(std::span(reinterpret_cast<const std::uint8_t*>(blob->data()), blob->size())));
            out.set("hmac_secret", secret);
            wipe_string(secret);
        } else if (body["hmac"] == Json(false)) {
            sets.emplace_back("hmac_blob", db::Value());
        }
        std::string s;
        db::Params params;
        for (const auto& [k, v] : sets) {
            s += (s.empty() ? "" : ", ") + k + "=?";
            params.push_back(v);
        }
        params.emplace_back(tid);
        if (auto e = S().svc.db().execute("UPDATE act_triggers SET " + s + " WHERE id=?", params); !e) return err(e.error());
        return json(out);
    }
    HandlerResult run_now(Context& ctx) {
        const std::string tid(ctx.path_param("tid"));
        auto r = usable_trigger(ctx, tid);
        if (!r) return std::unexpected(r.error());
        if (auto e = check_folder_role(ctx, (*r)["kind"])) return std::unexpected(*e);
        auto rid = S().start_run(*r, "manual", std::nullopt);
        if (!rid) return std::unexpected(rid.error());
        return json(Json::object({{"run_id", *rid}}));
    }
    HandlerResult trigger_runs(Context& ctx) {
        const std::string tid(ctx.path_param("tid"));
        auto r = own_trigger(ctx, tid);
        if (!r) return std::unexpected(r.error());
        auto rows = S().svc.db().query("SELECT * FROM act_runs WHERE trigger_id=? ORDER BY started DESC LIMIT ?",
                                       {db::Value(tid), db::Value(static_cast<long long>(kRunsKept))});
        if (!rows) return err(rows.error());
        Json out = Json::array();
        for (const auto& x : *rows) out.push_back(public_run(row_json(x)));
        return json(Json::object({{"runs", out}}));
    }

    // ---------------------------------------------------------------- inbound webhook (public)
    HandlerResult webhook(Context& ctx) {
        const std::string ip = ctx.client_ip().empty() ? std::string("?") : std::string(ctx.client_ip());
        const double t = S().now();
        const bool noisy = S().hook_fail.full(ip, t);
        auto refuse = [&](int status, std::string message) -> HandlerResult {
            if (!S().hook_fail.allow(ip, t) || noisy) return too_many("Too many requests.");
            return err(status, std::move(message));
        };
        if (!noisy && !S().hook_global.allow("*", t)) return too_many("Too many requests.");
        const std::string tid(ctx.path_param("tid"));
        const std::string token(ctx.path_param("token"));
        const bool token_shape = token.size() >= 20 && token.size() <= 100 &&
                                 std::ranges::all_of(token, [](char c) { return ascii_alnum(c) || c == '_' || c == '-'; });
        if (!id_ok(tid) || !token_shape) return refuse(404, "Not found");
        auto row = S().svc.db().one("SELECT * FROM act_triggers WHERE id=? AND kind='webhook'", {db::Value(tid)});
        if (!row) return err(row.error());
        if (!*row || !(**row).truthy("enabled") || !(**row).truthy("token_hash") ||
            !crypto::constant_time_equal((**row).text_or("token_hash", ""), token_hash(token)))
            return refuse(404, "Not found");
        if (noisy && !S().hook_global.allow("*", t)) return too_many("Too many requests.");
        auto raw = ctx.bytes(kWebhookMaxBytes);
        if (!raw) return std::unexpected(raw.error());
        const Json trig = trigger_row_json(**row);
        if (trig["_has_hmac"].truthy()) {
            auto blob = (**row).get_blob("hmac_blob");
            const std::string_view b(reinterpret_cast<const char*>(blob->data()), blob->size());
            auto secret = S().vault().decrypt(b, "astrala-trigger-hmac:" + tid);
            if (!secret) return err(500, "The trigger's signing key cannot be read.");
            const auto sig = ctx.header("x-astrala-signature");
            const auto ts = ctx.header("x-astrala-timestamp");
            const std::string_view sv(reinterpret_cast<const char*>(secret->view().data()), secret->size());   // byte view as text (C API style boundary)
            auto bad = verify_signature(sv, *raw, sig, ts, t);
            if (bad) return refuse(401, *bad);
            if (!S().hook_seen.add(tid + ":" + signature_digest(*sig), t)) return refuse(409, "This signed request was already delivered.");
        }
        if (!S().hook_trigger.allow(tid, t)) return too_many("Too many requests for this trigger.");
        auto rid = S().start_run(trig, "webhook", payload_text(*raw, ctx.header("content-type").value_or("")));
        if (!rid) {
            if (rid.error().status == 409) return err(404, "Not found");
            return std::unexpected(rid.error());
        }
        return json(Json::object({{"accepted", true}, {"run_id", *rid}}), 202);
    }
};

}   // namespace

Status install_routes(app::Routes& routes, const std::shared_ptr<State>& state) {
    auto r = std::make_shared<Routes>(state);   // owned by its handlers
    return r->install(routes);
}

}   // namespace astrala::feat_actions
