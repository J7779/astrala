// /api/codeenv/* routes. Python reference: astrala/features/codeenv.py install(). Every route is admin-only by
// POLICY and checked again in each handler ("The Code page is for administrators."), as Python does.
#include <algorithm>
#include <format>

#include "astrala/db/database.hpp"
#include "astrala/feat_chats/chat_store.hpp"
#include "astrala/feat_workspace/codeenv.hpp"
#include "feature.hpp"
#include "internal.hpp"

namespace astrala::feat_workspace {

namespace {
using app::Context;
using app::HandlerResult;
using app::http_error;

HandlerResult ok(Json body) { return app::Reply(app::JsonReply{std::move(body), 200, {}}); }

std::optional<app::HttpError> admin_only(const Context& ctx) {
    if (!ctx.me().is_admin()) return http_error(403, "The Code page is for administrators.");
    return std::nullopt;
}

HandlerResult wrap(Result<Json> r) {
    if (!r) return std::unexpected(http_error(r.error().status, r.error().message));
    return ok(std::move(*r));
}

bool flag_true(std::optional<std::string_view> v) { return v && (*v == "1" || *v == "true" || *v == "yes"); }

std::optional<bool> flag(std::optional<std::string_view> v) {
    if (!v || v->empty()) return std::nullopt;
    return !(*v == "0" || *v == "false" || *v == "no");
}
}   // namespace

Status install_codeenv_routes(app::Routes& routes, app::Services& svc) {
    const std::filesystem::path data_dir = svc.paths().data;
    Status st = routes.get("/api/codeenv/browse", [data_dir](Context& ctx) -> HandlerResult {
        if (auto e = admin_only(ctx)) return std::unexpected(*e);
        const auto path = ctx.query("path");
        return wrap(codeenv::browse(path ? Json(std::string(*path)) : Json(), flag_true(ctx.query("hidden")), data_dir));
    });
    if (!st) return st;
    st = routes.get("/api/codeenv/info", [data_dir](Context& ctx) -> HandlerResult {
        if (auto e = admin_only(ctx)) return std::unexpected(*e);
        const auto path = ctx.query("path");
        return wrap(codeenv::info(path ? Json(std::string(*path)) : Json(), data_dir));
    });
    if (!st) return st;
    st = routes.get("/api/codeenv/recent", [data_dir](Context& ctx) -> HandlerResult {
        if (auto e = admin_only(ctx)) return std::unexpected(*e);
        return ok(codeenv::view(ctx.services().db(), ctx.me().id, data_dir));
    });
    if (!st) return st;
    st = routes.post("/api/codeenv/recent", [data_dir](Context& ctx) -> HandlerResult {
        if (auto e = admin_only(ctx)) return std::unexpected(*e);
        auto body = ctx.json_object();
        if (!body) return std::unexpected(body.error());
        const std::string action = (*body)["action"].truthy() ? detail::py_str((*body)["action"]) : "use";
        return wrap(codeenv::remember(ctx.services().db(), ctx.me().id, (*body)["path"], action, data_dir));
    });
    if (!st) return st;
    st = routes.post("/api/codeenv/mkdir", [data_dir](Context& ctx) -> HandlerResult {
        if (auto e = admin_only(ctx)) return std::unexpected(*e);
        auto body = ctx.json_object();
        if (!body) return std::unexpected(body.error());
        return wrap(codeenv::make_dir((*body)["parent"], (*body)["name"], data_dir));
    });
    if (!st) return st;
    st = routes.get("/api/codeenv/tasks", [](Context& ctx) -> HandlerResult {
        if (auto e = admin_only(ctx)) return std::unexpected(*e);
        auto limit = ctx.query_int("limit");
        if (!limit) return std::unexpected(limit.error());
        auto offset = ctx.query_int("offset");
        if (!offset) return std::unexpected(offset.error());
        auto chats = ctx.services().find<feat_chats::ChatStore>();
        if (!chats) return std::unexpected(http_error(503, "Conversations are not available in this build."));
        feat_chats::ListQuery q;
        q.agent = "default";
        if (!ctx.uid().empty()) q.user = std::string(ctx.uid());
        q.channels = false;
        q.archived = flag(ctx.query("archived"));
        const std::string folder(detail::py_strip(ctx.query("folder").value_or(""))), tag(detail::py_strip(ctx.query("tag").value_or("")));
        if (!folder.empty()) q.folder = folder;
        if (!tag.empty()) q.tag = tag;
        const std::string text(detail::py_strip(ctx.query("q").value_or("")));
        if (!text.empty()) q.q = text;
        q.limit = std::clamp<std::int64_t>(limit->value_or(100), 1, 500);
        q.offset = std::max<std::int64_t>(offset->value_or(0), 0);
        q.pinned_first = true;
        auto rows = chats->list(q);
        if (!rows) return std::unexpected(app::to_http_error(rows.error()));
        Json list = *rows;
        if (list.size() > 0) {
            std::string marks;
            std::vector<db::Value> ids;
            for (const auto& r : list.items()) {
                marks += marks.empty() ? "?" : ",?";
                ids.emplace_back(r["id"].str());
            }
            auto cwd_rows = detail::rows_json(
                ctx.services().db(),
                std::format("SELECT id, CASE WHEN json_valid(transcript) THEN json_extract(transcript, '$.cwd') END AS cwd "
                            "FROM sessions WHERE id IN ({})", marks),
                ids);
            if (!cwd_rows) return std::unexpected(app::to_http_error(cwd_rows.error()));
            std::map<std::string, std::string> cwds;
            for (const auto& r : cwd_rows->items()) cwds[r["id"].str()] = r["cwd"].is_string() ? r["cwd"].str() : "";
            if (auto* items = list.mutable_items()) {
                for (auto& r : *items) {
                    auto it = cwds.find(r["id"].str());
                    r.set("cwd", it == cwds.end() ? std::string() : it->second);
                }
            }
        }
        auto total = chats->count(q);
        if (!total) return std::unexpected(app::to_http_error(total.error()));
        return ok(Json::object({{"chats", std::move(list)}, {"total", *total}}));
    });
    return st;
}

}   // namespace astrala::feat_workspace
