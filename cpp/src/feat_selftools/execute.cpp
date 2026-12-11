// Python reference: astrala/selftools.py — execute, _mutation_limits, _ask (approval), dump, call_route (its own
// checks: path segments, route role, the API-key rules _KEY_REFUSED / _MODEL_ROUTES / _check_key_model), and
// astrala/features/selftools.py startup (agent tools, pre_tool hook).
#include <algorithm>
#include <exception>
#include <format>

#include "astrala/app/policy.hpp"
#include "astrala/base/ids.hpp"
#include "astrala/db/database.hpp"
#include "astrala/feat_agent/agent.hpp"
#include "astrala/feat_agent/run_seams.hpp"
#include "astrala/feat_dataops/redact.hpp"
#include "astrala/textlib/glob.hpp"
#include "selftools.hpp"

namespace astrala::feat_selftools {

std::string dump(const Json& obj, bool note) {
    std::string text = python_json_dumps(feat_dataops::redact_obj(obj), {.ensure_ascii = false, .separators = std::pair{",", ":"}});
    if (cp_len(text) > kMaxResult) text = cp_head(text, kMaxResult) + "...[truncated]";
    return note ? std::string(kDataNote) + "\n" + text : text;
}

// ------------------------------------------------------------------------------------------------ keys
std::optional<Json> key_of(const Caller& c) {
    if (c.p.via != app::Via::api_key) return std::nullopt;
    const std::string id = !c.key_id.empty() ? c.key_id : (c.p.key ? c.p.key->key_id : std::string());
    const Json none = Json::object({{"models", Json(Json::Array{Json(std::string("\0none", 5))})}});
    if (id.empty() || c.svc == nullptr) return none;
    auto k = c.svc->auth().api_key(id);
    if (!k || !k->is_object()) return none;
    Json key = *k;
    if (!key["models"].truthy() && !c.key_models.empty()) {   // the list /v1/mcp read for this call
        Json m = Json::array();
        for (const auto& x : c.key_models) m.push_back(x);
        key.set("models", std::move(m));
    }
    return key;
}

TR<void> check_key_model(const Caller& c, const std::string& model_id) {
    auto key = key_of(c);
    if (!key || !(*key)["models"].truthy()) return {};
    const std::string bare = model_id.find("::") == std::string::npos ? model_id : model_id.substr(model_id.find("::") + 2);
    bool ok = false;
    if (!model_id.empty()) {
        for (const auto& x : (*key)["models"].items()) {
            if (!x.is_string()) continue;
            ok = ok || textlib::fnmatchcase(model_id, x.str()) || textlib::fnmatchcase(bare, x.str());
        }
    }
    if (!ok) return refused("This API key may not use that model.");
    return {};
}

TR<void> before_start(Caller& c, std::string_view kind, const Json& info) {
    if (auto no = c.svc->check_before_start(kind, info)) {
        if (no->status == 401 || no->status == 403) return refused(no->message);
        return failed(no->message);
    }
    return {};
}

// ------------------------------------------------------------------------------------------------ call_route
namespace {
bool seg_ok(std::string_view s) {
    if (s.empty() || s.size() > kMaxSegmentChars || s == "." || s == "..") return false;
    return std::ranges::all_of(s, [](char ch) {
        return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '.' ||
               ch == ':' || ch == '@' || ch == '-';
    });
}
std::vector<std::string_view> segments(std::string_view path) {
    std::vector<std::string_view> out;
    std::size_t i = 1;
    while (i <= path.size()) {
        const std::size_t j = path.find('/', i);
        const std::size_t end = j == std::string_view::npos ? path.size() : j;
        out.push_back(path.substr(i, end - i));
        if (j == std::string_view::npos) break;
        i = j + 1;
    }
    return out;
}
// _KEY_REFUSED: ^/api/runs/schedules(/|$)|^/api/runs/[^/]+/approve/?$|^/api/actions/triggers(/|$)
bool key_refused_path(std::string_view p) {
    auto prefix_dir = [&](std::string_view pre) { return p == pre || p.starts_with(std::string(pre) + "/"); };
    if (prefix_dir("/api/runs/schedules") || prefix_dir("/api/actions/triggers")) return true;
    if (p.starts_with("/api/runs/")) {
        std::string_view rest = p.substr(10);
        const auto slash = rest.find('/');
        if (slash != std::string_view::npos && slash > 0) {
            std::string_view tail = rest.substr(slash);
            if (tail == "/approve" || tail == "/approve/") return true;
        }
    }
    return false;
}
// _MODEL_ROUTES: ^/api/models/load/?$|^/api/(imagegen|audiogen|videogen)/jobs/?$|^/api/studiotest/agents/[^/]+/chat$
bool model_route(std::string_view p) {
    if (p == "/api/models/load" || p == "/api/models/load/") return true;
    for (std::string_view g : {"imagegen", "audiogen", "videogen"}) {
        const std::string base = std::format("/api/{}/jobs", g);
        if (p == base || p == base + "/") return true;
    }
    constexpr std::string_view pre = "/api/studiotest/agents/";
    if (p.starts_with(pre) && p.ends_with("/chat")) {
        std::string_view mid = p.substr(pre.size(), p.size() - pre.size() - 5);
        return !mid.empty() && mid.find('/') == std::string_view::npos;
    }
    return false;
}
std::string detail_text(const Json& d) {
    if (d.is_string()) return cp_head(d.str(), 500);
    return cp_head(cp_head(python_json_dumps(d), 300), 500);
}
}   // namespace


TR<Json> call_route(Caller& c, std::string_view method, const std::string& path, const Json& body, const Json& query) {
    app::Services& svc = *c.svc;
    if (!path.starts_with("/") || path.size() > kMaxPathChars) return failed("Not a valid id.");
    for (auto s : segments(path))
        if (!seg_ok(s)) return failed("Not a valid id.");
    if (svc.config().is_server() && !app::allowed(&c.p, svc.policy().required_role(method, path)))
        return refused("Your role may not do this.");
    bool key_backstop_passed = false;
    if (auto key = key_of(c)) {
        if (method != "GET" && method != "HEAD" && key_refused_path(path))
            return refused("Not with an API key: sign in to Astrala to change or run schedules and triggers.");
        if (method == "POST" && model_route(path) && (*key)["models"].truthy()) {
            const Json& wanted = body["model"];
            const bool has = wanted.truthy();
            if (has || path.find("/studiotest/") == std::string::npos) {
                const std::string resolved = has ? svc.models().resolve(py_str(wanted)) : std::string();
                if (auto k = check_key_model(c, resolved); !k) return std::unexpected(k.error());
            }
        }
        key_backstop_passed = true;
    }
    auto caller = svc.find<RouteCaller>();
    if (!caller) return failed("That is not available in this Astrala.");
    Json q = Json::object();
    for (const auto& [k, v] : query.members())
        if (!v.is_null()) q.set(k, v);
    // Only an API key over /v1/mcp whose call passed the key rules above may reach the app routes (core item 34).
    const RouteCallOptions opts{.key_app_routes = key_backstop_passed && c.via == "mcp" && c.p.via == app::Via::api_key};
    auto r = caller->call(c.p, method, path, body.is_null() ? Json::object() : body, q, opts);
    if (!r) {
        if (r.error().no_route) return failed("That is not available in this Astrala.");
        const std::string d = detail_text(r.error().detail);
        if (r.error().status == 401 || r.error().status == 403) return refused(d);
        return failed(d);
    }
    return std::move(*r);
}

// ------------------------------------------------------------------------------------------------ approval
namespace {
TR<void> ask(Caller& c, const Tool& t, const Json& args, const std::string& summary) {
    app::RunContext& run = *c.ctx;
    auto st = state_of(*c.svc);
    auto rules = c.svc->find<feat_agent::PermissionRules>();
    const std::string user = run.user().empty() ? std::string("owner") : run.user();
    const std::string effect = rules ? rules->evaluate(user, t.name, args, run.cwd()) : std::string();
    if (run.mode() == "plan") return refused("Plan mode is read-only: describe this change in the plan instead.");
    if (effect == "deny") return denied("Refused by a permission rule.");
    // A mark from the pre_tool hook: the agent loop is calling this tool with these arguments right now.
    bool marked = false;
    bool always = false;
    const std::string digest = feat_agent::args_digest(args);
    if (st) {
        st->with_run(&run, [&](RunState& r) {
            always = r.auto_allow.contains(t.name);
            for (auto it = r.pending.begin(); it != r.pending.end(); ++it) {
                if (it->first == t.name) {
                    marked = true;
                    r.pending.erase(it);
                    break;
                }
            }
        });
    }
    std::string how;
    if (!t.always_ask) {
        if (run.mode() == "auto") how = "auto";
        else if (always) how = "preapproved";
        else if (effect == "allow") how = "rule";
    }
    if (how.empty()) {
        if ((run.policy() != nullptr && run.policy()->no_approval) || !marked) return refused("Nobody can approve this change here.");
        // the card goes on the running call (Python capture_call_id); the agent loop also puts it there itself
        std::string id;
        if (auto bridge = c.svc->find<feat_agent::RunBridge>()) id = bridge->current_call_id(run);
        if (id.empty()) id = "selftools-" + ids::token_hex(8);
        (void)run.send(Json::object({{"type", "notice"}, {"message", cp_head(std::format("Approval needed - {}: {}", t.title, summary), 2000)}}));
        const Json call = Json::object({{"id", id}, {"name", t.name}, {"arguments", args}, {"suggest", Json::array()},
                                        {"every_time", t.always_ask}, {"summary", cp_head(summary, 2000)}});
        auto answer = run.ask_permission(call, Json::array());
        const std::string a = answer ? *answer : std::string("deny");
        if (a == "deny") {
            how = "deny";
        } else if (a == "always" && !t.always_ask) {
            if (st) st->with_run(&run, [&](RunState& r) { r.auto_allow.insert(t.name); });
            (void)run.send(Json::object({{"type", "auto_allow"}, {"name", t.name}}));
            how = "always";
        } else {
            how = "allow";
        }
    }
    (void)digest;
    Json row = run.owner_columns();
    row.set("session_id", run.session_id().empty() ? Json() : Json(run.session_id()));
    row.set("ts", c.svc->clock().now());
    row.set("agent_id", run.agent_id());
    row.set("model", run.model_id());
    row.set("tool", t.name);
    row.set("decision", how);
    row.set("mode", run.mode());
    c.svc->audit().write(app::AuditEntry{"approvals", std::move(row)});
    if (how == "deny") return denied("The user declined this change.");
    return {};
}

TR<void> mutation_limits(Caller& c, const Tool& t) {
    const Json lim = limits(c.svc->db());
    if (c.ctx != nullptr) {
        std::int64_t n = 0;
        if (auto st = state_of(*c.svc)) n = st->snapshot(c.ctx).mutations;
        if (n >= lim["per_run"].int_or(10))
            return refused(std::format("At most {} changes per run. Ask the person to continue in a new message.", lim["per_run"].int_or(10)));
    }
    auto [ok, wait] = c.svc->auth().hit("selftools:" + c.p.id, lim["per_minute"].int_or(20), 60.0);
    (void)wait;
    if (!ok) return refused(std::format("At most {} changes per minute. Wait a moment.", lim["per_minute"].int_or(20)));
    if (t.creates) {
        std::string sql = "SELECT COUNT(*) n FROM selftools_audit WHERE user_id=? AND outcome='ok' AND ts>? AND tool IN (";
        db::Params params{db::Value(c.p.id), db::Value(c.svc->clock().now() - kDay)};
        bool first = true;
        for (const auto& x : catalogue()) {
            if (!x.creates) continue;
            sql += first ? "?" : ",?";
            first = false;
            params.emplace_back(x.name);
        }
        sql += ")";
        auto row = c.svc->db().one(sql, params);
        std::int64_t n = 0;
        if (row && *row)
            if (const db::Value* v = (*row)->find("n")) n = v->as_int().value_or(0);
        if (n >= lim["creates_per_day"].int_or(20))
            return refused(std::format("At most {} agents / knowledge bases created by tools per day.", lim["creates_per_day"].int_or(20)));
    }
    return {};
}
}   // namespace

// ------------------------------------------------------------------------------------------------ execute
std::pair<bool, std::string> execute(Caller& c, std::string_view name, const Json& raw_args) {
    const Tool* t = find_tool(name);
    if (t == nullptr) return {false, "Unknown management tool: " + cp_head(name, 80)};
    std::optional<std::string> target;
    std::optional<Json> args;
    auto fail_with = [&](const ToolError& e) -> std::pair<bool, std::string> {
        audit(*c.svc, c, t->name, target, e.outcome,
              std::format("{} - {}", audit_text(*t, args ? &*args : nullptr), cp_head(e.message, 120)));
        return {false, cp_head(feat_dataops::redact(e.message), 1000)};
    };
    try {
        auto v = validate(t->input_schema(), raw_args.is_null() ? Json::object() : raw_args);
        if (!v) return fail_with(v.error());
        args = std::move(*v);
        if (auto g = gate(c, *t); !g) return fail_with(g.error());
        std::string summary = t->title;
        if (t->describe) {
            auto d = t->describe(c, *args);
            if (!d) return fail_with(d.error());
            summary = d->summary;
            target = d->target;
        }
        if (t->mutating) {
            if (auto l = mutation_limits(c, *t); !l) return fail_with(l.error());
            if (c.via == "tool") {
                if (auto a = ask(c, *t, *args, summary); !a) return fail_with(a.error());
                if (auto st = state_of(*c.svc)) st->with_run(c.ctx, [](RunState& r) { ++r.mutations; });
            } else if (c.via == "try" && !c.confirmed) {
                return fail_with(ToolError{"refused", "Confirm the change first."});
            }
        }
        auto out = t->run(c, *args);
        if (!out) return fail_with(out.error());
        if (out->target) target = out->target;
        audit(*c.svc, c, t->name, target, "ok", audit_text(*t, &*args));
        return {true, out->text ? out->value.str() : dump(out->value)};
    } catch (const std::exception&) {
    } catch (...) {
    }
    // A bug must not leak internals (Python names the exception type; C++ has no portable name).
    audit(*c.svc, c, t->name, target, "error", std::format("{} - Exception", audit_text(*t, args ? &*args : nullptr)));
    return {false, "The tool failed (Exception)."};
}

// ------------------------------------------------------------------------------------------------ agent tools
Status register_agent_tools(app::Services& svc) {
    auto st = state_of(svc);
    if (!st) return fail("unavailable", "selftools state missing", 503);
    app::Services* s = &svc;
    for (const auto& t : catalogue()) {
        app::ToolDef d;
        d.schema = t.openai_schema();
        d.label = "Astrala management: " + t.title;
        d.kind = app::ToolKind::extra;
        d.source = "astrala";
        d.read_only = !t.mutating;
        d.needs_approval = t.mutating;
        d.host = t.host;
        if (t.mutating) d.needs_approval_fn = [](const app::RunContext&) { return false; };   // the tool asks itself
        const std::string name = t.name;
        d.available = [s, name](const app::RunContext& run) {
            const Tool* tool = find_tool(name);
            return tool != nullptr && !in_app_block(*s, &run, *tool);
        };
        d.handler = [s, name](const Json& args, app::RunContext& run) -> Result<app::ToolResult> {
            auto p = principal_of(*s, run);
            if (!p) return app::ToolResult{"Not available here.", Json(), false};
            Caller c{.svc = s, .p = *p, .via = "tool", .ctx = &run, .stop = run.stop_token()};
            auto [ok, text] = execute(c, name, args);
            return app::ToolResult{ok ? text : "Not done: " + text, Json(), false};
        };
        if (auto r = svc.tools().add(std::move(d)); !r) return r;
    }
    svc.agent().add_pre_tool_hook([s](app::RunContext& run, std::string_view name, const Json& args) -> std::optional<std::string> {
        const Tool* t = find_tool(name);
        if (t == nullptr || !t->mutating) return std::nullopt;
        if (auto st = state_of(*s))
            st->with_run(&run, [&](RunState& r) { r.pending.emplace_back(std::string(name), feat_agent::args_digest(args)); });
        return std::nullopt;
    });
    svc.agent().add_session_start_hook([s](app::RunContext& run) {
        if (auto st = state_of(*s)) st->end_run(&run);
    });
    svc.agent().add_session_stop_hook([s](app::RunContext& run) {
        if (auto st = state_of(*s)) st->end_run(&run);
    });
    return {};
}

}   // namespace astrala::feat_selftools
