// Python matched: astrala/features/insights.py (_scope, _admin, _tz, _role_scope, _alert_row, check_alerts, report_due,
// sample_memory, persist_events, _loop, startup, maintenance, install: every /api/insights route).
// The model manager's log and counts come from the provider package's header-only feat_providers::SchedulerView
// (events(), queued(), generating()) when it is in the build; without it there is no log and the core status is used.
#include <algorithm>
#include <cmath>
#include <format>
#include <mutex>

#include "astrala/app/errors.hpp"
#include "astrala/app/feature.hpp"
#include "astrala/base/ids.hpp"
#include "astrala/db/json.hpp"
#include "astrala/feat_providers/scheduler.hpp"
#include "insights.hpp"
#include "routes.hpp"
#include "spec.hpp"

namespace astrala::feat_runs {

class InsightsState {
public:
    std::mutex mu;
    double last_sample = 0;
    double last_check = 0;
    std::optional<double> last_event;   // STATE["last_event"]: newest model event already copied
};

namespace {

namespace I = insights;
using app::Context;
using app::HandlerResult;
using app::http_error;
using app::HttpError;
using app::JsonReply;
using app::Reply;

constexpr std::string_view kPrefsKey = "insights.prefs.";
constexpr std::string_view kReportKey = "insights.reports";
constexpr std::string_view kReportState = "insights.reports_state";

HandlerResult json(Json body) { return Reply(JsonReply{std::move(body), 200, {}}); }
std::unexpected<HttpError> err(int status, std::string message) { return std::unexpected(http_error(status, std::move(message))); }
std::unexpected<HttpError> err_of(const Error& e) {
    return std::unexpected(http_error(e.status == 400 ? 400 : 500, e.status == 400 ? e.message : std::string("Internal Server Error")));
}

std::filesystem::path folder(app::Services& svc) { return std::filesystem::path(svc.paths().data) / "reports"; }

I::Scope scope_of(Context& ctx, std::string_view everyone) {
    if (!ctx.services().config().is_server()) return std::nullopt;
    const auto p = ctx.me();
    if (everyone == "all" && p.is_admin()) return std::nullopt;
    return p.id;
}

std::expected<void, HttpError> admin_only(Context& ctx) {
    if (ctx.services().config().is_server() && !ctx.me().is_admin()) return err(403, "Only an administrator can see this.");
    return {};
}

std::expected<int, HttpError> tz_of(Context& ctx) {
    auto v = ctx.query_int("tz");
    if (!v) return std::unexpected(v.error());
    const auto t = v->value_or(0);
    if (t < -14 * 60 || t > 14 * 60) return err(400, "tz must be minutes from UTC.");
    return static_cast<int>(t);
}

std::expected<I::Range, HttpError> range_of(Context& ctx) {
    auto s = ctx.query_float("start");
    if (!s) return std::unexpected(s.error());
    auto e = ctx.query_float("end");
    if (!e) return std::unexpected(e.error());
    I::Range r;
    if (*s && **s > 0) r.start = **s;
    if (*e && **e > 0) r.end = **e;
    r.now = ctx.services().clock().now();
    return r;
}

I::Scope role_scope(app::Services& svc, std::string_view user_id) {
    if (!svc.config().is_server()) return std::nullopt;
    if (I::has_table(svc.db(), "users")) {
        auto r = svc.db().one("SELECT role FROM users WHERE id = ?", {db::Value(std::string(user_id))});
        if (r && *r && (*r)->text_or("role", "") == "admin") return std::nullopt;
    }
    return std::string(user_id);
}

Json alert_row(const Json& r, const Json& st) {
    Json out = r;
    out.set("enabled", r["enabled"].truthy());
    const Json kinds = I::alert_kinds();
    out.set("label", kinds.contains(r["kind"].str()) ? kinds[r["kind"].str()] : r["kind"]);
    out.set("state", st.is_object() ? Json::object({{"firing", st["firing"].truthy()}, {"value", st["value"]}, {"message", st["message"]}, {"ts", st["ts"]}})
                                    : Json());
    return out;
}

Json kv(app::Services& svc, std::string_view key) {
    auto v = db::kv_get(svc.db(), key, Json());
    return v && v->truthy() ? *v : Json::object();
}

Json rows(app::Services& svc, std::string_view sql, std::vector<db::Value> p = {}) {
    Json out = Json::array();
    auto r = svc.db().query(sql, p);
    if (!r) return out;
    for (const auto& row : *r) out.push_back(db::to_json(row, db::BlobPolicy::error).value_or(Json()));
    return out;
}

Json one(app::Services& svc, std::string_view sql, std::vector<db::Value> p = {}) {
    auto r = svc.db().one(sql, p);
    if (!r || !*r) return Json();
    return db::to_json(**r, db::BlobPolicy::error).value_or(Json());
}

Json prefs_of(app::Services& svc, std::string_view uid) {
    auto p = I::clean_prefs(Json::object(), kv(svc, std::string(kPrefsKey) + std::string(uid)));
    return p ? *p : I::default_prefs();
}

db::Value to_value(const Json& v) { return db::to_value(v).value_or(db::Value()); }

}   // namespace

// check_alerts(svc, user_id, now)
Json check_alerts(app::Services& svc, const std::optional<std::string>& user_id, double now) {
    const Json as = user_id ? rows(svc, "SELECT * FROM insight_alerts WHERE enabled = 1 AND user_id = ?", {db::Value(*user_id)})
                            : rows(svc, "SELECT * FROM insight_alerts WHERE enabled = 1");
    Json out = Json::array();
    for (const auto& a : as.items()) {
        auto res = I::evaluate(svc.db(), a, role_scope(svc, a["user_id"].str()), now, svc.paths().data);
        if (!res) continue;
        (void)svc.db().execute("INSERT INTO insight_alert_state (alert_id, ts, firing, value, message) VALUES (?,?,?,?,?) "
                               "ON CONFLICT(alert_id) DO UPDATE SET ts=excluded.ts, firing=excluded.firing, value=excluded.value, message=excluded.message",
                               {db::Value(a["id"].str()), db::Value((*res)["ts"].double_or(now)), db::Value((*res)["firing"].truthy() ? 1 : 0),
                                to_value((*res)["value"]), db::Value((*res)["message"].str())});
        Json x = Json::object({{"id", a["id"]}});
        for (const auto& [k, v] : res->members()) x.set(k, v);
        out.push_back(std::move(x));
    }
    return out;
}

// report_due(svc, now)
Json report_due(app::Services& svc, double now) {
    auto sched = I::clean_report_schedule(Json::object(), kv(svc, kReportKey));
    if (!sched || (*sched)["frequency"] == Json("off")) return Json();
    const double last = kv(svc, kReportState)["last"].double_or(0);
    const double interval = (*sched)["frequency"] == Json("daily") ? 86400 : 7 * 86400;
    if (now - last < interval - 3600) return Json();
    auto r = I::write_report(svc.db(), folder(svc), (*sched)["frequency"].str(), (*sched)["format"].str(), (*sched)["keep"].int_or(14), now, std::nullopt);
    if (!r) return Json();
    (void)db::kv_set(svc.db(), kReportState, Json::object({{"last", now}, {"name", (*r)["name"]}}));
    return *r;
}

namespace {

// The models in memory and their size (manager.loaded_public(), through the status the core exposes).
Json loaded_models(app::Services& svc) {
    const Json st = svc.models().status();
    return st["loaded"].is_array() ? st["loaded"] : Json::array();
}

// features/insights.persist_events: new entries of the model manager's load / unload log (the provider package's
// header-only SchedulerView) go to insight_model_events. Without the provider package there is no log (0).
std::int64_t persist_events(app::Services& svc, InsightsState& st) {
    auto view = svc.find<feat_providers::SchedulerView>();
    if (!view) return 0;
    std::lock_guard lock(st.mu);
    if (!st.last_event || *st.last_event == 0) {
        auto row = svc.db().one("SELECT MAX(ts) AS t FROM insight_model_events");
        st.last_event = (row && *row && !(*row)->is_null("t")) ? (*row)->double_or("t", 0) : 0.0;
    }
    std::int64_t n = 0;
    const Json events = view->events();
    for (const auto& ev : events.items()) {
        const double t = ev["t"].double_or(0);
        if (t <= *st.last_event) continue;
        auto ins = svc.db().insert("insight_model_events", db::NamedParams{{"ts", db::Value(t)},
                                                                          {"action", to_value(ev["action"])},
                                                                          {"model", to_value(ev["model"])},
                                                                          {"seconds", to_value(ev["seconds"])},
                                                                          {"reason", to_value(ev["reason"])},
                                                                          {"freed_bytes", to_value(ev["freed_bytes"])},
                                                                          {"context", to_value(ev["context"])}});
        if (!ins) break;   // Python: the exception ends this pass; the next pass retries from last_event
        st.last_event = t;
        ++n;
    }
    return n;
}

// /api/insights/live: loaded, queue (non-preload waiters) and in_flight (manager.generating, a count).
Json live_models(app::Services& svc) {
    const Json st = svc.models().status();
    Json loaded = st["loaded"].is_array() ? st["loaded"] : Json::array();
    if (auto view = svc.find<feat_providers::SchedulerView>())
        return Json::object({{"loaded", std::move(loaded)}, {"queue", view->queued()}, {"in_flight", view->generating()}});
    // Without the provider package: the core's status (in_flight 1/0 when it only says whether one is generating).
    return Json::object({{"loaded", std::move(loaded)},
                         {"queue", st["queue"].int_or(0)},
                         {"in_flight", st["in_flight"].is_number() ? st["in_flight"] : Json(st["generating"].truthy() ? 1 : 0)}});
}

void sample_memory(app::Services& svc) {
    const Json mem = I::system_memory_gb(2);
    const Json sw = I::swap_gb();
    double models = 0;
    for (const auto& m : loaded_models(svc).items()) models += m["memory_gb"].double_or(0);
    (void)svc.db().insert("insight_memory", db::NamedParams{{"ts", db::Value(svc.clock().now())},
                                                            {"used_gb", to_value(mem["used_gb"])},
                                                            {"total_gb", to_value(mem["total_gb"])},
                                                            {"swap_gb", to_value(sw["used_gb"])},
                                                            {"models_gb", db::Value(models)}});
}

}   // namespace

Status insights_startup(app::Services& svc) {
    auto st = svc.find<InsightsState>();
    if (!st) return fail("unavailable", "insights: install did not run");
    {
        std::lock_guard lock(st->mu);
        st->last_check = svc.clock().now() - 540;   // first alert check a minute after start
    }
    std::weak_ptr<InsightsState> weak = st;
    svc.background().every("insights", std::chrono::seconds(5), std::chrono::seconds(5), [weak, &svc](std::stop_token) {
        auto s = weak.lock();
        if (!s) return;
        const double now = svc.clock().now();
        (void)persist_events(svc, *s);
        bool sample = false, check = false;
        {
            std::lock_guard lock(s->mu);
            if (now - s->last_sample >= 60) {
                s->last_sample = now;
                sample = true;
            }
            if (now - s->last_check >= 600) {
                s->last_check = now;
                check = true;
            }
        }
        if (sample) sample_memory(svc);
        if (check) {
            (void)check_alerts(svc, std::nullopt, now);
            (void)report_due(svc, now);
        }
    });
    return {};
}

std::int64_t insights_persist_events(app::Services& svc) {
    auto st = svc.find<InsightsState>();
    return st ? persist_events(svc, *st) : 0;
}

Json insights_maintenance(app::Services& svc) {
    const double now = svc.clock().now();
    Json out = Json::object({{"purged", I::purge(svc.db(), now)}});
    out.set("alerts", static_cast<std::int64_t>(check_alerts(svc, std::nullopt, now).size()));
    out.set("report", report_due(svc, now));
    return out;
}

Status insights_install(app::Routes& routes, app::Services& svc_install) {
    if (auto p = svc_install.provide<InsightsState>(std::make_shared<InsightsState>()); !p) return p;
    using std::unexpected;
    const auto GET = app::methods(app::Method::get), POST = app::methods(app::Method::post), PUT = app::methods(app::Method::put),
               DEL = app::methods(app::Method::del);
#define ROUTE(M, PATH, ...) \
    if (auto s = routes.add(M, PATH, [](Context& ctx) -> HandlerResult __VA_ARGS__); !s) return s

    ROUTE(GET, "/api/insights/latency", {
        auto r = range_of(ctx);
        if (!r) return unexpected(r.error());
        auto tz = tz_of(ctx);
        if (!tz) return unexpected(tz.error());
        auto out = I::latency(ctx.services().db(), *r, scope_of(ctx, ctx.query("scope").value_or("")), std::string(ctx.query("agent").value_or("")),
                              std::string(ctx.query("model").value_or("")), *tz);
        if (!out) return err_of(out.error());
        return json(std::move(*out));
    });
    ROUTE(GET, "/api/insights/heatmap", {
        auto r = range_of(ctx);
        if (!r) return unexpected(r.error());
        auto tz = tz_of(ctx);
        if (!tz) return unexpected(tz.error());
        auto out = I::heatmap(ctx.services().db(), *r, scope_of(ctx, ctx.query("scope").value_or("")), *tz);
        if (!out) return err_of(out.error());
        return json(std::move(*out));
    });
    ROUTE(GET, "/api/insights/context", {
        auto r = range_of(ctx);
        if (!r) return unexpected(r.error());
        auto out = I::context_growth(ctx.services().db(), *r, scope_of(ctx, ctx.query("scope").value_or("")));
        if (!out) return err_of(out.error());
        return json(std::move(*out));
    });
    ROUTE(GET, "/api/insights/tokens", {
        const std::string dim(ctx.query("dim").value_or("model"));
        if (std::ranges::find(I::kTokenDims, dim) == std::end(I::kTokenDims)) return err(400, "dim must be one of provider, model, agent, channel, apikey");
        auto r = range_of(ctx);
        if (!r) return unexpected(r.error());
        auto out = I::tokens_by(ctx.services().db(), dim, *r, scope_of(ctx, ctx.query("scope").value_or("")));
        if (!out) return err_of(out.error());
        if (ctx.query("format").value_or("json") == "csv")
            return Reply(app::download_reply(I::to_csv((*out)["rows"], I::token_cols()), "text/csv; charset=utf-8", std::format("astrala-tokens-by-{}.csv", dim)));
        return json(std::move(*out));
    });
    ROUTE(GET, "/api/insights/quantization", {
        auto r = range_of(ctx);
        if (!r) return unexpected(r.error());
        auto out = I::quantization(ctx.services().db(), *r, scope_of(ctx, ctx.query("scope").value_or("")));
        if (!out) return err_of(out.error());
        return json(std::move(*out));
    });
    ROUTE(GET, "/api/insights/ratings", {
        auto r = range_of(ctx);
        if (!r) return unexpected(r.error());
        auto tz = tz_of(ctx);
        if (!tz) return unexpected(tz.error());
        auto out = I::ratings(ctx.services().db(), *r, scope_of(ctx, ctx.query("scope").value_or("")), *tz);
        if (!out) return err_of(out.error());
        return json(std::move(*out));
    });
    ROUTE(GET, "/api/insights/prefs", { return json(prefs_of(ctx.services(), ctx.me().id)); });
    ROUTE(PUT, "/api/insights/prefs", {
        auto body = ctx.json_object();
        if (!body) return unexpected(body.error());
        const std::string uid = ctx.me().id;
        auto p = I::clean_prefs(body->is_object() ? *body : Json::object(), prefs_of(ctx.services(), uid));
        if (!p) return err(400, p.error().message);
        (void)db::kv_set(ctx.services().db(), std::string(kPrefsKey) + uid, *p);
        return json(std::move(*p));
    });
    ROUTE(GET, "/api/insights/energy", {
        auto r = range_of(ctx);
        if (!r) return unexpected(r.error());
        auto out = I::energy_cost(ctx.services().db(), prefs_of(ctx.services(), ctx.me().id), *r, scope_of(ctx, ctx.query("scope").value_or("")));
        if (!out) return err_of(out.error());
        return json(std::move(*out));
    });
    ROUTE(GET, "/api/insights/memory", {
        if (auto a = admin_only(ctx); !a) return unexpected(a.error());
        auto r = range_of(ctx);
        if (!r) return unexpected(r.error());
        auto out = I::memory_timeline(ctx.services().db(), *r);
        if (!out) return err_of(out.error());
        return json(std::move(*out));
    });
    ROUTE(GET, "/api/insights/live", {
        if (auto a = admin_only(ctx); !a) return unexpected(a.error());
        auto& svc = ctx.services();
        const double now = svc.clock().now();
        auto rate = I::recent_rate(svc.db(), now);
        const Json lm = live_models(svc);
        return json(Json::object({{"ts", now}, {"cpu_percent", I::cpu_percent()}, {"memory", I::system_memory_gb(1)}, {"swap", I::swap_gb()},
                                  {"rate", rate ? *rate : Json()}, {"loaded", lm["loaded"]}, {"queue", lm["queue"]},
                                  {"in_flight", lm["in_flight"]}}));
    });
    ROUTE(GET, "/api/insights/admin/usage", {
        if (auto a = admin_only(ctx); !a) return unexpected(a.error());
        auto r = range_of(ctx);
        if (!r) return unexpected(r.error());
        auto data = I::admin_usage(ctx.services().db(), *r, ctx.services().config().scheduler.tokens_per_day);
        if (!data) return err_of(data.error());
        if (ctx.query("format").value_or("json") == "csv") {
            const std::string table(ctx.query("table").value_or("per_user"));
            constexpr std::string_view tables[] = {"per_user", "per_api_key", "per_published_key", "top_agents", "errors_by_model", "quotas"};
            if (std::ranges::find(tables, table) == std::end(tables)) return err(400, "Unknown table");
            const Json& rs = (*data)[table];
            std::vector<std::string> cols;
            if (rs.size() > 0) {
                for (const auto& [k, v] : rs[std::size_t{0}].members()) cols.push_back(k);
            } else {
                cols = {"key"};
            }
            return Reply(app::download_reply(I::to_csv(rs, cols), "text/csv; charset=utf-8", std::format("astrala-admin-{}.csv", table)));
        }
        return json(std::move(*data));
    });
    ROUTE(GET, "/api/insights/alerts", {
        auto& svc = ctx.services();
        const std::string uid = ctx.me().id;
        const Json as = rows(svc, "SELECT * FROM insight_alerts WHERE user_id = ? ORDER BY created", {db::Value(uid)});
        const Json sts = rows(svc, "SELECT s.* FROM insight_alert_state s JOIN insight_alerts a ON a.id = s.alert_id WHERE a.user_id = ?", {db::Value(uid)});
        Json list = Json::array();
        for (const auto& a : as.items()) {
            Json st;
            for (const auto& s : sts.items()) {
                if (s["alert_id"] == a["id"]) st = s;
            }
            list.push_back(alert_row(a, st));
        }
        Json host = Json::array();
        if (!svc.config().is_server() || ctx.me().is_admin()) host.push_back("disk_free_below");
        return json(Json::object({{"alerts", std::move(list)}, {"kinds", I::alert_kinds()}, {"host_kinds", std::move(host)},
                                  {"queue_measured", I::has_column(svc.db(), "replies", "queue_wait")}}));
    });
    ROUTE(GET, "/api/insights/alerts/active", {
        return json(Json::object({{"active", rows(ctx.services(),
                                                  "SELECT a.id, a.kind, a.model, a.threshold, s.value, s.message, s.ts FROM insight_alerts a "
                                                  "JOIN insight_alert_state s ON s.alert_id = a.id WHERE a.user_id = ? AND a.enabled = 1 AND s.firing = 1 "
                                                  "ORDER BY s.ts DESC",
                                                  {db::Value(ctx.me().id)})}}));
    });
    ROUTE(POST, "/api/insights/alerts/check", {
        return json(Json::object({{"results", check_alerts(ctx.services(), ctx.me().id, ctx.services().clock().now())}}));
    });
    ROUTE(POST, "/api/insights/alerts", {
        auto body = ctx.json_object();
        if (!body) return unexpected(body.error());
        auto a = I::clean_alert(body->is_object() ? *body : Json::object());
        if (!a) return err(400, a.error().message);
        auto& svc = ctx.services();
        const auto me = ctx.me();
        if (I::is_host_kind((*a)["kind"].str()) && svc.config().is_server() && !me.is_admin())
            return err(403, "Only an administrator can watch the server's disk.");
        if (one(svc, "SELECT COUNT(*) AS n FROM insight_alerts WHERE user_id = ?", {db::Value(me.id)})["n"].int_or(0) >= I::kMaxAlerts)
            return err(400, std::format("At most {} alerts.", I::kMaxAlerts));
        Json row = Json::object({{"id", "al_" + ids::uuid4_hex().substr(0, 12)}, {"user_id", me.id}, {"created", svc.clock().now()}});
        for (const auto& [k, v] : a->members()) row.set(k, v);
        db::NamedParams np;
        for (const auto& [k, v] : row.members()) np.emplace_back(k, to_value(v));
        if (auto ins = svc.db().insert("insight_alerts", np); !ins) return err(500, "Internal Server Error");
        return json(alert_row(row, Json()));
    });
    ROUTE(PUT, "/api/insights/alerts/{aid}", {
        auto body = ctx.json_object();
        if (!body) return unexpected(body.error());
        auto& svc = ctx.services();
        const auto me = ctx.me();
        const std::string aid(ctx.path_param("aid"));
        const Json old = one(svc, "SELECT * FROM insight_alerts WHERE id = ? AND user_id = ?", {db::Value(aid), db::Value(me.id)});
        if (old.is_null()) return err(404, "No such alert.");
        Json merged = old;
        if (body->is_object()) {
            for (const auto& [k, v] : body->members()) merged.set(k, v);
        }
        auto a = I::clean_alert(merged);
        if (!a) return err(400, a.error().message);
        if (I::is_host_kind((*a)["kind"].str()) && svc.config().is_server() && !me.is_admin())
            return err(403, "Only an administrator can watch the server's disk.");
        (void)svc.db().execute("UPDATE insight_alerts SET kind=?, model=?, threshold=?, window_hours=?, enabled=? WHERE id=? AND user_id=?",
                               {to_value((*a)["kind"]), to_value((*a)["model"]), to_value((*a)["threshold"]), to_value((*a)["window_hours"]),
                                to_value((*a)["enabled"]), db::Value(aid), to_value(old["user_id"])});
        (void)svc.db().execute("DELETE FROM insight_alert_state WHERE alert_id = ?", {db::Value(aid)});
        Json row = old;
        for (const auto& [k, v] : a->members()) row.set(k, v);
        return json(alert_row(row, Json()));
    });
    ROUTE(DEL, "/api/insights/alerts/{aid}", {
        auto& svc = ctx.services();
        const std::string uid = ctx.me().id;
        const std::string aid(ctx.path_param("aid"));
        if (one(svc, "SELECT * FROM insight_alerts WHERE id = ? AND user_id = ?", {db::Value(aid), db::Value(uid)}).is_null())
            return err(404, "No such alert.");
        (void)svc.db().execute("DELETE FROM insight_alerts WHERE id = ? AND user_id = ?", {db::Value(aid), db::Value(uid)});
        (void)svc.db().execute("DELETE FROM insight_alert_state WHERE alert_id = ?", {db::Value(aid)});
        return json(Json::object({{"ok", true}}));
    });
    ROUTE(GET, "/api/insights/reports/schedule", {
        if (auto a = admin_only(ctx); !a) return unexpected(a.error());
        auto& svc = ctx.services();
        auto s = I::clean_report_schedule(Json::object(), kv(svc, kReportKey));
        Json out = s ? *s : I::report_default();
        out.set("last", kv(svc, kReportState));
        return json(std::move(out));
    });
    ROUTE(PUT, "/api/insights/reports/schedule", {
        if (auto a = admin_only(ctx); !a) return unexpected(a.error());
        auto body = ctx.json_object();
        if (!body) return unexpected(body.error());
        auto& svc = ctx.services();
        auto s = I::clean_report_schedule(body->is_object() ? *body : Json::object(), kv(svc, kReportKey));
        if (!s) return err(400, s.error().message);
        (void)db::kv_set(svc.db(), kReportKey, *s);
        I::prune_reports(folder(svc), (*s)["keep"].int_or(14));
        return json(std::move(*s));
    });
    ROUTE(GET, "/api/insights/reports", {
        if (auto a = admin_only(ctx); !a) return unexpected(a.error());
        return json(Json::object({{"reports", I::list_reports(folder(ctx.services()))}}));
    });
    ROUTE(POST, "/api/insights/reports", {
        if (auto a = admin_only(ctx); !a) return unexpected(a.error());
        auto& svc = ctx.services();
        // `body: dict | None = None`: no body is {}, anything else must be an object (422 otherwise).
        Json body = Json::object();
        if (auto b = ctx.json_object()) {
            body = *b;
        } else if (b.error().detail[std::size_t{0}]["type"] != Json("missing")) {
            return unexpected(b.error());
        }
        auto sched = I::clean_report_schedule(Json::object(), kv(svc, kReportKey));
        const Json sj = sched ? *sched : I::report_default();
        auto fmt = I::clean_report_schedule(Json::object({{"format", body.contains("format") ? body["format"] : sj["format"]}}), Json());
        if (!fmt) return err(400, fmt.error().message);
        const int days = body["period"] == Json("weekly") ? 7 : 1;
        auto r = I::write_report(svc.db(), folder(svc), "manual", (*fmt)["format"].str(), sj["keep"].int_or(14), svc.clock().now(), days);
        if (!r) return err(500, "Internal Server Error");
        return json(std::move(*r));
    });
    ROUTE(GET, "/api/insights/reports/{name}", {
        if (auto a = admin_only(ctx); !a) return unexpected(a.error());
        auto p = I::report_path(folder(ctx.services()), ctx.path_param("name"));
        if (!p) return err(404, "No such report.");
        const std::string ext = p->extension().string();
        const std::string media = ext == ".json" ? "application/json" : ext == ".csv" ? "text/csv; charset=utf-8" : "text/markdown; charset=utf-8";
        const std::string name = p->filename().string();   // REPORT_RE: plain ASCII
        return Reply(app::RawReply{200, media, {{"Content-Disposition", std::format("attachment; filename=\"{}\"", name)}}, app::FileBody{p->string(), true}});
    });
    ROUTE(DEL, "/api/insights/reports/{name}", {
        if (auto a = admin_only(ctx); !a) return unexpected(a.error());
        auto p = I::report_path(folder(ctx.services()), ctx.path_param("name"));
        if (!p) return err(404, "No such report.");
        std::error_code ec;
        std::filesystem::remove(*p, ec);
        if (ec) return err(500, "Internal Server Error");
        return json(Json::object({{"ok", true}}));
    });
#undef ROUTE
    return {};
}

}   // namespace astrala::feat_runs
