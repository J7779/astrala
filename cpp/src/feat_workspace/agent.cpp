// The workspace's part of an agent run: system-prompt contributor, memory / skill / project-knowledge tools and
// the hook adapters. Python reference: astrala/features/workspace.py (_personal_run, run_project, prompt_part,
// _hook_run, make_hooks, register_tools, startup) and astrala/knowledge.py (format_context, public_sources).
// None of it applies to published-agent conversations (their runs belong to the agent's owner, not the visitor).
#include <algorithm>
#include <format>

#include "astrala/app/policy.hpp"
#include "astrala/db/database.hpp"
#include "astrala/feat_agent/tools.hpp"
#include "astrala/feat_workspace/workspace.hpp"
#include "feature.hpp"
#include "internal.hpp"

namespace astrala::feat_workspace {

namespace {

bool personal_run(const app::RunContext& run) {
    const app::ToolPolicy* p = run.policy();
    return run.channel().is_null() && !(p != nullptr && p->no_approval);
}

std::string user_of(const app::RunContext& run) { return run.user().empty() ? std::string("owner") : run.user(); }

// run_project: the project this run belongs to (named in the request, then remembered for the chat; or the chat's).
Json run_project(app::Services& svc, WorkspaceState& st, const app::RunContext& run, const Json* req) {
    {
        std::lock_guard lock(st.runs_mutex);
        if (auto it = st.runs.find(&run); it != st.runs.end()) return it->second;
    }
    Json proj;
    if (personal_run(run)) {
        const std::string user = user_of(run);
        std::string pid;
        if (req != nullptr) {
            const Json& a = (*req)["project_id"];
            const Json& b = (*req)["chat"]["project_id"];
            pid = a.truthy() ? detail::py_str(a) : b.truthy() ? detail::py_str(b) : std::string();
        }
        if (!pid.empty()) {
            if (auto p = get_project(svc.db(), user, pid); p) proj = *p;
        }
        if (!proj.is_null() && !run.session_id().empty() && !run.temporary() && valid_id(run.session_id()))
            (void)attach_chat(svc.db(), user, proj["id"].str(), run.session_id());
        if (proj.is_null() && !run.session_id().empty()) {
            if (auto of = project_of_chat(svc.db(), user, run.session_id()); of && !of->empty())
                if (auto p = get_project(svc.db(), user, *of); p) proj = *p;
        }
    }
    if (!proj.is_null() || req != nullptr) {
        std::lock_guard lock(st.runs_mutex);
        if (st.runs.size() >= kMaxRunCache) st.runs.clear();
        st.runs.insert_or_assign(&run, proj);
    }
    return proj;
}

void forget_run(WorkspaceState& st, const app::RunContext& run) {
    std::lock_guard lock(st.runs_mutex);
    st.runs.erase(&run);
}

std::string host_cwd(const app::RunContext& run) { return run.host_ok("read_file") ? run.cwd() : std::string(); }

HookRun hook_run(const app::RunContext& run, std::string_view tool) {
    return HookRun{user_of(run), run.session_id(), run.agent_id(), run.cwd(), std::string(tool)};
}

std::string format_context(const Json& results) {
    std::vector<std::string> parts;
    std::size_t n = 0;
    for (const auto& r : results.items()) {
        std::string where = r["title"].truthy() ? detail::py_str(r["title"]) : std::string("source");
        if (r["locator"].truthy()) where += " - " + detail::py_str(r["locator"]);
        parts.push_back(std::format("[{}] {}\n{}", ++n, where, detail::py_strip(r["text"].str())));
    }
    return join(parts, "\n\n");
}

Json public_sources(const Json& results) {
    Json out = Json::array();
    std::int64_t n = 0;
    for (const auto& r : results.items()) {
        const Json& snippet = r.contains("match") ? r["match"] : r["text"];
        out.push_back(Json::object({{"n", ++n}, {"title", r["title"]}, {"locator", r["locator"]}, {"ref", r["ref"]}, {"kind", r["kind"]},
                                    {"score", r["score"]}, {"snippet", cut(detail::py_str(snippet), 500)}, {"chunk_id", r["chunk_id"]},
                                    {"source_id", r["source_id"]}, {"doc", r["doc"]}, {"url", r["url"]}, {"page", r["page"]},
                                    {"start", r["start"]}, {"end", r["end"]}}));
    }
    return out;
}

app::ToolResult text_result(std::string text) { return app::ToolResult{std::move(text), Json(), false}; }

}   // namespace

void audit_row(app::Services& svc, WorkspaceState& state, const Json& row) {
    std::call_once(state.rules_schema_once, [&svc] { (void)svc.db().script(rules_schema()); });
    svc.audit().write(app::AuditEntry{"audit_log", row});
}

// prompt_part(svc, ctx, req): project instructions, the memory digest and the skill list (owner's own runs only).
std::optional<std::string> workspace_prompt_part(app::Services& svc, WorkspaceState& st, const app::RunContext& run, const Json& req) {
    if (!personal_run(run) || run.depth() > 0) return std::nullopt;
    const std::string user = user_of(run);
    const Json proj = run_project(svc, st, run, &req);
    std::vector<std::string> parts;
    if (!proj.is_null() && proj["instructions"].truthy())
        parts.push_back(std::format("# Project: {}\n{}", proj["name"].str(), detail::py_strip(proj["instructions"].str())));
    const Json prefs = get_prefs(svc.db(), user);
    const std::string pid = proj.is_null() ? std::string() : proj["id"].str();
    if (prefs["memory_enabled"].truthy()) {
        Json rp = Json::array(), rs = Json::array();
        if (!pid.empty())
            if (auto r = list_memory(svc.db(), user, pid, {}, MemoryScope::scope, 200); r) rp = *r;
        if (auto r = list_memory(svc.db(), user, {}, {}, MemoryScope::scope, 200); r) rs = *r;
        if (auto d = digest(rp, rs, prefs["digest_tokens"].int_or(kDigestTokens)); !d.empty()) parts.push_back(std::move(d));
    }
    const Json* tools_enabled = run.settings().find("tools_enabled");
    if (prefs["skills_enabled"].truthy() && (tools_enabled == nullptr || tools_enabled->truthy())) {
        if (auto skills = visible_skills(svc.db(), user, pid, host_cwd(run), st.data_dir); skills && skills->size() > 0)
            parts.push_back(skills_prompt(*skills));
    }
    if (parts.empty()) return std::string();
    return join(parts, "\n\n");
}

Status workspace_startup(app::Services& svc, const std::shared_ptr<WorkspaceState>& state) {
    app::Services* s = &svc;
    std::weak_ptr<WorkspaceState> weak = state;
    db::Database* db = &svc.db();
    auto mem_on = [db](const app::RunContext& run) {
        return personal_run(run) && get_prefs(*db, user_of(run))["memory_enabled"].truthy();
    };
    auto prop = [](std::string_view type, std::string_view desc) {
        return Json::object({{"type", type}, {"description", desc}});
    };

    // ---- tools
    std::vector<app::ToolDef> defs;
    {
        app::ToolDef t;
        Json props = Json::object({{"text", prop("string", "The fact, written so it makes sense on its own.")}});
        Json scope = prop("string", "project (default inside a project) or personal.");
        scope.set("enum", Json(Json::Array{Json("project"), Json("personal")}));
        props.set("scope", scope);
        t.schema = feat_agent::function_schema(
            "memory_save",
            "Save a short fact to the user's persistent memory so later chats know it (a preference, a decision, "
            "a project detail). One fact per call, at most 1000 characters. Never save passwords, keys or tokens.",
            props, {"text"});
        t.label = "Save memory";
        t.needs_approval = true;
        t.read_only = false;
        t.available = mem_on;
        t.needs_approval_fn = [db](const app::RunContext& run) { return !get_prefs(*db, user_of(run))["auto_memory"].truthy(); };
        t.handler = [s, weak](const Json& args, app::RunContext& run) -> Result<app::ToolResult> {
            auto st = weak.lock();
            if (!st) return text_result("Not saved: the workspace is not available.");
            const std::string user = user_of(run);
            const Json proj = run_project(*s, *st, run, nullptr);
            const std::string scope = args["scope"].truthy() ? detail::py_str(args["scope"]) : (proj.is_null() ? "personal" : "project");
            const std::string pid = (!proj.is_null() && scope == "project") ? proj["id"].str() : std::string();
            auto m = add_memory(s->db(), user, args["text"], pid, "model");
            if (!m) return text_result("Not saved: " + m.error().message);
            return text_result(std::format("Saved to {} memory as [{}].", pid.empty() ? "personal" : "project", detail::py_str((*m)["id"])));
        };
        defs.push_back(std::move(t));
    }
    {
        app::ToolDef t;
        t.schema = feat_agent::function_schema("memory_search", "Search the user's saved memories (personal and this project's).",
                                               Json::object({{"query", prop("string", "Words to look for.")}}), {"query"});
        t.label = "Search memory";
        t.available = mem_on;
        t.handler = [s, weak](const Json& args, app::RunContext& run) -> Result<app::ToolResult> {
            auto st = weak.lock();
            if (!st) return text_result("No saved memories match.");
            const Json proj = run_project(*s, *st, run, nullptr);
            const std::string q = cut(args["query"].truthy() ? detail::py_str(args["query"]) : std::string(), 200);
            auto rows = list_memory(s->db(), user_of(run), proj.is_null() ? std::string() : proj["id"].str(), q, MemoryScope::both, 20);
            if (!rows || rows->size() == 0) return text_result("No saved memories match.");
            std::vector<std::string> lines;
            for (const auto& r : rows->items())
                lines.push_back(std::format("[{}] {}{}", detail::py_str(r["id"]), r["project_id"].truthy() ? "(project) " : "", r["text"].str()));
            return text_result(join(lines, "\n"));
        };
        defs.push_back(std::move(t));
    }
    {
        app::ToolDef t;
        t.schema = feat_agent::function_schema("memory_delete", "Delete a saved memory by its [id] when it is wrong or the user asks to forget it.",
                                               Json::object({{"id", prop("integer", "The memory id shown in brackets.")}}), {"id"});
        t.label = "Delete memory";
        t.needs_approval = true;
        t.read_only = false;
        t.available = mem_on;
        t.handler = [s, weak](const Json& args, app::RunContext& run) -> Result<app::ToolResult> {
            auto st = weak.lock();
            if (!st) return text_result("No such memory in this chat's scope.");
            const Json proj = run_project(*s, *st, run, nullptr);
            std::vector<std::string> scopes{""};
            if (!proj.is_null()) scopes.push_back(proj["id"].str());
            bool ok = false;
            if (args["id"].is_int()) {
                auto r = delete_memory(s->db(), user_of(run), args["id"].int_or(0), scopes);
                ok = r && *r;
            }
            return text_result(ok ? "Deleted." : "No such memory in this chat's scope.");
        };
        defs.push_back(std::move(t));
    }
    {
        app::ToolDef t;
        t.schema = feat_agent::function_schema("load_skill", "Load the full instructions of one of the skills listed in the system prompt.",
                                               Json::object({{"name", prop("string", "The skill name.")}}), {"name"});
        t.label = "Load skill";
        t.available = [db](const app::RunContext& run) {
            return personal_run(run) && get_prefs(*db, user_of(run))["skills_enabled"].truthy();
        };
        t.handler = [s, weak](const Json& args, app::RunContext& run) -> Result<app::ToolResult> {
            auto st = weak.lock();
            const std::string name = to_lower_ascii(detail::py_strip(args["name"].truthy() ? detail::py_str(args["name"]) : std::string()));
            if (st) {
                const Json proj = run_project(*s, *st, run, nullptr);
                auto skills = visible_skills(s->db(), user_of(run), proj.is_null() ? std::string() : proj["id"].str(), host_cwd(run), st->data_dir);
                if (skills)
                    for (const auto& sk : skills->items())
                        if (sk["name"].str() == name) return text_result(skill_text(sk));
            }
            return text_result(std::format("No skill called {}.", detail::py_repr(name)));
        };
        defs.push_back(std::move(t));
    }
    {
        app::ToolDef t;
        t.schema = feat_agent::function_schema("project_knowledge",
                                               "Search the knowledge bases attached to this chat's project; returns numbered excerpts to cite.",
                                               Json::object({{"query", prop("string", "What to look for.")}}), {"query"});
        t.label = "Project knowledge";
        t.available = [s, weak](const app::RunContext& run) {
            auto st = weak.lock();
            if (!st) return false;
            const Json proj = run_project(*s, *st, run, nullptr);
            return proj["knowledge"].truthy();
        };
        t.handler = [s, weak](const Json& args, app::RunContext& run) -> Result<app::ToolResult> {
            auto st = weak.lock();
            const Json proj = st ? run_project(*s, *st, run, nullptr) : Json();
            if (proj.is_null() || !proj["knowledge"].truthy()) return text_result("This chat's project has no knowledge bases.");
            const std::string query = cut(args["query"].truthy() ? detail::py_str(args["query"]) : std::string(), 1000);
            Json::Array merged;
            for (const auto& ref : proj["knowledge"].items()) {
                auto a = s->studio().get(ref["agent_id"].truthy() ? detail::py_str(ref["agent_id"]) : std::string());
                if (!a) continue;
                const Json* kb = nullptr;
                for (const auto& k : (*a)["knowledge"].items())
                    if (k["id"] == ref["kb_id"]) {
                        kb = &k;
                        break;
                    }
                if (kb == nullptr) continue;
                if (s->config().is_server() && !(run.principal() != nullptr && app::can_edit_agent(*a, *run.principal()))) continue;
                auto res = s->knowledge().search(Json(Json::Array{*kb}), query, (*kb)["top_k"].int_or(4), "", run.stop_token());
                if (!res) continue;
                for (const auto& r : (*res)["results"].items()) {
                    Json x = r;
                    x.set("kb", (*kb)["name"]);
                    merged.push_back(std::move(x));
                }
            }
            std::ranges::stable_sort(merged, std::greater<>{}, [](const Json& r) { return r["score"].double_or(0.0); });
            if (merged.size() > 8) merged.resize(8);
            if (merged.empty()) return text_result("No relevant excerpts were found in the project's knowledge bases.");
            const Json results(std::move(merged));
            (void)run.send(Json::object({{"type", "sources"}, {"sources", public_sources(results)}}));
            return text_result(format_context(results) + "\n\nCite the excerpts you use as [n].");
        };
        defs.push_back(std::move(t));
    }
    bool all_ok = true;
    for (auto& t : defs) {
        if (auto r = svc.tools().add(std::move(t)); !r) all_ok = false;
    }
    if (!all_ok) return {};   // no agent in this build: the seams stay off (SEAMS all false), as Python without an agent
    state->tools = true;
    state->approval_fn = true;

    // ---- prompt part
    svc.agent().add_prompt_part([s, weak](const app::RunContext& run, const Json& req) -> std::optional<std::string> {
        auto st = weak.lock();
        if (!st) return std::nullopt;
        return workspace_prompt_part(*s, *st, run, req);
    });
    state->prompt = true;

    // ---- hooks (admin-configured commands; the owner's own runs only)
    auto audit = [s, weak](const Json& row) {
        if (auto st = weak.lock()) audit_row(*s, *st, row);
    };
    svc.agent().add_pre_tool_hook([s, weak, audit](app::RunContext& run, std::string_view tool, const Json& args) -> std::optional<std::string> {
        auto st = weak.lock();
        if (!st || !personal_run(run)) return std::nullopt;
        const Json hooks = get_hooks(s->db());
        if (hooks.size() == 0) return std::nullopt;
        return run_event(hooks, "pre_tool", hook_run(run, tool), Json::object({{"arguments", redact(args)}}), st->data_dir, audit,
                         run.stop_token());
    });
    svc.agent().add_post_tool_hook([s, weak, audit](app::RunContext& run, std::string_view tool, const Json& args,
                                                    const app::ToolResult& result) -> std::optional<std::string> {
        auto st = weak.lock();
        if (!st || !personal_run(run)) return std::nullopt;
        const Json hooks = get_hooks(s->db());
        if (hooks.size() == 0) return std::nullopt;
        (void)run_event(hooks, "post_tool", hook_run(run, tool),
                        Json::object({{"arguments", redact(args)}, {"result", cut(result.text, 4000)}, {"is_error", result.is_error}}),
                        st->data_dir, audit, run.stop_token());
        return std::nullopt;   // a hook's output is data: it never replaces what the model sees
    });
    svc.agent().add_session_start_hook([s, weak, audit](app::RunContext& run) {
        auto st = weak.lock();
        if (!st) return;
        forget_run(*st, run);
        if (!personal_run(run) || run.depth() != 0) return;
        const Json hooks = get_hooks(s->db());
        if (hooks.size() > 0) (void)run_event(hooks, "session_start", hook_run(run, {}), Json::object(), st->data_dir, audit, run.stop_token());
    });
    svc.agent().add_session_stop_hook([s, weak, audit](app::RunContext& run) {
        auto st = weak.lock();
        if (!st) return;
        if (personal_run(run) && run.depth() == 0) {
            const Json hooks = get_hooks(s->db());
            if (hooks.size() > 0) (void)run_event(hooks, "session_stop", hook_run(run, {}), Json::object(), st->data_dir, audit, {});
        }
        forget_run(*st, run);
    });
    state->hooks = true;
    return {};
}

}   // namespace astrala::feat_workspace
