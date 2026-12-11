// Python reference: astrala/selftools.py — validate, the settings (prefs, role caps, limits), availability
// (role_allows, in_app_block, mcp_allows, gate), the audit table, the text helpers (_short, _diff, _page).
#include <algorithm>
#include <cmath>
#include <format>
#include <ranges>

#include "astrala/app/policy.hpp"
#include "astrala/db/database.hpp"
#include "astrala/db/json.hpp"
#include "astrala/feat_dataops/redact.hpp"
#include "astrala/feat_runs/runs.hpp"
#include "selftools.hpp"

namespace astrala::feat_selftools {

// ------------------------------------------------------------------------------------------------ areas, levels
bool is_area(std::string_view a) noexcept {
    return std::ranges::any_of(kAreas, [&](const AreaDef& d) { return d.key == a; });
}
std::string_view area_label(std::string_view a) noexcept {
    for (const auto& d : kAreas)
        if (d.key == a) return d.label;
    return {};
}
std::optional<Level> level_of(const Json& v) noexcept {
    if (!v.is_string()) return std::nullopt;
    for (std::size_t i = 0; i < kLevels.size(); ++i)
        if (v.str() == kLevels[i]) return static_cast<Level>(i);
    return std::nullopt;
}
std::string_view level_name(Level l) noexcept { return kLevels[static_cast<std::size_t>(l)]; }

std::unexpected<ToolError> refused(std::string m) { return std::unexpected(ToolError{"refused", std::move(m)}); }
std::unexpected<ToolError> denied(std::string m) { return std::unexpected(ToolError{"denied", std::move(m)}); }
std::unexpected<ToolError> failed(std::string m) { return std::unexpected(ToolError{"error", std::move(m)}); }

// ------------------------------------------------------------------------------------------------ caller
bool Caller::server() const noexcept { return svc != nullptr && svc->config().is_server(); }
bool Caller::admin() const noexcept { return !server() || p.role == app::Role::admin; }
std::optional<std::string> Caller::agent_id() const {
    if (ctx == nullptr) return std::nullopt;
    return ctx->agent_id();
}
std::optional<std::string> Caller::session_id() const {
    if (ctx == nullptr || ctx->session_id().empty()) return std::nullopt;
    return ctx->session_id();
}

// ------------------------------------------------------------------------------------------------ text helpers
std::size_t cp_len(std::string_view s) noexcept {
    std::size_t n = 0;
    for (char ch : s)
        if ((static_cast<unsigned char>(ch) & 0xC0U) != 0x80U) ++n;
    return n;
}
std::string cp_head(std::string_view s, std::size_t n) {
    std::size_t count = 0, i = 0;
    for (; i < s.size(); ++i) {
        if ((static_cast<unsigned char>(s[i]) & 0xC0U) != 0x80U) {
            if (count == n) break;
            ++count;
        }
    }
    return std::string(s.substr(0, i));
}
std::string py_str(const Json& v) {
    if (v.is_string()) return v.str();
    if (v.is_null()) return "None";
    if (v.is_bool()) return v.bool_or(false) ? "True" : "False";
    if (v.is_int()) return std::to_string(v.int_or(0));
    if (v.is_number()) return python_float_repr(v.double_or(0), false);
    return python_json_dumps(v, {.ensure_ascii = false});
}
std::string short_text(const Json& v, std::size_t n) {
    std::string s = v.is_string() ? v.str() : python_json_dumps(v, {.ensure_ascii = false});
    std::ranges::replace(s, '\n', ' ');
    if (cp_len(s) <= n) return s;
    return cp_head(s, n) + "...";
}
std::string diff_text(const Json& old, const Json& changes) {
    std::vector<std::string> parts;
    for (const auto& [k, v] : changes.members()) {
        const Json& before = old[k];
        if (before == v && before.is_bool() == v.is_bool()) continue;
        if (k == "instructions") {
            const std::size_t lb = before.truthy() && before.is_string() ? cp_len(before.str()) : before.truthy() ? before.size() : 0;
            const std::size_t lv = v.truthy() && v.is_string() ? cp_len(v.str()) : v.truthy() ? v.size() : 0;
            parts.push_back(std::format("instructions ({} -> {} chars): \"{}\"", lb, lv, short_text(v, 200)));
        } else {
            auto q = [](const Json& x) { return short_text(Json(python_json_dumps(x, {.ensure_ascii = false})), 80); };
            parts.push_back(std::format("{}: {} -> {}", k, q(before), q(v)));
        }
    }
    if (parts.empty()) return "no change";
    std::string out;
    for (std::size_t i = 0; i < parts.size(); ++i) out += (i ? "; " : "") + parts[i];
    return out;
}
Json page(const Json& rows, const Json& args, std::int64_t def) {
    const std::int64_t off = args["offset"].truthy() ? args["offset"].int_or(0) : 0;
    const std::int64_t lim = args["limit"].truthy() ? args["limit"].int_or(def) : def;
    const auto total = static_cast<std::int64_t>(rows.size());
    Json items = Json::array();
    for (std::int64_t i = std::max<std::int64_t>(off, 0); i < total && i < off + lim; ++i) items.push_back(rows[static_cast<std::size_t>(i)]);
    return Json::object({{"total", total}, {"offset", off}, {"items", std::move(items)}, {"more", off + lim < total}});
}

// ------------------------------------------------------------------------------------------------ schema helpers
Json S(std::int64_t max_len, std::string_view desc, Json extra) {
    Json s = Json::object({{"type", "string"}, {"maxLength", max_len}});
    if (!desc.empty()) s.set("description", desc);
    for (const auto& [k, v] : extra.members()) s.set(k, v);
    return s;
}
Json I(std::int64_t lo, std::int64_t hi, std::string_view desc) {
    Json s = Json::object({{"type", "integer"}, {"minimum", lo}, {"maximum", hi}});
    if (!desc.empty()) s.set("description", desc);
    return s;
}
bool valid_id_text(std::string_view s) noexcept {
    if (s.empty() || s.size() > 64) return false;
    return std::ranges::all_of(s, [](char ch) {
        return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-';
    });
}
static constexpr std::string_view kIdPattern = "^[A-Za-z0-9_-]{1,64}$";

namespace {
std::string num_text(const Json& v) { return v.is_null() ? "None" : py_str(v); }
// Python numeric comparison of a JSON number with a schema bound (both int64 or double).
int cmp_num(const Json& a, const Json& b) {
    if (a.is_int() && b.is_int()) return a.int_or(0) < b.int_or(0) ? -1 : (a.int_or(0) > b.int_or(0) ? 1 : 0);
    const double x = a.double_or(0), y = b.double_or(0);
    return x < y ? -1 : (x > y ? 1 : 0);
}
}   // namespace

TR<Json> validate(const Json& schema, const Json& value, const std::string& path, int depth) {
    if (depth > kMaxSchemaDepth) return refused(std::format("{} is nested too deeply.", path));
    const std::string t(schema["type"].string_or(""));
    if (t == "object") {
        if (!value.is_object()) return refused(path + " must be an object.");
        const Json& props = schema["properties"];
        for (const auto& k : schema["required"].items()) {
            const Json& v = value[k.str()];
            if (v.is_null() || (v.is_string() && v.str().empty())) return refused(std::format("{}.{} is required.", path, k.str()));
        }
        Json out = Json::object();
        for (const auto& [k, v] : value.members()) {
            if (!props.contains(k)) {
                const Json* ap = schema.find("additionalProperties");
                if (ap != nullptr && ap->is_bool() && !ap->bool_or(true))
                    return refused(std::format("Unknown argument {}.{}.", path, cp_head(k, 40)));
                continue;
            }
            if (v.is_null()) continue;
            auto r = validate(props[k], v, path + "." + k, depth + 1);
            if (!r) return r;
            out.set(k, std::move(*r));
        }
        return out;
    }
    if (t == "string") {
        if (!value.is_string()) return refused(path + " must be text.");
        const std::int64_t max = schema.contains("maxLength") ? schema["maxLength"].int_or(0) : static_cast<std::int64_t>(kDefaultMaxLength);
        if (std::cmp_greater(cp_len(value.str()), max)) return refused(std::format("{} is too long (max {} characters).", path, max));
        if (schema.contains("pattern")) {
            const bool ok = schema["pattern"].str() == kIdPattern && valid_id_text(value.str());
            if (!ok) return refused(path + " is not a valid id.");
        }
    } else if (t == "integer") {
        if (value.is_bool() || !value.is_int()) return refused(path + " must be a whole number.");
    } else if (t == "number") {
        if (value.is_bool() || !value.is_number()) return refused(path + " must be a number.");
    } else if (t == "boolean") {
        if (!value.is_bool()) return refused(path + " must be true or false.");
    } else if (t == "array") {
        if (!value.is_array()) return refused(path + " must be a list.");
        const std::int64_t max = schema.contains("maxItems") ? schema["maxItems"].int_or(0) : static_cast<std::int64_t>(kDefaultMaxItems);
        if (std::cmp_greater(value.size(), max)) return refused(std::format("{} has too many items (max {}).", path, max));
        Json out = Json::array();
        const Json items = schema["items"].truthy() ? schema["items"] : Json::object();
        std::size_t i = 0;
        for (const auto& v : value.items()) {
            auto r = validate(items, v, std::format("{}[{}]", path, i++), depth + 1);
            if (!r) return r;
            out.push_back(std::move(*r));
        }
        return out;
    }
    if (const Json* e = schema.find("enum")) {
        bool hit = false;
        for (const auto& x : e->items()) hit = hit || (x == value && x.is_bool() == value.is_bool());
        if (!hit) {
            std::string list;
            for (std::size_t i = 0; i < e->size(); ++i) list += (i ? ", " : "") + py_str((*e)[i]);
            return refused(std::format("{} must be one of: {}.", path, list));
        }
    }
    if (t == "integer" || t == "number") {
        const Json* lo = schema.find("minimum");
        const Json* hi = schema.find("maximum");
        if ((lo != nullptr && cmp_num(value, *lo) < 0) || (hi != nullptr && cmp_num(value, *hi) > 0))
            return refused(std::format("{} must be between {} and {}.", path, num_text(schema["minimum"]), num_text(schema["maximum"])));
    }
    return value;
}

// ------------------------------------------------------------------------------------------------ settings
Json default_app() {
    Json o = Json::object();
    for (const auto& a : kAreas) o.set(a.key, "off");
    return o;
}
Json default_mcp() {
    Json o = default_app();
    o.set("agents", "read");
    o.set("models", "read");
    o.set("knowledge", "read");
    return o;
}
Json default_roles() {
    Json all = Json::object(), user = Json::object();
    for (const auto& a : kAreas) all.set(a.key, "write");
    for (const auto& a : kAreas) user.set(a.key, "off");
    user.set("chats", "read");
    user.set("memory", "read");
    user.set("app", "read");
    user.set("create", "write");
    return Json::object({{"admin", all}, {"builder", all}, {"user", user}});
}

namespace {
Json load_levels(const db::Value* raw, const Json& def) {
    Json v = Json::object();
    if (raw != nullptr && raw->as_text() != nullptr && !raw->as_text()->empty()) {
        if (auto p = Json::parse(*raw->as_text()); p && p->is_object()) v = std::move(*p);
    }
    Json out = Json::object();
    for (const auto& a : kAreas) out.set(a.key, level_of(v[a.key]) ? v[a.key] : def[a.key]);
    return out;
}
bool truthy_value(const db::Value* v) {
    if (v == nullptr || v->is_null()) return false;
    if (auto i = v->as_int()) return *i != 0;
    if (auto d = v->as_double()) return *d != 0.0;
    if (v->as_text() != nullptr) return !v->as_text()->empty();
    return true;
}
bool levels_ok(const Json& m) {
    if (!m.is_object()) return false;
    for (const auto& [k, v] : m.members())
        if (!is_area(k) || !level_of(v)) return false;
    return true;
}
std::string areas_list() {
    std::string s;
    for (std::size_t i = 0; i < kAreas.size(); ++i) s += (i ? ", " : "") + std::string(kAreas[i].key);
    return s;
}
}   // namespace

Json prefs(db::Database& db, std::string_view user_id) {
    auto row = db.one("SELECT app, mcp, mcp_destructive FROM selftools_prefs WHERE user_id=?", {db::Value(user_id)});
    const db::Row* r = (row && *row) ? &**row : nullptr;
    return Json::object({{"app", load_levels(r ? r->find("app") : nullptr, default_app())},
                         {"mcp", load_levels(r ? r->find("mcp") : nullptr, default_mcp())},
                         {"mcp_destructive", truthy_value(r ? r->find("mcp_destructive") : nullptr)}});
}

Result<Json> save_prefs(db::Database& db, std::string_view user_id, const Json* app, const Json* mcp,
                        std::optional<bool> mcp_destructive, double now) {
    Json cur = prefs(db, user_id);
    for (auto [key, val] : {std::pair<std::string_view, const Json*>{"app", app}, {"mcp", mcp}}) {
        if (val == nullptr || val->is_null()) continue;
        if (!levels_ok(*val))
            return fail("invalid", std::format("'{}' must map areas ({}) to off, read or write.", key, areas_list()), 400);
        Json merged = cur[key];
        for (const auto& [k, v] : val->members()) merged.set(k, v);
        cur.set(key, std::move(merged));
    }
    if (mcp_destructive) cur.set("mcp_destructive", *mcp_destructive);
    auto r = db.execute("INSERT INTO selftools_prefs (user_id, app, mcp, mcp_destructive, updated) VALUES (?,?,?,?,?) "
                        "ON CONFLICT(user_id) DO UPDATE SET app=excluded.app, mcp=excluded.mcp, "
                        "mcp_destructive=excluded.mcp_destructive, updated=excluded.updated",
                        {db::Value(user_id), db::Value(python_json_dumps(cur["app"])), db::Value(python_json_dumps(cur["mcp"])),
                         db::Value(cur["mcp_destructive"].bool_or(false) ? 1 : 0), db::Value(now)});
    if (!r) return std::unexpected(r.error());
    return cur;
}

Json role_caps(db::Database& db) {
    Json saved = db::kv_get(db, "selftools_roles", Json()).value_or(Json());
    if (!saved.is_object()) saved = Json::object();
    const Json defs = default_roles();
    Json out = Json::object();
    for (const auto& [role, def] : defs.members()) {
        const Json mine = saved[role].is_object() ? saved[role] : Json::object();
        Json m = Json::object();
        for (const auto& a : kAreas) m.set(a.key, level_of(mine[a.key]) ? mine[a.key] : def[a.key]);
        out.set(role, std::move(m));
    }
    return out;
}

Result<Json> save_role_caps(db::Database& db, const Json& caps) {
    Json cur = role_caps(db);
    if (!caps.is_object()) return fail("invalid", "Send {role: {area: level}}.", 400);
    for (const auto& [role, areas] : caps.members()) {
        if (!cur.contains(role) || !levels_ok(areas)) return fail("invalid", "Unknown role, area or level.", 400);
        Json m = cur[role];
        for (const auto& [a, v] : areas.members()) m.set(a, v);
        cur.set(role, std::move(m));
    }
    if (auto s = db.kv_set_text("selftools_roles", python_json_dumps(cur)); !s) return std::unexpected(s.error());
    return cur;
}

Json limits(db::Database& db) {
    Json saved = db::kv_get(db, "selftools_limits", Json()).value_or(Json());
    if (!saved.is_object()) saved = Json::object();
    Json out = Json::object();
    for (const auto& l : kLimits) {
        const Json& x = saved[l.key];
        const bool ok = x.is_int() && !x.is_bool() && x.int_or(0) >= l.lo && x.int_or(0) <= l.hi;
        out.set(l.key, ok ? x : Json(l.def));
    }
    return out;
}

Result<Json> save_limits(db::Database& db, const Json& body) {
    Json cur = limits(db);
    if (!body.is_null() && !body.is_object()) {
        if (body.truthy()) return fail("internal", "Internal Server Error", 500);   // Python: AttributeError -> 500
    }
    for (const auto& [k, v] : body.members()) {
        const LimitDef* d = nullptr;
        for (const auto& l : kLimits)
            if (l.key == k) d = &l;
        if (d == nullptr) return fail("invalid", std::format("Unknown limit {}.", k), 400);
        if (!v.is_int() || v.is_bool() || v.int_or(0) < d->lo || v.int_or(0) > d->hi)
            return fail("invalid", std::format("{}: a whole number from {} to {}.", k, d->lo, d->hi), 400);
        cur.set(k, v);
    }
    if (auto s = db.kv_set_text("selftools_limits", python_json_dumps(cur)); !s) return std::unexpected(s.error());
    return cur;
}

// ------------------------------------------------------------------------------------------------ state
State::State(app::Services& s) : svc(s) {
    feature_loaded = [this](std::string_view f) { return default_feature_probe(svc, f); };
}
RunState State::snapshot(const app::RunContext* run) {
    std::lock_guard l(mu_);
    auto it = runs_.find(run);
    return it == runs_.end() ? RunState{} : it->second;
}
void State::with_run(const app::RunContext* run, const std::function<void(RunState&)>& fn) {
    std::lock_guard l(mu_);
    fn(runs_[run]);
}
void State::end_run(const app::RunContext* run) {
    std::lock_guard l(mu_);
    runs_.erase(run);
}
std::shared_ptr<State> state_of(app::Services& svc) { return svc.find<State>(); }

bool default_feature_probe(app::Services& svc, std::string_view feature) {
    return svc.feature_loaded(feature);   // features.LOADED (core item 32)
}

// ------------------------------------------------------------------------------------------------ availability
std::string_view needed(const Tool& t) noexcept { return t.mutating ? "write" : "read"; }

bool feature_ok(const Caller& c, const Tool& t) {
    if (t.feature.empty()) return true;
    auto st = c.svc ? state_of(*c.svc) : nullptr;
    return st && st->feature_loaded && st->feature_loaded(t.feature);
}

namespace {
Json cached_roles(app::Services& svc, const app::RunContext* run) {
    if (run == nullptr) return role_caps(svc.db());
    auto st = state_of(svc);
    if (!st) return role_caps(svc.db());
    std::optional<Json> got;
    st->with_run(run, [&](RunState& r) { got = r.roles; });
    if (got) return *got;
    Json caps = role_caps(svc.db());
    st->with_run(run, [&](RunState& r) { r.roles = caps; });
    return caps;
}
Json cached_prefs(app::Services& svc, const app::RunContext* run, std::string_view uid) {
    auto st = state_of(svc);
    if (!st || run == nullptr) return prefs(svc.db(), uid);
    std::optional<Json> got;
    st->with_run(run, [&](RunState& r) { got = r.prefs; });
    if (got) return *got;
    Json p = prefs(svc.db(), uid);
    st->with_run(run, [&](RunState& r) { r.prefs = p; });
    return p;
}
int rank(const Json& lv) { return static_cast<int>(level_of(lv).value_or(Level::off)); }
int rank_needed(const Tool& t) { return t.mutating ? 2 : 1; }

bool role_allows_run(const Caller& c, const app::RunContext* run, const Tool& t) {
    if (!c.server()) return true;
    if (!app::allowed(&c.p, t.min_role)) return false;
    const Json caps = cached_roles(*c.svc, run);
    const std::string role(app::role_name(c.p.role));
    const Json cap = caps[role].is_object() ? caps[role] : default_roles()["user"];
    return rank(cap[t.area]) >= rank_needed(t);
}
}   // namespace

bool role_allows(const Caller& c, const Tool& t) { return role_allows_run(c, c.ctx, t); }

std::optional<app::Principal> principal_of(app::Services& svc, const app::RunContext& run) {
    if (const app::Principal* p = run.principal()) return *p;
    if (!svc.config().is_server()) return app::local_owner();
    return std::nullopt;
}

bool management_allowed(const app::Principal& p) noexcept { return p.via == app::Via::local || p.via == app::Via::session; }

std::optional<std::string> in_app_block(app::Services& svc, const app::RunContext* run, const Tool& t) {
    if (run == nullptr) return "no run";
    if (!run->channel().is_null() || (run->policy() != nullptr && run->policy()->no_approval))
        return "published, triggered or unattended runs never get management tools";
    if (run->depth() > 0) return "subagents do not get management tools";
    auto p = principal_of(svc, *run);
    if (!p || !management_allowed(*p)) return "only interactive runs get management tools";
    if (!run->session_id().empty()) {
        if (auto bg = svc.find<feat_runs::RunsApi>(); bg && bg->session_busy(run->session_id()))
            return "background runs do not get management tools";
    }
    if (t.host && svc.config().is_server() && p->role != app::Role::admin)
        return "this tool reads the server's files (administrators only)";
    Caller c{.svc = &svc, .p = *p, .via = "tool"};
    if (!feature_ok(c, t)) return "the feature is not loaded";
    if (!role_allows_run(c, run, t)) return "your role may not use this area";
    const Json& agent = run->agent();
    if (agent.truthy()) {
        const Json& listed = agent["tools"];
        bool in = false;
        if (listed.is_array())
            for (const auto& n : listed.items()) in = in || (n.is_string() && n.str() == t.name);
        if (!in) return "the agent's owner has not switched this tool on";
        const std::string owner = agent["owner_id"].truthy() ? py_str(agent["owner_id"]) : std::string("owner");
        if (owner != p->id) return "management tools run only in your own agents";
    } else {
        const Json pr = cached_prefs(svc, run, p->id);
        if (rank(pr["app"][t.area]) < rank_needed(t)) return "switched off in Settings > Management tools";
    }
    return std::nullopt;
}

std::optional<std::string> mcp_allows(app::Services& svc, const app::Principal& p, const Tool& t) {
    if (!t.mcp) return "not offered over MCP";
    Caller c{.svc = &svc, .p = p, .via = "mcp"};
    if (!feature_ok(c, t)) return "the feature is not loaded";
    if (!role_allows(c, t)) return "your role may not use this area";
    const Json pr = prefs(svc.db(), p.id);
    if (rank(pr["mcp"][t.area]) < rank_needed(t)) return "switched off for MCP in Settings > Management tools";
    if (t.always_ask && !(pr["mcp_destructive"].truthy() && c.admin()))
        return "always-ask tools need 'allow destructive tools over MCP'";
    return std::nullopt;
}

Json mcp_tools(app::Services& svc, const app::Principal& p) {
    Json out = Json::array();
    for (const auto& t : catalogue())
        if (!mcp_allows(svc, p, t))
            out.push_back(Json::object({{"name", t.name}, {"description", t.description}, {"inputSchema", t.input_schema()}}));
    return out;
}

TR<void> gate(Caller& c, const Tool& t) {
    if (!feature_ok(c, t)) return refused("That feature is not available in this Astrala.");
    if (!role_allows(c, t)) return refused("Your role may not use this management tool.");
    if (c.via == "tool") {
        if (auto why = in_app_block(*c.svc, c.ctx, t)) return refused(std::format("Not available here: {}.", *why));
    } else if (c.via == "mcp") {
        if (auto why = mcp_allows(*c.svc, c.p, t)) return refused(std::format("Not available over MCP: {}.", *why));
    } else if (c.via == "try") {
        if (t.host) return refused("This tool needs an agent run with a working folder.");
    } else {
        return refused("Unknown caller.");
    }
    return {};
}

// ------------------------------------------------------------------------------------------------ audit
void audit(app::Services& svc, const Caller& c, std::string_view tool, const std::optional<std::string>& target,
           std::string_view outcome, std::string_view summary) {
    const auto aid = c.agent_id();
    const auto sid = c.session_id();
    const std::string tgt = target ? cp_head(*target, 120) : std::string();
    Json row = Json::object({{"ts", svc.clock().now()}, {"user_id", c.p.id}, {"via", c.via},
                             {"agent_id", aid ? Json(*aid) : Json()}, {"session_id", sid ? Json(*sid) : Json()},
                             {"tool", cp_head(tool, 80)}, {"target", tgt.empty() ? Json() : Json(tgt)},
                             {"outcome", outcome}, {"summary", cp_head(feat_dataops::redact(summary), 300)}});
    svc.audit().write(app::AuditEntry{"selftools_audit", std::move(row)});
}

Result<Json> audit_rows(db::Database& db, const std::optional<std::string>& user_id, std::string_view tool,
                        std::string_view outcome, std::string_view via, std::int64_t limit, std::int64_t offset) {
    std::string sql = "SELECT id, ts, user_id, via, agent_id, session_id, tool, target, outcome, summary FROM selftools_audit";
    std::vector<std::string> where;
    db::Params args;
    if (user_id) where.emplace_back("user_id=?"), args.emplace_back(*user_id);
    for (auto [col, val] : {std::pair<std::string_view, std::string_view>{"tool", tool}, {"outcome", outcome}, {"via", via}}) {
        if (!val.empty()) where.push_back(std::string(col) + "=?"), args.emplace_back(val);
    }
    for (std::size_t i = 0; i < where.size(); ++i) sql += (i ? " AND " : " WHERE ") + where[i];
    sql += " ORDER BY id DESC LIMIT ? OFFSET ?";
    args.emplace_back(static_cast<long long>(std::clamp<std::int64_t>(limit, 1, 500)));
    args.emplace_back(static_cast<long long>(std::max<std::int64_t>(0, offset)));
    auto rows = db.query(sql, args);
    if (!rows) return std::unexpected(rows.error());
    return db::to_json(std::span<const db::Row>(*rows), db::BlobPolicy::error);
}

std::string audit_text(const Tool& t, const Json* args) {
    if (args == nullptr || !args->is_object() || args->size() == 0) return t.title;
    std::vector<std::pair<std::string, const Json*>> items;
    for (const auto& [k, v] : args->members()) items.emplace_back(k, &v);
    std::ranges::sort(items, {}, &std::pair<std::string, const Json*>::first);
    std::string keys;
    for (std::size_t i = 0; i < items.size(); ++i) {
        std::string part = items[i].first;
        if (items[i].second->is_object()) {
            std::vector<std::string> names;
            for (const auto& [k, v] : items[i].second->members()) names.push_back(k);
            std::ranges::sort(names);
            part += ": ";
            for (std::size_t j = 0; j < names.size(); ++j) part += (j ? ", " : "") + names[j];
        }
        keys += (i ? "; " : "") + part;
    }
    return std::format("{} ({})", t.title, keys);
}

}   // namespace astrala::feat_selftools
