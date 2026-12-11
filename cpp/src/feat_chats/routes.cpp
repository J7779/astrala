// Routes of the chats package. Python sources:
//   server.py "chats / sessions" (_my_chat, /api/chats, /api/chats/{id} GET/PUT/DELETE, /api/sessions,
//     /api/sessions/{sid}/export), PUT /api/chats/{id}/context, "analytics, exports, clearing" (_range, _scope,
//     /api/analytics, /api/export/sessions, /api/export/metrics, /api/data/clear), _read_body's 413 text;
//   astrala/features/chatcore.py (/api/chatlist, /api/chatlist/facets, /api/chats/{id}/meta, /api/retention,
//     retention_plan, _days, _flag);
//   astrala/features/chatx.py (attachments, share, prompts, canvas frame + KaTeX stylesheet, compare runs,
//     maintenance).
// FastAPI order is kept: query/path/body validation (422) happens before the handler's own checks.
#include <algorithm>
#include <format>
#include <mutex>
#include <string>
#include <vector>

#include "assets.inc"
#include "astrala/app/errors.hpp"
#include "astrala/app/services.hpp"
#include "astrala/app/store_impl.hpp"
#include "astrala/base/encoding.hpp"
#include "astrala/base/fs.hpp"
#include "astrala/base/ids.hpp"
#include "astrala/base/text.hpp"
#include "astrala/db/database.hpp"
#include "astrala/db/history.hpp"
#include "astrala/db/json.hpp"
#include "astrala/feat_chats/chat_store.hpp"
#include "astrala/feat_knowledge/knowledge.hpp"
#include "astrala/feat_dataops/redact.hpp"   // header-only use: find<Redactor> (provided by the dataops package)
#include "astrala/textlib/regex.hpp"
#include "chats_internal.hpp"
#include "routes.hpp"

namespace astrala::feat_chats {

namespace {

using app::Context;
using app::HandlerResult;
using app::http_error;
using app::JsonReply;
using app::Reply;
using app::Services;
using db::Value;

constexpr std::int64_t kRetentionDays = 28;
constexpr std::array<std::int64_t, 4> kAllowedRetention = {7, 28, 90, 0};
constexpr std::size_t kMaxPromptsImport = 1000;
constexpr std::size_t kMaxPromptChars = 50'000;
constexpr std::size_t kImportLimitMb = 10;
constexpr std::size_t kCompareLimitMb = 8;

#define TRY_ASSIGN(var, expr)                                     \
    auto var = (expr);                                            \
    if (!var) return std::unexpected(var.error());
#define TRY_DB(var, expr)                                         \
    auto var = (expr);                                            \
    if (!var) return std::unexpected(app::to_http_error(var.error()));

HandlerResult json(Json body) { return Reply(JsonReply{std::move(body), 200, {}}); }
HandlerResult ok() { return json(Json::object({{"ok", true}})); }

std::optional<std::string> opt_text(const Context& ctx, std::string_view name) {
    auto v = ctx.query(name);
    if (!v || v->empty()) return std::nullopt;   // `x or None`
    return std::string(*v);
}
std::optional<std::string> opt_stripped(const Context& ctx, std::string_view name) {
    auto v = ctx.query(name);
    if (!v) return std::nullopt;
    const std::string_view s = py_strip(*v);
    if (s.empty()) return std::nullopt;
    return std::string(s);
}
std::optional<std::string> uid_of(const Context& ctx) {
    if (ctx.uid().empty()) return std::nullopt;
    return std::string(ctx.uid());
}

// server._read_body(request, limit_mb): 413 "Too large: the limit is N MB." when larger.
std::expected<std::string, app::HttpError> read_body(Context& ctx, std::size_t limit_mb) {
    auto b = ctx.bytes(limit_mb * 1024 * 1024);
    if (!b && b.error().status == 413) return std::unexpected(http_error(413, std::format("Too large: the limit is {} MB.", limit_mb)));
    return b;
}

// chatcore._days.
std::optional<std::int64_t> retention_value(const Json& v, std::optional<std::int64_t> fallback) {
    std::optional<std::int64_t> n;
    if (v.is_bool()) n = v.bool_or(false) ? 1 : 0;
    else if (v.is_int()) n = v.int_or(0);
    else if (v.is_number()) {
        const double d = v.double_or(0);
        if (d > -1e18 && d < 1e18) n = static_cast<std::int64_t>(d);
    } else if (v.is_string()) {
        if (auto p = text::parse_int<std::int64_t>(text::trim(v.str()))) n = *p;
    }
    if (!n) return fallback;
    return std::ranges::find(kAllowedRetention, *n) != kAllowedRetention.end() ? n : fallback;
}

// chatcore.retention_plan(store, studio): (global days, [(agent id, days)]).
Result<std::pair<std::int64_t, std::vector<std::pair<std::string, std::int64_t>>>> retention_plan(Services& svc) {
    const Json settings = svc.settings().settings();
    const Json& raw = settings.contains("retention_days") ? settings["retention_days"] : Json(kRetentionDays);
    const std::int64_t days = retention_value(raw, kRetentionDays).value_or(kRetentionDays);
    std::vector<std::pair<std::string, std::int64_t>> agents;
    auto rows = svc.db().query("SELECT id, data FROM agents");
    if (!rows) return std::unexpected(rows.error());
    for (const auto& r : *rows) {
        auto data = Json::parse(r.text_or("data", ""));
        if (!data || !data->is_object() || !data->contains("retention_days")) continue;
        if (auto d = retention_value((*data)["retention_days"], std::nullopt)) agents.emplace_back(std::string(r.text_or("id", "")), *d);
    }
    return std::pair{days, std::move(agents)};
}

class Retention final : public app::RetentionPlan {
public:
    explicit Retention(Services& svc) : svc_(&svc) {}
    std::pair<double, std::vector<std::pair<std::string, double>>> plan() const override {
        auto p = retention_plan(*svc_);
        if (!p) return {static_cast<double>(kRetentionDays), {}};   // server._retention_plan's fallback
        std::vector<std::pair<std::string, double>> agents;
        for (const auto& [id, d] : p->second) agents.emplace_back(id, static_cast<double>(d));
        return {static_cast<double>(p->first), std::move(agents)};
    }

private:
    Services* svc_;
};

std::int64_t retention_days(Services& svc) {
    auto p = retention_plan(svc);
    return p ? p->first : kRetentionDays;
}

// re.sub(r"\s+", "-", (title or "chat").strip())[:50]
std::string file_stem(const Json& chat) {
    const Json& t = chat["title"];
    const std::string title = t.truthy() ? py_str(t) : std::string("chat");
    return std::string(cp_prefix(collapse_space(py_strip(title), "-"), 50));
}

std::shared_ptr<ChatStore> store_of(Services& svc) { return svc.find<ChatStore>(); }

// ----------------------------------------------------------------------------------- server.py chats / sessions

Status install_chats(app::Routes& routes, Services& svc) {
    auto store = std::make_shared<ChatStore>(svc.db());
    if (auto st = svc.provide<ChatStore>(store); !st) return st;
    Services* s = &svc;

    if (auto st = routes.get("/api/chats", [store](Context& ctx) -> HandlerResult {
            TRY_ASSIGN(limit, ctx.query_int("limit"));
            TRY_ASSIGN(offset, ctx.query_int("offset"));
            ListQuery q;
            q.agent = opt_text(ctx, "agent_id");
            q.q = opt_stripped(ctx, "q");
            q.limit = std::clamp<std::int64_t>(limit->value_or(200), 1, kMaxListLimit);
            q.offset = std::max<std::int64_t>(offset->value_or(0), 0);
            q.user = uid_of(ctx);
            q.channels = false;
            TRY_DB(rows, store->list(q));
            return json(Json::object({{"chats", std::move(*rows)}}));
        }); !st) return st;

    if (auto st = routes.get("/api/chats/{chat_id}", [store](Context& ctx) -> HandlerResult {
            TRY_ASSIGN(chat, store->mine(ctx, ctx.path_param("chat_id")));
            return json(std::move(*chat));
        }); !st) return st;

    if (auto st = routes.put("/api/chats/{chat_id}", [store](Context& ctx) -> HandlerResult {
            TRY_ASSIGN(body, ctx.json_object());
            const std::string id(ctx.path_param("chat_id"));
            if (!valid_id(id)) return std::unexpected(http_error(400, "Bad chat id"));
            TRY_DB(owner, store->owner(id));
            const bool server = ctx.services().config().is_server();
            if (*owner && server && **owner != ctx.me().id) return std::unexpected(http_error(404, "No such chat"));
            TRY_DB(old_opt, store->get(id));
            const Json old = old_opt->value_or(Json::object());
            const Json* msgs = body->find("messages");
            if (msgs != nullptr && (!msgs->is_array() || std::ranges::any_of(msgs->items(), [](const Json& m) { return !m.is_object(); })))
                return std::unexpected(http_error(400, "messages must be a list of message objects"));
            for (const std::string_view k : {"title", "agent_id", "agent_name", "model", "folder"}) {
                const Json* v = body->find(k);
                if (v != nullptr && !v->is_null() && !v->is_string()) return std::unexpected(http_error(400, std::format("{} must be text", k)));
            }
            Json chat = Json::object();
            for (const auto& [k, v] : body->members())
                if (k != "user_id" && k != "channel") chat.set(k, v);
            if (!chat.contains("created")) chat.set("created", old["created"]);
            chat.set("user_id", old["user_id"].truthy() ? old["user_id"] : Json(ctx.me().id));
            if (old["channel"].truthy()) chat.set("channel", old["channel"]);
            if (auto r = store->put(id, std::move(chat)); !r) return std::unexpected(app::to_http_error(r.error()));
            return ok();
        }); !st) return st;

    if (auto st = routes.del("/api/chats/{chat_id}", [store](Context& ctx) -> HandlerResult {
            const std::string id(ctx.path_param("chat_id"));
            if (valid_id(id)) {
                TRY_DB(gone, store->remove(id, uid_of(ctx)));
                (void)gone;
                // Python also sweeps audio clips only this chat used (astrala/audioin.py, WP-22); not ported here.
            }
            return ok();
        }); !st) return st;

    if (auto st = routes.get("/api/sessions", [store, s](Context& ctx) -> HandlerResult {
            TRY_ASSIGN(limit, ctx.query_int("limit"));
            TRY_ASSIGN(offset, ctx.query_int("offset"));
            ListQuery q;
            const auto source = ctx.query("source");
            if (source && *source == "channels") q.channels = true;
            else if (source && *source == "chats") q.channels = false;
            q.agent = opt_text(ctx, "agent_id");
            q.user = uid_of(ctx);
            q.channel = opt_text(ctx, "channel");
            q.end_user = opt_text(ctx, "end_user");
            ListQuery count_q = q;
            q.q = opt_stripped(ctx, "q");
            q.limit = std::clamp<std::int64_t>(limit->value_or(100), 1, kMaxListLimit);
            q.offset = std::max<std::int64_t>(offset->value_or(0), 0);
            q.detail = true;
            TRY_DB(rows, store->list(q));
            TRY_DB(total, store->count(count_q));
            return json(Json::object({{"sessions", std::move(*rows)}, {"total", static_cast<long long>(*total)},
                                      {"retention_days", static_cast<long long>(retention_days(*s))}}));
        }); !st) return st;

    if (auto st = routes.get("/api/sessions/{sid}/export", [store](Context& ctx) -> HandlerResult {
            TRY_ASSIGN(chat, store->mine(ctx, ctx.path_param("sid")));
            const std::string name = file_stem(*chat);
            const auto format = ctx.query("format");
            if (format && *format == "json")
                return Reply(app::download_reply(dumps_indent(*chat, 1), "application/json", name + ".json"));
            return Reply(app::download_reply(session_markdown(*chat, 1, now_unix()), "text/markdown; charset=utf-8", name + ".md"));
        }); !st) return st;

    if (auto st = routes.put("/api/chats/{chat_id}/context", [store, s](Context& ctx) -> HandlerResult {
            TRY_ASSIGN(body, ctx.json_object());
            const std::string id(ctx.path_param("chat_id"));
            TRY_ASSIGN(chat, store->mine(ctx, id));
            auto mc = s->find<ModelContext>();
            if (!mc) return std::unexpected(http_error(503, "Model context settings are not available in this build."));
            const Json& wanted = (*body)["model"].truthy() ? (*body)["model"] : (*chat)["model"];
            // manager.resolve: nothing -> the active / default model; a non-text value -> None.
            std::string mid = !wanted.truthy() ? s->models().resolve("") : wanted.is_string() ? s->models().resolve(wanted.str()) : std::string();
            if (mid.empty() && (*chat)["model"].truthy()) mid = py_str((*chat)["model"]);
            if (mid.empty()) return std::unexpected(http_error(400, "This chat has no model yet"));
            TRY_ASSIGN(n, mc->context_arg(mid, (*body)["context"]));
            chat->set("context", *n ? Json(static_cast<long long>(**n)) : Json());
            if (auto r = store->put(id, std::move(*chat), false); !r) return std::unexpected(app::to_http_error(r.error()));
            TRY_ASSIGN(payload, mc->info_payload(ctx, mid, id));
            return json(std::move(*payload));
        }); !st) return st;

    // ---- analytics, exports, clearing
    auto range = [](const std::optional<double>& v) -> std::optional<double> { return v && *v > 0 ? v : std::nullopt; };
    auto scope_of = [](const Context& ctx, bool everyone) -> std::optional<Scope> {
        const auto channel = opt_text(ctx, "channel");
        const auto end_user = opt_text(ctx, "end_user");
        if (!ctx.services().config().is_server()) {
            if (!channel && !end_user) return std::nullopt;
            return Scope{.user = std::nullopt, .channel = channel, .end_user = end_user, .channels = std::nullopt};
        }
        Scope sc{.user = std::nullopt, .channel = channel, .end_user = end_user, .channels = std::nullopt};
        if (!(everyone && ctx.me().is_admin())) sc.user = ctx.me().id;
        return sc;
    };

    if (auto st = routes.get("/api/analytics", [s, range, scope_of](Context& ctx) -> HandlerResult {
            TRY_ASSIGN(start, ctx.query_float("start"));
            TRY_ASSIGN(end, ctx.query_float("end"));
            const auto scope = ctx.query("scope");
            TRY_DB(out, analytics_summary(s->db(), range(*start), range(*end), opt_text(ctx, "agent"), opt_text(ctx, "model"),
                                          scope_of(ctx, scope && *scope == "all"), now_unix()));
            return json(std::move(*out));
        }); !st) return st;

    if (auto st = routes.get("/api/export/sessions", [s, scope_of](Context& ctx) -> HandlerResult {
            const auto format = ctx.query("format");
            const bool md = format && *format == "md";
            const auto agent = opt_text(ctx, "agent");
            TRY_DB(out, sessions_export(s->db(), md, agent, scope_of(ctx, false), now_unix()));
            std::string content = std::move(out->first);
            if (s->settings().settings()["redact_exports"].truthy()) {   // looked up per request; absent = 503, never unredacted
                auto red = s->find<feat_dataops::Redactor>();
                if (!red) return std::unexpected(http_error(503, "Redaction of exports is not available in this build."));
                content = red->redact(content);
            }
            return Reply(app::download_reply(std::move(content), out->second,
                                             std::format("astrala-sessions-{}.{}", agent.value_or("all"), md ? "md" : "json")));
        }); !st) return st;

    if (auto st = routes.get("/api/export/metrics", [s, range, scope_of](Context& ctx) -> HandlerResult {
            TRY_ASSIGN(start, ctx.query_float("start"));
            TRY_ASSIGN(end, ctx.query_float("end"));
            const auto format = ctx.query("format");
            const std::string table(ctx.query("table").value_or("replies"));
            const auto agent = opt_text(ctx, "agent");
            const auto scope = ctx.query("scope");
            const auto sc = scope_of(ctx, scope && *scope == "all");
            if (format && *format == "json") {
                TRY_DB(data, metrics_json(s->db(), agent, range(*start), range(*end), opt_text(ctx, "model"), sc, now_unix()));
                return Reply(app::download_reply(dumps_indent(*data, 1), "application/json",
                                                 std::format("astrala-metrics-{}.json", agent.value_or("all"))));
            }
            if (!known_metrics_table(table)) return std::unexpected(http_error(400, "Unknown table"));
            TRY_DB(csv, metrics_csv(s->db(), table, agent, range(*start), range(*end), opt_text(ctx, "model"), sc));
            return Reply(app::download_reply(std::move(*csv), "text/csv; charset=utf-8",
                                             std::format("astrala-{}-{}.csv", table, agent.value_or("all"))));
        }); !st) return st;

    // The conversations db.clear(agent, user) is about to delete (its own filters), so deletion listeners can be told.
    auto doomed = [](Services& sv, const std::optional<std::string>& agent, const std::optional<std::string>& user)
        -> Result<std::vector<std::pair<std::string, std::optional<std::string>>>> {
        std::string sql = "SELECT id, user_id FROM sessions";
        std::vector<Value> args;
        if (user) {
            sql += " WHERE user_id=?";
            args.emplace_back(*user);
            if (agent) {
                sql += " AND agent_id=?";
                args.emplace_back(*agent);
            }
        } else if (agent) {
            sql += " WHERE agent_id=?";
            args.emplace_back(*agent);
        }
        auto rows = sv.db().query(sql, args);
        if (!rows) return std::unexpected(rows.error());
        std::vector<std::pair<std::string, std::optional<std::string>>> out;
        for (const auto& r : *rows)
            out.emplace_back(std::string(r.text_or("id", "")), r.is_null("user_id") ? std::nullopt : std::optional<std::string>(std::string(r.text_or("user_id", ""))));
        return out;
    };
    auto clear_and_notify = [store, doomed](Services& sv, const std::optional<std::string>& agent,
                                            const std::optional<std::string>& user) -> Result<db::Counts> {
        auto lock = sv.db().hold();   // nothing can add a conversation between the listing and the clear
        auto ids = doomed(sv, agent, user);
        if (!ids) return std::unexpected(ids.error());
        auto counts = db::clear(sv.db(), agent, user);
        if (!counts) return counts;
        lock.unlock();
        for (const auto& [id, owner] : *ids) store->notify_deleted(id, owner);
        return counts;
    };

    if (auto st = routes.post("/api/data/clear", [s, clear_and_notify](Context& ctx) -> HandlerResult {
            TRY_ASSIGN(body, ctx.json_object());
            const Json& scope = (*body)["scope"];
            const auto user = uid_of(ctx);
            auto counts_json = [](const db::Counts& c) {
                Json out = Json::object();
                for (const auto& [k, n] : c) out.set(k, static_cast<long long>(n));
                return out;
            };
            if (scope.is_string() && scope.str() == "everyone") {
                const Json& confirm = (*body)["confirm"];
                if (!ctx.me().is_admin() || !(confirm.is_string() && confirm.str() == "everyone"))
                    return std::unexpected(http_error(403, "Only an administrator can clear everyone's data (confirm must be 'everyone')."));
                TRY_DB(c, clear_and_notify(*s, std::nullopt, std::nullopt));
                return json(Json::object({{"ok", true}, {"deleted", counts_json(*c)}}));
            }
            if (scope.is_string() && scope.str() == "all") {
                const Json& confirm = (*body)["confirm"];
                if (!(confirm.is_string() && confirm.str() == "all")) return std::unexpected(http_error(400, "confirm must be 'all'"));
                TRY_DB(c, clear_and_notify(*s, std::nullopt, user));
                return json(Json::object({{"ok", true}, {"deleted", counts_json(*c)}}));
            }
            if (scope.is_string() && scope.str() == "agent" && (*body)["agent"].truthy()) {
                TRY_DB(c, clear_and_notify(*s, py_str((*body)["agent"]), user));
                return json(Json::object({{"ok", true}, {"deleted", counts_json(*c)}}));
            }
            return std::unexpected(http_error(400, "scope must be 'all' or 'agent' (with an agent id)"));
        }); !st) return st;
    return {};
}

// ----------------------------------------------------------------------------------- chatcore

std::expected<std::optional<bool>, app::HttpError> flag(const Context& ctx, std::string_view name) {
    const auto v = ctx.query(name);
    if (!v || v->empty()) return std::optional<bool>();
    if (*v == "1" || *v == "true" || *v == "yes") return std::optional<bool>(true);
    if (*v == "0" || *v == "false" || *v == "no") return std::optional<bool>(false);
    return std::unexpected(http_error(400, "Use 0 or 1"));
}

Status install_chatcore(app::Routes& routes, Services& svc) {
    Services* s = &svc;
    if (auto st = svc.provide<app::RetentionPlan>(std::make_shared<Retention>(svc)); !st) return st;

    if (auto st = routes.get("/api/chatlist", [s](Context& ctx) -> HandlerResult {
            TRY_ASSIGN(limit, ctx.query_int("limit"));
            TRY_ASSIGN(offset, ctx.query_int("offset"));
            TRY_ASSIGN(archived, flag(ctx, "archived"));
            TRY_ASSIGN(pinned, flag(ctx, "pinned"));
            auto store = store_of(*s);
            if (!store) return std::unexpected(http_error(503, "Chats are not available in this build."));
            ListQuery q;
            q.agent = opt_text(ctx, "agent_id");
            q.user = uid_of(ctx);
            q.channels = false;
            q.archived = *archived;
            q.folder = opt_stripped(ctx, "folder");
            q.tag = opt_stripped(ctx, "tag");
            q.pinned = *pinned;
            q.q = opt_stripped(ctx, "q");
            ListQuery list_q = q;
            list_q.limit = std::clamp<std::int64_t>(limit->value_or(200), 1, kMaxListLimit);
            list_q.offset = std::max<std::int64_t>(offset->value_or(0), 0);
            list_q.pinned_first = true;
            TRY_DB(rows, store->list(list_q));
            TRY_DB(total, store->count(q));
            return json(Json::object({{"chats", std::move(*rows)}, {"total", static_cast<long long>(*total)}}));
        }); !st) return st;

    if (auto st = routes.get("/api/chatlist/facets", [s](Context& ctx) -> HandlerResult {
            auto store = store_of(*s);
            if (!store) return std::unexpected(http_error(503, "Chats are not available in this build."));
            TRY_DB(f, store->facets(uid_of(ctx), false));
            return json(std::move(*f));
        }); !st) return st;

    if (auto st = routes.post("/api/chats/{chat_id}/meta", [s](Context& ctx) -> HandlerResult {
            TRY_ASSIGN(body, ctx.json_object());
            auto store = store_of(*s);
            if (!store) return std::unexpected(http_error(503, "Chats are not available in this build."));
            const std::string id(ctx.path_param("chat_id"));
            TRY_ASSIGN(chat, store->mine(ctx, id));   // 404 unless the caller owns it
            Json patch = Json::object();
            for (const std::string_view k : {"title", "pinned", "archived", "folder", "tags", "keep"})
                if (const Json* v = body->find(k)) patch.set(k, *v);
            if (patch.contains("tags") && !patch["tags"].is_array()) return std::unexpected(http_error(400, "tags must be a list of strings"));
            const Json& owner = (*chat)["user_id"];
            std::optional<std::string> user;
            if (!owner.is_null()) user = py_str(owner);
            TRY_DB(row, store->update_meta(id, patch, user));
            if (!*row) return std::unexpected(http_error(404, "No such chat"));
            return json(std::move(**row));
        }); !st) return st;

    if (auto st = routes.get("/api/retention", [s](Context& ctx) -> HandlerResult {
            TRY_DB(plan, retention_plan(*s));
            std::optional<std::vector<std::string>> mine;
            if (ctx.services().config().is_server()) {   // only the agents this account can see (studio.list)
                TRY_DB(rows, s->db().query("SELECT id FROM agents WHERE owner_id=? OR visibility='org'", {Value(ctx.me().id)}));
                mine.emplace();
                for (const auto& r : *rows) mine->emplace_back(r.text_or("id", ""));
            }
            Json allowed = Json::array();
            for (const auto d : kAllowedRetention) allowed.push_back(static_cast<long long>(d));
            Json agents = Json::object();
            for (const auto& [id, d] : plan->second)
                if (!mine || std::ranges::find(*mine, id) != mine->end()) agents.set(id, static_cast<long long>(d));
            return json(Json::object({{"days", static_cast<long long>(plan->first)}, {"allowed", std::move(allowed)}, {"agents", std::move(agents)}}));
        }); !st) return st;
    return {};
}

// ----------------------------------------------------------------------------------- chatx

bool prompt_id_ok(std::string_view id) noexcept {   // ^[a-z0-9]{8,40}$
    if (id.size() < 8 || id.size() > 40) return false;
    return std::ranges::all_of(id, [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'); });
}

std::string new_id() { return ids::uuid4_hex().substr(0, 16); }

// chatx._clean_tags.
Json clean_tags(const Json& tags) {
    std::vector<std::string> list;
    std::vector<Json> items;
    if (tags.is_string()) {
        for (const auto part : text::split(tags.str(), ',')) items.emplace_back(std::string(part));
    } else {
        for (const Json& t : tags.items()) items.push_back(t);
    }
    for (const Json& t : items) {
        const std::string tag(cp_prefix(py_strip(collapse_space(py_str(t), " ")), 40));
        if (!tag.empty() && std::ranges::find(list, tag) == list.end()) list.push_back(tag);
    }
    Json out = Json::array();
    for (std::size_t i = 0; i < list.size() && i < 20; ++i) out.push_back(list[i]);
    return out;
}

// chatx._prompt_fields: [(column, value)] in Python's order.
std::expected<std::vector<std::pair<std::string, Value>>, app::HttpError> prompt_fields(const Json& body, bool partial) {
    std::vector<std::pair<std::string, Value>> f;
    if (!partial || body.contains("title")) {
        const Json& t = body["title"];
        const std::string title(cp_prefix(py_strip(t.truthy() ? py_str(t) : std::string()), 200));
        if (title.empty()) return std::unexpected(http_error(400, "Give the prompt a title."));
        f.emplace_back("title", Value(title));
    }
    if (!partial || body.contains("text")) {
        const Json& t = body["text"];
        const std::string text_value = t.truthy() ? py_str(t) : std::string();
        if (py_strip(text_value).empty()) return std::unexpected(http_error(400, "The prompt text is empty."));
        if (cp_len(text_value) > kMaxPromptChars) return std::unexpected(http_error(400, "The prompt is too long (50 000 characters at most)."));
        f.emplace_back("text", Value(text_value));
    }
    if (!partial || body.contains("tags")) f.emplace_back("tags", Value(dumps(clean_tags(body["tags"]))));
    return f;
}

Json prompt_out(const db::Row& r, std::string_view me_id) {
    auto tags = Json::parse(r.text_or("tags", "").empty() ? std::string_view("[]") : r.text_or("tags", "[]"));
    auto num = [&](std::string_view k) {
        auto j = db::to_json(r[k]);
        return j ? std::move(*j) : Json();
    };
    return Json::object({{"id", std::string(r.text_or("id", ""))}, {"title", std::string(r.text_or("title", ""))},
                         {"text", std::string(r.text_or("text", ""))}, {"tags", tags ? std::move(*tags) : Json::array()},
                         {"shared", r.truthy("shared")}, {"mine", r.text_or("user_id", "") == me_id},
                         {"created", num("created")}, {"updated", num("updated")}});
}

Json parse_or(std::string_view textv, std::string_view fallback) {
    auto j = Json::parse(textv.empty() ? fallback : textv);
    return j ? std::move(*j) : Json();
}

Json run_out(const db::Row& r, bool full) {
    const std::string prompt(r.text_or("prompt", ""));
    auto num = [&](std::string_view k) {
        auto j = db::to_json(r[k]);
        return j ? std::move(*j) : Json();
    };
    Json out = Json::object({{"id", std::string(r.text_or("id", ""))}, {"created", num("created")}, {"updated", num("updated")},
                             {"prompt", full ? prompt : std::string(cp_prefix(prompt, 300))},
                             {"models", parse_or(r.text_or("models", ""), "[]")}, {"votes", parse_or(r.text_or("votes", ""), "{}")}});
    if (full) {
        out.set("system", std::string(r.text_or("system", "")));
        out.set("answers", parse_or(r.text_or("answers", ""), "[]"));
        out.set("stats", parse_or(r.text_or("stats", ""), "{}"));
        out.set("council", r.truthy("council") ? parse_or(r.text_or("council", ""), "null") : Json());
    } else {
        out.set("council", r.truthy("council"));
    }
    return out;
}

std::string text_field(const Json& obj, std::string_view k, std::size_t max) {
    const Json& v = obj[k];
    return std::string(cp_prefix(v.truthy() ? py_str(v) : std::string(), max));
}

Json number_stats(const Json& stats, std::initializer_list<std::string_view> keys) {
    Json out = Json::object();
    if (!stats.is_object()) return out;
    for (const auto k : keys) {
        const Json* v = stats.find(k);
        if (v != nullptr && (v->is_number() || v->is_bool())) out.set(k, *v);   // isinstance(x, (int, float)); bool is an int
    }
    return out;
}

std::expected<Json, app::HttpError> clean_answers(const Json& answers) {
    if (!answers.is_array() || answers.size() > 4) return std::unexpected(http_error(400, "A run has 1 to 4 answers."));
    Json out = Json::array();
    for (const Json& a : answers.items()) {
        if (!a.is_object()) return std::unexpected(http_error(400, "Each answer is an object."));
        const std::string err = text_field(a, "error", 2000);
        out.push_back(Json::object({{"model", text_field(a, "model", 300)}, {"text", text_field(a, "text", 400'000)},
                                    {"reasoning", text_field(a, "reasoning", 400'000)}, {"error", err.empty() ? Json() : Json(err)},
                                    {"stopped", a["stopped"].truthy()},
                                    {"stats", number_stats(a["stats"], {"tokens", "tps", "time", "ttft", "prompt_tokens"})}}));
    }
    return out;
}

std::expected<Json, app::HttpError> clean_council(const Json& c) {
    if (!c.truthy()) return Json();
    if (!c.is_object()) return std::unexpected(http_error(400, "Council is an object."));
    Json labels = Json::array();
    const Json& raw = c["labels"];
    std::vector<std::string> items;
    if (raw.is_string()) {
        for (std::size_t i = 0; i < raw.str().size();) {
            const std::string_view one = cp_prefix(std::string_view(raw.str()).substr(i), 1);
            items.emplace_back(one);
            i += one.size();
        }
    } else if (raw.is_object()) {
        for (const auto& [k, _] : raw.members()) items.push_back(k);
    } else {
        for (const Json& x : raw.items()) items.push_back(py_str(x));
    }
    for (std::size_t i = 0; i < items.size() && i < 4; ++i) labels.push_back(std::string(cp_prefix(items[i], 4)));
    const std::string err = text_field(c, "error", 2000);
    return Json::object({{"chair", text_field(c, "chair", 300)}, {"text", text_field(c, "text", 400'000)},
                         {"error", err.empty() ? Json() : Json(err)}, {"labels", std::move(labels)},
                         {"stats", number_stats(c["stats"], {"tokens", "tps", "time", "ttft"})}});
}

std::expected<Json, app::HttpError> clean_votes(const Json& v, std::size_t n) {
    if (!v.is_object()) return std::unexpected(http_error(400, "Votes are an object."));
    const Json& best = v["best"];
    if (!best.is_null()) {
        const std::int64_t limit = static_cast<std::int64_t>(std::max<std::size_t>(n, 1));
        if (!best.is_int() || best.int_or(-1) < 0 || best.int_or(-1) >= limit)
            return std::unexpected(http_error(400, "The best answer is the index of an answer."));
    }
    return Json::object({{"best", best}});
}

Json models_of(const Json& answers) {
    Json out = Json::array();
    for (const Json& a : answers.items()) out.push_back(a["model"]);
    return out;
}

// chatx._katex_css: the stylesheet with its woff2 fonts inlined as data: URLs (cached after the first read).
Result<std::string> katex_css(const std::string& root) {
    static std::mutex mutex;   // guards cache
    static std::optional<std::string> cache;
    std::scoped_lock lock(mutex);
    if (cache) return *cache;
    const std::string base = root + "/static/vendor/katex";
    TRY_ASSIGN(css, fs::read_file(base + "/katex.min.css", 16 * 1024 * 1024));
    TRY_ASSIGN(rx, textlib::Regex::compile(R"(src:url\(fonts/([\w-]+)\.woff2\) format\("woff2"\)[^;}]*)"));
    TRY_ASSIGN(out, rx->sub([&](const textlib::Match& m) -> std::string {
        const std::string file = base + "/fonts/" + std::string(m.group(1).value_or("")) + ".woff2";
        auto font = fs::read_file(file, 16 * 1024 * 1024);
        if (!font) return std::string(m.group(0).value_or(""));
        return "src:url(data:font/woff2;base64," + encoding::base64_encode(*font) + ") format(\"woff2\")";
    }, *css));
    cache = *out;
    return *cache;
}

Status install_chatx(app::Routes& routes, Services& svc) {
    Services* s = &svc;
    auto may_share = [](const Context& ctx) { return ctx.me().is_admin() || ctx.me().is_builder(); };

    if (auto st = routes.post("/api/attachments/extract", [s](Context& ctx) -> HandlerResult {
            TRY_ASSIGN(data, read_body(ctx, kExtractLimitMb));
            if (data->empty()) return std::unexpected(http_error(400, "The file is empty."));
            const std::string name(ctx.query("name").value_or("file"));
            const bool vision = ctx.query("vision").value_or("0") == "1";
            TRY_ASSIGN(out, extract_attachment(name, *data, std::filesystem::path(s->paths().runtime) / "chats-extract", vision));
            return json(std::move(*out));
        }); !st) return st;

    // The text in pictures the chat page took itself (the frames of a video), for a model that cannot see. Body: a
    // picture bundle (feat_knowledge::kPictureBundleMagic, then little-endian u32-prefixed names and JPEG data).
    if (auto st = routes.post("/api/attachments/pictures", [s](Context& ctx) -> HandlerResult {
            TRY_ASSIGN(data, read_body(ctx, kExtractLimitMb));
            if (!data->starts_with(feat_knowledge::kPictureBundleMagic)) return std::unexpected(http_error(400, "Expected a picture bundle."));
            auto batch = feat_knowledge::pictures(std::filesystem::path(s->paths().runtime) / "kb-extract", *data, false);
            if (!batch) return std::unexpected(batch.error().status == 503 ? app::to_http_error(batch.error()) : http_error(422, batch.error().message));
            Json items = Json::array();
            for (const auto& it : batch->items) items.push_back(Json::object({{"name", it.name}, {"text", it.text}}));
            return json(Json::object({{"items", std::move(items)}}));
        }); !st) return st;

    if (auto st = routes.get("/api/chats/{chat_id}/share", [s](Context& ctx) -> HandlerResult {
            TRY_ASSIGN(reasoning, ctx.query_int("reasoning"));
            TRY_ASSIGN(tools, ctx.query_int("tools"));
            auto store = store_of(*s);
            if (!store) return std::unexpected(http_error(503, "Chats are not available in this build."));
            TRY_ASSIGN(chat, store->mine(ctx, ctx.path_param("chat_id")));
            const std::string& app_name = s->config().branding.app_name;
            TRY_DB(page, render_chat(*chat, reasoning->value_or(1) != 0, tools->value_or(1) != 0, s->paths().uploads,
                                     app_name.empty() ? "Astrala" : app_name, now_unix()));
            return Reply(app::download_reply(std::move(*page), "text/html; charset=utf-8", file_stem(*chat) + ".html"));
        }); !st) return st;

    // ---- prompt library
    auto visible_prompt = [s](const Context& ctx, std::string_view pid) -> std::expected<db::Row, app::HttpError> {
        if (!prompt_id_ok(pid)) return std::unexpected(http_error(404, "No such prompt"));
        auto row = s->db().one("SELECT * FROM prompts WHERE id=?", {Value(pid)});
        if (!row) return std::unexpected(app::to_http_error(row.error()));
        if (!*row || ((*row)->text_or("user_id", "") != ctx.me().id && !(*row)->truthy("shared")))
            return std::unexpected(http_error(404, "No such prompt"));
        return std::move(**row);
    };

    if (auto st = routes.get("/api/prompts", [s, may_share](Context& ctx) -> HandlerResult {
            const std::string me = ctx.me().id;
            TRY_DB(rows, s->db().query("SELECT * FROM prompts WHERE user_id=? OR shared=1 ORDER BY updated DESC LIMIT 1000", {Value(me)}));
            const std::string q = ascii_lower(py_strip(ctx.query("q").value_or("")));
            Json out = Json::array();
            std::size_t n = 0;
            for (const auto& r : *rows) {
                if (!q.empty() && ascii_lower(r.text_or("title", "")).find(q) == std::string::npos &&
                    ascii_lower(r.text_or("text", "")).find(q) == std::string::npos &&
                    ascii_lower(r.text_or("tags", "")).find(q) == std::string::npos)
                    continue;
                if (n++ >= 500) break;
                out.push_back(prompt_out(r, me));
            }
            return json(Json::object({{"prompts", std::move(out)}, {"can_share", may_share(ctx) && ctx.services().config().is_server()}}));
        }); !st) return st;

    if (auto st = routes.post("/api/prompts", [s, may_share](Context& ctx) -> HandlerResult {
            TRY_ASSIGN(body, ctx.json_object());
            TRY_ASSIGN(f, prompt_fields(*body, false));
            const bool shared = (*body)["shared"].truthy();
            if (shared && !may_share(ctx)) return std::unexpected(http_error(403, "Only builders and admins can share prompts with everyone."));
            const double now = now_unix();
            db::NamedParams row = {{"id", Value(new_id())}, {"user_id", Value(ctx.me().id)}};
            for (auto& kv : *f) row.push_back(std::move(kv));
            row.emplace_back("shared", Value(shared ? 1 : 0));
            row.emplace_back("created", Value(now));
            row.emplace_back("updated", Value(now));
            const std::string id = *row[0].second.as_text();
            TRY_DB(ins, s->db().insert("prompts", row));
            TRY_DB(back, s->db().one("SELECT * FROM prompts WHERE id=?", {Value(id)}));
            if (!*back) return std::unexpected(http_error(500, "prompt vanished"));
            return json(prompt_out(**back, ctx.me().id));
        }); !st) return st;

    if (auto st = routes.get("/api/prompts/export", [s](Context& ctx) -> HandlerResult {
            TRY_DB(rows, s->db().query("SELECT * FROM prompts WHERE user_id=? ORDER BY created", {Value(ctx.me().id)}));
            Json list = Json::array();
            for (const auto& r : *rows)
                list.push_back(Json::object({{"title", std::string(r.text_or("title", ""))}, {"text", std::string(r.text_or("text", ""))},
                                             {"tags", parse_or(r.text_or("tags", ""), "[]")}}));
            const Json data = Json::object({{"astrala_prompts", 1}, {"prompts", std::move(list)}});
            return Reply(app::download_reply(dumps_indent(data, 1), "application/json", "prompts.json"));
        }); !st) return st;

    if (auto st = routes.post("/api/prompts/import", [s](Context& ctx) -> HandlerResult {
            TRY_ASSIGN(raw, read_body(ctx, kImportLimitMb));
            std::string_view textv = *raw;
            if (textv.starts_with("\xEF\xBB\xBF")) textv.remove_prefix(3);   // json.loads(bytes) accepts a UTF-8 BOM
            auto data = Json::parse(raw->empty() ? std::string_view("null") : textv);
            if (!data) return std::unexpected(http_error(400, "That is not a JSON file."));
            const Json items = data->is_object() ? (*data)["prompts"] : *data;
            if (!items.is_array()) return std::unexpected(http_error(400, "Expected a list of prompts."));
            if (items.size() > kMaxPromptsImport) return std::unexpected(http_error(400, std::format("At most {} prompts at once.", kMaxPromptsImport)));
            const double now = now_unix();
            std::int64_t n = 0, skipped = 0;
            for (const Json& it : items.items()) {
                auto f = prompt_fields(it.is_object() ? it : Json::object(), false);
                if (!f) {
                    ++skipped;
                    continue;
                }
                db::NamedParams row = {{"id", Value(new_id())}, {"user_id", Value(ctx.me().id)}};
                for (auto& kv : *f) row.push_back(std::move(kv));
                row.emplace_back("shared", Value(0));
                row.emplace_back("created", Value(now));
                row.emplace_back("updated", Value(now));
                TRY_DB(ins, s->db().insert("prompts", row));
                ++n;
            }
            return json(Json::object({{"imported", static_cast<long long>(n)}, {"skipped", static_cast<long long>(skipped)}}));
        }); !st) return st;

    if (auto st = routes.put("/api/prompts/{pid}", [s, visible_prompt, may_share](Context& ctx) -> HandlerResult {
            TRY_ASSIGN(body, ctx.json_object());
            const std::string pid(ctx.path_param("pid"));
            TRY_ASSIGN(row, visible_prompt(ctx, pid));
            if (row->text_or("user_id", "") != ctx.me().id) return std::unexpected(http_error(403, "This shared prompt belongs to someone else."));
            TRY_ASSIGN(f, prompt_fields(*body, true));
            if (body->contains("shared")) {
                const bool shared = (*body)["shared"].truthy();
                if (shared && !may_share(ctx)) return std::unexpected(http_error(403, "Only builders and admins can share prompts with everyone."));
                f->emplace_back("shared", Value(shared ? 1 : 0));
            }
            f->emplace_back("updated", Value(now_unix()));
            std::string set;
            std::vector<Value> args;
            for (auto& [k, v] : *f) {
                set += (set.empty() ? "" : ", ") + k + "=?";
                args.push_back(std::move(v));
            }
            args.emplace_back(pid);
            args.emplace_back(std::string(row->text_or("user_id", "")));
            TRY_DB(upd, s->db().execute("UPDATE prompts SET " + set + " WHERE id=? AND user_id=?", args));
            TRY_DB(back, s->db().one("SELECT * FROM prompts WHERE id=?", {Value(pid)}));
            if (!*back) return std::unexpected(http_error(404, "No such prompt"));
            return json(prompt_out(**back, ctx.me().id));
        }); !st) return st;

    if (auto st = routes.del("/api/prompts/{pid}", [s, visible_prompt](Context& ctx) -> HandlerResult {
            const std::string pid(ctx.path_param("pid"));
            TRY_ASSIGN(row, visible_prompt(ctx, pid));
            if (row->text_or("user_id", "") != ctx.me().id && !ctx.me().is_admin())
                return std::unexpected(http_error(403, "This shared prompt belongs to someone else."));
            TRY_DB(del, s->db().execute("DELETE FROM prompts WHERE id=?", {Value(pid)}));
            return ok();
        }); !st) return st;

    // ---- preview frame
    if (auto st = routes.get("/canvas/frame", [](Context&) -> HandlerResult {
            app::RawReply r;
            r.content_type = "text/html; charset=utf-8";
            r.headers = {{"Content-Security-Policy", std::string(assets::kFrameCsp)}, {"X-Content-Type-Options", "nosniff"},
                         {"Referrer-Policy", "no-referrer"}, {"Cache-Control", "no-store"},
                         {"Permissions-Policy", "camera=(), microphone=(), geolocation=(), payment=(), usb=()"},
                         {"Cross-Origin-Resource-Policy", "same-origin"}};
            r.body = std::string(assets::kFrameHtml);
            return Reply(std::move(r));
        }); !st) return st;

    if (auto st = routes.get("/canvas/katex.css", [s](Context&) -> HandlerResult {
            TRY_DB(css, katex_css(s->paths().root));
            app::RawReply r;
            r.content_type = "text/css; charset=utf-8";
            r.headers = {{"Cache-Control", "public, max-age=86400"}, {"X-Content-Type-Options", "nosniff"}};
            r.body = std::move(*css);
            return Reply(std::move(r));
        }); !st) return st;

    // ---- compare / council runs
    auto my_run = [s](const Context& ctx, std::string_view rid) -> std::expected<db::Row, app::HttpError> {
        if (!prompt_id_ok(rid)) return std::unexpected(http_error(404, "No such run"));
        auto row = s->db().one("SELECT * FROM compare_runs WHERE id=? AND user_id=?", {Value(rid), Value(ctx.me().id)});
        if (!row) return std::unexpected(app::to_http_error(row.error()));
        if (!*row) return std::unexpected(http_error(404, "No such run"));
        return std::move(**row);
    };
    auto json_body = [](Context& ctx) -> std::expected<Json, app::HttpError> {
        auto raw = read_body(ctx, kCompareLimitMb);
        if (!raw) return std::unexpected(raw.error());
        std::string_view t = *raw;
        if (t.starts_with("\xEF\xBB\xBF")) t.remove_prefix(3);
        auto body = Json::parse(raw->empty() ? std::string_view("{}") : t);
        if (!body) return std::unexpected(http_error(400, "Invalid JSON."));
        if (!body->is_object()) return std::unexpected(http_error(400, "Expected an object."));
        return std::move(*body);
    };

    if (auto st = routes.get("/api/compare/runs", [s](Context& ctx) -> HandlerResult {
            TRY_ASSIGN(limit, ctx.query_int("limit"));
            TRY_DB(rows, s->db().query("SELECT * FROM compare_runs WHERE user_id=? ORDER BY created DESC LIMIT ?",
                                       {Value(ctx.me().id), Value(static_cast<long long>(std::clamp<std::int64_t>(limit->value_or(100), 1, 200)))}));
            Json runs = Json::array();
            for (const auto& r : *rows) runs.push_back(run_out(r, false));
            return json(Json::object({{"runs", std::move(runs)}, {"retention_days", kRetentionDays}}));
        }); !st) return st;

    if (auto st = routes.post("/api/compare/runs", [s, json_body](Context& ctx) -> HandlerResult {
            TRY_ASSIGN(body, json_body(ctx));
            const Json& p = (*body)["prompt"];
            const std::string prompt = p.truthy() ? py_str(p) : std::string();
            if (py_strip(prompt).empty()) return std::unexpected(http_error(400, "The prompt is empty."));
            const Json& answers_in = (*body)["answers"];
            TRY_ASSIGN(answers, clean_answers(answers_in.truthy() ? answers_in : Json::array()));
            Value council;
            if ((*body)["council"].truthy()) {
                TRY_ASSIGN(c, clean_council((*body)["council"]));
                council = Value(dumps(*c));
            }
            const Json& votes_in = (*body)["votes"];
            TRY_ASSIGN(votes, clean_votes(votes_in.truthy() ? votes_in : Json::object(), answers->size()));
            const double now = now_unix();
            const std::string id = new_id();
            const db::NamedParams row = {
                {"id", Value(id)}, {"user_id", Value(ctx.me().id)}, {"created", Value(now)}, {"updated", Value(now)},
                {"prompt", Value(std::string(cp_prefix(prompt, 100'000)))}, {"system", Value(text_field(*body, "system", 50'000))},
                {"models", Value(dumps_ascii(models_of(*answers)))}, {"answers", Value(dumps(*answers))},
                {"stats", Value("{}")}, {"council", council}, {"votes", Value(dumps_ascii(*votes))}};
            TRY_DB(ins, s->db().insert("compare_runs", row));
            TRY_DB(back, s->db().one("SELECT * FROM compare_runs WHERE id=?", {Value(id)}));
            if (!*back) return std::unexpected(http_error(500, "run vanished"));
            return json(run_out(**back, true));
        }); !st) return st;

    if (auto st = routes.get("/api/compare/runs/{rid}", [my_run](Context& ctx) -> HandlerResult {
            TRY_ASSIGN(row, my_run(ctx, ctx.path_param("rid")));
            return json(run_out(*row, true));
        }); !st) return st;

    if (auto st = routes.put("/api/compare/runs/{rid}", [s, my_run, json_body](Context& ctx) -> HandlerResult {
            const std::string rid(ctx.path_param("rid"));
            TRY_ASSIGN(row, my_run(ctx, rid));
            TRY_ASSIGN(body, json_body(ctx));
            std::vector<std::pair<std::string, Value>> f;
            std::size_t n = parse_or(row->text_or("answers", ""), "[]").size();
            if (body->contains("answers")) {
                TRY_ASSIGN(answers, clean_answers((*body)["answers"]));
                f.emplace_back("answers", Value(dumps(*answers)));
                f.emplace_back("models", Value(dumps_ascii(models_of(*answers))));
                n = answers->size();
            }
            if (body->contains("council")) {
                TRY_ASSIGN(c, clean_council((*body)["council"]));
                f.emplace_back("council", c->is_null() ? Value() : Value(dumps(*c)));
            }
            if (body->contains("votes")) {
                TRY_ASSIGN(v, clean_votes((*body)["votes"], n));
                f.emplace_back("votes", Value(dumps_ascii(*v)));
            }
            f.emplace_back("updated", Value(now_unix()));
            std::string set;
            std::vector<Value> args;
            for (auto& [k, v] : f) {
                set += (set.empty() ? "" : ", ") + k + "=?";
                args.push_back(std::move(v));
            }
            args.emplace_back(rid);
            args.emplace_back(std::string(row->text_or("user_id", "")));
            TRY_DB(upd, s->db().execute("UPDATE compare_runs SET " + set + " WHERE id=? AND user_id=?", args));
            TRY_ASSIGN(back, my_run(ctx, rid));
            return json(run_out(*back, true));
        }); !st) return st;

    if (auto st = routes.del("/api/compare/runs/{rid}", [s, my_run](Context& ctx) -> HandlerResult {
            const std::string rid(ctx.path_param("rid"));
            TRY_ASSIGN(row, my_run(ctx, rid));
            TRY_DB(del, s->db().execute("DELETE FROM compare_runs WHERE id=? AND user_id=?", {Value(rid), Value(ctx.me().id)}));
            return ok();
        }); !st) return st;
    return {};
}

}   // namespace

Status install_chats_routes(app::Routes& routes, Services& svc) { return install_chats(routes, svc); }
Status install_chatcore_routes(app::Routes& routes, Services& svc) { return install_chatcore(routes, svc); }
Status install_chatx_routes(app::Routes& routes, Services& svc) { return install_chatx(routes, svc); }

Json chatx_maintenance(Services& svc) {
    const double cut = now_unix() - static_cast<double>(kRetentionDays) * 86400;
    auto r = svc.db().execute("DELETE FROM compare_runs WHERE created < ?", {Value(cut)});
    return Json::object({{"compare_runs_removed", r ? static_cast<long long>(r->rowcount) : 0LL}});
}

}   // namespace astrala::feat_chats
