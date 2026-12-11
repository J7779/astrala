// /api/workspace/* routes. Python reference: astrala/features/workspace.py install() (and server._my_chat, _kb,
// _read_body, _download for the helpers it calls).
#include <algorithm>
#include <format>

#include "astrala/app/errors.hpp"
#include "astrala/app/policy.hpp"
#include "astrala/db/database.hpp"
#include "astrala/feat_chats/chat_store.hpp"
#include "astrala/feat_workspace/workspace.hpp"
#include "feature.hpp"
#include "internal.hpp"

namespace astrala::feat_workspace {

namespace {
using app::Context;
using app::HandlerResult;
using app::http_error;
using app::JsonReply;
using app::Reply;

HandlerResult ok(Json body) { return Reply(JsonReply{std::move(body), 200, {}}); }
std::unexpected<app::HttpError> bad(const Error& e) {
    if (e.code == "invalid") return std::unexpected(http_error(400, e.message));
    return std::unexpected(app::to_http_error(e));
}

struct Ctx {
    app::Services* svc;
    std::shared_ptr<WorkspaceState> st;
    [[nodiscard]] db::Database& db() const { return svc->db(); }
};

std::string me(const Context& ctx) { return ctx.me().id; }
bool host_ok(const Context& ctx) { return !ctx.services().config().is_server() || ctx.me().is_admin(); }

// project_or_404 / scope(pid): "" = personal; another account's project is "No such project".
std::expected<Json, app::HttpError> project_or_404(const Context& ctx, std::string_view pid) {
    auto p = get_project(ctx.services().db(), me(ctx), pid);
    if (!p) return std::unexpected(app::to_http_error(p.error()));
    if (p->is_null()) return std::unexpected(http_error(404, "No such project"));
    return *p;
}
std::expected<std::string, app::HttpError> scope(const Context& ctx, const Json& pid) {
    if (!pid.truthy()) return std::string();
    auto p = project_or_404(ctx, detail::py_str(pid));
    if (!p) return std::unexpected(p.error());
    return (*p)["id"].str();
}

Json public_project(const Context& ctx, Json p) {
    p.erase("user_id");
    if (!host_ok(ctx)) p.set("cwd", "");   // a server path is only shown to accounts that may use the server's files
    return p;
}

std::expected<Json, app::HttpError> check_knowledge(const Context& ctx, const Json& items) {
    if (!items.is_array() || items.size() > 10) return std::unexpected(http_error(400, "knowledge must be a list of at most 10 knowledge bases."));
    Json out = Json::array();
    for (const auto& it : items.items()) {
        if (!it.is_object()) return std::unexpected(http_error(400, "Each knowledge base is {agent_id, kb_id}."));
        const std::string aid = it["agent_id"].truthy() ? detail::py_str(it["agent_id"]) : "";
        const std::string kid = it["kb_id"].truthy() ? detail::py_str(it["kb_id"]) : "";
        bool found = false;
        if (valid_id(aid)) {
            if (auto a = ctx.services().studio().get(aid); a) {
                for (const auto& k : (*a)["knowledge"].items())
                    if (k["id"].str() == kid && k["id"].is_string()) found = true;
                if (found && ctx.services().config().is_server() && !app::can_edit_agent(*a, ctx.me())) found = false;
            }
        }
        if (!found) return std::unexpected(http_error(400, std::format("No such knowledge base, or you cannot use it: {}", kid)));
        out.push_back(Json::object({{"agent_id", aid}, {"kb_id", kid}}));
    }
    return out;
}

std::expected<Json, app::HttpError> project_fields(const Context& ctx, const WorkspaceState& st, const Json& body, bool partial,
                                                    const Json& current) {
    auto fields = clean_project(body, partial);
    if (!fields) return bad(fields.error());
    if (body.contains("cwd")) {
        const Json wanted = body["cwd"].truthy() ? body["cwd"] : Json("");
        const Json cur = current["cwd"].truthy() ? current["cwd"] : Json("");
        if (!(wanted == cur)) {
            if (!host_ok(ctx)) return std::unexpected(http_error(403, "Only an administrator can set a project's working directory."));
            auto cwd = validate_cwd(wanted, st.data_dir);
            if (!cwd) return bad(cwd.error());
            fields->set("cwd", *cwd);
        }
    }
    if (body.contains("knowledge")) {
        auto k = check_knowledge(ctx, body["knowledge"]);
        if (!k) return std::unexpected(k.error());
        fields->set("knowledge", *k);
    }
    return std::move(*fields);
}

// command_cwd: the folder whose .astrala/commands are read (server files: host accounts only).
std::string command_cwd(const Context& ctx, const WorkspaceState& st, std::string_view pid, std::string_view cwd) {
    if (!host_ok(ctx)) return "";
    if (!pid.empty()) {
        auto p = get_project(ctx.services().db(), me(ctx), pid);
        return p && !p->is_null() ? (*p)["cwd"].str() : std::string();
    }
    const Json wanted = cwd.empty() ? ctx.services().settings().settings()["cwd"] : Json(std::string(cwd));
    auto v = validate_cwd(wanted.truthy() ? wanted : Json(""), st.data_dir);
    return v ? *v : std::string();
}

template <class T>
std::expected<T, app::HttpError> res(Result<T> r) {
    if (!r) return bad(r.error());
    return std::move(*r);
}

#define WS_TRY(var, expr)                         \
    auto var##_r = (expr);                        \
    if (!var##_r) return std::unexpected(var##_r.error()); \
    auto& var = *var##_r

}   // namespace

Status install_workspace_routes(app::Routes& routes, app::Services& svc, const std::shared_ptr<WorkspaceState>& state) {
    const Ctx c{&svc, state};
    auto add = [&](Status st) { return st; };
    Status st;

    // ---------------------------------------------------------- status
    st = routes.get("/api/workspace/status", [c](Context& ctx) -> HandlerResult {
        return ok(Json::object({{"seams", c.st->seams()}, {"host", host_ok(ctx)},
                                {"limits", Json::object({{"memory_chars", static_cast<std::int64_t>(kMaxMemoryChars)},
                                                         {"memories", kMaxMemories},
                                                         {"skill_chars", static_cast<std::int64_t>(kMaxSkillChars)},
                                                         {"projects", kMaxProjects}})}}));
    });
    if (!st) return st;

    // ---------------------------------------------------------- projects
    st = routes.get("/api/workspace/projects", [c](Context& ctx) -> HandlerResult {
        WS_TRY(list, res(list_projects(c.db(), me(ctx))));
        Json out = Json::array();
        for (const auto& p : list.items()) out.push_back(public_project(ctx, p));
        return ok(Json::object({{"projects", std::move(out)}, {"can_set_cwd", host_ok(ctx)}}));
    });
    if (!st) return st;
    st = routes.post("/api/workspace/projects", [c](Context& ctx) -> HandlerResult {
        WS_TRY(body, ctx.json_object());
        WS_TRY(fields, project_fields(ctx, *c.st, body, false, Json()));
        WS_TRY(p, res(create_project(c.db(), me(ctx), fields)));
        return ok(public_project(ctx, p));
    });
    if (!st) return st;
    st = routes.get("/api/workspace/projects/{pid}", [c](Context& ctx) -> HandlerResult {
        const std::string pid(ctx.path_param("pid"));
        WS_TRY(p, project_or_404(ctx, pid));
        const std::string u = me(ctx);
        WS_TRY(chats, res(project_chats(c.db(), u, pid)));
        WS_TRY(mem, res(list_memory(c.db(), u, pid, {}, MemoryScope::scope, kMaxMemories)));
        WS_TRY(skills, res(list_skills(c.db(), u, pid)));
        WS_TRY(cmds, res(list_commands(c.db(), u, pid)));
        Json out = public_project(ctx, p);
        out.set("chat_list", chats);
        out.set("memories", static_cast<std::int64_t>(mem.size()));
        out.set("skills", static_cast<std::int64_t>(skills.size()));
        out.set("commands", static_cast<std::int64_t>(cmds.size()));
        return ok(std::move(out));
    });
    if (!st) return st;
    st = routes.put("/api/workspace/projects/{pid}", [c](Context& ctx) -> HandlerResult {
        const std::string pid(ctx.path_param("pid"));
        WS_TRY(body, ctx.json_object());
        WS_TRY(cur, project_or_404(ctx, pid));
        WS_TRY(fields, project_fields(ctx, *c.st, body, true, cur));
        WS_TRY(p, res(update_project(c.db(), me(ctx), pid, fields)));
        return ok(public_project(ctx, p));
    });
    if (!st) return st;
    st = routes.del("/api/workspace/projects/{pid}", [c](Context& ctx) -> HandlerResult {
        WS_TRY(gone, res(delete_project(c.db(), me(ctx), ctx.path_param("pid"))));
        if (!gone) return std::unexpected(http_error(404, "No such project"));
        return ok(Json::object({{"ok", true}}));
    });
    if (!st) return st;
    st = routes.get("/api/workspace/projects/{pid}/chats", [c](Context& ctx) -> HandlerResult {
        const std::string pid(ctx.path_param("pid"));
        WS_TRY(p, project_or_404(ctx, pid));
        (void)p;
        WS_TRY(chats, res(project_chats(c.db(), me(ctx), pid)));
        return ok(Json::object({{"chats", chats}}));
    });
    if (!st) return st;
    st = routes.put("/api/workspace/projects/{pid}/chats/{sid}", [c](Context& ctx) -> HandlerResult {
        const std::string pid(ctx.path_param("pid")), sid(ctx.path_param("sid"));
        WS_TRY(p, project_or_404(ctx, pid));
        (void)p;
        auto chats = ctx.services().find<feat_chats::ChatStore>();
        if (!chats) return std::unexpected(http_error(503, "Conversations are not available in this build."));
        WS_TRY(chat, chats->mine(ctx, sid));   // server._my_chat: 404 "No such chat" for another account's
        (void)chat;
        if (auto r = attach_chat(c.db(), me(ctx), pid, sid); !r) return bad(r.error());
        return ok(Json::object({{"ok", true}}));
    });
    if (!st) return st;
    st = routes.del("/api/workspace/projects/{pid}/chats/{sid}", [c](Context& ctx) -> HandlerResult {
        WS_TRY(p, project_or_404(ctx, ctx.path_param("pid")));
        (void)p;
        if (auto r = detach_chat(c.db(), me(ctx), ctx.path_param("sid")); !r) return bad(r.error());
        return ok(Json::object({{"ok", true}}));
    });
    if (!st) return st;
    st = routes.get("/api/workspace/chat-projects", [c](Context& ctx) -> HandlerResult {
        WS_TRY(rows, res(detail::rows_json(c.db(), "SELECT session_id, project_id FROM ws_project_chats WHERE user_id=?",
                                           {db::Value(me(ctx))})));
        Json map = Json::object();
        for (const auto& r : rows.items()) map.set(r["session_id"].str(), r["project_id"]);
        return ok(Json::object({{"map", std::move(map)}}));
    });
    if (!st) return st;

    // ---------------------------------------------------------- preferences + memory
    st = routes.get("/api/workspace/prefs", [c](Context& ctx) -> HandlerResult { return ok(get_prefs(c.db(), me(ctx))); });
    if (!st) return st;
    st = routes.put("/api/workspace/prefs", [c](Context& ctx) -> HandlerResult {
        WS_TRY(body, ctx.json_object());
        WS_TRY(p, res(set_prefs(c.db(), me(ctx), body)));
        return ok(p);
    });
    if (!st) return st;
    st = routes.get("/api/workspace/memory", [c](Context& ctx) -> HandlerResult {
        WS_TRY(all, ctx.query_int("all"));
        WS_TRY(limit, ctx.query_int("limit"));
        const std::string project(ctx.query("project").value_or(""));
        WS_TRY(pid, scope(ctx, Json(project)));
        const std::string q = cut(ctx.query("q").value_or(""), 200);
        const std::int64_t lim = std::clamp<std::int64_t>(limit.value_or(200), 1, kMaxMemories);
        WS_TRY(rows, res(list_memory(c.db(), me(ctx), pid, q, all.value_or(0) ? MemoryScope::all : MemoryScope::scope, lim)));
        return ok(Json::object({{"memories", rows}, {"prefs", get_prefs(c.db(), me(ctx))}, {"limit", kMaxMemories},
                                {"max_chars", static_cast<std::int64_t>(kMaxMemoryChars)}}));
    });
    if (!st) return st;
    st = routes.post("/api/workspace/memory", [c](Context& ctx) -> HandlerResult {
        WS_TRY(body, ctx.json_object());
        WS_TRY(pid, scope(ctx, body["project_id"]));
        WS_TRY(m, res(add_memory(c.db(), me(ctx), body["text"], pid)));
        return ok(m);
    });
    if (!st) return st;
    st = routes.put("/api/workspace/memory/{mid}", [c](Context& ctx) -> HandlerResult {
        WS_TRY(mid, ctx.path_int("mid"));
        WS_TRY(body, ctx.json_object());
        WS_TRY(m, res(update_memory(c.db(), me(ctx), mid, body["text"])));
        if (m.is_null()) return std::unexpected(http_error(404, "No such memory"));
        return ok(m);
    });
    if (!st) return st;
    st = routes.del("/api/workspace/memory/{mid}", [c](Context& ctx) -> HandlerResult {
        WS_TRY(mid, ctx.path_int("mid"));
        WS_TRY(gone, res(delete_memory(c.db(), me(ctx), mid)));
        if (!gone) return std::unexpected(http_error(404, "No such memory"));
        return ok(Json::object({{"ok", true}}));
    });
    if (!st) return st;
    st = routes.post("/api/workspace/memory/clear", [c](Context& ctx) -> HandlerResult {
        WS_TRY(body, ctx.json_object());
        if (body["all"].is_bool() && body["all"].bool_or(false)) {
            WS_TRY(n, res(clear_memory(c.db(), me(ctx), {}, true)));
            return ok(Json::object({{"deleted", n}}));
        }
        WS_TRY(pid, scope(ctx, body["project_id"]));
        WS_TRY(n, res(clear_memory(c.db(), me(ctx), pid, false)));
        return ok(Json::object({{"deleted", n}}));
    });
    if (!st) return st;
    st = routes.get("/api/workspace/memory/export", [c](Context& ctx) -> HandlerResult {
        const std::string u = me(ctx);
        WS_TRY(rows, res(list_memory(c.db(), u, {}, {}, MemoryScope::all, 100'000)));
        WS_TRY(projects, res(list_projects(c.db(), u)));
        std::map<std::string, Json> names;
        for (const auto& p : projects.items()) names[p["id"].str()] = p["name"];
        auto name_of = [&](const Json& pid) -> Json {
            auto it = names.find(pid.str());
            return it == names.end() ? Json() : it->second;
        };
        if (ctx.query("format").value_or("json") == "md") {
            std::vector<std::string> lines{"# Astrala memory", ""};
            for (const auto& r : rows.items()) {
                std::string where = "personal";
                if (r["project_id"].truthy()) {
                    const Json n = name_of(r["project_id"]);
                    where = "project " + detail::py_str(n.is_null() ? r["project_id"] : n);
                }
                lines.push_back(std::format("- ({}) {}", where, r["text"].str()));
            }
            return Reply(app::download_reply(join(lines, "\n") + "\n", "text/markdown; charset=utf-8", "astrala-memory.md"));
        }
        Json out = Json::array();
        for (const auto& r : rows.items()) {
            Json x = r;
            x.set("project", r["project_id"].truthy() ? name_of(r["project_id"]) : Json());
            out.push_back(std::move(x));
        }
        return Reply(app::download_reply(
            python_json_dumps(Json::object({{"memories", std::move(out)}}), PythonDumpOptions{.ensure_ascii = false, .indent = 1}),
            "application/json", "astrala-memory.json"));
    });
    if (!st) return st;

    // ---------------------------------------------------------- skills
    st = routes.get("/api/workspace/skills", [c](Context& ctx) -> HandlerResult {
        const std::string u = me(ctx);
        WS_TRY(pid, scope(ctx, Json(std::string(ctx.query("project").value_or("")))));
        const Json prefs = get_prefs(c.db(), u);
        WS_TRY(skills, res(list_skills(c.db(), u, pid)));
        Json out = Json::object({{"skills", skills}, {"builtin", pid.empty() ? builtin_skills(prefs) : Json::array()},
                                 {"folder", Json::array()}, {"enabled", prefs["skills_enabled"]}});
        if (!pid.empty() && host_ok(ctx)) {
            WS_TRY(p, res(get_project(c.db(), u, pid)));
            Json folder = Json::array();
            for (auto s : folder_skills(p["cwd"].str(), c.st->data_dir).items()) {
                s.erase("path");
                folder.push_back(std::move(s));
            }
            out.set("folder", std::move(folder));
        }
        return ok(std::move(out));
    });
    if (!st) return st;
    st = routes.post("/api/workspace/skills", [c](Context& ctx) -> HandlerResult {
        WS_TRY(body, ctx.json_object());
        WS_TRY(pid, scope(ctx, body["project_id"]));
        WS_TRY(fields, res(clean_skill(body)));
        const bool enabled = !(body["enabled"].is_bool() && !body["enabled"].bool_or(true));
        WS_TRY(s, res(save_skill(c.db(), me(ctx), fields, pid, {}, enabled)));
        return ok(s);
    });
    if (!st) return st;
    st = routes.post("/api/workspace/skills/import", [c](Context& ctx) -> HandlerResult {
        WS_TRY(pid, scope(ctx, Json(std::string(ctx.query("project").value_or("")))));
        constexpr std::size_t limit = kImportLimitMb * 1024 * 1024;
        const std::string too_large = std::format("Too large: the limit is {} MB.", kImportLimitMb);
        if (auto cl = ctx.header("content-length")) {
            if (auto n = parse_int<std::uint64_t>(*cl); n && *n > limit) return std::unexpected(http_error(413, too_large));
        }
        auto data = ctx.bytes(limit);
        if (!data) {
            if (data.error().status == 413) return std::unexpected(http_error(413, too_large));
            return std::unexpected(data.error());
        }
        WS_TRY(text, res(skill_from_upload(*data)));
        const std::string name(ctx.query("name").value_or(""));
        auto stripped = detail::rx(R"(\.(md|zip)$)", 2).sub("", name, 1);
        WS_TRY(fields, res(parse_skill(text, stripped ? *stripped : name)));
        WS_TRY(s, res(save_skill(c.db(), me(ctx), fields, pid)));
        return ok(s);
    }, app::RouteOptions{.stream = false, .max_body = 2 * kImportLimitMb * 1024 * 1024});
    if (!st) return st;
    st = routes.put("/api/workspace/skills/{sid}", [c](Context& ctx) -> HandlerResult {
        const std::string u = me(ctx), sid(ctx.path_param("sid"));
        WS_TRY(body, ctx.json_object());
        WS_TRY(cur, res(get_skill(c.db(), u, sid)));
        if (cur.is_null()) return std::unexpected(http_error(404, "No such skill"));
        const bool enabled = body.contains("enabled") ? (body["enabled"].is_bool() && body["enabled"].bool_or(false)) : cur["enabled"].truthy();
        Json merged = Json::object();
        for (std::string_view k : {"name", "description", "allowed_tools", "body"}) merged.set(k, cur[k]);
        for (std::string_view k : {"name", "description", "allowed_tools", "body", "text"})
            if (body.contains(k)) merged.set(k, body[k]);
        WS_TRY(fields, res(clean_skill(merged)));
        WS_TRY(s, res(save_skill(c.db(), u, fields, cur["project_id"].str(), sid, enabled)));
        return ok(s);
    });
    if (!st) return st;
    st = routes.del("/api/workspace/skills/{sid}", [c](Context& ctx) -> HandlerResult {
        const std::string u = me(ctx), sid(ctx.path_param("sid"));
        WS_TRY(cur, res(get_skill(c.db(), u, sid)));
        if (cur.is_null()) return std::unexpected(http_error(404, "No such skill"));
        if (auto r = c.db().execute("DELETE FROM ws_skills WHERE id=? AND user_id=?", {db::Value(sid), db::Value(u)}); !r) return bad(r.error());
        return ok(Json::object({{"ok", true}}));
    });
    if (!st) return st;

    // ---------------------------------------------------------- commands
    st = routes.get("/api/workspace/commands", [c](Context& ctx) -> HandlerResult {
        const std::string u = me(ctx);
        WS_TRY(pid, scope(ctx, Json(std::string(ctx.query("project").value_or("")))));
        const std::string cwd = command_cwd(ctx, *c.st, pid, ctx.query("cwd").value_or(""));
        WS_TRY(vis, res(visible_commands(c.db(), u, pid, cwd, c.st->data_dir)));
        WS_TRY(mine, res(list_commands(c.db(), u, pid)));
        Json reserved = Json::array();
        for (auto n : reserved_commands()) reserved.push_back(n);
        return ok(Json::object({{"commands", vis}, {"mine", mine}, {"reserved", std::move(reserved)}}));
    });
    if (!st) return st;
    st = routes.post("/api/workspace/commands", [c](Context& ctx) -> HandlerResult {
        WS_TRY(body, ctx.json_object());
        WS_TRY(pid, scope(ctx, body["project_id"]));
        WS_TRY(cmd, res(clean_command(body)));
        WS_TRY(saved, res(save_command(c.db(), me(ctx), cmd, pid)));
        return ok(saved);
    });
    if (!st) return st;
    st = routes.put("/api/workspace/commands/{cid}", [c](Context& ctx) -> HandlerResult {
        const std::string u = me(ctx), cid(ctx.path_param("cid"));
        WS_TRY(body, ctx.json_object());
        WS_TRY(cur, res(get_command(c.db(), u, cid)));
        if (cur.is_null()) return std::unexpected(http_error(404, "No such command"));
        Json merged = Json::object();
        for (std::string_view k : {"name", "description", "arguments", "argument_hint", "body"}) merged.set(k, cur[k]);
        for (const auto& [k, v] : body.members())
            if (k == "name" || k == "description" || k == "arguments" || k == "argument_hint" || k == "body" || k == "text") merged.set(k, v);
        WS_TRY(cmd, res(clean_command(merged)));
        WS_TRY(saved, res(save_command(c.db(), u, cmd, cur["project_id"].str(), cid)));
        return ok(saved);
    });
    if (!st) return st;
    st = routes.del("/api/workspace/commands/{cid}", [c](Context& ctx) -> HandlerResult {
        const std::string u = me(ctx), cid(ctx.path_param("cid"));
        WS_TRY(cur, res(get_command(c.db(), u, cid)));
        if (cur.is_null()) return std::unexpected(http_error(404, "No such command"));
        if (auto r = c.db().execute("DELETE FROM ws_commands WHERE id=? AND user_id=?", {db::Value(cid), db::Value(u)}); !r) return bad(r.error());
        return ok(Json::object({{"ok", true}}));
    });
    if (!st) return st;
    st = routes.post("/api/workspace/commands/expand", [c](Context& ctx) -> HandlerResult {
        WS_TRY(body, ctx.json_object());
        WS_TRY(pid, scope(ctx, body["project_id"]));
        std::string name = to_lower_ascii(body["name"].truthy() ? detail::py_str(body["name"]) : std::string());
        while (name.starts_with("/")) name.erase(0, 1);
        const Json args = body["arguments"].truthy() ? body["arguments"] : Json("");
        if (!args.is_string() || length(args.str()) > 20'000) return std::unexpected(http_error(400, "arguments must be text."));
        const std::string cwd = command_cwd(ctx, *c.st, pid, body["cwd"].truthy() ? detail::py_str(body["cwd"]) : std::string());
        WS_TRY(cmds, res(visible_commands(c.db(), me(ctx), pid, cwd, c.st->data_dir)));
        for (const auto& cmd : cmds.items()) {
            if (cmd["name"].str() != name) continue;
            std::vector<std::string> names;
            for (const auto& a : cmd["arguments"].items()) names.push_back(detail::py_str(a));
            return ok(Json::object({{"name", name}, {"text", expand(cmd["body"].str(), args.str(), names)}}));
        }
        return std::unexpected(http_error(404, std::format("No command /{}", name)));
    });
    if (!st) return st;

    // ---------------------------------------------------------- hooks (admin, by POLICY)
    st = routes.get("/api/workspace/hooks", [c](Context&) -> HandlerResult {
        Json events = Json::array();
        for (auto e : hook_events()) events.push_back(e);
        return ok(Json::object({{"hooks", get_hooks(c.db())}, {"events", std::move(events)}, {"active", c.st->hooks.load()}}));
    });
    if (!st) return st;
    st = routes.put("/api/workspace/hooks", [c](Context& ctx) -> HandlerResult {
        WS_TRY(body, ctx.json_object());
        WS_TRY(hooks, res(set_hooks(c.db(), body["hooks"])));
        return ok(Json::object({{"hooks", hooks}, {"active", c.st->hooks.load()}}));
    });
    if (!st) return st;
    st = routes.post("/api/workspace/hooks/test", [c](Context& ctx) -> HandlerResult {
        WS_TRY(body, ctx.json_object());
        const Json& hid = body["id"];
        Json hook;
        for (const auto& h : get_hooks(c.db()).items())
            if (h["id"] == hid) {
                hook = h;
                break;
            }
        if (hook.is_null()) return std::unexpected(http_error(404, "No such hook"));
        const HookRun run{me(ctx), "", "", "", "read_file"};
        const Json payload = Json::object({{"event", hook["event"]}, {"test", true}, {"tool", "read_file"},
                                           {"arguments", Json::object({{"path", "README.md"}})}});
        const HookResult r = run_hook(hook, payload, {}, c.st->data_dir);
        const bool failed = r.timed_out || !r.code || *r.code != 0;
        audit_row(*c.svc, *c.st, hook_audit_row(hook, r, run, hook["event"].str() == "pre_tool" && failed, detail::now()));
        Json out = r.to_json();
        out.set("duration", std::round(r.duration * 1000.0) / 1000.0);
        return ok(std::move(out));
    });
    (void)add;
    return st;
}

}   // namespace astrala::feat_workspace
