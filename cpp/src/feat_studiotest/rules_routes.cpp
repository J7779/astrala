// WP-14 feat_studiotest: the permission-rule and audit-log routes (astrala/features/rules.py) and its maintenance.
// Audit rows are written by the agent through svc.audit(); there is no route that changes or deletes one (only the
// retention in maintenance()). Everybody reads their own rows; scope=all is for an administrator only.
#include "rules_routes.hpp"

#include <ctime>
#include <format>

#include "astrala/app/context.hpp"
#include "astrala/app/errors.hpp"
#include "astrala/db/database.hpp"
#include "astrala/db/json.hpp"
#include "astrala/feat_studiotest/rules.hpp"
#include "pytext.hpp"

namespace astrala::feat_studiotest {

using app::Context;
using app::HandlerResult;
using app::http_error;
using app::HttpError;

namespace {

constexpr std::string_view kAuditCols = "id, ts, user_id, session_id, agent_id, tool, source, arguments, decision, how, ok, duration, "
                                        "result_size, cwd";
constexpr std::array<std::string_view, 14> kAuditNames = {"id", "ts", "user_id", "session_id", "agent_id", "tool", "source",
                                                          "arguments", "decision", "how", "ok", "duration", "result_size", "cwd"};
constexpr std::int64_t kAuditPage = 50, kAuditPageMax = 500, kAuditOffsetMax = 10'000'000, kAuditExportMax = 100'000;
constexpr double kDefaultRetentionDays = 28;

HandlerResult json(Json body) { return app::Reply(app::JsonReply{std::move(body), 200, {}}); }
std::unexpected<HttpError> err(int status, std::string text) { return std::unexpected(http_error(status, std::move(text))); }
std::unexpected<HttpError> db_err(const Error& e) { return std::unexpected(app::to_http_error(e)); }

// _int(v, default, lo, hi): int(v) clamped, default when it does not parse.
std::int64_t clamp_int(std::optional<std::string_view> v, std::int64_t def, std::int64_t lo, std::int64_t hi) {
    if (!v) return def;
    auto n = py::to_int(Json(std::string(*v)));
    if (!n) return def;
    return std::max(lo, std::min(hi, *n));
}

// _audit_query: (" WHERE ...", args) for the caller; 403 for scope=all without admin.
std::expected<std::pair<std::string, std::vector<db::Value>>, HttpError> audit_query(Context& ctx) {
    const app::Principal& p = ctx.me();
    std::vector<std::string> where;
    std::vector<db::Value> args;
    if (ctx.query("scope") == std::optional<std::string_view>("all")) {
        if (!p.is_admin()) return err(403, "Only an administrator can see everybody's audit log.");
    } else {
        where.emplace_back("user_id = ?");
        args.emplace_back(p.id);
    }
    if (auto t = ctx.query("tool"); t && !t->empty()) {
        where.emplace_back("tool = ?");
        args.emplace_back(std::string(*t));
    }
    if (auto d = ctx.query("decision"); d && !d->empty()) {
        where.emplace_back("(decision = ? OR how = ?)");
        args.emplace_back(std::string(*d));
        args.emplace_back(std::string(*d));
    }
    if (auto s = ctx.query("session"); s && !s->empty()) {
        where.emplace_back("session_id = ?");
        args.emplace_back(std::string(*s));
    }
    std::string sql;
    for (std::size_t i = 0; i < where.size(); ++i) sql += (i ? " AND " : " WHERE ") + where[i];
    return std::pair{std::move(sql), std::move(args)};
}

// csv.writer cell (QUOTE_MINIMAL, "\r\n" rows) with the formula-injection prefix of features/rules.py.
std::string csv_cell(const db::Value& v, bool is_ts) {
    std::string s;
    if (v.is_null()) return s;
    if (is_ts) {
        const auto t = static_cast<std::time_t>(v.as_double().value_or(0));
        std::tm tm{};
#if ASTRALA_WINDOWS
        (void)localtime_s(&tm, &t);
#else
        localtime_r(&t, &tm);
#endif
        return std::format("{:04}-{:02}-{:02}T{:02}:{:02}:{:02}", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
    }
    if (const auto* t = v.as_text()) {
        s = *t;
        if (!s.empty() && std::string_view("=+-@\t\r").find(s[0]) != std::string_view::npos) s = "'" + s;
    } else if (v.type() == db::Type::real) {
        s = python_float_repr(*v.as_double());
    } else if (auto i = v.as_int()) {
        s = std::to_string(*i);
    }
    if (s.find_first_of(",\"\r\n") != std::string::npos) {
        std::string q = "\"";
        for (char c : s) q += c == '"' ? std::string("\"\"") : std::string(1, c);
        return q + "\"";
    }
    return s;
}

}   // namespace

Status install_rules_routes(app::Routes& r, app::Services& svc) {
    if (auto s = r.get("/api/audit", [&svc](Context& ctx) -> HandlerResult {
            auto q = audit_query(ctx);
            if (!q) return std::unexpected(q.error());
            const std::int64_t limit = clamp_int(ctx.query("limit"), kAuditPage, 1, kAuditPageMax);
            const std::int64_t offset = clamp_int(ctx.query("offset"), 0, 0, kAuditOffsetMax);
            auto args = q->second;
            args.emplace_back(limit + 1);
            args.emplace_back(offset);
            auto rows = svc.db().query(std::format("SELECT {} FROM audit_log{} ORDER BY ts DESC, id DESC LIMIT ? OFFSET ?", kAuditCols, q->first), args);
            if (!rows) return db_err(rows.error());
            const bool more = static_cast<std::int64_t>(rows->size()) > limit;
            if (more) rows->resize(static_cast<std::size_t>(limit));
            auto j = db::to_json(std::span<const db::Row>(*rows), db::BlobPolicy::null);
            if (!j) return db_err(j.error());
            return json(Json::object({{"rows", std::move(*j)}, {"more", more}, {"offset", offset}, {"limit", limit}}));
        }); !s) return s;

    if (auto s = r.get("/api/audit/export", [&svc](Context& ctx) -> HandlerResult {
            auto q = audit_query(ctx);
            if (!q) return std::unexpected(q.error());
            auto rows = svc.db().query(std::format("SELECT {} FROM audit_log{} ORDER BY ts DESC, id DESC LIMIT {}", kAuditCols, q->first, kAuditExportMax),
                                       q->second);
            if (!rows) return db_err(rows.error());
            std::string out;
            for (std::size_t i = 0; i < kAuditNames.size(); ++i) out += (i ? "," : "") + std::string(kAuditNames[i]);
            out += "\r\n";
            for (const auto& row : *rows) {
                for (std::size_t i = 0; i < kAuditNames.size(); ++i) out += (i ? "," : "") + csv_cell(row[kAuditNames[i]], i == 1);
                out += "\r\n";
            }
            return app::Reply(app::download_reply(std::move(out), "text/csv; charset=utf-8", "astrala-audit.csv"));
        }); !s) return s;

    if (auto s = r.get("/api/rules", [&svc](Context& ctx) -> HandlerResult {
            const app::Principal& p = ctx.me();
            auto rows = rules::rules_for(svc.db(), p.id);
            if (!rows) return db_err(rows.error());
            Json out = Json::array();
            for (auto rr : rows->items()) {
                rr.set("scope", rr["user_id"].string_or("") == "*" ? "global" : "account");
                out.push_back(std::move(rr));
            }
            return json(Json::object({{"rules", std::move(out)}, {"can_global", p.is_admin() && svc.config().is_server()}}));
        }); !s) return s;

    if (auto s = r.post("/api/rules", [&svc](Context& ctx) -> HandlerResult {
            const app::Principal& p = ctx.me();
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            const Json effect = (*body)["effect"], tool = (*body)["tool"], pattern = (*body)["pattern"];
            if (auto e = rules::validate(effect, tool, pattern)) return err(400, *e);
            std::string owner = p.id;
            if ((*body)["scope"] == Json("global")) {
                if (!(p.is_admin() && svc.config().is_server())) return err(403, "Only an administrator can create rules for everyone.");
                owner = "*";
            }
            auto id = rules::add_rule(svc.db(), owner, effect.str(), tool.str(), std::string(py::strip(pattern.str())), svc.clock().now());
            if (!id) return db_err(id.error());
            return json(Json::object({{"ok", true}, {"id", *id}}));
        }); !s) return s;

    if (auto s = r.del("/api/rules/{rule_id}", [&svc](Context& ctx) -> HandlerResult {
            const app::Principal& p = ctx.me();
            auto id = ctx.path_int("rule_id");
            if (!id) return std::unexpected(id.error());
            auto row = svc.db().one("SELECT id, user_id FROM permission_rules WHERE id = ?", {*id});
            if (!row) return db_err(row.error());
            const std::string owner = *row ? std::string((**row).text_or("user_id", "")) : std::string();
            if (!*row || (owner != p.id && !(owner == "*" && p.is_admin()))) return err(404, "No such rule.");
            if (owner == "*" && ctx.query("scope") != std::optional<std::string_view>("global"))
                return err(400, "This is a rule for everyone: delete it with scope=global.");
            if (auto d = svc.db().execute("DELETE FROM permission_rules WHERE id = ?", {*id}); !d) return db_err(d.error());
            return json(Json::object({{"ok", true}}));
        }); !s) return s;
    return {};
}

Json rules_maintenance(app::Services& svc) {
    const Json days = svc.settings().settings().contains("retention_days") ? svc.settings().settings()["retention_days"] : Json(kDefaultRetentionDays);
    if (!days.truthy()) return Json::object({{"audit_deleted", 0}});
    const double d = days.is_number() ? days.double_or(kDefaultRetentionDays) : static_cast<double>(py::to_int(days).value_or(0));
    auto cur = svc.db().execute("DELETE FROM audit_log WHERE ts < ?", {svc.clock().now() - d * 86400.0});
    return Json::object({{"audit_deleted", cur ? cur->rowcount : 0}});
}

}   // namespace astrala::feat_studiotest
