// Personal API keys with limits, model aliases, the request log and usage (the /api/apikeys and /api/apilog routes).
// Python matched: astrala/features/apicompat.py (_install_admin). Keys are stored, updated and counted only by
// feat_auth's Users (create_api_key, update_api_key, count_api_key_use, revoke_api_key).
#include <algorithm>
#include <format>

#include "astrala/base/clock.hpp"
#include "astrala/base/text.hpp"
#include "astrala/db/database.hpp"
#include "astrala/db/json.hpp"
#include "astrala/feat_auth/auth.hpp"
#include "apicompat_internal.hpp"

namespace astrala::feat_apicompat {

using app::Context;
using app::HandlerResult;
using app::http_error;

namespace {

constexpr std::string_view kSurfaces[] = {"openai", "anthropic", "ollama", "responses", "runs", "mcp"};   // users.API_SURFACES
constexpr std::size_t kMaxAliasCount = 50;

HandlerResult fail(const feat_auth::AuthError& e) {
    return json_reply(Json::object({{"error", e.message}, {"detail", e.message}, {"code", e.code}}), e.status);
}

std::shared_ptr<feat_auth::AuthCore> core_of(app::Services& svc) {
    return std::dynamic_pointer_cast<feat_auth::AuthCore>(svc.find<app::AuthService>());
}

HandlerResult no_keys() { return std::unexpected(http_error(503, "API keys are not available in this build.")); }

std::expected<void, app::HttpError> owner_ok(const app::Principal& p) {
    if (p.via != app::Via::session && p.via != app::Via::local)
        return std::unexpected(http_error(403, "API keys are managed from a signed-in browser session, not with a key."));
    return {};
}

std::expected<Json, app::HttpError> body_of(Context& ctx) {
    auto raw = ctx.bytes(kMaxBody);
    if (!raw) return std::unexpected(raw.error());
    auto data = Json::parse(*raw);
    if (!data) return std::unexpected(http_error(400, "The request body is not valid JSON."));
    if (!data->is_object()) return std::unexpected(http_error(400, "The request body must be a JSON object."));
    return std::move(*data);
}

Json limits_of(const Json& data) {
    Json out = Json::object();
    for (std::string_view k : {"rpm", "tokens_day", "models", "surfaces"}) {
        if (data.contains(k)) out.set(k, data[k]);
    }
    return out;
}


bool all_scope(Context& ctx, std::expected<void, app::HttpError>& refused) {
    if (ctx.query("scope").value_or("") != "all") return false;
    if (!ctx.me().is_admin()) refused = std::unexpected(http_error(403, "Only administrators can see every account."));
    return true;
}

std::expected<std::int64_t, app::HttpError> py_int(std::optional<std::string_view> v, std::int64_t fallback, std::string_view msg) {
    if (!v || v->empty()) return fallback;
    auto n = text::parse_int<std::int64_t>(text::trim(*v));
    if (!n) return std::unexpected(http_error(400, std::string(msg)));
    return *n;
}

Result<Json> rows_json(db::Database& db, std::string_view sql, const std::vector<db::Value>& args) {
    auto rows = db.query(sql, std::span<const db::Value>(args));
    if (!rows) return std::unexpected(rows.error());
    return db::to_json(std::span<const db::Row>(*rows), db::BlobPolicy::null);
}

HandlerResult internal_error() { return std::unexpected(http_error(500, "Internal Server Error")); }

// ------------------------------------------------------------------------------------------------ routes
HandlerResult keys_list(Context& ctx) {
    app::Services& svc = ctx.services();
    auto core = core_of(svc);
    if (!core) return no_keys();
    const app::Principal& p = ctx.me();
    auto keys = core->users().list_api_keys(p.id);
    if (!keys) return internal_error();
    const double since = clock::now_unix() - 86400;
    Json out = Json::array();
    for (const auto& k : keys->items()) {
        Json row = k;
        auto used = tokens_used(svc.db(), k["id"].str(), since);
        row.set("tokens_24h", used ? used->first : 0);
        out.push_back(std::move(row));
    }
    Json surfaces = Json::array();
    for (auto s : kSurfaces) surfaces.push_back(s);
    return json_reply(Json::object({{"keys", out}, {"surfaces", surfaces},
                                    {"mode", svc.config().is_server() ? "server" : "local"},
                                    {"aliases", aliases(svc)}, {"can_edit_aliases", p.is_admin()}}));
}

HandlerResult aliases_get(Context& ctx) { return json_reply(Json::object({{"aliases", aliases(ctx.services())}})); }

HandlerResult aliases_put(Context& ctx) {
    if (!ctx.me().is_admin()) return std::unexpected(http_error(403, "Only administrators can change model aliases."));
    auto data = body_of(ctx);
    if (!data) return std::unexpected(data.error());
    const Json& al = (*data)["aliases"];
    bool ok = al.is_object() && al.size() <= kMaxAliasCount;
    for (const auto& [k, v] : al.members()) {
        const std::size_t kn = text::utf8_length(k), vn = v.is_string() ? text::utf8_length(v.str()) : 0;
        ok = ok && v.is_string() && kn > 0 && kn <= 200 && vn > 0 && vn <= 300;
    }
    if (!ok) return std::unexpected(http_error(400, "aliases must map up to 50 name patterns to model ids."));
    if (!db::kv_set(ctx.services().db(), kAliasesKv, al)) return internal_error();
    return json_reply(Json::object({{"aliases", al}}));
}

HandlerResult keys_create(Context& ctx) {
    auto core = core_of(ctx.services());
    if (!core) return no_keys();
    const app::Principal& p = ctx.me();
    if (auto ok = owner_ok(p); !ok) return std::unexpected(ok.error());
    auto data = body_of(ctx);
    if (!data) return std::unexpected(data.error());
    const Json name = (*data)["name"].truthy() ? Json(py_str((*data)["name"])) : Json("");
    auto made = core->users().create_api_key(p.id, name, (*data)["expires_days"], limits_of(*data));
    if (!made) return fail(made.error());
    Json out = Json::object({{"key", made->first}});
    for (const auto& [k, v] : made->second.members()) out.set(k, v);
    return json_reply(std::move(out), 201);
}

HandlerResult keys_update(Context& ctx) {
    app::Services& svc = ctx.services();
    auto core = core_of(svc);
    if (!core) return no_keys();
    const app::Principal& p = ctx.me();
    if (auto ok = owner_ok(p); !ok) return std::unexpected(ok.error());
    auto data = body_of(ctx);
    if (!data) return std::unexpected(data.error());
    const std::string key_id(ctx.path_param("key_id"));
    // users.update_api_key: the one writer of the keys table (feat_auth)
    const std::optional<Json> name = data->contains("name") ? std::optional<Json>((*data)["name"]) : std::nullopt;
    auto info = core->users().update_api_key(p.id, key_id, name, limits_of(*data));
    if (!info) return fail(info.error());
    return json_reply(*info);
}

HandlerResult keys_delete(Context& ctx) {
    auto core = core_of(ctx.services());
    if (!core) return no_keys();
    const app::Principal& p = ctx.me();
    if (auto ok = owner_ok(p); !ok) return std::unexpected(ok.error());
    auto gone = core->users().revoke_api_key(p.id, ctx.path_param("key_id"));
    if (!gone) return internal_error();
    if (!*gone) return std::unexpected(http_error(404, "No such API key."));
    return json_reply(Json::object({{"ok", true}}));
}

HandlerResult apilog(Context& ctx) {
    app::Services& svc = ctx.services();
    std::vector<std::string> where;
    std::vector<db::Value> args;
    std::expected<void, app::HttpError> refused;
    const bool scope_all = all_scope(ctx, refused);
    if (!refused) return std::unexpected(refused.error());
    if (!scope_all) {
        where.emplace_back("r.user_id=?");
        args.emplace_back(ctx.me().id);
    } else if (auto u = ctx.query("user_id"); u && !u->empty()) {
        where.emplace_back("r.user_id=?");
        args.emplace_back(std::string(*u));
    }
    for (std::string_view col : {"surface", "key_id"}) {
        if (auto v = ctx.query(col); v && !v->empty()) {
            where.push_back(std::format("r.{}=?", col));
            args.emplace_back(std::string(*v));
        }
    }
    if (auto model = ctx.query("model"); model && !model->empty()) {
        const std::string cleaned = text::replace_all(text::replace_all(*model, "%", ""), "_", "\\_");
        const std::string cut = from_u32(std::u32string_view(to_u32(cleaned)).substr(0, 100));
        where.emplace_back("r.model LIKE ? ESCAPE '\\'");
        args.emplace_back("%" + cut + "%");
    }
    const std::string_view status = ctx.query("status").value_or("");
    if (status == "error") where.emplace_back("r.status>=400");
    else if (status == "ok") where.emplace_back("r.status<400");
    auto limit = py_int(ctx.query("limit"), 50, "limit and offset must be numbers.");
    if (!limit) return std::unexpected(limit.error());
    auto offset = py_int(ctx.query("offset"), 0, "limit and offset must be numbers.");
    if (!offset) return std::unexpected(offset.error());
    const std::int64_t lim = std::clamp<std::int64_t>(*limit, 1, 200), off = std::max<std::int64_t>(0, *offset);
    const std::string cond = where.empty() ? std::string() : "WHERE " + text::join(where, " AND ");
    auto total = rows_json(svc.db(), std::format("SELECT COUNT(*) AS n FROM api_requests r {}", cond), args);
    if (!total) return internal_error();
    std::vector<db::Value> page = args;
    page.emplace_back(static_cast<long long>(lim));
    page.emplace_back(static_cast<long long>(off));
    auto rows = rows_json(svc.db(),
                          std::format("SELECT r.id, r.ts, r.user_id, u.email AS user_email, r.key_id, k.name AS key_name, k.prefix AS key_prefix, "
                                      "r.surface, r.method, r.path, r.model, r.status, r.prompt_tokens, r.output_tokens, r.duration_ms, r.stream, "
                                      "r.error, r.user_agent FROM api_requests r LEFT JOIN users u ON u.id=r.user_id "
                                      "LEFT JOIN api_keys k ON k.id=r.key_id {} ORDER BY r.ts DESC, r.id DESC LIMIT ? OFFSET ?",
                                      cond),
                          page);
    if (!rows) return internal_error();
    return json_reply(Json::object({{"items", *rows}, {"total", (*total)[0]["n"]}, {"limit", lim}, {"offset", off}}));
}

HandlerResult apilog_usage(Context& ctx) {
    app::Services& svc = ctx.services();
    auto days_raw = py_int(ctx.query("days"), 30, "days must be a number.");
    if (!days_raw) return std::unexpected(days_raw.error());
    const auto days = std::clamp<std::int64_t>(*days_raw, 1, static_cast<std::int64_t>(kRetentionDays));
    std::expected<void, app::HttpError> refused;
    const bool scope_all = all_scope(ctx, refused);
    if (!refused) return std::unexpected(refused.error());
    std::vector<std::string> where{"r.ts>?"};
    std::vector<db::Value> args{db::Value(clock::now_unix() - static_cast<double>(days) * 86400)};
    if (!scope_all) {
        where.emplace_back("r.user_id=?");
        args.emplace_back(ctx.me().id);
    }
    const std::string cond = "WHERE " + text::join(where, " AND ");
    constexpr std::string_view agg = "COUNT(*) AS requests, SUM(CASE WHEN r.status>=400 THEN 1 ELSE 0 END) AS errors, "
                                     "COALESCE(SUM(r.prompt_tokens),0) AS prompt_tokens, COALESCE(SUM(r.output_tokens),0) AS output_tokens";
    auto by_day = rows_json(svc.db(), std::format("SELECT CAST(r.ts/86400 AS INTEGER)*86400 AS day, {} FROM api_requests r {} "
                                                  "GROUP BY CAST(r.ts/86400 AS INTEGER) ORDER BY day", agg, cond), args);
    auto by_key = rows_json(svc.db(), std::format("SELECT r.key_id, r.user_id, k.name AS key_name, k.prefix AS key_prefix, {} "
                                                  "FROM api_requests r LEFT JOIN api_keys k ON k.id=r.key_id {} "
                                                  "GROUP BY r.key_id, r.user_id, k.name, k.prefix ORDER BY requests DESC LIMIT 100", agg, cond), args);
    if (!by_day || !by_key) return internal_error();
    Json out = Json::object({{"days", days}, {"by_day", *by_day}, {"by_key", *by_key}});
    if (scope_all) {
        auto by_user = rows_json(svc.db(), std::format("SELECT r.user_id, u.email AS user_email, {} FROM api_requests r "
                                                       "LEFT JOIN users u ON u.id=r.user_id {} GROUP BY r.user_id, u.email "
                                                       "ORDER BY requests DESC LIMIT 200", agg, cond), args);
        if (!by_user) return internal_error();
        out.set("by_user", *by_user);
    }
    return json_reply(std::move(out));
}

}   // namespace

Status install_compat(app::Routes& routes, app::Services&) {
    if (auto st = install_ollama_and_shapes(routes); !st) return st;
    if (auto st = routes.get("/api/apikeys", keys_list); !st) return st;
    if (auto st = routes.get("/api/apikeys/aliases", aliases_get); !st) return st;
    if (auto st = routes.put("/api/apikeys/aliases", aliases_put); !st) return st;
    if (auto st = routes.post("/api/apikeys", keys_create); !st) return st;
    if (auto st = routes.patch("/api/apikeys/{key_id}", keys_update); !st) return st;
    if (auto st = routes.del("/api/apikeys/{key_id}", keys_delete); !st) return st;
    if (auto st = routes.get("/api/apilog", apilog); !st) return st;
    return routes.get("/api/apilog/usage", apilog_usage);
}

}   // namespace astrala::feat_apicompat
