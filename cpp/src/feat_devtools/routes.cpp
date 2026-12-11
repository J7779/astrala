// WP-16 feat_devtools: the 31 routes of the coding workbench. Python reference: astrala/features/devtools.py
// (2026-12-09). Every route is admin-only (POLICY, and me() again in each handler; the local owner is an admin), never
// reachable with a personal API key or a published agent's web key. Working directories are per account and are
// validated again on every use; every path is resolved inside one. State-changing actions write an audit_log row
// (tool "devtools.<action>").
#include <algorithm>
#include <chrono>
#include <format>
#include <memory>
#include <mutex>

#include "astrala/app/errors.hpp"
#include "astrala/app/feature.hpp"
#include "astrala/app/services.hpp"
#include "astrala/base/text.hpp"
#include "astrala/db/database.hpp"
#include "astrala/feat_agent/agent.hpp"
#include "astrala/feat_devtools/devtools.hpp"
#include "astrala/feat_devtools/gitops.hpp"
#include "internal.hpp"
#include "routes.hpp"
#if ASTRALA_HAVE_WORKSPACE
#include "astrala/feat_workspace/terminal.hpp"
#endif

namespace astrala::feat_devtools {

namespace fs = std::filesystem;
using app::Context;
using app::HandlerResult;
using app::http_error;
using app::HttpError;
using app::JsonReply;
using app::Reply;

namespace {

constexpr std::string_view kRulesSchema = R"(
CREATE TABLE IF NOT EXISTS permission_rules (
    id INTEGER PRIMARY KEY AUTOINCREMENT, user_id TEXT NOT NULL, effect TEXT NOT NULL, tool TEXT NOT NULL,
    pattern TEXT NOT NULL, created REAL NOT NULL);
CREATE INDEX IF NOT EXISTS permission_rules_user ON permission_rules(user_id);
CREATE TABLE IF NOT EXISTS audit_log (
    id INTEGER PRIMARY KEY AUTOINCREMENT, ts REAL NOT NULL, user_id TEXT, session_id TEXT, agent_id TEXT, tool TEXT,
    source TEXT, arguments TEXT, decision TEXT, how TEXT, ok INTEGER, duration REAL, result_size INTEGER, cwd TEXT);
CREATE INDEX IF NOT EXISTS audit_log_user_ts ON audit_log(user_id, ts);
)";

const std::map<std::string_view, std::string_view>& commit_styles() {
    static const std::map<std::string_view, std::string_view> m = {
        {"conventional", "Use the Conventional Commits format: `type(scope): summary` (types: feat, fix, docs, refactor, test, "
                         "chore, perf, build, ci), summary at most 72 characters, then a blank line and a short body if needed."},
        {"plain", "Write one summary line in the imperative mood, at most 72 characters, and nothing else."},
        {"detailed", "Write a summary line in the imperative mood (at most 72 characters), a blank line, then a few bullet "
                     "points describing what changed and why."},
    };
    return m;
}

HttpError err(int status, std::string_view message) { return http_error(status, std::string(message)); }

// call(): devtools.Invalid / GitError -> their status; anything else as an OSError (400) or 500.
HttpError to_err(const Error& e) {
    if (e.code == "invalid" || e.code == "git" || e.code == "forbidden" || e.code == "not_found" || e.code == "limit")
        return err(e.status ? e.status : 400, e.message);
    if (e.code == "io") return err(400, e.message);
    return app::to_http_error(e);
}

template <class T>
std::expected<T, HttpError> lift(Result<T> r) {
    if (!r) return std::unexpected(to_err(r.error()));
    return std::move(*r);
}

Reply ok(Json body) { return Reply(JsonReply{std::move(body), 200, {}}); }

bool valid_chat_id(std::string_view s) {
    if (s.empty() || s.size() > 64) return false;
    return std::ranges::all_of(s, [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-'; });
}

// redact() + summarize_args(): secret-looking keys hidden, JSON text cut at 2000 characters.
Json redact(const Json& v, int depth = 0) {
    if (depth > 6) return Json("…");
    if (v.is_object()) {
        Json out = Json::object();
        for (const auto& [k, x] : v.members()) {
            const std::string low = to_lower_ascii(k);
            const bool secret = std::ranges::any_of(std::array<std::string_view, 6>{"key", "token", "secret", "password", "passwd", "authorization"},
                                                    [&](std::string_view s) { return low.find(s) != std::string::npos; });
            out.set(k, secret ? Json("[redacted]") : redact(x, depth + 1));
        }
        return out;
    }
    if (v.is_array()) {
        Json out = Json::array();
        for (const auto& x : v.items()) out.push_back(redact(x, depth + 1));
        return out;
    }
    return v;
}
std::string summarize_args(const Json& args) {
    PythonDumpOptions o;
    o.ensure_ascii = false;
    const std::string text = python_json_dumps(redact(args), o);
    if (utf8_length(text) <= 2000) return text;
    std::size_t count = 0, i = 0;
    while (i < text.size() && count < 1999) {
        const auto cp = decode_utf8(text, i);
        i += cp ? cp->length : 1;
        ++count;
    }
    return text.substr(0, i) + "…";
}

#if ASTRALA_HAVE_WORKSPACE
std::string shlex_quote(std::string_view s) {
    if (s.empty()) return "''";
    const bool safe = std::ranges::all_of(s, [](char c) {
        const auto u = static_cast<unsigned char>(c);
        return u < 0x80 && (std::isalnum(u) || std::string_view("@%+=:,./-_").find(c) != std::string_view::npos);
    });
    if (safe) return std::string(s);
    std::string out = "'";
    for (char c : s) {
        if (c == '\'') out += "'\"'\"'";
        else out += c;
    }
    return out + "'";
}
#endif

struct Env {
    app::Services* svc;
    fs::path data;
    std::once_flag rules_schema;

    [[nodiscard]] db::Database& db() const { return svc->db(); }

    // me(): the caller, admin only; never through an API key, a published agent's web key or a background run
    // (Via::run, core item 31: the workbench is for a signed-in administrator at the keyboard).
    [[nodiscard]] std::expected<app::Principal, HttpError> me(const Context& ctx) const {
        const app::Principal& p = ctx.me();
        if (!p.is_admin() || p.via == app::Via::api_key || p.via == app::Via::web_key || p.via == app::Via::run)
            return std::unexpected(err(403, "The coding tools are for administrators."));
        return p;
    }
    [[nodiscard]] Json settings() const { return load_settings(svc->db()); }
    [[nodiscard]] std::expected<Json, HttpError> need(const Context& ctx, std::string_view feature) const {
        if (auto p = me(ctx); !p) return std::unexpected(p.error());
        Json s = settings();
        if (!s["features"][feature].bool_or(true))
            return std::unexpected(err(409, std::format("This part of the coding tools is turned off (Settings → Coding tools: {}).", feature)));
        return s;
    }
    [[nodiscard]] std::expected<fs::path, HttpError> root_of(const Context& ctx, const Json& rid) const {
        auto p = me(ctx);
        if (!p) return std::unexpected(p.error());
        return lift(get_root(svc->db(), p->id, rid, data));
    }

    void audit(const Context& ctx, std::string_view action, const Json& args, bool ok_ = true, std::string_view decision = "allow",
               std::string_view how = "workbench", std::string_view cwd = "", double duration = 0.0) {
        audit_as(std::string(ctx.me().id), action, args, ok_, decision, how, cwd, duration);
    }
    void audit_as(const std::string& user, std::string_view action, const Json& args, bool ok_, std::string_view decision,
                  std::string_view how, std::string_view cwd, double duration) {
        std::call_once(rules_schema, [this] { (void)svc->db().script(kRulesSchema); });
        svc->audit().write(app::AuditEntry{
            "audit_log",
            Json::object({{"ts", svc->clock().now()}, {"user_id", user}, {"session_id", Json()}, {"agent_id", Json()},
                          {"tool", std::format("devtools.{}", action)}, {"source", "devtools"},
                          {"arguments", summarize_args(args)}, {"decision", std::string(decision)}, {"how", std::string(how)},
                          {"ok", ok_ ? 1 : 0}, {"duration", std::round(duration * 1000) / 1000}, {"result_size", 0},
                          {"cwd", std::string(cwd)}})});
    }
};

// FastAPI's required query parameter: 422 "missing".
std::expected<std::string, HttpError> required_query(const Context& ctx, std::string_view name) {
    auto v = ctx.query(name);
    if (!v) return std::unexpected(app::missing_error(Json(Json::Array{"query", std::string(name)})));
    return std::string(*v);
}
std::expected<std::int64_t, HttpError> required_int(const Context& ctx, std::string_view name) {
    auto v = ctx.query_int(name);
    if (!v) return std::unexpected(v.error());
    if (!*v) return std::unexpected(app::missing_error(Json(Json::Array{"query", std::string(name)})));
    return **v;
}
std::expected<bool, HttpError> opt_bool(const Context& ctx, std::string_view name) {
    auto v = ctx.query_bool(name);
    if (!v) return std::unexpected(v.error());
    return v->value_or(false);
}

#define TRY(var, expr)                          \
    auto var = (expr);                          \
    if (!var) return std::unexpected(var.error())

}   // namespace

Status install_routes(app::Routes& routes, app::Services& svc, std::shared_ptr<RouteState> state) {
    auto env = std::make_shared<Env>();
    env->svc = &svc;
    env->data = fs::path(svc.paths().data);
    (void)state;
    using R = app::Routes;
    std::vector<std::pair<std::string_view, std::function<Status(R&)>>> add;
    auto get = [&](std::string_view path, app::Handler h) { return routes.get(path, std::move(h)); };
    auto post = [&](std::string_view path, app::Handler h, app::RouteOptions o = {}) { return routes.post(path, std::move(h), o); };

    // ------------------------------------------------------------ settings and working directories
    if (auto st = get("/api/devtools/settings", [env](Context& ctx) -> HandlerResult {
            TRY(p, env->me(ctx));
            return ok(env->settings());
        }); !st) return st;
    if (auto st = routes.put("/api/devtools/settings", [env](Context& ctx) -> HandlerResult {
            TRY(body, ctx.json_object());
            TRY(p, env->me(ctx));
            TRY(out, lift(save_settings(env->db(), *body, env->data)));
            env->audit(ctx, "settings", *body);
            return ok(*out);
        }); !st) return st;
    if (auto st = get("/api/devtools/roots", [env](Context& ctx) -> HandlerResult {
            TRY(p, env->me(ctx));
            const Json s = env->settings();
            const Json store = env->svc->settings().settings();
            std::string def = s["default_cwd"].str();
            if (def.empty()) def = store["cwd"].is_string() ? store["cwd"].str() : std::string();
            TRY(roots, lift(list_roots(env->db(), p->id, def, env->data)));
            return ok(Json::object({{"roots", *roots}, {"features", s["features"]},
                                    {"mode", store["permission_mode"].is_null() ? Json("ask") : store["permission_mode"]}}));
        }); !st) return st;
    if (auto st = post("/api/devtools/roots", [env](Context& ctx) -> HandlerResult {
            TRY(body, ctx.json_object());
            TRY(p, env->me(ctx));
            TRY(out, lift(add_root(env->db(), p->id, (*body)["path"], env->data)));
            env->audit(ctx, "open_folder", Json::object({{"path", (*out)["path"]}}), true, "allow", "workbench", (*out)["path"].str());
            return ok(*out);
        }); !st) return st;
    if (auto st = routes.del("/api/devtools/roots/{rid}", [env](Context& ctx) -> HandlerResult {
            TRY(rid, ctx.path_int("rid"));
            TRY(p, env->me(ctx));
            TRY(gone, lift(remove_root(env->db(), p->id, *rid)));
            if (!*gone) return std::unexpected(err(404, "No such working directory."));
            return ok(Json::object({{"ok", true}}));
        }); !st) return st;

    // ------------------------------------------------------------ files
    if (auto st = get("/api/devtools/tree", [env](Context& ctx) -> HandlerResult {
            TRY(root, required_int(ctx, "root"));
            TRY(ign, opt_bool(ctx, "ignored"));
            const std::string path(ctx.query("path").value_or(""));
            TRY(s, env->need(ctx, "files"));
            TRY(r, env->root_of(ctx, Json(*root)));
            TRY(out, lift(list_dir(*r, Json(path), *ign, env->data)));
            return ok(*out);
        }); !st) return st;
    if (auto st = get("/api/devtools/file", [env](Context& ctx) -> HandlerResult {
            TRY(root, required_int(ctx, "root"));
            TRY(path, required_query(ctx, "path"));
            TRY(reveal, opt_bool(ctx, "reveal"));
            TRY(s, env->need(ctx, "files"));
            TRY(r, env->root_of(ctx, Json(*root)));
            TRY(out, lift(read_text(*r, Json(*path), *reveal, (*s)["limits"]["max_file_kb"].int_or(2048), env->data)));
            if (*reveal && (*out)["secret"].truthy())
                env->audit(ctx, "reveal_secret_file", Json::object({{"path", (*out)["path"]}}), true, "allow", "workbench", r->string());
            return ok(*out);
        }); !st) return st;
    if (auto st = get("/api/devtools/search", [env](Context& ctx) -> HandlerResult {
            TRY(root, required_int(ctx, "root"));
            TRY(q, required_query(ctx, "q"));
            TRY(regex, opt_bool(ctx, "regex"));
            TRY(cs, opt_bool(ctx, "case"));
            const std::string glob(ctx.query("glob").value_or(""));
            const std::string path(ctx.query("path").value_or(""));
            TRY(s, env->need(ctx, "files"));
            TRY(r, env->root_of(ctx, Json(*root)));
            TRY(hits, lift(search(*r, Json(*q), glob, *regex, *cs, Json(path), env->data)));
            return ok(Json::object({{"hits", *hits}}));
        }); !st) return st;
    if (auto st = get("/api/devtools/outline", [env](Context& ctx) -> HandlerResult {
            TRY(root, required_int(ctx, "root"));
            TRY(path, required_query(ctx, "path"));
            TRY(s, env->need(ctx, "files"));
            TRY(r, env->root_of(ctx, Json(*root)));
            TRY(out, lift(outline(*r, Json(*path), env->data)));
            return ok(*out);
        }); !st) return st;

    // ------------------------------------------------------------ git
    if (auto st = get("/api/devtools/git/status", [env](Context& ctx) -> HandlerResult {
            TRY(root, required_int(ctx, "root"));
            TRY(s, env->need(ctx, "git"));
            TRY(r, env->root_of(ctx, Json(*root)));
            auto out = git::status(*r);
            if (!out) {
                if (out.error().status == 409) return ok(Json::object({{"repo", false}, {"message", out.error().message}}));
                return std::unexpected(to_err(out.error()));
            }
            return ok(*out);
        }); !st) return st;
    if (auto st = get("/api/devtools/git/diff", [env](Context& ctx) -> HandlerResult {
            TRY(root, required_int(ctx, "root"));
            TRY(staged, opt_bool(ctx, "staged"));
            const std::string path(ctx.query("path").value_or(""));
            TRY(s, env->need(ctx, "git"));
            TRY(r, env->root_of(ctx, Json(*root)));
            TRY(files, lift(git::diff(*r, *staged, path.empty() ? std::nullopt : std::optional<std::string>(path), env->data)));
            Json out = Json::array();
            for (std::size_t i = 0; i < files->size() && i < git::kMaxDiffFiles; ++i) out.push_back((*files)[i].to_json());
            return ok(Json::object({{"files", out}, {"truncated", files->size() > git::kMaxDiffFiles}}));
        }); !st) return st;
    if (auto st = post("/api/devtools/git/hunk", [env](Context& ctx) -> HandlerResult {
            TRY(body, ctx.json_object());
            TRY(s, env->need(ctx, "git"));
            TRY(r, env->root_of(ctx, (*body)["root"]));
            const Json args = Json::object({{"path", (*body)["path"]}, {"hunk", (*body)["hunk"]}, {"action", (*body)["action"]}});
            const Json& h = (*body)["hunk"];
            std::optional<std::int64_t> idx;
            if (h.is_int()) idx = h.int_or(0);
            else if (h.is_number()) idx = static_cast<std::int64_t>(h.double_or(0));
            else if (h.is_bool()) idx = h.bool_or(false) ? 1 : 0;
            else if (h.is_string()) {
                const std::string t(trim(h.str()));
                if (!t.empty() && t.size() < 18 && std::ranges::all_of(t.substr(t[0] == '-' ? 1 : 0), [](char c) { return c >= '0' && c <= '9'; }) &&
                    t != "-")
                    idx = std::stoll(t);
            }
            if (!idx) return std::unexpected(err(400, "Choose a hunk."));
            TRY(out, lift(git::hunk_action(*r, (*body)["path"], *idx, (*body)["action"], (*body)["hash"], env->data)));
            env->audit(ctx, std::format("git_hunk_{}", (*body)["action"].is_string() ? (*body)["action"].str() : std::string("None")),
                       args, true, "allow", "workbench", r->string());
            return ok(*out);
        }); !st) return st;
    if (auto st = post("/api/devtools/git/file", [env](Context& ctx) -> HandlerResult {
            TRY(body, ctx.json_object());
            TRY(s, env->need(ctx, "git"));
            TRY(r, env->root_of(ctx, (*body)["root"]));
            TRY(out, lift(git::file_action(*r, (*body)["paths"], (*body)["action"], env->data)));
            env->audit(ctx, std::format("git_file_{}", (*body)["action"].is_string() ? (*body)["action"].str() : std::string("None")),
                       Json::object({{"paths", (*body)["paths"]}}), true, "allow", "workbench", r->string());
            return ok(*out);
        }); !st) return st;
    if (auto st = post("/api/devtools/git/commit", [env](Context& ctx) -> HandlerResult {
            TRY(body, ctx.json_object());
            TRY(s, env->need(ctx, "git"));
            TRY(r, env->root_of(ctx, (*body)["root"]));
            TRY(out, lift(git::commit(*r, (*body)["message"])));
            env->audit(ctx, "git_commit", Json::object({{"commit", (*out)["commit"]}}), true, "allow", "workbench", r->string());
            return ok(*out);
        }); !st) return st;
    if (auto st = get("/api/devtools/git/branches", [env](Context& ctx) -> HandlerResult {
            TRY(root, required_int(ctx, "root"));
            TRY(s, env->need(ctx, "git"));
            TRY(r, env->root_of(ctx, Json(*root)));
            TRY(out, lift(git::branches(*r)));
            return ok(*out);
        }); !st) return st;
    if (auto st = post("/api/devtools/git/branch", [env](Context& ctx) -> HandlerResult {
            TRY(body, ctx.json_object());
            TRY(s, env->need(ctx, "git"));
            TRY(r, env->root_of(ctx, (*body)["root"]));
            TRY(out, lift(git::branch(*r, (*body)["name"], (*body)["action"])));
            env->audit(ctx, std::format("git_branch_{}", (*body)["action"].is_string() ? (*body)["action"].str() : std::string("None")),
                       Json::object({{"name", (*body)["name"]}}), true, "allow", "workbench", r->string());
            return ok(*out);
        }); !st) return st;
    if (auto st = get("/api/devtools/git/log", [env](Context& ctx) -> HandlerResult {
            TRY(root, required_int(ctx, "root"));
            TRY(n, ctx.query_int("n"));
            const std::string rev(ctx.query("rev").value_or(""));
            TRY(s, env->need(ctx, "git"));
            TRY(r, env->root_of(ctx, Json(*root)));
            TRY(out, lift(git::log(*r, n->value_or(50), rev.empty() ? std::nullopt : std::optional<std::string>(rev))));
            return ok(Json::object({{"commits", *out}}));
        }); !st) return st;
    if (auto st = get("/api/devtools/git/show", [env](Context& ctx) -> HandlerResult {
            TRY(root, required_int(ctx, "root"));
            TRY(rev, required_query(ctx, "rev"));
            TRY(s, env->need(ctx, "git"));
            TRY(r, env->root_of(ctx, Json(*root)));
            TRY(out, lift(git::show(*r, Json(*rev))));
            return ok(*out);
        }); !st) return st;
    if (auto st = get("/api/devtools/git/stash", [env](Context& ctx) -> HandlerResult {
            TRY(root, required_int(ctx, "root"));
            TRY(s, env->need(ctx, "git"));
            TRY(r, env->root_of(ctx, Json(*root)));
            TRY(out, lift(git::stash_list(*r)));
            return ok(Json::object({{"stashes", *out}}));
        }); !st) return st;
    if (auto st = post("/api/devtools/git/stash", [env](Context& ctx) -> HandlerResult {
            TRY(body, ctx.json_object());
            TRY(s, env->need(ctx, "git"));
            TRY(r, env->root_of(ctx, (*body)["root"]));
            const Json idx = (*body)["index"].truthy() ? (*body)["index"] : Json(0);
            const Json msg = (*body)["message"].truthy() ? (*body)["message"] : Json("");
            TRY(out, lift(git::stash(*r, (*body)["action"], idx, msg, (*body)["untracked"].truthy())));
            env->audit(ctx, std::format("git_stash_{}", (*body)["action"].is_string() ? (*body)["action"].str() : std::string("None")),
                       Json::object({{"index", (*body)["index"]}}), true, "allow", "workbench", r->string());
            return ok(*out);
        }); !st) return st;

    // ------------------------------------------------------------ review of an agent run
    auto my_session = [env](const Context& ctx, const Json& sid) -> std::expected<std::string, HttpError> {
        if (!sid.is_string() || sid.str().empty()) return std::unexpected(err(400, "Choose a conversation."));
        if (!valid_chat_id(sid.str())) return std::unexpected(err(404, "No such chat"));
        const std::string uid(ctx.uid());
        auto row = uid.empty() ? env->db().one("SELECT id FROM sessions WHERE id=?", {sid.str()})
                               : env->db().one("SELECT id FROM sessions WHERE id=? AND user_id=?", {sid.str(), uid});
        if (!row) return std::unexpected(app::to_http_error(row.error()));
        if (!*row) return std::unexpected(err(404, "No such chat"));
        return sid.str();
    };
    if (auto st = get("/api/devtools/review/sessions", [env](Context& ctx) -> HandlerResult {
            TRY(s, env->need(ctx, "review"));
            TRY(p, env->me(ctx));
            auto rows = env->db().query(
                "SELECT c.session_id AS id, MAX(c.ts) AS ts, COUNT(DISTINCT c.path) AS files, s.title AS title "
                "FROM checkpoints c JOIN sessions s ON s.id = c.session_id WHERE COALESCE(s.user_id, 'owner') = ? "
                "GROUP BY c.session_id ORDER BY ts DESC LIMIT 50",
                {p->id});
            if (!rows) return std::unexpected(app::to_http_error(rows.error()));
            Json out = Json::array();
            for (const auto& r : *rows)
                out.push_back(Json::object({{"id", std::string(r.text_or("id", ""))}, {"ts", r.double_or("ts", 0)},
                                            {"files", r.int_or("files", 0)},
                                            {"title", r.is_null("title") ? Json() : Json(std::string(r.text_or("title", "")))}}));
            return ok(Json::object({{"sessions", out}}));
        }); !st) return st;
    if (auto st = get("/api/devtools/review", [env, my_session](Context& ctx) -> HandlerResult {
            TRY(session, required_query(ctx, "session"));
            TRY(since, ctx.query_float("since"));
            TRY(s, env->need(ctx, "review"));
            TRY(p, env->me(ctx));
            TRY(sid, my_session(ctx, Json(*session)));
            TRY(files, lift(review(env->db(), p->id, *sid, since->value_or(0), env->data)));
            return ok(Json::object({{"session", *sid}, {"files", *files}}));
        }); !st) return st;
    if (auto st = post("/api/devtools/review", [env, my_session](Context& ctx) -> HandlerResult {
            TRY(body, ctx.json_object());
            TRY(s, env->need(ctx, "review"));
            TRY(p, env->me(ctx));
            TRY(sid, my_session(ctx, (*body)["session"]));
            const Json& action = (*body)["action"];
            const double since = (*body)["since"].is_string() ? std::strtod((*body)["since"].str().c_str(), nullptr)
                                                               : (*body)["since"].double_or(0);
            Result<Json> out = (action.is_string() && (action.str() == "accept_all" || action.str() == "reject_all"))
                                   ? review_all(env->db(), p->id, *sid, action.str(), since, env->data)
                                   : review_action(env->db(), p->id, *sid, (*body)["path"], action, (*body)["hunk"],
                                                   (*body)["hash"], since, env->data);
            TRY(res, lift(std::move(out)));
            env->audit(ctx, std::format("review_{}", action.is_string() ? action.str() : std::string("None")),
                       Json::object({{"session", *sid}, {"path", (*body)["path"]}, {"hunk", (*body)["hunk"]}}));
            return ok(*res);
        }); !st) return st;

    // ------------------------------------------------------------ the model: commit message, explain a change
    if (auto st = post("/api/devtools/ask", [env](Context& ctx) -> HandlerResult {
            TRY(body, ctx.json_object());
            TRY(p, env->me(ctx));
            const Json& kind = (*body)["kind"];
            std::string prompt;
            if (kind.is_string() && kind.str() == "commit") {
                TRY(s, env->need(ctx, "git"));
                TRY(r, env->root_of(ctx, (*body)["root"]));
                TRY(patch, lift(git::staged_patch(*r)));
                if (trim(*patch).empty()) return std::unexpected(err(400, "Stage some changes first."));
                prompt = std::format("Write a git commit message for this staged change. {} "
                                     "Reply with the commit message only: no code fences, no preamble.\n\n{}",
                                     commit_styles().at((*s)["commit_style"].str()), *patch);
            } else if (kind.is_string() && kind.str() == "explain") {
                TRY(s, env->need(ctx, "review"));
                const Json& diff = (*body)["diff"];
                if (!diff.is_string() || trim(diff.str()).empty()) return std::unexpected(err(400, "Nothing to explain."));
                std::size_t count = 0, i = 0;
                const std::string& d = diff.str();
                while (i < d.size() && count < kExplainMaxDiff) {
                    const auto cp = decode_utf8(d, i);
                    i += cp ? cp->length : 1;
                    ++count;
                }
                prompt = "Explain this code change to a reviewer: what it does, why it might have been made, and anything "
                         "risky or worth checking. Be concise.\n\n```diff\n" + d.substr(0, i) + "\n```";
            } else {
                return std::unexpected(err(400, "kind must be commit or explain"));
            }
            Json req = Json::object({{"messages", Json(Json::Array{Json::object({{"role", "user"}, {"content", prompt}})})},
                                     {"temporary", true},
                                     {"settings", Json::object({{"tools_enabled", false}, {"permission_mode", "plan"},
                                                                {"reasoning", "off"}})}});
            if ((*body)["model"].is_string() && !(*body)["model"].str().empty()) req.set("model", (*body)["model"]);
            app::Services* svc = env->svc;
            auto prepared = svc->agent().prepare(ctx, std::move(req));
            if (!prepared) return std::unexpected(prepared.error());
            app::RunSpec spec;
            spec.request_id = svc->runs().request_id("");
            spec.owner = *p;
            spec.kind = "chat";
            spec.body = [svc, prep = std::move(*prepared)](const app::EmitFn& emit, std::stop_token stop) {
                return svc->agent().run(prep, emit, stop);
            };
            auto run = svc->runs().start(std::move(spec));
            if (!run) return std::unexpected(app::to_http_error(run.error()));
            return Reply(app::StreamReply{std::move(*run), {}, false});
        }, app::RouteOptions{.stream = true}); !st) return st;

    // ------------------------------------------------------------ command runner
#if ASTRALA_HAVE_WORKSPACE
    auto start_job = [env](Context& ctx, const app::Principal& p, const fs::path& r, const std::string& command,
                           std::vector<std::string> argv, bool confirmed, const std::string& kind) -> HandlerResult {
        auto runner = env->svc->find<feat_workspace::Runner>();
        if (!runner) return std::unexpected(err(503, "The command runner is not available in this build."));
        const Json s = env->settings();
        const Json store = env->svc->settings().settings();
        const std::string mode = store["permission_mode"].is_string() ? store["permission_mode"].str() : std::string("ask");
        std::string effect, verdict;
        if (auto rules = env->svc->find<feat_agent::PermissionRules>()) {
            effect = rules->evaluate(p.id, "run_command", Json::object({{"command", command}}), r.string());
            verdict = rules->command_verdict(p.id, command).first;
        }
        const auto [decision, how] = feat_workspace::decide(effect, verdict, mode, confirmed);
        const Json args = Json::object({{"command", command}, {"kind", kind}});
        if (decision == "deny") {
            env->audit(ctx, "terminal", args, false, "deny", how, r.string());
            return std::unexpected(err(403, how == "deny_rule" ? "Refused by a permission rule."
                                                               : "Plan mode is read-only: commands do not run. Switch the permission mode to Ask or Auto."));
        }
        if (decision == "confirm") return ok(Json::object({{"needs_confirm", true}, {"command", command}, {"cwd", r.string()}}));
        feat_workspace::Runner::StartOptions o;
        o.timeout = std::chrono::seconds(s["limits"]["command_timeout"].int_or(300));
        o.max_bytes = static_cast<std::size_t>(s["limits"]["max_output_kb"].int_or(1024)) * 1024;
        o.kind = kind;
        const std::string user = p.id, cwd = r.string(), how_s = how;
        std::weak_ptr<Env> weak = env;
        o.on_done = [weak, user, args, how_s, cwd](const Json& view) {
            if (auto e = weak.lock()) {
                const double dur = view["ended"].double_or(view["started"].double_or(0)) - view["started"].double_or(0);
                e->audit_as(user, "terminal", args, view["code"].is_int() && view["code"].int_or(1) == 0, "allow", how_s, cwd, dur);
            }
        };
        auto job = runner->start(p.id, r.string(), command, std::move(argv), std::move(o));
        if (!job) {
            if (job.error().code == "limit") return std::unexpected(err(429, job.error().message));
            return std::unexpected(to_err(job.error()));
        }
        return ok(Json::object({{"job", *job}, {"command", command}, {"cwd", r.string()}}));
    };
    if (auto st = post("/api/devtools/term", [env, start_job](Context& ctx) -> HandlerResult {
            TRY(body, ctx.json_object());
            TRY(p, env->me(ctx));
            TRY(s, env->need(ctx, "terminal"));
            TRY(r, env->root_of(ctx, (*body)["root"]));
            auto argv = feat_workspace::split_command((*body)["command"]);
            if (!argv) return std::unexpected(err(400, argv.error().message));
            return start_job(ctx, *p, *r, std::string(trim((*body)["command"].str())), std::move(*argv),
                             (*body)["confirmed"].truthy(), "command");
        }); !st) return st;
    if (auto st = get("/api/devtools/term", [env](Context& ctx) -> HandlerResult {
            TRY(p, env->me(ctx));
            auto runner = env->svc->find<feat_workspace::Runner>();
            if (!runner) return ok(Json::object({{"jobs", Json::array()}}));
            return ok(Json::object({{"jobs", runner->list(p->id)}}));
        }); !st) return st;
    if (auto st = get("/api/devtools/term/{job_id}", [env](Context& ctx) -> HandlerResult {
            TRY(offset, ctx.query_int("offset"));
            TRY(p, env->me(ctx));
            auto runner = env->svc->find<feat_workspace::Runner>();
            const std::string id(ctx.path_param("job_id"));
            auto v = runner ? runner->view(p->id, id, offset->value_or(0)) : std::nullopt;
            if (!v) return std::unexpected(err(404, "No such command."));
            const std::string kind = (*v)["kind"].str();
            if ((*v)["done"].truthy() && (kind == "test" || kind == "lint" || kind == "build" || kind == "typecheck")) {
                const std::string outb = repair_utf8(runner->output(p->id, id).value_or(""));
                const Json& code = (*v)["code"];
                v->set("summary", parse_summary(outb, code.is_int() ? std::optional<int>(static_cast<int>(code.int_or(0))) : std::nullopt));
            }
            return ok(*v);
        }); !st) return st;
    if (auto st = post("/api/devtools/term/{job_id}/stop", [env](Context& ctx) -> HandlerResult {
            TRY(p, env->me(ctx));
            auto runner = env->svc->find<feat_workspace::Runner>();
            if (!runner || !runner->stop(p->id, ctx.path_param("job_id"))) return std::unexpected(err(404, "No such command."));
            return ok(Json::object({{"ok", true}}));
        }); !st) return st;
    if (auto st = post("/api/devtools/project/run", [env, start_job](Context& ctx) -> HandlerResult {
            TRY(body, ctx.json_object());
            TRY(p, env->me(ctx));
            TRY(s1, env->need(ctx, "project"));
            TRY(s2, env->need(ctx, "terminal"));
            TRY(r, env->root_of(ctx, (*body)["root"]));
            const Json cmds = detect_commands(*r);
            const Json* c = nullptr;
            for (const auto& x : cmds.items()) {
                if ((*body)["kind"].is_string() && x["kind"].str() == (*body)["kind"].str()) c = &x;
            }
            if (c == nullptr) return std::unexpected(err(404, "This project declares no such command."));
            std::vector<std::string> argv;
            std::string joined;
            for (const auto& a : (*c)["argv"].items()) {
                if (!joined.empty()) joined += ' ';
                joined += shlex_quote(a.str());
                argv.push_back(a.str());
            }
            return start_job(ctx, *p, *r, joined, std::move(argv), (*body)["confirmed"].truthy(), (*c)["kind"].str());
        }); !st) return st;
#else
    auto unavailable = [env](Context& ctx) -> HandlerResult {
        TRY(p, env->me(ctx));
        return std::unexpected(err(503, "The command runner is not available in this build."));
    };
    if (auto st = post("/api/devtools/term", unavailable); !st) return st;
    if (auto st = get("/api/devtools/term", [env](Context& ctx) -> HandlerResult {
            TRY(p, env->me(ctx));
            return ok(Json::object({{"jobs", Json::array()}}));
        }); !st) return st;
    if (auto st = get("/api/devtools/term/{job_id}", [env](Context& ctx) -> HandlerResult {
            TRY(p, env->me(ctx));
            return std::unexpected(err(404, "No such command."));
        }); !st) return st;
    if (auto st = post("/api/devtools/term/{job_id}/stop", [env](Context& ctx) -> HandlerResult {
            TRY(p, env->me(ctx));
            return std::unexpected(err(404, "No such command."));
        }); !st) return st;
    if (auto st = post("/api/devtools/project/run", unavailable); !st) return st;
#endif

    // ------------------------------------------------------------ project conveniences
    if (auto st = get("/api/devtools/project", [env](Context& ctx) -> HandlerResult {
            TRY(root, required_int(ctx, "root"));
            TRY(s, env->need(ctx, "project"));
            TRY(r, env->root_of(ctx, Json(*root)));
            return ok(Json::object({{"commands", detect_commands(*r)}}));
        }); !st) return st;
    if (auto st = get("/api/devtools/todos", [env](Context& ctx) -> HandlerResult {
            TRY(root, required_int(ctx, "root"));
            TRY(s, env->need(ctx, "project"));
            TRY(r, env->root_of(ctx, Json(*root)));
            return ok(Json::object({{"todos", todos(*r, env->data)}}));
        }); !st) return st;
    return {};
}

}   // namespace astrala::feat_devtools
