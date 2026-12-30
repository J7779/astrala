// Routes of feat_agent. Python: server.py /api/tools, /api/subagents (GET, PUT), /api/files, /api/checkpoints/{id}/undo,
// _request_id, _stream, /api/chat, /api/compact, /api/stop, /api/permission, _agent, _vet_agent_body, /api/agents
// (GET, POST), /api/agents/import, /api/agents/{id} (GET, PUT, DELETE), /api/agents/{id}/duplicate,
// /api/agents/{id}/export, _download, /api/topics/match, /api/tools/test. Role checks are the core's access.POLICY.
#include <algorithm>
#include <filesystem>
#include <cmath>
#include <format>
#include <functional>
#include <set>

#include "astrala/app/feature.hpp"
#include "astrala/base/ids.hpp"
#include "astrala/base/text.hpp"
#include "astrala/db/database.hpp"
#include "astrala/textlib/regex.hpp"
#include "internal.hpp"
#include "service.hpp"

namespace astrala::feat_agent {
namespace fs = std::filesystem;
using app::Context;
using app::HandlerResult;
using app::http_error;
using detail::py_str;
using detail::py_strip;

namespace {

// How many subagents fit at the same time in the loaded model's context pool; null when no local model is ready.
Json subagent_room(app::Services& svc) {
    const std::string model = svc.models().resolve("");
    const auto sep = model.find("::");
    const auto provider = sep == std::string::npos ? nullptr : svc.models().provider(model.substr(0, sep));
    const auto pool = provider ? provider->context_pool(model.substr(sep + 2)) : std::nullopt;
    if (!pool) return {};
    return Json::object({{"tokens", pool->tokens}, {"fits", subagent_capacity(*pool, 0, subagent_limits(svc.settings().settings()))}});
}


constexpr std::string_view kSkipDirs[] = {".git", "node_modules", ".venv", "venv", "__pycache__", ".cache", "Library", ".Trash"};
constexpr std::size_t kFilesSeenCap = 20000;

HandlerResult json(Json body) { return app::Reply(app::JsonReply{std::move(body), 200, {}}); }
app::HttpError db_error(const Error& e) { return app::to_http_error(e); }

AgentService& agent_of(Context& ctx) { return *ctx.services().find<AgentService>(); }

// server._agent: an agent the caller may see (or, with edit, change); 404 otherwise.
std::expected<Json, app::HttpError> agent_for(Context& ctx, StudioStore& studio, std::string_view id, bool edit) {
    auto a = valid_id(id) ? studio.find(id) : std::nullopt;
    const bool server = ctx.services().config().is_server();
    if (!a || (server && !(edit ? app::can_edit_agent(*a, ctx.me()) : app::can_view_agent(*a, ctx.me()))))
        return std::unexpected(http_error(404, "No such agent"));
    return std::move(*a);
}

std::string dumps_sorted(const Json& v) { return python_json_dumps(v, {.sort_keys = true}); }

// server._vet_agent_body
std::expected<Json, app::HttpError> vet_agent_body(Context& ctx, StudioStore& studio, const Json& raw, const Json* old) {
    app::Services& svc = ctx.services();
    const app::Principal& p = ctx.me();
    const bool server = svc.config().is_server();
    Json body = Json::object();
    for (const auto& [k, v] : raw.members()) {
        if (k != "owner_id" && k != "host_tools" && k != "icon_image" && k != "mine") body.set(k, v);
    }
    const Json none;
    const Json& o = old != nullptr ? *old : none;
    if (server) {
        const app::ToolPolicy pol = app::tool_policy(svc.config(), &p);
        if (!pol.author_code) {
            const Json before_v = o["custom_tools"].truthy() ? o["custom_tools"] : Json::array();
            const Json now_v = body["custom_tools"].truthy() ? body["custom_tools"] : Json::array();
            if (body.contains("custom_tools") && dumps_sorted(now_v) != dumps_sorted(before_v))
                return std::unexpected(http_error(403, "Only an administrator can add or change custom tool code."));
            body.set("custom_tools", before_v);
        }
        if (!pol.auto_mode && body["permission_mode"] == Json("auto")) body.set("permission_mode", "ask");
        if (!p.is_admin()) body.set("cwd", o["cwd"].truthy() ? o["cwd"] : Json(""));
    }
    if (body["cwd"].truthy() && body["cwd"] != o["cwd"]) {
        if (auto why = folder_refusal(py_str(body["cwd"]), svc.paths().data)) return std::unexpected(http_error(400, *why));
    }
    for (std::string_view keep : {"host_tools", "icon_image", "branding"}) {
        if (old != nullptr && !o[keep].is_null() && o.contains(keep) && !body.contains(keep)) body.set(keep, o[keep]);
    }
    std::set<std::string> mine;
    for (const auto& k : o["knowledge"].items()) mine.insert(py_str(k["id"]));
    std::optional<AgentNormalizers> norms;
    if (auto n = svc.find<AgentNormalizers>()) norms = *n;
    else norms = default_normalizers(svc);
    for (const auto& kb : body["knowledge"].items()) {
        if (!kb.is_object() || !kb["id"].truthy()) continue;
        const std::string kid = py_str(kb["id"]);
        if (mine.contains(kid)) continue;
        auto other = valid_id(kid) ? studio.owner_of_kb(kid) : std::nullopt;
        if (other && (*other)["id"] != o["id"]) return std::unexpected(http_error(403, "That knowledge base belongs to another agent."));
        std::optional<std::string> temp_user;
        bool temp = false;
        if (auto has = svc.db().table_exists("kbx_temp"); has && *has) {
            if (auto r = svc.db().one("SELECT user_id FROM kbx_temp WHERE kb_id=?", {kid}); r && *r) {
                temp = true;
                if (const std::string* u = (**r)["user_id"].as_text()) temp_user = *u;
            }
        }
        std::optional<std::string> made_by;
        if (auto made = svc.db().kv_get_text("kb_creator:" + kid); made && *made) {
            if (auto j = Json::parse(**made); j && j->is_object() && (*j)["user"].truthy()) made_by = py_str((*j)["user"]);
        }
        bool allowed = false;
        if (temp || kid.starts_with("tmp")) {
            allowed = temp && temp_user == p.id;
        } else if (made_by) {
            allowed = *made_by == p.id;
        } else {
            // Content nobody is recorded for: only an administrator (or local mode). Without the knowledge
            // package's hooks the content cannot be checked, so a non-empty base is assumed (fails closed).
            bool has_content = true;
            if (norms && norms->kb_sources) has_content = norms->kb_sources(kid).size() > 0;
            allowed = !server || p.is_admin() || !has_content;
        }
        if (!allowed) return std::unexpected(http_error(403, "That knowledge base is not yours to attach."));
    }
    return body;
}

HandlerResult with_400(Result<Json> r) {
    if (!r) {
        if (r.error().code == "invalid") return std::unexpected(http_error(400, r.error().message));
        return std::unexpected(db_error(r.error()));
    }
    return json(std::move(*r));
}

std::string request_id(app::Services& svc, const Json& body) {
    const std::string rid = py_str(body["request_id"].truthy() ? body["request_id"] : Json(""));
    return svc.runs().request_id(valid_id(rid) ? rid : std::string());
}

HandlerResult stream(Context& ctx, bool compact) {
    auto body = ctx.json_object();
    if (!body) return std::unexpected(body.error());
    RunOptions opts;
    opts.kind = compact ? "compact" : "chat";
    opts.compact = compact;
    opts.request_id = request_id(ctx.services(), *body);
    auto handle = start_run(ctx.services(), ctx.me(), std::move(*body), std::move(opts));
    if (!handle) return std::unexpected(handle.error());
    return app::Reply(app::StreamReply{std::move(*handle), {}, false});
}

// GET /api/files: files under the working folder for @mentions.
Json list_files(const fs::path& base, std::string_view q, const fs::path& data_dir) {
    const std::string needle = text::to_lower_ascii(q);
    std::vector<std::pair<int, std::string>> hits;
    std::size_t seen = 0;
    // os.walk order: a directory's files, then its subdirectories in sorted order (depth first).
    std::function<bool(const fs::path&)> walk = [&](const fs::path& root) -> bool {
        if (inside_any(root, {data_dir})) return true;
        std::vector<std::string> dirs, names;
        std::error_code ec;
        for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
            const std::string n = it->path().filename().string();
            std::error_code e2;
            if (it->is_directory(e2) && !it->is_symlink(e2)) dirs.push_back(n);
            else if (!it->is_directory(e2)) names.push_back(n);
        }
        std::ranges::sort(dirs);
        std::ranges::sort(names);
        for (const auto& n : names) {
            if (n.starts_with(".")) continue;
            ++seen;
            const std::string rel = (root / n).lexically_relative(base).generic_string();
            const std::string low = text::to_lower_ascii(rel);
            const std::string nl = text::to_lower_ascii(n);
            if (needle.empty()) hits.emplace_back(static_cast<int>(std::ranges::count(rel, '/')), rel);
            else if (nl.find(needle) != std::string::npos) hits.emplace_back(nl.starts_with(needle) ? 0 : 1, rel);
            else if (low.find(needle) != std::string::npos) hits.emplace_back(2, rel);
            if (seen > kFilesSeenCap) break;
        }
        if (seen > kFilesSeenCap || hits.size() > 400) return false;
        for (const auto& d : dirs) {
            if (d.starts_with(".") || std::ranges::find(kSkipDirs, d) != std::end(kSkipDirs)) continue;
            if (!walk(root / d)) return false;
        }
        return true;
    };
    (void)walk(base);
    std::ranges::sort(hits, [](const auto& a, const auto& b) {
        if (a.first != b.first) return a.first < b.first;
        if (a.second.size() != b.second.size()) return a.second.size() < b.second.size();
        return a.second < b.second;
    });
    Json out = Json::array();
    for (std::size_t i = 0; i < hits.size() && i < 30; ++i) out.push_back(hits[i].second);
    return out;
}

}   // namespace

// ------------------------------------------------------------------------------------------------- start_run

std::expected<std::unique_ptr<app::RunHandle>, app::HttpError> start_run(app::Services& svc, const app::Principal& principal, Json body,
                                                                         RunOptions options) {
    auto agent = svc.find<AgentService>();
    if (!agent) return std::unexpected(http_error(503, "The agent is not available."));
    auto prepared = agent->prepare_for(principal, std::move(body));
    if (!prepared) return std::unexpected(prepared.error());
    // As given only for an object override (fails closed to narrowing otherwise).
    const bool as_given = (options.policy_as_given || options.kind == "pub") && options.policy_override &&
                          options.policy_override->is_object();
    if (as_given) prepared->set("_policy", *options.policy_override);
    else if (options.policy_override) prepared->set("_policy", narrow_policy((*prepared)["_policy"], *options.policy_override));
    if (options.unattended) {
        if (!as_given)
            prepared->set("_policy", narrow_policy((*prepared)["_policy"], unattended_policy((*prepared)["_policy"], {})));
        Json settings = (*prepared)["settings"].is_object() ? (*prepared)["settings"] : Json::object();
        settings.set("permission_mode", "ask");
        prepared->set("settings", std::move(settings));
        prepared->erase("auto_allow");
    }
    if (options.agent_snapshot.is_object()) prepared->set("_agent", options.agent_snapshot);
    if (!options.channel.is_null()) prepared->set("_channel", options.channel);
    app::RunSpec spec;
    spec.request_id = options.request_id;
    spec.owner = principal;
    spec.kind = options.kind;
    const bool compact = options.compact;
    auto observer = std::move(options.observer);
    spec.body = [agent, req = std::move(*prepared), compact, observer](const app::EmitFn& emit, std::stop_token stop) -> Status {
        app::EmitFn e = emit;
        if (observer) {
            e = [&emit, &observer](app::Event ev) {
                observer(ev);
                return emit(std::move(ev));
            };
        }
        return compact ? agent->compact(req, e, stop) : agent->run(req, e, stop);
    };
    auto h = svc.runs().start(std::move(spec));
    if (!h) return std::unexpected(app::to_http_error(h.error()));
    return std::move(*h);
}

// ------------------------------------------------------------------------------------------------- install

Status install_routes(app::Routes& r, app::Services& /*svc*/) {
    auto studio_of = [](Context& ctx) -> StudioStore& { return agent_of(ctx).studio(); };

    if (auto s = r.get("/api/tools", [](Context& ctx) -> HandlerResult {
            Json items = agent_of(ctx).available_tools();
            const Json pol = policy_for(ctx.services(), ctx.me(), Json());
            if (!pol.is_null() && !pol["all"].truthy()) {
                std::set<std::string> names;
                for (const auto& n : pol["names"].items()) names.insert(py_str(n));
                if (names.contains("knowledge")) names.insert("knowledge_search");
                Json kept = Json::array();
                for (const auto& t : items.items()) {
                    if (names.contains(py_str(t["name"])) || (pol["mcp"].truthy() && t["kind"] == Json("mcp"))) kept.push_back(t);
                }
                items = std::move(kept);
            }
            return json(Json::object({{"tools", items}}));
        }); !s) return s;

    if (auto s = r.get("/api/subagents", [](Context& ctx) -> HandlerResult {
            return json(Json::object({{"subagents", ctx.services().settings().config()["subagents"]},
                                      {"defaults", default_subagents()}, {"room", subagent_room(ctx.services())}}));
        }); !s) return s;

    if (auto s = r.put("/api/subagents", [](Context& ctx) -> HandlerResult {
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            if (!(*body)["subagents"].is_array()) return std::unexpected(http_error(400, "subagents must be a list"));
            Json clean = clean_subagents((*body)["subagents"]);
            if (auto st = ctx.services().settings().set_config("subagents", clean); !st) return std::unexpected(db_error(st.error()));
            return json(Json::object({{"subagents", clean}}));
        }); !s) return s;

    if (auto s = r.get("/api/files", [](Context& ctx) -> HandlerResult {
            const std::string cwd(ctx.query("cwd").value_or(""));
            const std::string q(ctx.query("q").value_or(""));
            const std::string base_s = expand_user(!cwd.empty() ? cwd : std::string(ctx.services().settings().settings()["cwd"].string_or("")));
            const fs::path base(base_s);
            std::error_code ec;
            if (!fs::is_directory(base, ec)) return json(Json::object({{"files", Json::array()}, {"cwd", base_s}}));
            return json(Json::object({{"files", list_files(base, q, ctx.services().paths().data)}, {"cwd", base_s}}));
        }); !s) return s;

    if (auto s = r.post("/api/checkpoints/{checkpoint_id}/undo", [](Context& ctx) -> HandlerResult {
            auto id = ctx.path_int("checkpoint_id");
            if (!id) return std::unexpected(id.error());
            bool force = false;
            if (auto b = ctx.json_any(); b && b->is_object()) force = (*b)["force"].truthy();
            auto res = undo_checkpoint(ctx.services().db(), *id, force, std::nullopt, ctx.services().paths().data);
            if (!res) {
                if (res.error().code == "not_found") return std::unexpected(http_error(404, res.error().message));
                return std::unexpected(db_error(res.error()));
            }
            return json(std::move(*res));
        }); !s) return s;

    if (auto s = r.post("/api/chat", [](Context& ctx) { return stream(ctx, false); }, {.stream = true}); !s) return s;
    if (auto s = r.post("/api/compact", [](Context& ctx) { return stream(ctx, true); }, {.stream = true}); !s) return s;

    if (auto s = r.post("/api/stop", [](Context& ctx) -> HandlerResult {
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            const std::string rid = (*body)["request_id"].is_string() ? (*body)["request_id"].str() : py_str((*body)["request_id"]);
            return json(Json::object({{"ok", ctx.services().runs().stop(rid, ctx.me())}}));
        }); !s) return s;

    if (auto s = r.post("/api/permission", [](Context& ctx) -> HandlerResult {
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            const Json& b = *body;
            const Json id = b.contains("id") ? b["id"] : Json("");
            const Json decision = b.contains("decision") ? b["decision"] : Json("deny");
            if (!id.is_string() || !decision.is_string()) return json(Json::object({{"ok", false}}));
            return json(Json::object({{"ok", agent_of(ctx).resolve_permission(id.str(), decision.str(), ctx.me(), b["rule"])}}));
        }); !s) return s;

    if (auto s = r.get("/api/agents", [](Context& ctx) -> HandlerResult {
            auto& studio = agent_of(ctx).studio();
            const std::string uid(ctx.uid());
            auto list = studio.list_for(uid.empty() ? std::nullopt : std::optional<std::string>(uid));
            if (!list) return std::unexpected(db_error(list.error()));
            return json(Json::object({{"agents", *list}, {"icons", studio_icons()}, {"colors", studio_colors()},
                                      {"tool_template", Json::object({{"code", std::string(custom_tool_template())},
                                                                      {"parameters", custom_tool_template_schema()}})}}));
        }); !s) return s;

    if (auto s = r.post("/api/agents", [studio_of](Context& ctx) -> HandlerResult {
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            auto& studio = studio_of(ctx);
            auto vetted = vet_agent_body(ctx, studio, *body, nullptr);
            if (!vetted) return std::unexpected(vetted.error());
            return with_400(studio.create(*vetted, ctx.me().id));
        }); !s) return s;

    if (auto s = r.post("/api/agents/import", [studio_of](Context& ctx) -> HandlerResult {
            auto raw = ctx.json_object();
            if (!raw) return std::unexpected(raw.error());
            Json body = std::move(*raw);
            const app::Principal& p = ctx.me();
            const bool server = ctx.services().config().is_server();
            if (!body["agent"].is_object()) return std::unexpected(http_error(400, "That file is not an Astrala agent export."));
            if (server && !p.is_admin()) {
                Json data = body["agent"];
                data.set("cwd", "");
                Json kbs = Json::array();
                for (const auto& kb : data["knowledge"].items()) {
                    if (!kb.is_object()) continue;
                    Json k = kb;
                    k.set("sources", Json::array());
                    kbs.push_back(std::move(k));
                }
                data.set("knowledge", std::move(kbs));
                body.set("agent", std::move(data));
            }
            // Tool code from someone who may not author it is dropped before anything looks at it (it is never even
            // compiled by the check).
            bool code_left_out = false;
            if (server && body["agent"]["custom_tools"].truthy() && !app::tool_policy(ctx.services().config(), &p).author_code) {
                Json data = body["agent"];
                data.set("custom_tools", Json::array());
                body.set("agent", std::move(data));
                code_left_out = true;
            }
            auto& studio = studio_of(ctx);
            auto res = studio.import_agent(body);
            if (!res) return with_400(std::unexpected(res.error()));
            auto [created, notes] = std::move(*res);
            if (code_left_out) notes.emplace_back("Custom tools were left out: only an administrator can add tool code.");
            if (server && created["custom_tools"].truthy() && !app::tool_policy(ctx.services().config(), &p).author_code) {
                created.set("custom_tools", Json::array());
                notes.emplace_back("Custom tools were left out: only an administrator can add tool code.");
            }
            auto saved = studio.store(created, p.id, std::nullopt);
            if (!saved) return with_400(std::unexpected(saved.error()));
            Json n = Json::array();
            for (auto& x : notes) n.push_back(std::move(x));
            return json(Json::object({{"agent", std::move(*saved)}, {"notes", std::move(n)}}));
        }); !s) return s;

    if (auto s = r.get("/api/agents/{agent_id}", [studio_of](Context& ctx) -> HandlerResult {
            auto a = agent_for(ctx, studio_of(ctx), ctx.path_param("agent_id"), false);
            if (!a) return std::unexpected(a.error());
            if (ctx.services().config().is_server() && !app::can_edit_agent(*a, ctx.me())) {
                Json out = Json::object();
                for (std::string_view k : {"id", "name", "icon", "color", "icon_image", "description", "model", "starters",
                                           "permission_mode", "visibility", "owner_id"})
                    out.set(k, (*a)[k]);
                out.set("read_only", true);
                return json(std::move(out));
            }
            return json(std::move(*a));
        }); !s) return s;

    if (auto s = r.put("/api/agents/{agent_id}", [studio_of](Context& ctx) -> HandlerResult {
            auto& studio = studio_of(ctx);
            const std::string id(ctx.path_param("agent_id"));
            auto old = agent_for(ctx, studio, id, true);
            if (!old) return std::unexpected(old.error());
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            auto vetted = vet_agent_body(ctx, studio, *body, &*old);
            if (!vetted) return std::unexpected(vetted.error());
            vetted->set("id", id);
            vetted->set("created", (*old)["created"]);
            auto saved = studio.store(*vetted, std::nullopt, std::nullopt);
            if (!saved) return with_400(std::unexpected(saved.error()));
            std::set<std::string> kept;
            for (const auto& k : (*saved)["knowledge"].items()) kept.insert(py_str(k["id"]));
            std::optional<AgentNormalizers> norms;
            if (auto n = ctx.services().find<AgentNormalizers>()) norms = *n;
            else norms = default_normalizers(ctx.services());
            if (norms && norms->delete_kb) {
                for (const auto& kb : (*old)["knowledge"].items()) {
                    if (!kept.contains(py_str(kb["id"]))) norms->delete_kb(py_str(kb["id"]));
                }
            }
            return json(std::move(*saved));
        }); !s) return s;

    if (auto s = r.del("/api/agents/{agent_id}", [studio_of](Context& ctx) -> HandlerResult {
            auto& studio = studio_of(ctx);
            const std::string id(ctx.path_param("agent_id"));
            auto old = agent_for(ctx, studio, id, true);
            if (!old) return std::unexpected(old.error());
            if (auto e = studio.erase(id); !e) return std::unexpected(db_error(e.error()));
            studio.notify_deleted(id);
            return json(Json::object({{"ok", true}}));
        }); !s) return s;

    if (auto s = r.post("/api/agents/{agent_id}/duplicate", [studio_of](Context& ctx) -> HandlerResult {
            auto& studio = studio_of(ctx);
            const std::string id(ctx.path_param("agent_id"));
            auto old = agent_for(ctx, studio, id, true);
            if (!old) return std::unexpected(old.error());
            auto copy = studio.duplicate(id);
            if (!copy) return with_400(std::unexpected(copy.error()));
            if (!*copy) return std::unexpected(http_error(404, "No such agent"));
            Json c = std::move(**copy);
            c.set("host_tools", Json());
            return with_400(studio.store(c, ctx.me().id, std::string("private")));
        }); !s) return s;

    if (auto s = r.get("/api/agents/{agent_id}/export", [studio_of](Context& ctx) -> HandlerResult {
            auto& studio = studio_of(ctx);
            const std::string id(ctx.path_param("agent_id"));
            auto old = agent_for(ctx, studio, id, true);
            if (!old) return std::unexpected(old.error());
            auto data = studio.export_agent(id);
            if (!data) return std::unexpected(db_error(data.error()));
            if (!*data) return std::unexpected(http_error(404, "No such agent"));
            static const auto bad = textlib::Regex::compile(R"([^A-Za-z0-9._-]+)");
            const std::string fname = py_str((**data)["agent"]["name"]) + ".astrala-agent.json";
            std::string safe(text::trim_chars(bad->sub("-", fname).value_or("export"), "-"));
            if (safe.empty()) safe = "export";
            app::RawReply reply;
            reply.content_type = "application/json";
            reply.headers.emplace_back("Content-Disposition", "attachment; filename=\"" + safe + "\"");
            reply.body = python_json_dumps(**data, {.ensure_ascii = false, .indent = 1});
            return app::Reply(std::move(reply));
        }); !s) return s;

    if (auto s = r.post("/api/topics/match", [](Context& ctx) -> HandlerResult {
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            Json topics = Json::array();
            for (const auto& t : (*body)["topics"].items()) {
                if (t.is_object()) topics.push_back(clean_topic(t));
            }
            const Json hit = match_topic(topics, py_str((*body)["text"].truthy() ? (*body)["text"] : Json("")));
            if (hit.is_null()) return json(Json::object({{"topic", Json()}}));
            return json(Json::object({{"topic", hit["topic"]["name"]}, {"id", hit["topic"]["id"]}, {"trigger", hit["trigger"]}}));
        }); !s) return s;

    if (auto s = r.post("/api/tools/test", [](Context& ctx) -> HandlerResult {
            auto& svc = ctx.services();
            if (svc.config().is_server() && !app::tool_policy(svc.config(), &ctx.me()).author_code)
                return std::unexpected(http_error(403, "Only an administrator can run custom tool code."));
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            const Json& b = *body;
            auto fail_json = [](std::string msg) {
                return json(Json::object({{"ok", false}, {"error", std::move(msg)}, {"stdout", ""}, {"duration", 0}}));
            };
            auto runner = svc.find<CustomToolRunner>();
            if (!runner) runner = helper_tool_runner(svc);
            auto tool = validate_custom_tool(Json::object({{"name", b["name"].truthy() ? b["name"] : Json("test_tool")}, {"code", b["code"]},
                                                           {"parameters", b["parameters"]}, {"timeout", b["timeout"]}}),
                                             {}, runner.get());
            if (!tool) return fail_json(tool.error().message);
            Json args = b["args"].truthy() ? b["args"] : Json::object();
            if (args.is_string()) {
                auto p = Json::parse(args.str().empty() ? std::string_view("{}") : std::string_view(args.str()));
                if (!p) return fail_json("Test arguments are not valid JSON: " + p.error().message);
                args = std::move(*p);
            }
            if (!args.is_object()) return fail_json("Test arguments must be a JSON object.");
            const auto t0 = std::chrono::steady_clock::now();
            Json res = runner->run((*tool)["code"].str(), args, (*tool)["timeout"].double_or(30),
                                   expand_user(svc.settings().settings()["cwd"].string_or("")), {});
            if (!res.contains("stdout")) res.set("stdout", "");
            if (!res.contains("duration"))
                res.set("duration", std::round(std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() * 1000) / 1000);
            return json(std::move(res));
        }); !s) return s;

    return {};
}

}   // namespace astrala::feat_agent
