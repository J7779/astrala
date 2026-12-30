// Python reference: server.py (knowledge-base section: _kb, _kb_by_id, kb_new, _source_view, kb_info, kb_add,
// kb_upload, kb_remove, kb_index, kb_query, _read_body; embedding_models; _my_chat) and astrala/features/knowledgex.py
// (_id, _src, _chunk, _source_view, _upsert_src, _query, _scan, watch_once, _temp_kb, _my_temp, drop_temp, install,
// _register_tools, maintenance).
#include "routes.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <format>

#include "astrala/app/errors.hpp"
#include "astrala/base/pathsep.hpp"
#include "astrala/app/policy.hpp"
#include "astrala/base/ids.hpp"
#include "astrala/base/text.hpp"
#include "astrala/db/database.hpp"
#include "astrala/db/json.hpp"
#include "astrala/db/vectors.hpp"
#include "astrala/feat_knowledge/crawler.hpp"
#include "astrala/feat_knowledge/text.hpp"
#include "astrala/netclient/guard.hpp"
#include "kb_internal.hpp"

namespace astrala::feat_knowledge {

namespace {

using app::Context;
using app::HandlerResult;
using app::HttpError;
using app::JsonReply;

std::unexpected<HttpError> err(int status, std::string msg) { return std::unexpected(app::http_error(status, std::move(msg))); }

// Python ValueError -> 400 str(e); anything else as the core maps library errors.
std::unexpected<HttpError> value_error(const Error& e) {
    if (e.code == "ValueError") return err(400, e.message);
    return std::unexpected(app::to_http_error(e));
}

bool valid_id(std::string_view v) {
    if (v.empty() || v.size() > 64) return false;
    return std::all_of(v.begin(), v.end(), [](char c) { return (std::isalnum(static_cast<unsigned char>(c)) != 0 && static_cast<unsigned char>(c) < 0x80) || c == '_' || c == '-'; });
}

// str(v or "")
std::string str_or_empty(const Json& v) { return v.truthy() ? (v.is_string() ? v.str() : py_str(v)) : std::string(); }

// features/knowledgex._id
std::expected<std::string, HttpError> check_id(const Json& v, std::string_view what) {
    std::string s = str_or_empty(v);
    if (!valid_id(s)) return std::unexpected(app::http_error(400, std::format("Invalid {}.", what)));
    return s;
}

std::string strip(std::string_view s) { return to_utf8(py_strip(to_u32(s))); }

// Python int(x) for a JSON value (str with blanks/sign/underscores between digits, int, float truncated, bool).
std::optional<std::int64_t> py_int(const Json& v) {
    if (v.is_bool()) return v.bool_or(false) ? 1 : 0;
    if (v.is_int()) return v.int_or(0);
    if (v.is_number()) {
        const double d = v.double_or(0);
        if (!std::isfinite(d) || std::fabs(d) > 9e18) return std::nullopt;
        return static_cast<std::int64_t>(d);
    }
    if (!v.is_string()) return std::nullopt;
    std::string s = strip(v.str());
    std::string digits;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '_' && i > 0 && i + 1 < s.size() && std::isdigit(static_cast<unsigned char>(s[i - 1])) && std::isdigit(static_cast<unsigned char>(s[i + 1])))
            continue;
        digits += s[i];
    }
    if (digits.starts_with('+')) digits.erase(0, 1);
    std::int64_t x = 0;
    const auto r = std::from_chars(digits.data(), digits.data() + digits.size(), x);
    if (digits.empty() || r.ec != std::errc() || r.ptr != digits.data() + digits.size()) return std::nullopt;
    return x;
}

// The request body, refused past limit_mb (server._read_body's message).
std::expected<std::string, HttpError> read_body(Context& ctx, double limit_mb) {
    const auto limit = static_cast<std::size_t>(limit_mb * 1024 * 1024);
    const std::string msg = std::format("Too large: the limit is {} MB.", py_str(Json(limit_mb == std::floor(limit_mb) ? Json(static_cast<std::int64_t>(limit_mb)) : Json(limit_mb))));
    if (auto cl = ctx.header("content-length")) {
        std::uint64_t n = 0;
        const auto r = std::from_chars(cl->data(), cl->data() + cl->size(), n);
        if (r.ec == std::errc() && n > limit) return std::unexpected(app::http_error(413, msg));
    }
    auto b = ctx.bytes(limit);
    if (!b) {
        if (b.error().status == 413) return std::unexpected(app::http_error(413, msg));
        return std::unexpected(b.error());
    }
    return std::move(*b);
}

struct Env {
    app::Services* svc;
    std::shared_ptr<KnowledgeStore> store;
    std::shared_ptr<EmbeddingsService> emb;
    std::shared_ptr<WatchState> watch;
    [[nodiscard]] bool server() const { return svc->config().is_server(); }
    [[nodiscard]] db::Database& db() const { return svc->db(); }
};

// server._kb
std::expected<std::pair<Json, Json>, HttpError> kb_check(const Env& env, const Context& ctx, const std::string& agent_id, std::string_view kb_id) {
    Json a;
    if (valid_id(agent_id)) {
        auto r = agent_row(env.svc, env.db(), agent_id);
        if (!r) return std::unexpected(app::to_http_error(r.error()));
        a = std::move(*r);
    }
    Json kb;
    if (a.is_object())
        for (const auto& k : a["knowledge"].items())
            if (k.is_object() && k["id"].is_string() && k["id"].str() == kb_id) {
                kb = k;
                break;
            }
    if (!a.is_object() || kb.is_null() || (env.server() && !app::can_edit_agent(a, ctx.me())))
        return std::unexpected(app::http_error(404, "No such knowledge base. Save the agent first."));
    return std::pair{std::move(a), std::move(kb)};
}

// server._kb_by_id: nullopt when no saved agent refers to it.
std::expected<std::optional<std::pair<Json, Json>>, HttpError> kb_by_id(const Env& env, const Context& ctx, std::string_view kb_id) {
    if (!valid_id(kb_id)) return std::nullopt;
    auto a = owner_of_kb(env.svc, env.db(), kb_id);
    if (!a) return std::unexpected(app::to_http_error(a.error()));
    if (!a->is_object()) return std::nullopt;
    auto r = kb_check(env, ctx, (*a)["id"].is_string() ? (*a)["id"].str() : std::string(), kb_id);
    if (!r) return std::unexpected(r.error());
    return std::optional(std::move(*r));
}

std::string basename_of(std::string_view s) {
    const auto p = astrala::text::last_separator(s);
    return std::string(p == std::string_view::npos ? s : s.substr(p + 1));
}

// server._source_view
Json source_view(const Env& env, const Context& ctx, Json src) {
    const std::string kind = src["kind"].is_string() ? src["kind"].str() : "";
    if (env.server() && !ctx.me().is_admin() && (kind == "upload" || kind == "file" || kind == "folder") && src["ref"].truthy()) {
        std::string ref = py_str(src["ref"]);
        while (!ref.empty() && ref.back() == '/') ref.pop_back();
        src.set("ref", basename_of(ref));
    }
    return src;
}

Json parse_or(std::string_view text, Json fallback) {
    if (text.empty()) return fallback;
    auto j = Json::parse(text);
    return j ? *j : fallback;
}

// features/knowledgex._source_view
Json source_view_x(const Env& env, const Context& ctx, Json s) {
    auto x = env.db().one("SELECT tags, options, watch, state FROM kbx_sources WHERE source_id=?", {db::Value(s["id"].str())});
    std::string tags, options, state;
    bool watch = false;
    if (x && *x) {
        tags = std::string((*x)->text_or("tags", ""));
        options = std::string((*x)->text_or("options", ""));
        state = std::string((*x)->text_or("state", ""));
        watch = (*x)->truthy("watch");
    }
    s.set("tags", parse_or(tags, Json::array()));
    s.set("watch", watch);
    s.set("options", parse_or(options, Json::object()));
    s.set("state", parse_or(state, Json()));
    const std::string kind = s["kind"].is_string() ? s["kind"].str() : "";
    if ((kind == "file" || kind == "folder" || kind == "upload") && s["ref"].truthy() && env.server() && !ctx.me().is_admin()) {
        std::string ref = py_str(s["ref"]);
        while (ref.size() > 1 && ref.back() == '/') ref.pop_back();   // Path(...).name
        s.set("ref", basename_of(ref));
    }
    return s;
}

void upsert_src(db::Database& db, const std::string& sid, const std::string& kb_id, std::initializer_list<std::pair<std::string_view, db::Value>> cols) {
    (void)db.execute("INSERT OR IGNORE INTO kbx_sources (source_id, kb_id, updated) VALUES (?,?,?)", {db::Value(sid), db::Value(kb_id), db::Value(detail::now())});
    for (const auto& [k, v] : cols) {
        const std::string sql = std::format("UPDATE kbx_sources SET {}=?, updated=? WHERE source_id=?", k);   // k: fixed column names below
        (void)db.execute(sql, {v, db::Value(detail::now()), db::Value(sid)});
    }
}

std::string dumps(const Json& v) { return python_json_dumps(v, PythonDumpOptions{}); }

// features/knowledgex._src
std::expected<Json, HttpError> src_of(const Env& env, std::string_view kb_id, const Json& source_id) {
    auto id = check_id(source_id, "source");
    if (!id) return std::unexpected(id.error());
    auto row = env.db().one("SELECT * FROM kb_sources WHERE id=? AND kb_id=?", {db::Value(*id), db::Value(kb_id)});
    if (!row) return std::unexpected(app::to_http_error(row.error()));
    if (!*row) return std::unexpected(app::http_error(404, "No such source."));
    return db::to_json(**row, db::BlobPolicy::null).value_or(Json::object());
}

// features/knowledgex._chunk
std::expected<Json, HttpError> chunk_of(const Env& env, std::string_view kb_id, std::string_view chunk_id) {
    const auto cid = py_int(Json(std::string(chunk_id)));
    if (!cid) return err(400, "Invalid chunk.");
    auto row = env.db().one("SELECT c.id, c.source_id, c.title, c.locator, c.ord, c.text, c.emb IS NOT NULL AS has_vec, m.doc, m.url, "
                            "m.pos_start AS start, m.pos_end AS end, m.page, COALESCE(m.disabled,0) AS disabled, COALESCE(m.edited,0) AS edited "
                            "FROM kb_chunks c LEFT JOIN kbx_chunks m ON m.chunk_id=c.id WHERE c.id=? AND c.kb_id=?",
                            {db::Value(static_cast<long long>(*cid)), db::Value(kb_id)});
    if (!row) return std::unexpected(app::to_http_error(row.error()));
    if (!*row) return err(404, "No such chunk.");
    return db::to_json(**row, db::BlobPolicy::null).value_or(Json::object());
}

// server._my_chat
std::expected<void, HttpError> my_chat(const Env& env, const Context& ctx, std::string_view chat_id) {
    if (!valid_id(chat_id)) return err(404, "No such chat");
    // db.get_session(chat_id, uid()): uid() is None in local mode (no owner filter), the account id in server mode
    const bool server = env.server();
    auto r = server ? env.db().one("SELECT 1 x FROM sessions WHERE id=? AND user_id=?", {db::Value(chat_id), db::Value(ctx.uid())})
                    : env.db().one("SELECT 1 x FROM sessions WHERE id=?", {db::Value(chat_id)});
    if (!r) return std::unexpected(app::to_http_error(r.error()));
    if (!*r) return err(404, "No such chat");
    return {};
}

Json temp_kb(std::string_view kb_id) {
    return normalize_kb(Json::object({{"id", std::string(kb_id)}, {"name", "Chat file"}, {"retrieval", "hybrid"}, {"top_k", 5}}));
}

std::unexpected<HttpError> missing(std::string_view where, std::string_view name) {
    Json loc = Json::array();
    loc.push_back(std::string(where));
    loc.push_back(std::string(name));
    return std::unexpected(app::missing_error(std::move(loc)));
}

std::expected<std::string, HttpError> required_query(const Context& ctx, std::string_view name) {
    auto v = ctx.query(name);
    if (!v) return missing("query", name);
    return std::string(*v);
}

Json ok() { return Json::object({{"ok", true}}); }

HandlerResult reply(Json body) { return JsonReply{std::move(body), 200, {}}; }

// netguard.resolve_public(urlparse(url).hostname or "")
bool public_host(const Env& env, std::string_view url) {
    const std::string host = url_hostname(url);
    auto resolver = env.store->options().client.resolver ? env.store->options().client.resolver : netclient::system_resolver();
    return netclient::resolve_public(host, 80, *resolver).has_value();
}

// features/knowledgex._query
std::expected<Json, HttpError> run_query(const Env& env, const Context& ctx, const Json& kb, const Json& body, std::stop_token stop) {
    const std::string q = prefix_chars(strip(str_or_empty(body["q"])), 2000);
    if (q.empty()) return err(400, "Enter a question to test.");
    Json overrides = Json::object();
    if (body["overrides"].is_object())
        for (const auto& [k, v] : body["overrides"].members())
            if (k == "rerank" || k == "rerank_model" || k == "rewrite" || k == "multi_query" || k == "rewrite_model" || k == "parent_tokens" ||
                k == "ann" || k == "top_k")
                overrides.set(k, v);
    Json cx = body["context"];
    if (cx.is_string()) {
        std::vector<Json> lines;
        std::string_view s = cx.str();
        std::size_t i = 0;
        while (i <= s.size()) {
            std::size_t j = s.find_first_of("\r\n", i);
            if (j == std::string_view::npos) j = s.size();
            const std::string line(s.substr(i, j - i));
            if (!strip(line).empty()) lines.push_back(Json::object({{"role", "user"}, {"content", line}}));
            if (j < s.size() && s[j] == '\r' && j + 1 < s.size() && s[j + 1] == '\n') ++j;
            i = j + 1;
        }
        cx = Json::array();
        for (std::size_t k = lines.size() > 6 ? lines.size() - 6 : 0; k < lines.size(); ++k) cx.push_back(lines[k]);
    }
    SearchRequest req;
    req.kb = kb;
    req.query = q;
    if (body["method"].is_string()) req.method = body["method"].str();
    if (const auto t = py_int(body["top_k"].truthy() ? body["top_k"] : Json(0)); t && *t != 0) req.top_k = *t;
    req.filters = body["filters"];
    if (body["rerank"].is_string()) req.rerank = body["rerank"].str();
    req.context = cx.is_array() ? cx : Json();
    req.overrides = overrides;
    req.user = std::string(ctx.me().id);
    auto res = env.store->search(req, stop);
    if (!res) return std::unexpected(app::to_http_error(res.error()));
    if (body["compare"].truthy() && res->contains("before") && !(*res)["before"].is_null()) {
        req.rerank = "off";
        auto base = env.store->search(req, stop);
        if (!base) return std::unexpected(app::to_http_error(base.error()));
        Json bl = Json::array();
        for (const auto& r : (*base)["results"].items())
            bl.push_back(Json::object({{"chunk_id", r["chunk_id"]}, {"title", r["title"]}, {"locator", r["locator"]}, {"score", r["score"]}}));
        res->set("baseline", bl);
    }
    return std::move(*res);
}

}   // namespace

// ------------------------------------------------------------------------------------------------ server.py routes

Status install_kb_routes(app::Routes& routes, app::Services& svc, std::shared_ptr<KnowledgeStore> store, std::shared_ptr<EmbeddingsService> emb,
                         std::shared_ptr<WatchState> watch) {
    const Env env{&svc, std::move(store), std::move(emb), std::move(watch)};

    if (auto st = routes.get("/api/embeddings", [env](Context&) -> HandlerResult {
            Json out = env.emb->available();
            auto listed = env.svc->models().list_models(false, {});
            if (listed) {
                const Json& ms = listed->is_object() ? (*listed)["models"] : *listed;
                for (const auto& m : ms.items()) {
                    const std::string p = m["provider"].is_string() ? m["provider"].str() : "";
                    if (m["embedding"].truthy() && p != "mlx" && p != "llamacpp")
                        out.push_back(Json::object({{"id", m["id"]}, {"label", m["label"]}, {"provider", m["provider_label"]}, {"usable", true}, {"default", false}}));
                }
            }
            Json methods = Json::array();
            for (const char* m : {"hybrid", "dense", "bm25"}) methods.push_back(m);
            return reply(Json::object({{"models", out}, {"default", std::string(kDefaultEmbeddingModel)}, {"default_repo", std::string(kDefaultEmbeddingRepo)},
                                           {"methods", methods}, {"kb_defaults", kb_defaults()}}));
        });
        !st)
        return st;

    if (auto st = routes.post("/api/kb/new", [env](Context& ctx) -> HandlerResult {
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            const Json kb = new_kb((*body)["name"].truthy() ? py_str((*body)["name"]) : std::string("Knowledge base"));
            (void)db::kv_set(env.db(), "kb_creator:" + kb["id"].str(), Json::object({{"user", std::string(ctx.me().id)}, {"ts", detail::now()}}));
            return reply(kb);
        });
        !st)
        return st;

    if (auto st = routes.get("/api/kb/{kb_id}", [env](Context& ctx) -> HandlerResult {
            const std::string kb_id(ctx.path_param("kb_id"));
            auto owner = kb_by_id(env, ctx, kb_id);
            if (!owner) return std::unexpected(owner.error());
            auto srcs = env.store->sources(kb_id);
            if (!srcs) return std::unexpected(app::to_http_error(srcs.error()));
            if (!*owner && srcs->size() > 0 && env.server()) return err(404, "No such knowledge base.");
            Json views = Json::array();
            for (const auto& s : srcs->items()) views.push_back(source_view(env, ctx, s));
            auto stats = env.store->stats(kb_id);
            if (!stats) return std::unexpected(app::to_http_error(stats.error()));
            Json out = Json::object({{"sources", views}});
            for (const auto& [k, v] : stats->members()) out.set(k, v);
            return reply(out);
        });
        !st)
        return st;

    if (auto st = routes.post("/api/kb/{kb_id}/sources", [env](Context& ctx) -> HandlerResult {
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            const std::string kb_id(ctx.path_param("kb_id"));
            if (auto k = kb_check(env, ctx, str_or_empty((*body)["agent_id"]), kb_id); !k) return std::unexpected(k.error());
            const std::string kind = str_or_empty((*body)["kind"]);
            if (env.server() && (kind == "file" || kind == "folder") && !ctx.me().is_admin())
                return err(403, "Only an administrator can index files that are on the server. Upload the file instead.");
            const std::string ref = (*body)["ref"].truthy() ? py_str((*body)["ref"]) : std::string();
            if (env.server() && kind == "url" && !ctx.me().is_admin() && !public_host(env, ref)) return err(400, "That address is not allowed.");
            auto r = env.store->add_source(kb_id, kind, ref, (*body)["title"].truthy() ? py_str((*body)["title"]) : std::string());
            if (!r) return value_error(r.error());
            return reply(source_view(env, ctx, *r));
        });
        !st)
        return st;

    if (auto st = routes.post("/api/kb/{kb_id}/upload", [env](Context& ctx) -> HandlerResult {
            auto agent_id = required_query(ctx, "agent_id");
            if (!agent_id) return std::unexpected(agent_id.error());
            const std::string name = std::string(ctx.query("name").value_or("upload.txt"));
            const std::string kb_id(ctx.path_param("kb_id"));
            if (auto k = kb_check(env, ctx, *agent_id, kb_id); !k) return std::unexpected(k.error());
            auto data = read_body(ctx, static_cast<double>(env.svc->config().server.max_upload_mb));
            if (!data) return std::unexpected(data.error());
            std::string title = prefix_chars(basename_of(name), 120);
            if (title.empty()) title = "upload.txt";
            auto r = env.store->add_source(kb_id, "upload", "", title, *data);
            if (!r) return value_error(r.error());
            return reply(source_view(env, ctx, *r));
        });
        !st)
        return st;

    if (auto st = routes.del("/api/kb/{kb_id}/sources/{source_id}", [env](Context& ctx) -> HandlerResult {
            const std::string kb_id(ctx.path_param("kb_id"));
            auto owner = kb_by_id(env, ctx, kb_id);
            if (!owner) return std::unexpected(owner.error());
            if (!*owner && env.server()) return err(404, "No such knowledge base.");
            if (auto r = env.store->remove_source(kb_id, ctx.path_param("source_id")); !r) return std::unexpected(app::to_http_error(r.error()));
            return reply(ok());
        });
        !st)
        return st;

    if (auto st = routes.post("/api/kb/{kb_id}/index", [env](Context& ctx) -> HandlerResult {
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            const std::string kb_id(ctx.path_param("kb_id"));
            auto k = kb_check(env, ctx, str_or_empty((*body)["agent_id"]), kb_id);
            if (!k) return std::unexpected(k.error());
            std::optional<std::vector<std::string>> only;
            if ((*body)["sources"].is_array()) {
                only.emplace();
                for (const auto& s : (*body)["sources"].items())
                    if (s.is_string()) only->push_back(s.str());
            }
            const std::string agent = k->first["id"].str();
            db::Database* dbp = &env.db();
            app::Services* svcp = env.svc;
            return reply(env.store->start_index(k->second, only, [svcp, dbp, agent, kb_id](const std::optional<std::string>& m) {
                (void)set_kb_embedded(svcp, *dbp, agent, kb_id, m);
            }));
        });
        !st)
        return st;

    if (auto st = routes.post("/api/kb/{kb_id}/query", [env](Context& ctx) -> HandlerResult {
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            auto k = kb_check(env, ctx, str_or_empty((*body)["agent_id"]), ctx.path_param("kb_id"));
            if (!k) return std::unexpected(k.error());
            const std::string q = strip(str_or_empty((*body)["q"]));
            if (q.empty()) return err(400, "Enter a question to test.");
            SearchRequest req;
            req.kb = k->second;
            req.query = q;
            if ((*body)["method"].is_string()) req.method = (*body)["method"].str();
            if ((*body)["top_k"].truthy()) {
                const auto t = py_int((*body)["top_k"]);
                if (!t) return std::unexpected(app::http_error(500, "Internal Server Error"));
                req.top_k = *t;
            }
            req.user.clear();   // server.kb_query passes no user
            auto r = env.store->search(req, {});
            if (!r) return std::unexpected(app::to_http_error(r.error()));
            return reply(*r);
        });
        !st)
        return st;
    return {};
}

// ------------------------------------------------------------------------------------------------ knowledgex routes

Status install_kbx_routes(app::Routes& routes, app::Services& svc, std::shared_ptr<KnowledgeStore> store, std::shared_ptr<EmbeddingsService> emb,
                          std::shared_ptr<WatchState> watch) {
    const Env env{&svc, std::move(store), std::move(emb), std::move(watch)};
    auto kb_of = [env](const Context& ctx, const Json& agent_id, std::string_view kb_id) -> std::expected<std::pair<Json, Json>, HttpError> {
        const std::string a = str_or_empty(agent_id);
        auto id = check_id(Json(std::string(kb_id)), "knowledge base");
        if (!id) return std::unexpected(id.error());
        return kb_check(env, ctx, a, *id);
    };

    // ---- chat with this file
    if (auto st = routes.post("/api/kbx/chatfile", [env](Context& ctx) -> HandlerResult {
            auto chat_id = required_query(ctx, "chat_id");
            if (!chat_id) return std::unexpected(chat_id.error());
            const std::string name = std::string(ctx.query("name").value_or("file.txt"));
            if (auto id = check_id(Json(*chat_id), "chat"); !id) return std::unexpected(id.error());
            if (auto m = my_chat(env, ctx, *chat_id); !m) return std::unexpected(m.error());
            auto n = env.db().one("SELECT COUNT(*) n FROM kbx_temp WHERE chat_id=?", {db::Value(*chat_id)});
            if (n && *n && (*n)->int_or("n", 0) >= 10) return err(400, "This chat already has 10 files. Remove one first.");
            auto data = read_body(ctx, std::min(static_cast<double>(env.svc->config().server.max_upload_mb), 20.0));
            if (!data) return std::unexpected(data.error());
            const std::string kb_id = "tmp" + ids::token_hex(6);
            std::string title = prefix_chars(basename_of(name), 120);
            if (title.empty()) title = "file.txt";
            auto src = env.store->add_source(kb_id, "upload", "", title, *data);
            if (!src) return value_error(src.error());
            (void)env.db().insert("kbx_temp", {{"kb_id", db::Value(kb_id)}, {"chat_id", db::Value(*chat_id)}, {"user_id", db::Value(ctx.me().id)},
                                               {"name", db::Value(title)}, {"created", db::Value(detail::now())}});
            Json job = env.store->start_index(temp_kb(kb_id), std::nullopt);
            return reply(Json::object({{"kb_id", kb_id}, {"name", title}, {"source", (*src)["id"]}, {"job", job}}));
        });
        !st)
        return st;

    if (auto st = routes.get("/api/kbx/chatfile", [env](Context& ctx) -> HandlerResult {
            auto chat_id = required_query(ctx, "chat_id");
            if (!chat_id) return std::unexpected(chat_id.error());
            if (auto id = check_id(Json(*chat_id), "chat"); !id) return std::unexpected(id.error());
            if (auto m = my_chat(env, ctx, *chat_id); !m) return std::unexpected(m.error());
            auto rows = env.db().query("SELECT * FROM kbx_temp WHERE chat_id=? ORDER BY created", {db::Value(*chat_id)});
            if (!rows) return std::unexpected(app::to_http_error(rows.error()));
            Json out = Json::array();
            for (const auto& row : *rows) {
                if (env.server() && row.text_or("user_id", "") != ctx.me().id) continue;
                const std::string kb_id(row.text_or("kb_id", ""));
                auto stats = env.store->stats(kb_id);
                auto srcs = env.store->sources(kb_id);
                const Json src = srcs && srcs->size() > 0 ? (*srcs)[0] : Json::object();
                out.push_back(Json::object({{"kb_id", kb_id}, {"name", db::to_json(row["name"]).value_or(Json())}, {"created", db::to_json(row["created"]).value_or(Json())},
                                            {"chunks", stats ? (*stats)["chunks"] : Json(0)}, {"status", src["status"]}, {"error", src["error"]},
                                            {"job", stats ? (*stats)["job"] : Json()}}));
            }
            return reply(Json::object({{"files", out}}));
        });
        !st)
        return st;

    if (auto st = routes.post("/api/kbx/chatfile/query", [env](Context& ctx) -> HandlerResult {
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            auto chat_id = check_id((*body)["chat_id"], "chat");
            if (!chat_id) return std::unexpected(chat_id.error());
            if (auto m = my_chat(env, ctx, *chat_id); !m) return std::unexpected(m.error());
            const std::string q = prefix_chars(strip(str_or_empty((*body)["q"])), 2000);
            if (q.empty()) return err(400, "Enter a question.");
            const auto t = py_int((*body)["top_k"].truthy() ? (*body)["top_k"] : Json(5));
            if (!t) return std::unexpected(app::http_error(500, "Internal Server Error"));
            auto r = env.store->chat_file_search(*chat_id, ctx.me().id, q, std::clamp<std::int64_t>(*t, 1, 20), {});
            if (!r) return std::unexpected(app::to_http_error(r.error()));
            return reply(Json::object({{"results", *r}}));
        });
        !st)
        return st;

    if (auto st = routes.del("/api/kbx/chatfile/{kb_id}", [env](Context& ctx) -> HandlerResult {
            auto id = check_id(Json(std::string(ctx.path_param("kb_id"))), "id");
            if (!id) return std::unexpected(id.error());
            auto row = env.db().one("SELECT * FROM kbx_temp WHERE kb_id=?", {db::Value(*id)});
            if (!row) return std::unexpected(app::to_http_error(row.error()));
            if (!*row || (env.server() && (*row)->text_or("user_id", "") != ctx.me().id)) return err(404, "No such file.");
            if (auto m = my_chat(env, ctx, (*row)->text_or("chat_id", "")); !m) return std::unexpected(m.error());
            if (auto r = drop_temp(*env.store, *id); !r) return std::unexpected(app::to_http_error(r.error()));
            return reply(ok());
        });
        !st)
        return st;

    // ---- knowledge bases of an agent
    if (auto st = routes.get("/api/kbx/{kb_id}/info", [env, kb_of](Context& ctx) -> HandlerResult {
            const std::string kb_id(ctx.path_param("kb_id"));
            auto k = kb_of(ctx, Json(std::string(ctx.query("agent_id").value_or(""))), kb_id);
            if (!k) return std::unexpected(k.error());
            auto srcs = env.store->sources(kb_id);
            auto stats = env.store->stats(kb_id);
            if (!srcs || !stats) return std::unexpected(app::to_http_error(!srcs ? srcs.error() : stats.error()));
            Json views = Json::array();
            for (const auto& s : srcs->items()) views.push_back(source_view_x(env, ctx, s));
            Json out = Json::object({{"kb", k->second}, {"sources", views}});
            for (const auto& [kk, v] : stats->members()) out.set(kk, v);
            out.set("can_watch", !env.server() || ctx.me().is_admin());
            out.set("ann_min", kAnnMin);
            return reply(out);
        });
        !st)
        return st;

    if (auto st = routes.post("/api/kbx/{kb_id}/query", [env, kb_of](Context& ctx) -> HandlerResult {
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            auto k = kb_of(ctx, (*body)["agent_id"], ctx.path_param("kb_id"));
            if (!k) return std::unexpected(k.error());
            auto r = run_query(env, ctx, k->second, *body, {});
            if (!r) return std::unexpected(r.error());
            return reply(*r);
        });
        !st)
        return st;

    if (auto st = routes.post("/api/kbx/{kb_id}/crawl", [env, kb_of](Context& ctx) -> HandlerResult {
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            const std::string kb_id(ctx.path_param("kb_id"));
            auto k = kb_of(ctx, (*body)["agent_id"], kb_id);
            if (!k) return std::unexpected(k.error());
            const std::string url = prefix_chars(strip(str_or_empty((*body)["url"])), 2000);
            const std::string low = text::to_lower_ascii(url.substr(0, 8));
            if (!(low.starts_with("http://") || low.starts_with("https://"))) return err(400, "Enter a full http(s) URL to crawl.");
            if (env.server() && !public_host(env, url)) return err(400, "That address is not allowed.");
            auto opts = CrawlOptions::from_json(*body, env.server());
            if (!opts) return err(400, opts.error().message);
            std::string title = prefix_chars(str_or_empty((*body)["title"]), 120);
            auto src = env.store->add_source(kb_id, "crawl", url, title.empty() ? url : title);
            if (!src) return value_error(src.error());
            upsert_src(env.db(), (*src)["id"].str(), kb_id, {{"options", db::Value(dumps(opts->to_json()))}});
            const std::string agent = k->first["id"].str();
            db::Database* dbp = &env.db();
            app::Services* svcp = env.svc;
            Json job = env.store->start_index(k->second, std::vector<std::string>{(*src)["id"].str()}, [svcp, dbp, agent, kb_id](const std::optional<std::string>& m) {
                (void)set_kb_embedded(svcp, *dbp, agent, kb_id, m);
            });
            return reply(Json::object({{"source", *src}, {"job", job}, {"options", opts->to_json()}}));
        });
        !st)
        return st;

    if (auto st = routes.post("/api/kbx/{kb_id}/cancel", [env, kb_of](Context& ctx) -> HandlerResult {
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            const std::string kb_id(ctx.path_param("kb_id"));
            if (auto k = kb_of(ctx, (*body)["agent_id"], kb_id); !k) return std::unexpected(k.error());
            env.store->cancel(kb_id);
            return reply(ok());
        });
        !st)
        return st;

    if (auto st = routes.patch("/api/kbx/{kb_id}/sources/{source_id}", [env, kb_of](Context& ctx) -> HandlerResult {
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            const std::string kb_id(ctx.path_param("kb_id"));
            if (auto k = kb_of(ctx, (*body)["agent_id"], kb_id); !k) return std::unexpected(k.error());
            const Json sid_json(std::string(ctx.path_param("source_id")));
            auto src = src_of(env, kb_id, sid_json);
            if (!src) return std::unexpected(src.error());
            const std::string sid = (*src)["id"].str();
            if (body->contains("tags")) {
                upsert_src(env.db(), sid, kb_id, {{"tags", db::Value(dumps(clean_tags((*body)["tags"])))}});
                env.store->forget_index(kb_id);
            }
            if (body->contains("watch")) {
                if (env.server() && !ctx.me().is_admin()) return err(403, "Only an administrator can watch folders on the server.");
                const std::string kind = (*src)["kind"].str();
                const bool on = (*body)["watch"].truthy();
                if (on && kind != "file" && kind != "folder") return err(400, "Only files and folders on this machine can be watched.");
                upsert_src(env.db(), sid, kb_id,
                           {{"watch", db::Value(on ? 1 : 0)}, {"state", db::Value(dumps(Json::object({{"mode", on ? "watching" : "off"}, {"checked", Json()}})))}});
                env.watch->forget(sid);
            }
            if (body->contains("options") && (*src)["kind"].str() == "crawl") {
                auto opts = CrawlOptions::from_json((*body)["options"], env.server());
                if (!opts) return err(400, opts.error().message);
                upsert_src(env.db(), sid, kb_id, {{"options", db::Value(dumps(opts->to_json()))}});
            }
            auto fresh = src_of(env, kb_id, sid_json);
            if (!fresh) return std::unexpected(fresh.error());
            return reply(source_view_x(env, ctx, *fresh));
        });
        !st)
        return st;

    if (auto st = routes.get("/api/kbx/{kb_id}/sources/{source_id}/chunks", [env, kb_of](Context& ctx) -> HandlerResult {
            const std::string kb_id(ctx.path_param("kb_id"));
            auto offset = ctx.query_int("offset");
            if (!offset) return std::unexpected(offset.error());
            auto limit = ctx.query_int("limit");
            if (!limit) return std::unexpected(limit.error());
            if (auto k = kb_of(ctx, Json(std::string(ctx.query("agent_id").value_or(""))), kb_id); !k) return std::unexpected(k.error());
            const std::string source_id(ctx.path_param("source_id"));
            if (auto s = src_of(env, kb_id, Json(source_id)); !s) return std::unexpected(s.error());
            const std::int64_t off = std::max<std::int64_t>(offset->value_or(0), 0), lim = std::clamp<std::int64_t>(limit->value_or(50), 1, 200);
            std::string where = "c.source_id=? AND c.kb_id=?";
            db::Params args{db::Value(source_id), db::Value(kb_id)};
            const std::string q = strip(ctx.query("q").value_or(""));
            if (!q.empty()) {
                where += " AND c.text LIKE ? ESCAPE '\\'";
                std::string pat = "%";
                for (const char c : prefix_chars(q, 200)) {
                    if (c == '%' || c == '_' || c == '\\') pat += '\\';
                    pat += c;
                }
                args.push_back(db::Value(pat + "%"));
            }
            auto total = env.db().one("SELECT COUNT(*) n FROM kb_chunks c WHERE " + where, args);
            if (!total) return std::unexpected(app::to_http_error(total.error()));
            db::Params args2 = args;
            args2.push_back(db::Value(static_cast<long long>(lim)));
            args2.push_back(db::Value(static_cast<long long>(off)));
            auto rows = env.db().query("SELECT c.id, c.title, c.locator, c.ord, c.text, c.emb IS NOT NULL AS has_vec, m.doc, m.url, m.pos_start AS start, "
                                       "m.pos_end AS end, m.page, COALESCE(m.disabled,0) AS disabled, COALESCE(m.edited,0) AS edited FROM kb_chunks c "
                                       "LEFT JOIN kbx_chunks m ON m.chunk_id=c.id WHERE " + where + " ORDER BY c.id LIMIT ? OFFSET ?",
                                       args2);
            if (!rows) return std::unexpected(app::to_http_error(rows.error()));
            return reply(Json::object({{"total", (*total)->int_or("n", 0)}, {"offset", off}, {"chunks", db::to_json(*rows, db::BlobPolicy::null).value_or(Json::array())}}));
        });
        !st)
        return st;

    if (auto st = routes.get("/api/kbx/{kb_id}/chunks/{chunk_id}", [env, kb_of](Context& ctx) -> HandlerResult {
            const std::string kb_id(ctx.path_param("kb_id"));
            if (auto k = kb_of(ctx, Json(std::string(ctx.query("agent_id").value_or(""))), kb_id); !k) return std::unexpected(k.error());
            auto c = chunk_of(env, kb_id, ctx.path_param("chunk_id"));
            if (!c) return std::unexpected(c.error());
            const Json doc = (*c)["doc"].truthy() ? (*c)["doc"] : (*c)["title"];
            const std::int64_t ord = (*c)["ord"].int_or(0), id = (*c)["id"].int_or(0);
            auto near = env.db().query("SELECT c.id, c.text, c.locator FROM kb_chunks c LEFT JOIN kbx_chunks m ON m.chunk_id=c.id "
                                       "WHERE c.source_id=? AND COALESCE(m.doc, c.title)=? AND c.ord IN (?,?) ORDER BY c.ord",
                                       {db::Value((*c)["source_id"].str()), doc.is_string() ? db::Value(doc.str()) : db::Value(),
                                        db::Value(static_cast<long long>(ord - 1)), db::Value(static_cast<long long>(ord + 1))});
            if (!near) return std::unexpected(app::to_http_error(near.error()));
            Json before, after;
            for (const auto& n : *near) {
                const Json j = db::to_json(n).value_or(Json());
                if (before.is_null() && j["id"].int_or(0) < id) before = j;
                if (after.is_null() && j["id"].int_or(0) > id) after = j;
            }
            auto src = src_of(env, kb_id, (*c)["source_id"]);
            if (!src) return std::unexpected(src.error());
            return reply(Json::object({{"chunk", *c}, {"before", before}, {"after", after}, {"source", source_view_x(env, ctx, *src)}}));
        });
        !st)
        return st;

    if (auto st = routes.patch("/api/kbx/{kb_id}/chunks/{chunk_id}", [env, kb_of](Context& ctx) -> HandlerResult {
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            const std::string kb_id(ctx.path_param("kb_id"));
            auto k = kb_of(ctx, (*body)["agent_id"], kb_id);
            if (!k) return std::unexpected(k.error());
            const Json kb = normalize_kb(k->second);
            auto c = chunk_of(env, kb_id, ctx.path_param("chunk_id"));
            if (!c) return std::unexpected(c.error());
            std::optional<std::string> text;
            if (body->contains("text") && !(*body)["text"].is_null()) {
                text = strip(py_str((*body)["text"]));
                if (text->empty() || char_len(*text) > 20000) return err(400, "A chunk needs between 1 and 20000 characters.");
            }
            const bool disabled = body->contains("disabled") ? (*body)["disabled"].truthy() : (*c)["disabled"].truthy();
            const std::string doc = (*c)["doc"].truthy() ? (*c)["doc"].str() : (*c)["title"].is_string() ? (*c)["title"].str() : std::string();
            const std::string sid = (*c)["source_id"].str(), ctext = (*c)["text"].str();
            const std::int64_t ord = (*c)["ord"].int_or(0), cid = (*c)["id"].int_or(0);
            auto old = env.db().one("SELECT orig FROM kbx_edits WHERE source_id=? AND doc=? AND ord=?", {db::Value(sid), db::Value(doc), db::Value(static_cast<long long>(ord))});
            const std::string orig = old && *old ? std::string((*old)->text_or("orig", "")) : edit_key(ctext);
            const db::Value new_text = text ? db::Value(*text) : ((*c)["edited"].truthy() ? db::Value(ctext) : db::Value());
            (void)env.db().execute("INSERT OR REPLACE INTO kbx_edits (source_id,doc,ord,orig,text,disabled) VALUES (?,?,?,?,?,?)",
                                   {db::Value(sid), db::Value(doc), db::Value(static_cast<long long>(ord)), db::Value(orig), new_text, db::Value(disabled ? 1 : 0)});
            bool reembedded = false;
            if (text && *text != ctext) {
                db::Value emb;
                const std::string retrieval = kb["retrieval"].str();
                if (retrieval == "dense" || retrieval == "hybrid") {
                    const std::string title = (*c)["title"].is_string() ? (*c)["title"].str() : std::string();
                    auto v = env.store->embeddings().embed(kb["embedding_model"].str(), {title.empty() ? *text : title + "\n" + *text}, "passage", {});
                    if (v && !v->empty()) {
                        emb = db::floats_to_value(v->front());
                        reembedded = true;
                    }
                }
                (void)env.db().execute("UPDATE kb_chunks SET text=?, emb=? WHERE id=?", {db::Value(*text), emb, db::Value(static_cast<long long>(cid))});
            }
            (void)env.db().execute("INSERT OR IGNORE INTO kbx_chunks (chunk_id,kb_id,source_id,doc) VALUES (?,?,?,?)",
                                   {db::Value(static_cast<long long>(cid)), db::Value(kb_id), db::Value(sid), db::Value(doc)});
            (void)env.db().execute("UPDATE kbx_chunks SET disabled=?, edited=? WHERE chunk_id=?",
                                   {db::Value(disabled ? 1 : 0), db::Value(text || (*c)["edited"].truthy() ? 1 : 0), db::Value(static_cast<long long>(cid))});
            env.store->forget_index(kb_id);
            auto fresh = chunk_of(env, kb_id, ctx.path_param("chunk_id"));
            if (!fresh) return std::unexpected(fresh.error());
            fresh->set("reembedded", reembedded);
            return reply(*fresh);
        });
        !st)
        return st;

    if (auto st = routes.get("/api/kbx/{kb_id}/testset", [env, kb_of](Context& ctx) -> HandlerResult {
            const std::string kb_id(ctx.path_param("kb_id"));
            if (auto k = kb_of(ctx, Json(std::string(ctx.query("agent_id").value_or(""))), kb_id); !k) return std::unexpected(k.error());
            auto row = env.db().one("SELECT items, runs FROM kbx_testsets WHERE kb_id=?", {db::Value(kb_id)});
            std::string items, runs;
            if (row && *row) {
                items = std::string((*row)->text_or("items", ""));
                runs = std::string((*row)->text_or("runs", ""));
            }
            return reply(Json::object({{"items", parse_or(items, Json::array())}, {"runs", parse_or(runs, Json::array())}}));
        });
        !st)
        return st;

    if (auto st = routes.put("/api/kbx/{kb_id}/testset", [env, kb_of](Context& ctx) -> HandlerResult {
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            const std::string kb_id(ctx.path_param("kb_id"));
            if (auto k = kb_of(ctx, (*body)["agent_id"], kb_id); !k) return std::unexpected(k.error());
            const Json items = clean_items((*body)["items"]);
            (void)env.db().execute("INSERT INTO kbx_testsets (kb_id,user_id,items,runs,updated) VALUES (?,?,?,?,?) ON CONFLICT(kb_id) DO UPDATE "
                                   "SET items=excluded.items, updated=excluded.updated",
                                   {db::Value(kb_id), db::Value(ctx.me().id), db::Value(dumps(items)), db::Value("[]"), db::Value(detail::now())});
            return reply(Json::object({{"items", items}}));
        });
        !st)
        return st;

    if (auto st = routes.post("/api/kbx/{kb_id}/testset/run", [env, kb_of](Context& ctx) -> HandlerResult {
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            const std::string kb_id(ctx.path_param("kb_id"));
            auto k = kb_of(ctx, (*body)["agent_id"], kb_id);
            if (!k) return std::unexpected(k.error());
            auto row = env.db().one("SELECT items, runs FROM kbx_testsets WHERE kb_id=?", {db::Value(kb_id)});
            const Json items = row && *row ? parse_or((*row)->text_or("items", ""), Json::array()) : Json::array();
            if (!items.is_array() || items.size() == 0) return err(400, "Add questions with their expected sources first.");
            const auto kk = py_int((*body)["k"].truthy() ? (*body)["k"] : Json(5));
            if (!kk) return std::unexpected(app::http_error(500, "Internal Server Error"));
            const std::int64_t kv = std::clamp<std::int64_t>(*kk, 1, 20);
            Json overrides = Json::object();
            if ((*body)["overrides"].is_object())
                for (const auto& [key, v] : (*body)["overrides"].members())
                    if (key == "rerank" || key == "rerank_model" || key == "rewrite" || key == "multi_query" || key == "parent_tokens" || key == "ann")
                        overrides.set(key, v);
            std::optional<std::string> method;
            if ((*body)["method"].is_string()) {
                const std::string m = (*body)["method"].str();
                if (m == "hybrid" || m == "dense" || m == "bm25") method = m;
            }
            std::vector<Json> answers;
            for (const auto& it : items.items()) {
                SearchRequest req;
                req.kb = k->second;
                req.query = it["q"].str();
                req.method = method;
                req.top_k = kv;
                req.overrides = overrides;
                req.user = std::string(ctx.me().id);
                auto r = env.store->search(req, {});
                if (!r) return std::unexpected(app::to_http_error(r.error()));
                answers.push_back((*r)["results"]);
            }
            Json score = score_run(items, answers, kv);
            Json eff_in = k->second;
            for (const auto& [key, v] : overrides.members()) eff_in.set(key, v);
            const Json eff = normalize_kb(eff_in);
            score.set("settings", Json::object({{"method", method ? Json(*method) : eff["retrieval"]}, {"rerank", eff["rerank"]}, {"multi_query", eff["multi_query"]},
                                                {"rewrite", eff["rewrite"]}, {"parent_tokens", eff["parent_tokens"]}, {"k", kv}}));
            score.set("at", detail::now());
            Json runs = Json::array();
            Json first = Json::object();
            for (const std::string_view x : {"recall", "mrr", "k", "n", "settings", "at"}) first.set(x, score[x]);
            runs.push_back(first);
            const Json old = row && *row ? parse_or((*row)->text_or("runs", ""), Json::array()) : Json::array();
            for (const auto& r : old.items())
                if (runs.size() < 10) runs.push_back(r);
            (void)env.db().execute("UPDATE kbx_testsets SET runs=? WHERE kb_id=?", {db::Value(dumps(runs)), db::Value(kb_id)});
            score.set("runs", runs);
            return reply(score);
        });
        !st)
        return st;
    return {};
}

// ------------------------------------------------------------------------------------------------ background work

Status drop_temp(KnowledgeStore& store, std::string_view kb_id) {
    if (auto r = store.delete_kb(kb_id); !r) return r;
    if (auto r = store.database().execute("DELETE FROM kbx_temp WHERE kb_id=?", {db::Value(kb_id)}); !r) return std::unexpected(r.error());
    return {};
}

Json temp_maintenance(KnowledgeStore& store) {
    const double cutoff = detail::now() - kTempDays * 86400;
    std::int64_t gone = 0;
    auto rows = store.database().query("SELECT kb_id, chat_id, created FROM kbx_temp");
    if (rows) {
        for (const auto& row : *rows) {
            auto s = store.database().one("SELECT 1 x FROM sessions WHERE id=?", {row["chat_id"]});
            if (row.double_or("created", 0) < cutoff || !s || !*s) {
                (void)drop_temp(store, row.text_or("kb_id", ""));
                ++gone;
            }
        }
    }
    return Json::object({{"temp_removed", gone}});
}

void WatchState::forget(const std::string& source_id) {
    const std::lock_guard lock(mu);
    entries.erase(source_id);
}

namespace {

// features/knowledgex._scan
std::map<std::string, std::string> scan_source(const Json& src) {
    std::map<std::string, std::string> out;
    const std::string ref = src["ref"].str();
    auto sig = [](const FileStat& st) {
        return std::format("{}:{}", st.mtime_ns(), static_cast<long long>(st.size));
    };
    if (src["kind"].str() == "file") {
        if (const auto st = stat_path(std::filesystem::path(ref))) out[src["title"].is_string() ? src["title"].str() : std::string()] = sig(*st);
        return out;
    }
    static constexpr std::string_view kSkip[] = {".git", "node_modules", ".venv", "venv", "__pycache__", ".cache", "Library", ".Trash"};
    static constexpr std::string_view kExt[] = {".txt", ".md", ".markdown", ".rst", ".py", ".js", ".ts", ".tsx", ".jsx", ".json", ".yaml", ".yml",
                                                ".toml", ".ini", ".cfg", ".csv", ".tsv", ".html", ".htm", ".xml", ".css", ".sh", ".zsh", ".c",
                                                ".h", ".cpp", ".hpp", ".rs", ".go", ".java", ".kt", ".swift", ".rb", ".php", ".sql", ".tex",
                                                ".org", ".log", ".pdf", ".docx", ".pptx", ".xlsx", ".epub", ".eml", ".rtf", ".jsonl", ".ndjson",
                                                ".png", ".jpg", ".jpeg", ".tif", ".tiff", ".heic", ".bmp", ".gif", ".webp",
                                                ".mp3", ".wav", ".m4a", ".flac", ".ogg", ".aac", ".webm"};
    namespace stdfs = std::filesystem;
    std::vector<stdfs::path> stack{stdfs::path(ref)};
    while (!stack.empty()) {
        const stdfs::path root = stack.back();
        stack.pop_back();
        std::vector<std::string> dirs, names;
        std::error_code ec;
        for (stdfs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code e2;
            const std::string n = it->path().filename().string();
            if (it->is_directory(e2) && !it->is_symlink(e2)) dirs.push_back(n);
            else if (!it->is_directory(e2)) names.push_back(n);
        }
        std::ranges::sort(dirs);
        std::ranges::sort(names);
        for (const auto& n : names) {
            const auto dot = n.rfind('.');
            const std::string ext = dot == std::string::npos || dot == 0 ? std::string() : to_utf8(py_lower(to_u32(n.substr(dot))));
            if (n.starts_with('.') || std::find(std::begin(kExt), std::end(kExt), ext) == std::end(kExt)) continue;
            const stdfs::path p = root / n;
            const auto st = stat_path(p);
            if (!st) continue;
            out[p.lexically_relative(ref).string()] = sig(*st);
            if (out.size() >= kMaxFolderFiles) return out;
        }
        for (auto it = dirs.rbegin(); it != dirs.rend(); ++it)
            if (std::find(std::begin(kSkip), std::end(kSkip), *it) == std::end(kSkip) && !it->starts_with('.')) stack.push_back(root / *it);
    }
    return out;
}

}   // namespace

Json watch_once(KnowledgeStore& store, WatchState& watch) {
    db::Database& db = store.database();
    Json done = Json::array();
    auto list = db.query("SELECT x.source_id, x.kb_id FROM kbx_sources x WHERE x.watch=1");
    if (!list) return done;
    for (const auto& w : *list) {
        auto srow = db.one("SELECT * FROM kb_sources WHERE id=?", {w["source_id"]});
        if (!srow || !*srow) continue;
        const Json src = db::to_json(**srow, db::BlobPolicy::null).value_or(Json());
        const std::string kind = src["kind"].str(), sid = src["id"].str(), kb_id = src["kb_id"].str();
        if (kind != "file" && kind != "folder") continue;
        std::optional<std::map<std::string, std::string>> prev;
        {
            const std::lock_guard lock(watch.mu);
            auto& e = watch.entries[sid];
            if (e.busy) continue;
            prev = e.snap;
        }
        if (store.job(kb_id)["state"].str() == "running") continue;
        const auto snap = scan_source(src);
        std::map<std::string, std::string> indexed;
        if (auto rows = db.query("SELECT doc, sig FROM kbx_docs WHERE source_id=?", {db::Value(sid)}))
            for (const auto& r : *rows) indexed[std::string(r.text_or("doc", ""))] = std::string(r.text_or("sig", ""));
        std::vector<std::string> changed, removed;
        for (const auto& [d, sig] : snap)
            if (!indexed.contains(d) || indexed[d] != sig) changed.push_back(d);
        for (const auto& [d, _] : indexed)
            if (!snap.contains(d)) removed.push_back(d);
        Json state = Json::object({{"mode", "watching"}, {"files", static_cast<std::int64_t>(snap.size())}, {"checked", detail::now()}});
        {
            const std::lock_guard lock(watch.mu);
            watch.entries[sid].snap = snap;
        }
        auto oldrow = db.one("SELECT state FROM kbx_sources WHERE source_id=?", {db::Value(sid)});
        const Json old = oldrow && *oldrow ? parse_or((*oldrow)->text_or("state", ""), Json::object()) : Json::object();
        for (const std::string_view k : {"last_change", "last_result", "error"})
            if (old.is_object() && old.contains(k)) state.set(k, old[k]);
        if ((!changed.empty() || !removed.empty()) && prev && *prev == snap) {
            auto owner = owner_of_kb(store.services(), db, kb_id);
            Json kb;
            if (owner && owner->is_object())
                for (const auto& k : (*owner)["knowledge"].items())
                    if (k.is_object() && k["id"].is_string() && k["id"].str() == kb_id) kb = k;
            if (kb.is_null()) continue;
            {
                const std::lock_guard lock(watch.mu);
                watch.entries[sid].busy = true;
            }
            auto r = store.update_docs(kb, src, changed, removed);
            if (r) {
                state.set("last_change", detail::now());
                state.set("last_result", *r);
                state.set("error", (*r)["error"]);
                Json d = Json::object({{"source_id", sid}});
                for (const auto& [kk, v] : r->members()) d.set(kk, v);
                done.push_back(d);
            } else {
                state.set("error", prefix_chars(detail::py_error_text(r.error()), 300));
            }
            const std::lock_guard lock(watch.mu);
            watch.entries[sid].busy = false;
        } else if (!changed.empty() || !removed.empty()) {
            state.set("pending", static_cast<std::int64_t>(changed.size() + removed.size()));
        }
        upsert_src(db, sid, kb_id, {{"state", db::Value(dumps(state))}});
    }
    return done;
}

// ------------------------------------------------------------------------------------------------ agent tools

Status register_tools(app::Services& svc, std::shared_ptr<KnowledgeStore> store) {
    auto fn = [](std::string_view name, std::string_view desc, Json props, std::vector<std::string_view> required) {
        Json req = Json::array();
        for (auto r : required) req.push_back(std::string(r));
        return Json::object({{"type", "function"},
                             {"function", Json::object({{"name", std::string(name)}, {"description", std::string(desc)},
                                                        {"parameters", Json::object({{"type", "object"}, {"properties", std::move(props)}, {"required", req}})}})}});
    };
    auto prop = [](std::string_view d) { return Json::object({{"type", "string"}, {"description", std::string(d)}}); };
    app::ToolDef lookup;
    lookup.schema = fn("knowledge_lookup",
                       "Search this agent's knowledge base with optional metadata filters (source name, document type such as pdf/html/markdown/email, tag, "
                       "date range). Returns excerpts numbered for citation.",
                       Json::object({{"query", prop("What to look for.")},
                                     {"source", prop("Only sources whose name, path or URL contains this.")},
                                     {"type", prop("Only this document type (pdf, html, markdown, docx, pptx, email, text...).")},
                                     {"tag", prop("Only documents with this tag.")},
                                     {"date_from", prop("Only documents dated on or after this day (YYYY-MM-DD).")},
                                     {"date_to", prop("Only documents dated on or before this day (YYYY-MM-DD).")}}),
                       {"query"});
    lookup.label = "Knowledge lookup (filters)";
    lookup.read_only = true;
    lookup.available = [](const app::RunContext& run) { return run.agent().is_object() && run.agent()["knowledge"].truthy(); };
    lookup.handler = [store](const Json& args, app::RunContext& run) -> Result<app::ToolResult> {
        const Json& kbs = run.agent()["knowledge"];
        const std::string q = prefix_chars(to_utf8(py_strip(to_u32(args["query"].truthy() ? py_str(args["query"]) : std::string()))), 2000);
        if (!kbs.truthy() || q.empty()) return app::ToolResult{"No knowledge base or no query.", Json(), false};
        Json filters = Json::object();
        for (const std::string_view k : {"source", "type", "tag", "date_from", "date_to"})
            if (args[k].truthy()) filters.set(k, args[k]);
        std::vector<Json> merged;
        for (const auto& kb : kbs.items()) {
            SearchRequest req;
            req.kb = kb;
            req.query = q;
            req.filters = filters;
            req.user = run.user();
            auto r = store->search(req, run.stop_token());
            if (!r) return std::unexpected(r.error());
            for (const auto& x : (*r)["results"].items()) merged.push_back(x);
        }
        std::stable_sort(merged.begin(), merged.end(), [](const Json& a, const Json& b) { return a["score"].double_or(0) > b["score"].double_or(0); });
        if (merged.size() > 8) merged.resize(8);
        if (merged.empty()) return app::ToolResult{std::string("Nothing in the knowledge base matches") + (filters.size() > 0 ? " these filters." : "."), Json(), false};
        Json arr = Json::array();
        for (auto& m : merged) arr.push_back(m);
        return app::ToolResult{format_context(arr), Json::object({{"sources", public_sources(arr)}}), false};
    };
    if (auto st = svc.tools().add(std::move(lookup)); !st) return st;

    app::ToolDef chat_file;
    chat_file.schema = fn("chat_file_search",
                          "Search the files the user attached to this chat for reading (\"chat with this file\"). Returns the most relevant excerpts, "
                          "numbered for citation.",
                          Json::object({{"query", prop("What to look for in the attached files.")}}), {"query"});
    chat_file.label = "Search attached files";
    chat_file.read_only = true;
    chat_file.available = [store](const app::RunContext& run) {
        if (run.session_id().empty()) return false;
        auto r = store->database().one("SELECT 1 x FROM kbx_temp WHERE chat_id=? AND user_id=? LIMIT 1", {db::Value(run.session_id()), db::Value(run.user())});
        return r && r->has_value();
    };
    chat_file.handler = [store](const Json& args, app::RunContext& run) -> Result<app::ToolResult> {
        const std::string q = prefix_chars(to_utf8(py_strip(to_u32(args["query"].truthy() ? py_str(args["query"]) : std::string()))), 2000);
        if (run.session_id().empty() || q.empty()) return app::ToolResult{"No file is attached to this chat.", Json(), false};
        auto r = store->chat_file_search(run.session_id(), run.user(), q, 6, run.stop_token());
        if (!r) return std::unexpected(r.error());
        if (r->size() == 0) return app::ToolResult{"Nothing in the attached files matches.", Json(), false};
        return app::ToolResult{format_context(*r), Json::object({{"sources", public_sources(*r)}}), false};
    };
    return svc.tools().add(std::move(chat_file));
}

}   // namespace astrala::feat_knowledge
