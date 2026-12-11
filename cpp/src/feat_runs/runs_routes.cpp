// Python matched: astrala/features/runs.py (install: every /api/runs route, key_gate, key_problem, for_key,
// my_run, check_queue, validate_for, start_for, batches and their export, schedules (sched_fields, check_preapproved,
// fire, tick), _public, _sched_public, _on_finish, _book_on_key, startup, shutdown, maintenance).
// GET /api/runs/{id}/events streams live (live_events), with "id:" lines and Last-Event-ID resume, as Python.
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <format>

#include "astrala/app/errors.hpp"
#include "astrala/app/feature.hpp"
#include "astrala/app/policy.hpp"
#include "astrala/app/store_impl.hpp"
#include "astrala/base/ids.hpp"
#include "astrala/base/text.hpp"
#include "astrala/db/json.hpp"
#include "astrala/feat_runs/runs.hpp"
#if defined(ASTRALA_RUNS_WITH_AUTH)
#include "astrala/feat_auth/auth.hpp"
#endif
#include "manager.hpp"
#include "routes.hpp"
#include "schedule.hpp"
#include "spec.hpp"

namespace astrala::feat_runs {

using app::Context;
using app::HandlerResult;
using app::http_error;
using app::HttpError;
using app::JsonReply;
using app::Reply;

namespace {

constexpr std::string_view kPublicCols[] = {"id", "kind", "title", "session_id", "model", "agent_id", "mode", "status",
                                            "created", "started", "finished", "prompt_tokens", "output_tokens", "summary",
                                            "error", "batch_id", "batch_index", "schedule_id", "retry_of"};

HandlerResult json(Json body) { return Reply(JsonReply{std::move(body), 200, {}}); }
std::unexpected<HttpError> err(int status, std::string message) { return std::unexpected(http_error(status, std::move(message))); }

Json parse_or(std::string_view text, Json fallback) {
    auto j = Json::parse(text);
    return j ? *j : fallback;
}

Json rows_json(const Result<std::vector<db::Row>>& rows) {
    Json out = Json::array();
    if (!rows) return out;
    for (const auto& r : *rows) {
        auto j = db::to_json(r, db::BlobPolicy::error);
        out.push_back(j ? *j : Json());
    }
    return out;
}

Json one_json(app::Services& svc, std::string_view sql, db::Params params) {
    auto r = svc.db().one(sql, params);
    if (!r || !*r) return Json();
    auto j = db::to_json(**r, db::BlobPolicy::error);
    return j ? *j : Json();
}

}   // namespace

// _public(r, full)
Json public_run(const Json& r, bool full) {
    Json out = Json::object();
    for (auto k : kPublicCols) out.set(k, r[k]);
    out.set("pending", r["pending"].truthy() ? parse_or(r["pending"].str(), Json()) : Json());
    if (full) {
        out.set("result", r["result"]);
        const Json spec = parse_or(r["spec"].truthy() ? r["spec"].str() : std::string("{}"), Json::object());
        Json s = Json::object();
        for (std::string_view k : {"prompt", "model", "agent_id", "cwd", "mode", "max_turns", "tools_enabled", "allow", "interactive"}) {
            if (const Json* v = spec.find(k)) s.set(k, *v);
        }
        out.set("spec", std::move(s));
    }
    return out;
}

// _sched_public(r)
Json public_schedule(const Json& r) {
    Json out = Json::object();
    for (std::string_view k : {"id", "name", "prompt", "model", "agent_id", "cwd", "mode", "schedule", "tz", "created", "next_run",
                               "last_run", "last_run_id", "last_status", "missed"})
        out.set(k, r[k]);
    out.set("enabled", r["enabled"].truthy());
    out.set("preapproved", parse_or(r["preapproved"].truthy() ? r["preapproved"].str() : std::string("[]"), Json::array()));
    auto parsed = parse_schedule(r["schedule"].str());
    out.set("describe", parsed ? Json(describe(*parsed)) : r["schedule"]);
    return out;
}

namespace {

struct Ctx {
    std::shared_ptr<RunsState> st;
    Context& ctx;
    app::Services& svc;
    RunManager& m;
    app::Principal p;
    Json key;   // the API key row when the request came with one
    std::shared_ptr<RunManager> keep;   // keeps the manager alive for the request
};

// me(): who is asking; a request that came with an API key passes the key's own state and rate limit first.
std::expected<Ctx, HttpError> enter(const std::shared_ptr<RunsState>& st, Context& ctx) {
    auto mgr = st->manager();
    if (!mgr) return err(503, "Background runs are starting. Try again in a moment.");
    app::Services& svc = ctx.services();
    Ctx c{st, ctx, svc, *mgr, ctx.me(), Json(), mgr};
    if (c.p.via == app::Via::api_key) {
        const std::string key_id = c.p.key ? c.p.key->key_id : std::string();
        auto key = key_id.empty() ? Result<Json>(fail("not_found", "no key")) : svc.auth().api_key(key_id);
        c.key = key ? *key : Json();
        if (auto problem = key_problem(c.key, svc.clock().now()))
            return err(!c.key.is_object() || problem->find("revoked") != std::string::npos ? 401 : 403, *problem);
        if (c.key["rpm"].truthy()) {
            auto [ok, retry] = svc.auth().hit("apikey:" + c.key["id"].str(), c.key["rpm"].int_or(0), 60);
            if (!ok) {
                const auto wait = static_cast<std::int64_t>(retry) + 1;
                HttpError e = http_error(429, std::format("This API key's request limit is reached. Try again in {} s.", wait));
                e.headers.emplace_back("Retry-After", std::to_string(wait));
                return std::unexpected(std::move(e));
            }
        }
    }
    return c;
}

bool via_key(const Ctx& c) { return c.p.via == app::Via::api_key; }

std::expected<Json, HttpError> clean(const Json& body, bool schedule = false) {
    auto s = clean_spec(body, schedule);
    if (!s) return err(400, s.error().message);
    return *s;
}

// for_key: what a run may be when an API key starts it.
std::expected<Json, HttpError> for_key(Ctx& c, Json spec) {
    if (!via_key(c)) return spec;
    if (spec["cwd"].truthy()) return err(403, "A run started with an API key cannot set a working directory. Start it in the app.");
    if (spec["mode"] == Json("auto")) return err(403, "A run started with an API key cannot use Auto mode. Start it in the app.");
    if (auto over = key_budget(c.svc, c.key, c.svc.clock().now())) return err(429, *over);
    if (!key_model_ok(c.key, run_model(c.svc, spec))) return err(403, "This API key may not use this model.");
    spec.set("key_id", c.key["id"]);
    return spec;
}

std::expected<void, HttpError> check_queue(Ctx& c, std::int64_t adding = 1) {
    auto r = c.svc.db().one("SELECT COUNT(*) n FROM runs_runs WHERE user_id=? AND status='queued'", {db::Value(c.p.id)});
    const std::int64_t n = (r && *r) ? (*r)->int_or("n", 0) : 0;
    const auto max = c.m.limits().max_queued;
    if (n + adding > max) return err(429, std::format("You already have {} runs waiting. Let some finish first (limit {}).", n, max));
    return {};
}

bool may_use_host(app::Services& svc, const app::Principal& p) {
    return !svc.config().is_server() || app::tool_policy(svc.config(), &p).all;
}

std::string expanduser(const std::string& path) {
    if (!path.starts_with("~")) return path;
    const auto slash = path.find('/');
    const std::string head = path.substr(0, slash);
    if (head != "~") return path;   // ~user: left as is
    const char* home = std::getenv("HOME");
    if (home == nullptr) return path;
    return std::string(home, ::strnlen(home, 4096)) + (slash == std::string::npos ? std::string() : path.substr(slash));
}

// validate_for: refuse up front what the run could not do anyway (the run re-checks everything).
std::expected<void, HttpError> validate_spec(app::Services& svc, const app::Principal& p, const Json& spec) {
    if (spec["session_id"].truthy()) {
        auto o = svc.db().one("SELECT user_id FROM sessions WHERE id=?", {db::Value(spec["session_id"].str())});
        if (o && *o && !(*o)->is_null("user_id") && (*o)->text_or("user_id", "") != p.id) return err(404, "No such chat");
    }
    if (spec["agent_id"].truthy() && spec["agent_id"].str() != "default") {
        auto a = svc.studio().get(spec["agent_id"].str());
        if (!a || !a->is_object() || (svc.config().is_server() && !app::can_view_agent(*a, p))) return err(404, "No such agent");
    }
    if (spec["cwd"].truthy()) {
        if (!may_use_host(svc, p)) return err(403, "Only accounts that may use tools on the server can set a working directory.");
        std::error_code ec;
        const std::string& cwd = spec["cwd"].str();
        if (cwd.find('\0') != std::string::npos || !std::filesystem::is_directory(expanduser(cwd), ec))
            return err(400, std::format("The working directory does not exist: {}", cwd));
    }
    return {};
}

std::expected<void, HttpError> validate_for(auto& c, const Json& spec) { return validate_spec(c.svc, c.p, spec); }

std::expected<std::string, HttpError> start_for(Ctx& c, const Json& spec, const StartOptions& o) {
    if (auto v = validate_for(c, spec); !v) return std::unexpected(v.error());
    auto rid = c.m.start(c.p.id, spec, o);
    if (!rid) return std::unexpected(app::to_http_error(rid.error()));
    return *rid;
}

std::expected<Json, HttpError> my_run(Ctx& c, std::string_view rid) {
    Json r = c.m.row(rid, c.p.id);
    if (r.is_null()) return err(404, "No such run");
    return r;
}

std::expected<Json, HttpError> my_batch(Ctx& c, std::string_view bid) {
    Json b = valid_id(bid) ? one_json(c.svc, "SELECT * FROM runs_batches WHERE id=? AND user_id=?", {db::Value(std::string(bid)), db::Value(c.p.id)})
                           : Json();
    if (b.is_null()) return err(404, "No such batch");
    return b;
}

std::expected<Json, HttpError> my_sched(auto& c, std::string_view sid) {
    Json s = valid_id(sid) ? one_json(c.svc, "SELECT * FROM runs_schedules WHERE id=? AND user_id=?", {db::Value(std::string(sid)), db::Value(c.p.id)})
                           : Json();
    if (s.is_null()) return err(404, "No such schedule");
    return s;
}

std::pair<std::vector<std::string>, Json> batch_rows(Ctx& c, const Json& b) {
    const Json inputs = parse_or(b["inputs"].truthy() ? b["inputs"].str() : std::string("[]"), Json::array());
    const Json colsj = parse_or(b["columns"].truthy() ? b["columns"].str() : std::string("[]"), Json::array());
    std::vector<std::string> cols;
    for (const auto& x : colsj.items()) cols.push_back(py_str(x));
    const Json runs = rows_json(c.svc.db().query("SELECT * FROM runs_runs WHERE batch_id=? AND user_id=?",
                                                 {db::Value(b["id"].str()), db::Value(b["user_id"].str())}));
    Json out = Json::array();
    std::int64_t i = 0;
    for (const auto& inp : inputs.items()) {
        Json r;
        for (const auto& x : runs.items()) {
            if (x["batch_index"].is_int() && x["batch_index"].int_or(-1) == i) r = x;   // later rows win, as the dict
        }
        Json row = Json::object({{"index", i + 1}});
        for (const auto& col : cols) row.set(col, inp[col]);
        row.set("status", r["status"]);
        row.set("result", r["result"].truthy() ? r["result"] : Json(""));
        row.set("error", r["error"].truthy() ? r["error"] : Json(""));
        row.set("run_id", r["id"]);
        out.push_back(std::move(row));
        ++i;
    }
    return {cols, out};
}

// check_preapproved: in server mode only an administrator may pre-approve tools other than non-host feature tools.
std::expected<void, HttpError> check_preapproved(auto& c, const Json& names) {
    if (!c.svc.config().is_server() || c.p.is_admin()) return {};
    std::string bad;
    for (const auto& n : names.items()) {
        const auto* t = c.svc.tools().find(n.str());
        if (t == nullptr || t->kind != app::ToolKind::extra || t->host) bad += (bad.empty() ? "" : ", ") + n.str();
    }
    if (!bad.empty()) return err(403, "Only an administrator can pre-approve tools that act on the server: " + bad);
    return {};
}

struct SchedFields {
    Json row;   // column -> value (ordered as Python)
    Json spec;
    Schedule parsed;
};

std::expected<SchedFields, HttpError> sched_fields(auto& c, const Json& body, const Json& old) {
    Json merged = old.is_object() ? old : Json::object();
    for (const auto& [k, v] : body.members()) {
        if (!v.is_null()) merged.set(k, v);
    }
    if (old.is_object() && old.contains("preapproved") && !body.contains("preapproved"))
        merged.set("preapproved", parse_or(old["preapproved"].truthy() ? old["preapproved"].str() : std::string("[]"), Json::array()));
    const std::string name = std::string(py_strip(merged["name"].truthy() ? py_str(merged["name"]) : std::string()));
    std::string name120;
    {
        std::size_t n = 0, i = 0;
        for (; i < name.size(); ++i) {
            if ((static_cast<unsigned char>(name[i]) & 0xc0) != 0x80) {
                if (n == 120) break;
                ++n;
            }
        }
        name120 = name.substr(0, i);
    }
    if (name120.empty()) return err(400, "Give the schedule a name.");
    auto spec = clean(Json::object({{"prompt", merged["prompt"]},
                                    {"model", merged["model"]},
                                    {"agent_id", merged["agent_id"]},
                                    {"cwd", merged["cwd"]},
                                    {"mode", merged["mode"].truthy() ? merged["mode"] : Json("ask")},
                                    {"allow", merged["preapproved"].truthy() ? merged["preapproved"] : Json::array()}}),
                      true);
    if (!spec) return std::unexpected(spec.error());
    const std::string tz = merged["tz"].truthy() ? py_str(merged["tz"]) : local_tz_name();
    auto parsed = parse_schedule(merged["schedule"].truthy() ? py_str(merged["schedule"]) : std::string());
    if (!parsed) return err(400, parsed.error().message);
    if (auto z = check_zone(tz); !z) return err(400, z.error().message);
    auto gap = min_gap(*parsed, tz, c.svc.clock().now());
    if (!gap) return err(500, "Internal Server Error");
    const double mi = c.m.limits().min_interval;
    if (*gap < mi) {
        const auto minutes = static_cast<std::int64_t>(std::floor(mi / 60));
        return err(400, std::format("Runs must be at least {} minute(s) apart ({} s).", minutes != 0 ? minutes : 1, static_cast<std::int64_t>(mi)));
    }
    const Json* en = merged.find("enabled");
    bool enabled = true;
    if (en != nullptr) {
        const bool off = (en->is_bool() && !en->bool_or(true)) || (en->is_number() && en->double_or(1) == 0) ||
                         (en->is_string() && en->str() == "0");
        enabled = !off;
    }
    SchedFields f;
    f.row = Json::object({{"name", name120},
                          {"prompt", (*spec)["prompt"]},
                          {"model", (*spec)["model"]},
                          {"agent_id", (*spec)["agent_id"]},
                          {"cwd", (*spec)["cwd"]},
                          {"mode", (*spec)["mode"]},
                          {"schedule", std::string(py_strip(py_str(merged["schedule"])))},
                          {"tz", tz},
                          {"preapproved", python_json_dumps((*spec)["allow"])},
                          {"enabled", enabled ? 1 : 0}});
    f.spec = std::move(*spec);
    f.parsed = std::move(*parsed);
    return f;
}

db::Value to_value(const Json& v) {
    auto r = db::to_value(v);
    return r ? *r : db::Value();
}

// ---- schedules (the routes and RunsApi share these; `c` is any {svc, m, p})
Json sched_list(auto& c) {
    Json list = Json::array();
    for (const auto& r : rows_json(c.svc.db().query("SELECT * FROM runs_schedules WHERE user_id=? ORDER BY created", {db::Value(c.p.id)})).items())
        list.push_back(public_schedule(r));
    return Json::object({{"schedules", std::move(list)}, {"tz", local_tz_name()}, {"min_interval", c.m.limits().min_interval}});
}

std::expected<Json, HttpError> sched_create(auto& c, const Json& body) {
    auto n = c.svc.db().one("SELECT COUNT(*) n FROM runs_schedules WHERE user_id=?", {db::Value(c.p.id)});
    if ((n && *n ? (*n)->int_or("n", 0) : 0) >= c.m.limits().max_schedules)
        return err(429, std::format("You can have at most {} schedules.", c.m.limits().max_schedules));
    auto f = sched_fields(c, body, Json());
    if (!f) return std::unexpected(f.error());
    if (auto v = validate_for(c, f->spec); !v) return std::unexpected(v.error());
    if (auto pa = check_preapproved(c, f->spec["allow"]); !pa) return std::unexpected(pa.error());
    const double now = c.svc.clock().now();
    const std::string id = ids::uuid4_hex();
    auto nxt = next_run(f->parsed, now, f->row["tz"].str(), f->parsed.kind == Schedule::Kind::interval ? std::optional<double>(now) : std::nullopt);
    db::NamedParams row;
    for (const auto& [k, v] : f->row.members()) row.emplace_back(k, to_value(v));
    row.emplace_back("id", db::Value(id));
    row.emplace_back("user_id", db::Value(c.p.id));
    row.emplace_back("created", db::Value(now));
    row.emplace_back("next_run", nxt && *nxt ? db::Value(**nxt) : db::Value());
    if (auto ins = c.svc.db().insert("runs_schedules", row); !ins) return std::unexpected(app::to_http_error(ins.error()));
    return public_schedule(one_json(c.svc, "SELECT * FROM runs_schedules WHERE id=?", {db::Value(id)}));
}

std::expected<Json, HttpError> sched_update(auto& c, std::string_view sid_in, const Json& body) {
    const std::string sid(sid_in);
    auto old = my_sched(c, sid);
    if (!old) return std::unexpected(old.error());
    auto f = sched_fields(c, body, *old);
    if (!f) return std::unexpected(f.error());
    if (auto v = validate_for(c, f->spec); !v) return std::unexpected(v.error());
    if (auto pa = check_preapproved(c, f->spec["allow"]); !pa) return std::unexpected(pa.error());
    Json row = f->row;
    const double now = c.svc.clock().now();
    if (row["schedule"] != (*old)["schedule"] || row["tz"] != (*old)["tz"] || (row["enabled"].truthy() && !(*old)["enabled"].truthy())) {
        auto nxt = next_run(f->parsed, now, row["tz"].str(), f->parsed.kind == Schedule::Kind::interval ? std::optional<double>(now) : std::nullopt);
        row.set("next_run", nxt && *nxt ? Json(**nxt) : Json());
    }
    std::string sql = "UPDATE runs_schedules SET ";
    db::Params params;
    bool first = true;
    for (const auto& [k, v] : row.members()) {
        sql += (first ? "" : ", ") + k + "=?";
        first = false;
        params.push_back(to_value(v));
    }
    sql += " WHERE id=? AND user_id=?";
    params.emplace_back(sid);
    params.emplace_back(c.p.id);
    if (auto r = c.svc.db().execute(sql, params); !r) return std::unexpected(app::to_http_error(r.error()));
    auto now_row = my_sched(c, sid);
    if (!now_row) return std::unexpected(now_row.error());
    return public_schedule(*now_row);
}

std::expected<void, HttpError> sched_delete(auto& c, std::string_view sid_in) {
    const std::string sid(sid_in);
    if (auto o = my_sched(c, sid); !o) return std::unexpected(o.error());
    (void)c.svc.db().execute("DELETE FROM runs_schedules WHERE id=? AND user_id=?", {db::Value(sid), db::Value(c.p.id)});
    return {};
}

std::expected<std::string, HttpError> sched_run_now(auto& c, std::string_view sid) {
    auto sch = my_sched(c, sid);
    if (!sch) return std::unexpected(sch.error());
    auto rid = fire_schedule(c.m, c.svc, *sch);
    if (!rid) return err(409, "The previous run of this schedule is still in progress.");
    return *rid;
}


}   // namespace

// fire(s): start the schedule's run now unless its previous run is still in progress.
std::optional<std::string> fire_schedule(RunManager& m, app::Services& svc, const Json& s) {
    if (s["last_run_id"].truthy()) {
        auto last = svc.db().one("SELECT status FROM runs_runs WHERE id=?", {db::Value(s["last_run_id"].str())});
        if (last && *last) {
            const auto st = (*last)->text_or("status", "");
            if (st == "queued" || st == "running" || st == "waiting") return std::nullopt;
        }
    }
    auto spec = clean_spec(Json::object({{"prompt", s["prompt"]},
                                         {"model", s["model"]},
                                         {"agent_id", s["agent_id"]},
                                         {"cwd", s["cwd"]},
                                         {"mode", s["mode"]},
                                         {"allow", parse_or(s["preapproved"].truthy() ? s["preapproved"].str() : std::string("[]"), Json::array())}}),
                           true);
    if (!spec) return std::nullopt;
    StartOptions o;
    o.kind = "schedule";
    o.title = s["name"].str();
    o.schedule_id = s["id"].str();
    auto rid = m.start(s["user_id"].str(), *spec, o);
    if (!rid) return std::nullopt;
    (void)svc.db().execute("UPDATE runs_schedules SET last_run=?, last_run_id=?, last_status='queued' WHERE id=?",
                           {db::Value(svc.clock().now()), db::Value(*rid), db::Value(s["id"].str())});
    return *rid;
}

// tick(now): fire due schedules once (missed times are counted, never caught up).
std::int64_t tick_schedules(RunManager& m, app::Services& svc, double now) {
    std::int64_t fired = 0;
    const double grace = std::max(2 * m.limits().tick, 120.0);
    const Json due = rows_json(svc.db().query("SELECT * FROM runs_schedules WHERE enabled=1 AND next_run IS NOT NULL AND next_run<=?",
                                              {db::Value(now)}));
    for (const auto& s : due.items()) {
        auto parsed = parse_schedule(s["schedule"].str());
        std::optional<TickDecision> d;
        if (parsed) {
            auto r = decide(s["next_run"].is_number() ? std::optional<double>(s["next_run"].double_or(0)) : std::nullopt,
                            s["created"].double_or(0), s["tz"].str(), *parsed, now, grace);
            if (r) d = *r;
        }
        if (!d) {
            svc.log().write(app::LogLevel::error, "astrala.features.runs", std::format("schedule {} failed", s["id"].str()));
            (void)svc.db().execute("UPDATE runs_schedules SET enabled=0, last_status='error' WHERE id=?", {db::Value(s["id"].str())});
            continue;
        }
        std::int64_t missed = d->missed;
        // The owner's CURRENT account: a disabled or deleted account's schedules do not fire.
        if (d->fire && principal_for(svc, s["user_id"].str())) {
            if (!fire_schedule(m, svc, s)) ++missed;   // previous run still busy: this time is skipped
            else ++fired;
        }
        (void)svc.db().execute("UPDATE runs_schedules SET next_run=?, missed=missed+? WHERE id=?",
                               {d->next_run ? db::Value(*d->next_run) : db::Value(), db::Value(static_cast<long long>(missed)),
                                db::Value(s["id"].str())});
    }
    return fired;
}

// _on_finish: the schedule's last status, and the tokens of a key-started run booked on its key.
void on_run_finished(app::Services& svc, const Json& row) {
    if (!row.is_object()) return;
    if (row["schedule_id"].truthy())
        (void)svc.db().execute("UPDATE runs_schedules SET last_status=? WHERE id=? AND last_run_id=?",
                               {to_value(row["status"]), db::Value(row["schedule_id"].str()), db::Value(row["id"].str())});
    const Json spec = parse_or(row["spec"].truthy() ? row["spec"].str() : std::string("{}"), Json::object());
    if (!spec["key_id"].truthy()) return;
    const double now = svc.clock().now();
    const std::int64_t pt = row["prompt_tokens"].int_or(0), ot = row["output_tokens"].int_or(0);
    const double t0 = row["started"].truthy() ? row["started"].double_or(now) : row["created"].double_or(now);
    std::string error = row["error"].truthy() ? py_str(row["error"]) : std::string();
    if (error.size() > 200) error.resize(200);
    db::NamedParams r{{"ts", db::Value(now)},
                      {"user_id", to_value(row["user_id"])},
                      {"key_id", db::Value(spec["key_id"].str())},
                      {"surface", db::Value(std::string("runs"))},
                      {"method", db::Value(std::string("POST"))},
                      {"path", db::Value(std::string("/api/runs"))},
                      {"model", to_value(row["model"])},
                      {"status", db::Value(row["status"] == Json("done") ? 200 : 500)},
                      {"prompt_tokens", db::Value(static_cast<long long>(pt))},
                      {"output_tokens", db::Value(static_cast<long long>(ot))},
                      {"duration_ms", db::Value(static_cast<long long>(std::max(now - t0, 0.0) * 1000))},
                      {"stream", db::Value(0)},
                      {"error", error.empty() ? db::Value() : db::Value(error)},
                      {"user_agent", db::Value()}};
    if (auto ins = svc.db().insert("api_requests", r); !ins) {
        svc.log().write(app::LogLevel::error, "astrala.features.runs", "could not book a run on its API key");
        return;   // Python: the exception skips the key's counters too
    }
    // svc.auth.users.count_api_key_use(key_id, pt + ot): the sign-in package is the one writer of api_keys. Without
    // it in the build there are no API keys (nothing to count).
#if defined(ASTRALA_RUNS_WITH_AUTH)
    if (auto core = svc.find<feat_auth::AuthCore>()) {
        if (auto st = core->users().count_api_key_use(spec["key_id"].str(), pt + ot); !st)
            svc.log().write(app::LogLevel::error, "astrala.features.runs", "could not book a run on its API key");
    }
#endif
}


namespace {
// ---- GET /api/runs/{id}/events

std::string event_json(const Json& ev) { return python_json_dumps(ev, PythonDumpOptions{.ensure_ascii = false}); }
std::string end_json(const Json& row) { return python_json_dumps(Json::object({{"type", "end"}, {"status", row["status"]}})); }

// One frame: "id: <seq>" first, then the data (no id for live-only events, as Python).
app::Event frame_event(std::optional<std::int64_t> seq, const Json& ev) {
    return app::sse_raw_event(event_json(ev), {}, seq ? std::to_string(*seq) : std::string());
}

// features/runs.run_events gen(): stored events after `last`, then live ones as they happen (subscribed before the
// stored ones are read, so nothing falls between; repeats are skipped by seq), ": keep-alive" after 15 s of silence,
// then whatever was stored meanwhile and {"type": "end", "status": ...}. Runs on its own registry thread: a slow
// client only ever blocks this thread; the run itself appends to a bounded queue (Watch) and never waits.
HandlerResult live_events(Ctx& c, const std::string& rid, std::int64_t start) {
    std::shared_ptr<RunManager> m = c.keep;
    app::RunSpec spec;
    spec.owner = c.p;
    spec.kind = "run-events";
    spec.body = [m, rid, start](const app::EmitFn& emit, std::stop_token stop) -> Status {
        std::int64_t last = start;
        auto send_stored = [&]() -> bool {
            while (true) {
                auto page = m->events_after(rid, last);
                if (page.empty()) return true;
                for (auto& [seq, ev] : page) {
                    last = seq;
                    if (!emit(frame_event(seq, ev))) return false;
                }
                if (page.size() < kEventsPage) return true;
            }
        };
        std::shared_ptr<Watch> w = m->subscribe(rid);
        struct Detach {
            RunManager& m;
            const std::string& rid;
            std::shared_ptr<Watch>& w;
            ~Detach() {
                if (w) m.unsubscribe(rid, w);
            }
        } detach{*m, rid, w};
        if (!send_stored()) return {};
        while (w && !stop.stop_requested()) {
            Pulled p = m->pull(w, kKeepAlive, stop);
            if (stop.stop_requested()) return {};
            if (p.idle) {
                if (!emit(app::sse_comment_event("keep-alive"))) return {};
                continue;
            }
            for (auto& [seq, ev] : p.items) {
                if (seq && *seq <= last) continue;
                if (seq) last = *seq;
                if (!emit(frame_event(seq, ev))) return {};
            }
            if (p.lagged && !send_stored()) return {};
            if (p.ended) break;
        }
        if (stop.stop_requested() || !send_stored()) return {};
        (void)emit(app::sse_raw_event(end_json(m->row(rid))));
        return {};
    };
    auto handle = c.svc.runs().start(std::move(spec));
    if (!handle) return std::unexpected(app::to_http_error(handle.error()));
    app::StreamReply reply;
    reply.run = std::move(*handle);
    reply.raw = true;
    return Reply(std::move(reply));
}

}   // namespace

// ---- RunsApi (astrala/feat_runs/runs.hpp): features/runs.start_api, selftools._background_run, my_run.
namespace {
Error http_to_error(const HttpError& e) {
    const std::string msg = e.detail.is_string() ? e.detail.str() : python_json_dumps(e.detail);
    const char* code = e.status == 404 ? "not_found" : e.status == 403 ? "forbidden" : e.status == 429 ? "limit" : "invalid";
    return Error{code, msg, e.status};
}
Error unavailable() { return Error{"unavailable", "Background runs are not available.", 503}; }

// The caller for the schedule operations: what the route helpers read from a request (svc, m, p).
struct Who {
    app::Services& svc;
    RunManager& m;
    app::Principal p;
};

class RunsApiImpl final : public RunsApi {
public:
    RunsApiImpl(std::shared_ptr<RunsState> st, app::Services& svc) : st_(std::move(st)), svc_(svc) {}

    Result<std::string> start_api(std::string_view user, const Json& spec) override {
        auto m = st_->manager();
        if (!m) return std::unexpected(unavailable());
        auto p = principal_for(svc_, user);
        if (!p) return fail("invalid", "Unknown or disabled account.", 400);
        auto s = clean_spec(spec, false);
        if (!s) return fail("invalid", s.error().message, 400);
        if (auto v = validate_spec(svc_, *p, *s); !v) return std::unexpected(http_to_error(v.error()));
        StartOptions o;
        o.kind = "api";
        return m->start(p->id, *s, o);
    }

    bool session_busy(std::string_view session_id) override {
        auto m = st_->manager();
        return m && !session_id.empty() && m->session_busy(session_id);
    }

    Result<Json> status(std::string_view user, std::string_view run_id) override {
        auto m = st_->manager();
        if (!m) return std::unexpected(unavailable());
        Json r = m->row(run_id, user);
        if (r.is_null()) return fail("not_found", "No such run", 404);
        return public_run(r, true);
    }

    Result<bool> cancel(std::string_view user, std::string_view run_id) override {
        auto m = st_->manager();
        if (!m) return std::unexpected(unavailable());
        if (m->row(run_id, user).is_null()) return fail("not_found", "No such run", 404);
        return m->cancel(run_id);
    }

    Result<Json> schedule_list(std::string_view user) override {
        return with(user, [](Who& w) -> std::expected<Json, HttpError> { return sched_list(w); });
    }
    Result<Json> schedule_create(std::string_view user, const Json& body) override {
        if (!body.is_object()) return fail("invalid", "Send a JSON object.", 422);
        return with(user, [&](Who& w) { return sched_create(w, body); });
    }
    Result<Json> schedule_update(std::string_view user, std::string_view schedule_id, const Json& body) override {
        if (!body.is_object()) return fail("invalid", "Send a JSON object.", 422);
        return with(user, [&](Who& w) { return sched_update(w, schedule_id, body); });
    }
    Status schedule_delete(std::string_view user, std::string_view schedule_id) override {
        auto r = with(user, [&](Who& w) -> std::expected<Json, HttpError> {
            if (auto d = sched_delete(w, schedule_id); !d) return std::unexpected(d.error());
            return Json(true);
        });
        if (!r) return std::unexpected(r.error());
        return {};
    }
    Result<std::string> schedule_run(std::string_view user, std::string_view schedule_id) override {
        auto r = with(user, [&](Who& w) -> std::expected<Json, HttpError> {
            auto rid = sched_run_now(w, schedule_id);
            if (!rid) return std::unexpected(rid.error());
            return Json(*rid);
        });
        if (!r) return std::unexpected(r.error());
        return r->str();
    }

private:
    // Runs `fn` as account `user` (its CURRENT role; 400 when disabled or gone; 503 when runs are not running).
    template <class F>
    Result<Json> with(std::string_view user, F&& fn) {
        auto m = st_->manager();
        if (!m) return std::unexpected(unavailable());
        auto p = principal_for(svc_, user);
        if (!p) return fail("invalid", "Unknown or disabled account.", 400);
        Who w{svc_, *m, *p};
        auto r = fn(w);
        if (!r) return std::unexpected(http_to_error(r.error()));
        return std::move(*r);
    }

    std::shared_ptr<RunsState> st_;
    app::Services& svc_;
};
}   // namespace

std::shared_ptr<RunsApi> make_runs_api(std::shared_ptr<RunsState> st, app::Services& svc) {
    return std::make_shared<RunsApiImpl>(std::move(st), svc);
}

Status install_runs_routes(app::Routes& routes, const std::shared_ptr<RunsState>& st) {
    using std::unexpected;
    auto add = [&](app::MethodSet m, std::string_view path, auto fn, app::RouteOptions o = {}) -> Status {
        return routes.add(m, path, [st, fn](Context& ctx) -> HandlerResult {
            auto c = enter(st, ctx);
            if (!c) return unexpected(c.error());
            return fn(*c);
        }, o);
    };
    const auto GET = app::methods(app::Method::get), POST = app::methods(app::Method::post), PUT = app::methods(app::Method::put),
               DEL = app::methods(app::Method::del);

    // ------------------------------------------------------------ runs
    if (auto s = add(GET, "/api/runs", [](Ctx& c) -> HandlerResult {
            std::string where = "user_id=?";
            db::Params args{db::Value(c.p.id)};
            if (auto status = c.ctx.query("status"); status && !status->empty()) {
                std::vector<std::string> sts;
                for (auto x : text::split(*status, ",")) {
                    if (x == "queued" || x == "running" || x == "waiting" || x == "done" || x == "failed" || x == "cancelled")
                        sts.emplace_back(x);
                }
                if (!sts.empty()) {
                    where += " AND status IN (";
                    for (std::size_t i = 0; i < sts.size(); ++i) {
                        where += i ? ",?" : "?";
                        args.emplace_back(sts[i]);
                    }
                    where += ")";
                }
            }
            for (std::string_view col : {"agent_id", "kind", "schedule_id", "batch_id"}) {
                if (auto v = c.ctx.query(col); v && !v->empty()) {
                    where += std::format(" AND {}=?", col);
                    args.emplace_back(std::string(*v));
                }
            }
            auto since = c.ctx.query_float("since");
            if (!since) return unexpected(since.error());
            auto until = c.ctx.query_float("until");
            if (!until) return unexpected(until.error());
            auto limit = c.ctx.query_int("limit");
            if (!limit) return unexpected(limit.error());
            auto offset = c.ctx.query_int("offset");
            if (!offset) return unexpected(offset.error());
            if (*since && **since != 0) {
                where += " AND created>=?";
                args.emplace_back(**since);
            }
            if (*until && **until != 0) {
                where += " AND created<?";
                args.emplace_back(**until);
            }
            if (auto q = c.ctx.query("q"); q && !py_strip(*q).empty()) {
                where += " AND (title LIKE ? ESCAPE '\\' OR summary LIKE ? ESCAPE '\\')";
                std::string pat = "%";
                std::size_t n = 0;
                for (std::size_t i = 0; i < py_strip(*q).size(); ++i) {
                    const char ch = py_strip(*q)[i];
                    if ((static_cast<unsigned char>(ch) & 0xc0) != 0x80 && ++n > 200) break;
                    if (ch == '\\' || ch == '%' || ch == '_') pat.push_back('\\');
                    pat.push_back(ch);
                }
                pat += "%";
                args.emplace_back(pat);
                args.emplace_back(pat);
            }
            const std::int64_t lim = std::clamp<std::int64_t>(limit->value_or(50), 1, 200);
            const std::int64_t off = std::max<std::int64_t>(offset->value_or(0), 0);
            db::Params page = args;
            page.emplace_back(static_cast<long long>(lim));
            page.emplace_back(static_cast<long long>(off));
            const Json rows = rows_json(c.svc.db().query("SELECT * FROM runs_runs WHERE " + where + " ORDER BY created DESC LIMIT ? OFFSET ?", page));
            auto total = c.svc.db().one("SELECT COUNT(*) n FROM runs_runs WHERE " + where, args);
            Json counts = Json::object();
            for (const auto& r : rows_json(c.svc.db().query("SELECT status, COUNT(*) n FROM runs_runs WHERE user_id=? GROUP BY status",
                                                            {db::Value(c.p.id)}))
                                     .items())
                counts.set(r["status"].str(), r["n"]);
            Json list = Json::array();
            for (const auto& r : rows.items()) list.push_back(public_run(r, false));
            return json(Json::object({{"runs", std::move(list)}, {"total", (total && *total) ? (*total)->int_or("n", 0) : 0},
                                      {"counts", std::move(counts)}}));
        }); !s) return s;

    if (auto s = add(POST, "/api/runs", [](Ctx& c) -> HandlerResult {
            auto body = c.ctx.json_object();
            if (!body) return unexpected(body.error());
            auto spec = clean(*body);
            if (!spec) return unexpected(spec.error());
            auto k = for_key(c, std::move(*spec));
            if (!k) return unexpected(k.error());
            if (auto q = check_queue(c); !q) return unexpected(q.error());
            StartOptions o;
            o.kind = (*body)["source"] == Json("cli") ? "cli" : "run";
            auto rid = start_for(c, *k, o);
            if (!rid) return unexpected(rid.error());
            return json(Json::object({{"id", *rid}, {"run", public_run(c.m.row(*rid), false)}}));
        }); !s) return s;

    if (auto s = add(GET, "/api/runs/inbox", [](Ctx& c) -> HandlerResult {
            const Json rows = c.m.pending_for(c.p.id);
            Json out = Json::array();
            for (const auto& x : rows.items()) {
                Json a = x;
                Json t = one_json(c.svc, "SELECT title FROM runs_runs WHERE id=?", {db::Value(x["run_id"].str())});
                a.set("title", t["title"]);
                out.push_back(std::move(a));
            }
            return json(Json::object({{"approvals", std::move(out)}}));
        }); !s) return s;

    if (auto s = add(GET, "/api/runs/updates", [](Ctx& c) -> HandlerResult {
            auto since = c.ctx.query_float("since");
            if (!since) return unexpected(since.error());
            const Json fin = rows_json(c.svc.db().query("SELECT * FROM runs_runs WHERE user_id=? AND finished>? ORDER BY finished LIMIT 50",
                                                        {db::Value(c.p.id), db::Value(since->value_or(0))}));
            auto active = c.svc.db().one("SELECT COUNT(*) n FROM runs_runs WHERE user_id=? AND status IN ('queued','running','waiting')",
                                         {db::Value(c.p.id)});
            Json list = Json::array();
            for (const auto& r : fin.items()) list.push_back(public_run(r, false));
            return json(Json::object({{"finished", std::move(list)},
                                      {"active", (active && *active) ? (*active)->int_or("n", 0) : 0},
                                      {"pending", static_cast<std::int64_t>(c.m.pending_for(c.p.id).size())},
                                      {"now", c.svc.clock().now()}}));
        }); !s) return s;

    if (auto s = add(GET, "/api/runs/limits", [](Ctx& c) -> HandlerResult {
            const auto& l = c.m.limits();
            return json(Json::object({{"per_user", l.per_user}, {"global", l.global}, {"approval_timeout", l.approval_timeout},
                                      {"min_interval", l.min_interval}, {"max_schedules", l.max_schedules}, {"tz", local_tz_name()}}));
        }); !s) return s;

    // ------------------------------------------------------------ batches
    if (auto s = add(POST, "/api/runs/batch", [](Ctx& c) -> HandlerResult {
            auto bodyr = c.ctx.json_object();
            if (!bodyr) return unexpected(bodyr.error());
            const Json& body = *bodyr;
            Json base = Json::object();
            for (const auto& [k, v] : body.members()) {
                if (k != "prompts" && k != "template" && k != "inputs" && k != "files" && k != "prompt" && k != "session_id") base.set(k, v);
            }
            std::vector<std::pair<std::string, Json>> items;
            std::vector<std::string> columns;
            if (!body["prompts"].is_null()) {
                const Json& ps = body["prompts"];
                bool ok = ps.is_array() && ps.size() > 0;
                for (const auto& x : ps.items()) ok = ok && x.is_string() && !py_strip(x.str()).empty();
                if (!ok) return err(400, "prompts must be a list of non-empty strings.");
                for (const auto& x : ps.items()) items.emplace_back(x.str(), Json::object({{"prompt", x}}));
                columns = {"prompt"};
            } else {
                const Json& tmpl = body["template"];
                if (!tmpl.is_string() || py_strip(tmpl.str()).empty()) return err(400, "Send prompts, or a template with inputs or files.");
                if (!body["inputs"].is_null()) {
                    const Json inp = body["inputs"].is_object() ? body["inputs"] : Json::object();
                    auto parsed = parse_inputs(inp["text"], inp["format"].truthy() ? py_str(inp["format"]) : std::string("csv"));
                    if (!parsed) return err(400, parsed.error().message);
                    columns = parsed->columns;
                    for (const auto& r : parsed->rows) items.emplace_back(fill_template(tmpl.str(), r), r);
                } else if (!body["files"].is_null()) {
                    if (via_key(c)) return err(403, "A run started with an API key cannot read files on the server.");
                    const Json& files = body["files"];
                    bool ok = files.is_array() && files.size() > 0;
                    for (const auto& f : files.items()) ok = ok && f.is_string() && !py_strip(f.str()).empty() && code_points(f.str()) < 4096;
                    if (!ok) return err(400, "files must be a list of paths.");
                    if (!may_use_host(c.svc, c.p)) return err(403, "Only accounts that may use tools on the server can run over files.");
                    columns = {"file"};
                    for (const auto& f : files.items()) {
                        const std::string path(py_strip(f.str()));
                        Json row = Json::object({{"file", path}});
                        std::string t = tmpl.str().find("{{") != std::string::npos ? fill_template(tmpl.str(), row)
                                                                                    : tmpl.str() + "\n\nFile: @" + path;
                        items.emplace_back(std::move(t), std::move(row));
                    }
                } else {
                    return err(400, "A template needs inputs or files.");
                }
            }
            if (items.size() > kMaxBatchInputs) return err(400, "At most 500 items per batch.");
            std::vector<Json> specs;
            for (const auto& [t, _] : items) {
                Json b = base;
                b.set("prompt", t);
                auto sp = clean(b);
                if (!sp) return unexpected(sp.error());
                specs.push_back(std::move(*sp));
            }
            auto first = for_key(c, specs[0]);   // one model, one mode, one cwd for the batch
            if (!first) return unexpected(first.error());
            specs[0] = std::move(*first);
            if (via_key(c)) {
                for (std::size_t i = 1; i < specs.size(); ++i) specs[i].set("key_id", c.key["id"]);
            }
            if (auto q = check_queue(c, static_cast<std::int64_t>(specs.size())); !q) return unexpected(q.error());
            if (auto v = validate_for(c, specs[0]); !v) return unexpected(v.error());
            const std::string bid = ids::uuid4_hex();
            std::string title(py_strip(body["title"].truthy() ? py_str(body["title"]) : std::string()));
            {
                std::size_t n = 0, i = 0;
                for (; i < title.size(); ++i) {
                    if ((static_cast<unsigned char>(title[i]) & 0xc0) != 0x80) {
                        if (n == 120) break;
                        ++n;
                    }
                }
                title.resize(i);
            }
            if (title.empty()) title = std::format("Batch of {}", specs.size());
            Json colsj = Json::array(), inputs = Json::array();
            for (const auto& col : columns) colsj.push_back(col);
            for (const auto& [_, r] : items) inputs.push_back(r);
            if (auto ins = c.svc.db().insert("runs_batches", db::NamedParams{{"id", db::Value(bid)},
                                                                              {"user_id", db::Value(c.p.id)},
                                                                              {"title", db::Value(title)},
                                                                              {"created", db::Value(c.svc.clock().now())},
                                                                              {"total", db::Value(static_cast<long long>(specs.size()))},
                                                                              {"columns", db::Value(python_json_dumps(colsj))},
                                                                              {"inputs", db::Value(python_json_dumps(inputs))}});
                !ins)
                return unexpected(app::to_http_error(ins.error()));
            Json ids = Json::array();
            for (std::size_t i = 0; i < specs.size(); ++i) {
                StartOptions o;
                o.kind = "batch";
                o.title = std::format("{} #{}", title, i + 1);
                o.batch_id = bid;
                o.batch_index = static_cast<std::int64_t>(i);
                auto rid = c.m.start(c.p.id, specs[i], o);
                if (!rid) return unexpected(app::to_http_error(rid.error()));
                ids.push_back(*rid);
            }
            return json(Json::object({{"batch_id", bid}, {"runs", std::move(ids)}}));
        }, app::RouteOptions{.stream = false, .max_body = 4u << 20}); !s) return s;

    if (auto s = add(GET, "/api/runs/batches/{bid}", [](Ctx& c) -> HandlerResult {
            auto b = my_batch(c, c.ctx.path_param("bid"));
            if (!b) return unexpected(b.error());
            auto [cols, rows] = batch_rows(c, *b);
            Json colsj = Json::array();
            for (const auto& x : cols) colsj.push_back(x);
            return json(Json::object({{"id", (*b)["id"]}, {"title", (*b)["title"]}, {"created", (*b)["created"]}, {"total", (*b)["total"]},
                                      {"columns", std::move(colsj)}, {"rows", std::move(rows)}}));
        }); !s) return s;

    if (auto s = add(GET, "/api/runs/batches/{bid}/export", [](Ctx& c) -> HandlerResult {
            const std::string bid(c.ctx.path_param("bid"));
            auto b = my_batch(c, bid);
            if (!b) return unexpected(b.error());
            auto [cols, rows] = batch_rows(c, *b);
            const std::string short_id = bid.substr(0, std::min<std::size_t>(8, bid.size()));
            if (c.ctx.query("format").value_or("csv") == "json")
                return Reply(app::download_reply(python_json_dumps(rows, PythonDumpOptions{.ensure_ascii = false, .indent = 1}),
                                                 "application/json", std::format("batch-{}.json", short_id)));
            std::vector<std::string> names{"index"};
            for (const auto& col : cols) names.push_back(col);
            for (std::string_view n : {"status", "result", "error", "run_id"}) names.emplace_back(n);
            std::vector<std::string> head;
            for (const auto& n : names) head.push_back(csv_safe(n));
            std::string out = csv_row(head);
            for (const auto& r : rows.items()) {
                std::vector<std::string> cells;
                for (const auto& n : names) {
                    const Json& v = r[n];
                    cells.push_back(v.is_string() ? csv_safe(v.str()) : py_str(v));
                }
                out += csv_row(cells);
            }
            return Reply(app::download_reply(std::move(out), "text/csv; charset=utf-8", std::format("batch-{}.csv", short_id)));
        }); !s) return s;

    // ------------------------------------------------------------ schedules
    if (auto s = add(GET, "/api/runs/schedules", [](Ctx& c) -> HandlerResult { return json(sched_list(c)); }); !s) return s;

    if (auto s = add(POST, "/api/runs/schedules/preview", [](Ctx& c) -> HandlerResult {
            auto body = c.ctx.json_object();
            if (!body) return unexpected(body.error());
            const std::string tz = (*body)["tz"].truthy() ? py_str((*body)["tz"]) : local_tz_name();
            auto parsed = parse_schedule((*body)["schedule"].truthy() ? py_str((*body)["schedule"]) : std::string());
            if (!parsed) return err(400, parsed.error().message);
            if (auto z = check_zone(tz); !z) return err(400, z.error().message);
            const double now = c.svc.clock().now();
            std::optional<double> anchor;
            if (parsed->kind == Schedule::Kind::interval) anchor = now;
            double t = now;
            Json next = Json::array();
            for (int i = 0; i < 5; ++i) {
                auto n = next_run(*parsed, t, tz, anchor);
                if (!n) return err(500, "Internal Server Error");
                if (!*n) break;
                t = **n;
                next.push_back(t);
            }
            auto gap = min_gap(*parsed, tz, now);
            return json(Json::object({{"describe", describe(*parsed)}, {"next", std::move(next)}, {"tz", tz},
                                      {"too_frequent", gap && *gap < c.m.limits().min_interval}}));
        }); !s) return s;

    if (auto s = add(POST, "/api/runs/schedules", [](Ctx& c) -> HandlerResult {
            auto body = c.ctx.json_object();
            if (!body) return unexpected(body.error());
            auto r = sched_create(c, *body);
            if (!r) return unexpected(r.error());
            return json(std::move(*r));
        }); !s) return s;

    if (auto s = add(PUT, "/api/runs/schedules/{sid}", [](Ctx& c) -> HandlerResult {
            auto body = c.ctx.json_object();
            if (!body) return unexpected(body.error());
            auto r = sched_update(c, c.ctx.path_param("sid"), *body);
            if (!r) return unexpected(r.error());
            return json(std::move(*r));
        }); !s) return s;

    if (auto s = add(DEL, "/api/runs/schedules/{sid}", [](Ctx& c) -> HandlerResult {
            if (auto r = sched_delete(c, c.ctx.path_param("sid")); !r) return unexpected(r.error());
            return json(Json::object({{"ok", true}}));
        }); !s) return s;

    if (auto s = add(POST, "/api/runs/schedules/{sid}/run", [](Ctx& c) -> HandlerResult {
            auto rid = sched_run_now(c, c.ctx.path_param("sid"));
            if (!rid) return unexpected(rid.error());
            return json(Json::object({{"id", *rid}}));
        }); !s) return s;

    if (auto s = add(GET, "/api/runs/schedules/{sid}/history", [](Ctx& c) -> HandlerResult {
            const std::string sid(c.ctx.path_param("sid"));
            if (auto o = my_sched(c, sid); !o) return unexpected(o.error());
            auto limit = c.ctx.query_int("limit");
            if (!limit) return unexpected(limit.error());
            const auto lim = std::clamp<std::int64_t>(limit->value_or(20), 1, 100);
            Json list = Json::array();
            for (const auto& r : rows_json(c.svc.db().query("SELECT * FROM runs_runs WHERE schedule_id=? AND user_id=? ORDER BY created DESC LIMIT ?",
                                                            {db::Value(sid), db::Value(c.p.id), db::Value(static_cast<long long>(lim))}))
                                     .items())
                list.push_back(public_run(r, false));
            return json(Json::object({{"runs", std::move(list)}}));
        }); !s) return s;

    // ------------------------------------------------------------ one run
    if (auto s = add(GET, "/api/runs/{rid}", [](Ctx& c) -> HandlerResult {
            auto r = my_run(c, c.ctx.path_param("rid"));
            if (!r) return unexpected(r.error());
            return json(public_run(*r, true));
        }); !s) return s;

    if (auto s = add(DEL, "/api/runs/{rid}", [](Ctx& c) -> HandlerResult {
            const std::string rid(c.ctx.path_param("rid"));
            auto r = my_run(c, rid);
            if (!r) return unexpected(r.error());
            const auto& st = (*r)["status"].str();
            if (st == "queued" || st == "running" || st == "waiting") return err(409, "Cancel the run first.");
            (void)c.svc.db().execute("DELETE FROM runs_events WHERE run_id=?", {db::Value(rid)});
            (void)c.svc.db().execute("DELETE FROM runs_runs WHERE id=?", {db::Value(rid)});
            return json(Json::object({{"ok", true}}));
        }); !s) return s;

    if (auto s = add(POST, "/api/runs/{rid}/cancel", [](Ctx& c) -> HandlerResult {
            const std::string rid(c.ctx.path_param("rid"));
            if (auto r = my_run(c, rid); !r) return unexpected(r.error());
            return json(Json::object({{"ok", c.m.cancel(rid)}}));
        }); !s) return s;

    if (auto s = add(POST, "/api/runs/{rid}/retry", [](Ctx& c) -> HandlerResult {
            const std::string rid(c.ctx.path_param("rid"));
            auto r = my_run(c, rid);
            if (!r) return unexpected(r.error());
            const auto& st = (*r)["status"].str();
            if (st == "queued" || st == "running" || st == "waiting") return err(409, "The run is still in progress.");
            if (auto q = check_queue(c); !q) return unexpected(q.error());
            auto spec = for_key(c, parse_or((*r)["spec"].str(), Json::object()));
            if (!spec) return unexpected(spec.error());
            StartOptions o;
            o.kind = (*r)["kind"] == Json("batch") ? std::string("run") : (*r)["kind"].str();
            o.title = (*r)["title"].str();
            o.retry_of = rid;
            auto nid = start_for(c, *spec, o);
            if (!nid) return unexpected(nid.error());
            return json(Json::object({{"id", *nid}}));
        }); !s) return s;

    if (auto s = add(POST, "/api/runs/{rid}/approve", [](Ctx& c) -> HandlerResult {
            auto body = c.ctx.json_object();
            if (!body) return unexpected(body.error());
            const std::string rid(c.ctx.path_param("rid"));
            if (auto r = my_run(c, rid); !r) return unexpected(r.error());
            const Json& d = (*body)["decision"];
            const std::string decision = d.is_string() && (d.str() == "allow" || d.str() == "always" || d.str() == "deny") ? d.str() : "deny";
            const std::string call = (*body)["call_id"].truthy() ? py_str((*body)["call_id"]) : std::string();
            if (!c.m.approve(rid, call, decision)) return err(409, "This run is not waiting for that approval any more.");
            return json(Json::object({{"ok", true}}));
        }); !s) return s;

    if (auto s = add(GET, "/api/runs/{rid}/events", [](Ctx& c) -> HandlerResult {
            const std::string rid(c.ctx.path_param("rid"));
            if (auto r = my_run(c, rid); !r) return unexpected(r.error());
            auto after = c.ctx.query_int("after");
            if (!after) return unexpected(after.error());
            return live_events(c, rid, app::resume_after(c.ctx, after->value_or(0)));
        }, app::RouteOptions{.stream = true}); !s) return s;
    return {};
}

}   // namespace astrala::feat_runs
