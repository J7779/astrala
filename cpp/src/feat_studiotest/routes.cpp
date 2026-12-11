// WP-14 feat_studiotest: the /api/studiotest routes (astrala/features/studiotest.py install()). Another builder's
// agent, suite or run answers exactly like a missing one (404 "No such agent" / "No such suite" / "No such run").
#include <algorithm>
#include <charconv>
#include <filesystem>
#include <map>
#include <format>
#include <set>

#include "astrala/app/context.hpp"
#include "astrala/app/errors.hpp"
#include "astrala/app/policy.hpp"
#include "astrala/app/tool.hpp"
#include "astrala/db/database.hpp"
#include "astrala/db/json.hpp"
#include "astrala/feat_agent/agent.hpp"
#include "astrala/feat_agent/studio.hpp"
#include "astrala/feat_studiotest/guardrails.hpp"
#include "astrala/base/encoding.hpp"
#include "astrala/base/fs.hpp"
#include "astrala/base/text.hpp"
#include "astrala/feat_agent/tools.hpp"
#if ASTRALA_ST_WITH_KNOWLEDGE
#include "astrala/feat_knowledge/knowledge.hpp"
#endif
#include "pytext.hpp"
#include "service.hpp"

namespace astrala::feat_studiotest {

using app::Context;
using app::HandlerResult;
using app::http_error;
using app::HttpError;
using app::JsonReply;
using app::Principal;

namespace {

HandlerResult json(Json body) { return app::Reply(JsonReply{std::move(body), 200, {}}); }
std::unexpected<HttpError> err(int status, std::string text) { return std::unexpected(http_error(status, std::move(text))); }
std::unexpected<HttpError> db_err(const Error& e) { return std::unexpected(app::to_http_error(e)); }
std::unexpected<HttpError> bad(const Error& e) {
    return e.code == "invalid" ? err(400, e.message) : db_err(e);
}
std::string dumps(const Json& v) { return python_json_dumps(v); }
Json parse_or(std::string_view text, Json fallback) {
    auto j = Json::parse(text);
    return j ? std::move(*j) : std::move(fallback);
}
Json row_json(const db::Row& r) {
    auto j = db::to_json(r, db::BlobPolicy::null);
    return j ? std::move(*j) : Json::object();
}
Json rows_json(const std::vector<db::Row>& rs) {
    auto j = db::to_json(std::span<const db::Row>(rs), db::BlobPolicy::null);
    return j ? std::move(*j) : Json::array();
}
bool valid_id(std::string_view s) {
    if (s.empty() || s.size() > 64) return false;
    return std::ranges::all_of(s, [](char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' || c == '-'; });
}
std::string file_name(std::string_view name, std::string_view fallback) {
    std::string out;
    for (char c : name) {
        if (out.size() >= 60) break;
        if (std::isalnum(static_cast<unsigned char>(c)) != 0 || c == ' ' || c == '_' || c == '-') out += c;
    }
    return out.empty() ? std::string(fallback) : out;
}
std::expected<std::optional<std::string>, HttpError> check_model(const Json& model) {
    if (model.is_null() || (model.is_string() && model.str().empty())) return std::optional<std::string>();
    if (!model.is_string() || py::len(model.str()) > kMaxModelChars) return err(400, "model must be a model id.");
    return std::optional<std::string>(model.str());
}

// What every route needs: the service, the database, the caller.
struct Env {
    app::Services& svc;
    StudioTestService& st;
};

std::expected<Json, HttpError> editable(app::Services& svc, const Principal& p, std::string_view aid) {
    if (!valid_id(aid)) return err(404, "No such agent");
    auto a = svc.studio().get(aid);
    if (!a) {
        if (a.error().code == "not_found") return err(404, "No such agent");
        return db_err(a.error());
    }
    if (!a->is_object() || !app::can_edit_agent(*a, p)) return err(404, "No such agent");
    return std::move(*a);
}

struct SuiteRow {
    Json row;     // st_suites columns
    Json suite;   // {**data, id, agent_id, updated}
};
std::expected<SuiteRow, HttpError> suite_row(app::Services& svc, const Principal& p, std::string_view sid) {
    if (!valid_id(sid)) return err(404, "No such suite");
    auto r = svc.db().one("SELECT * FROM st_suites WHERE id=?", {std::string(sid)});
    if (!r) return db_err(r.error());
    if (!*r) return err(404, "No such suite");
    const Json row = row_json(**r);
    if (!editable(svc, p, row["agent_id"].string_or(""))) return err(404, "No such suite");   // someone else's: as missing
    Json suite = parse_or(row["data"].string_or("{}"), Json::object());
    if (!suite.is_object()) suite = Json::object();
    suite.set("id", row["id"]);
    suite.set("agent_id", row["agent_id"]);
    suite.set("updated", row["updated"]);
    return SuiteRow{row, std::move(suite)};
}

std::expected<Json, HttpError> run_row(app::Services& svc, const Principal& p, std::string_view rid) {
    if (!valid_id(rid)) return err(404, "No such run");
    auto r = svc.db().one("SELECT * FROM st_runs WHERE id=?", {std::string(rid)});
    if (!r) return db_err(r.error());
    if (!*r) return err(404, "No such run");
    Json row = row_json(**r);
    if (!editable(svc, p, row["agent_id"].string_or(""))) return err(404, "No such run");     // someone else's: as missing
    row.set("results", parse_or(row["results"].truthy() ? row["results"].str() : std::string("[]"), Json::array()));
    row.set("diff", row["diff"].truthy() ? parse_or(row["diff"].str(), Json()) : Json());
    return row;
}

Result<Json> put_suite(app::Services& svc, const std::string& sid, const Json& suite) {
    auto clean = normalize_suite(suite);
    if (!clean) return std::unexpected(clean.error());
    auto r = svc.db().execute("UPDATE st_suites SET name=?, data=?, updated=? WHERE id=?",
                              {(*clean)["name"].str(), dumps(*clean), svc.clock().now(), sid});
    if (!r) return std::unexpected(r.error());
    return clean;
}

Result<Json> create_suite(app::Services& svc, const Principal& p, const std::string& aid, const Json& suite) {
    auto clean = normalize_suite(suite);
    if (!clean) return std::unexpected(clean.error());
    auto n = svc.db().one("SELECT COUNT(*) n FROM st_suites WHERE agent_id=?", {aid});
    if (!n) return std::unexpected(n.error());
    if (*n && (**n).int_or("n", 0) >= static_cast<std::int64_t>(kMaxSuitesPerAgent))
        return fail("invalid", "At most 50 suites per agent.", 400);
    const std::string sid = new_id();
    const double now = svc.clock().now();
    auto ins = svc.db().insert("st_suites", {{"id", sid}, {"agent_id", aid}, {"user_id", p.id}, {"name", (*clean)["name"].str()},
                                             {"data", dumps(*clean)}, {"created", now}, {"updated", now}});
    if (!ins) return std::unexpected(ins.error());
    Json out = *clean;
    out.set("id", sid);
    out.set("agent_id", aid);
    return out;
}

std::optional<std::int64_t> env_version(app::Services& svc, std::string_view aid, std::string_view env) {
    auto r = svc.db().one("SELECT version FROM st_env WHERE agent_id=? AND env=?", {std::string(aid), std::string(env)});
    if (!r || !*r || (**r).is_null("version")) return std::nullopt;
    return (**r).int_or("version", 0);
}

Json env_vars(app::Services& svc, std::string_view aid, std::string_view env) {
    auto r = svc.db().one("SELECT data FROM st_env_vars WHERE agent_id=? AND env=?", {std::string(aid), std::string(env)});
    if (!r || !*r) return Json::object();
    return parse_or((**r).text_or("data", "{}"), Json::object());
}

// ---------------------------------------------------------------- published versions
// Python's studiotest builds Publisher(db) on the same database and reads agent_versions / agent_publish; these are
// the same statements, so the publish package does not have to be linked. Without its tables (publish not in the
// build) there are no versions, as Python's try/except gives.
bool has_table(app::Services& svc, std::string_view name) {
    auto t = svc.db().table_exists(std::string(name));
    return t && *t;
}

Json pub_versions(app::Services& svc, std::string_view aid) {
    if (!has_table(svc, "agent_versions")) return Json::array();
    auto rs = svc.db().query("SELECT version, note, created, created_by FROM agent_versions WHERE agent_id=? ORDER BY version DESC",
                             {std::string(aid)});
    return rs ? rows_json(*rs) : Json::array();
}

// Publisher.snapshot: the frozen agent of a version, nullopt when missing or unreadable.
std::optional<Json> pub_snapshot(app::Services& svc, std::string_view aid, std::int64_t version) {
    if (!has_table(svc, "agent_versions")) return std::nullopt;
    auto r = svc.db().one("SELECT snapshot FROM agent_versions WHERE agent_id=? AND version=?", {std::string(aid), version});
    if (!r || !*r) return std::nullopt;
    auto j = Json::parse((**r).text_or("snapshot", ""));
    if (!j) return std::nullopt;
    return std::move(*j);
}

// The snapshot helper of the routes: 404 "No such version" unless the version holds a (non-empty) agent.
std::expected<Json, HttpError> snapshot_or_404(app::Services& svc, std::string_view aid, std::int64_t version) {
    auto snap = pub_snapshot(svc, aid, version);
    if (!snap || !snap->is_object() || snap->size() == 0) return err(404, "No such version");
    return std::move(*snap);
}

std::optional<std::int64_t> parse_digits(std::string_view s) {
    std::int64_t v = 0;
    auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc() || ptr != s.data() + s.size()) return std::nullopt;
    return v;
}

// resolve_target: (agent object to run, label, environment) for draft | version:N | env:<name>.
struct Target {
    Json agent;
    std::string label, env;
};
std::expected<Target, HttpError> resolve_target(app::Services& svc, const Json& agent, const Json& target_in) {
    const std::string target = target_in.truthy() ? py::to_str(target_in) : std::string("draft");
    const std::string aid = std::string(agent["id"].string_or(""));
    if (target == "draft") return Target{agent, "draft", "dev"};
    const std::string_view num = std::string_view(target).substr(std::min<std::size_t>(target.size(), 8));
    if (target.starts_with("version:") && !num.empty() && std::ranges::all_of(num, [](char c) { return c >= '0' && c <= '9'; })) {
        const auto v = parse_digits(num);
        if (!v) return err(404, "No such version");   // more digits than any stored version number
        auto snap = snapshot_or_404(svc, aid, *v);
        if (!snap) return std::unexpected(snap.error());
        return Target{std::move(*snap), std::format("version {}", *v), "test"};
    }
    if (target.starts_with("env:")) {
        const std::string env = target.substr(4);
        if (std::ranges::find(envs(), env) != envs().end()) {
            auto v = env_version(svc, aid, env);
            if (!v) return err(400, std::format("No version is promoted to {} yet.", env));
            auto snap = snapshot_or_404(svc, aid, *v);
            if (!snap) return std::unexpected(snap.error());
            return Target{std::move(*snap), std::format("{} (version {})", env, *v), env};
        }
    }
    return err(400, "target must be draft, version:<n> or env:<dev|test|production>.");
}

// base_request: the run bound to the caller (server._prepare_run), the agent under "studiotest:<id>" (so its rows
// never count in the agent's analytics), nothing stored. {{env.NAME}} in the instructions comes from `env`.
std::expected<Json, HttpError> base_request(app::Services& svc, const Principal& p, const Json& agent, const std::string& aid,
                                            const std::optional<std::string>& model, const std::string& env, bool analytics) {
    Json body = Json::object({{"agent_id", aid}, {"messages", Json::array()}});
    if (model) body.set("model", *model);
    auto prepared = svc.agent().prepare_for(p, std::move(body));
    if (!prepared) return std::unexpected(prepared.error());
    Json run_agent = agent;
    run_agent.set("id", analytics ? aid : std::string(kTestPrefix) + aid);
    if (model) run_agent.set("model", *model);
    // {{env.NAME}} is substituted at session start by the run's guard (on_session_start), as for every channel.
    prepared->set("_agent", std::move(run_agent));
    prepared->set("temporary", true);
    prepared->set("session_id", Json());
    prepared->set("_st_env", env);
    prepared->erase("messages");
    return std::move(*prepared);
}

// unattended(): nobody watches or answers. No host tool (files, shell) and no feature tool marked host, no MCP or
// custom tools, no Auto mode, every tool that would ask refused without a card - narrowed with the caller's policy.
void unattended(app::Services& svc, Json& req) {
    std::vector<std::string> host_extra;
    for (const auto& t : svc.tools().describe(Json::array()).items()) {
        if (t["host"].truthy() && t["name"].is_string()) host_extra.push_back(t["name"].str());
    }
    const Json base = req["_policy"];
    req.set("_policy", feat_agent::narrow_policy(base, feat_agent::unattended_policy(base, host_extra)));
    Json a = req["_agent"].is_object() ? req["_agent"] : Json::object();
    a.set("permission_mode", "ask");
    a.set("cwd", "");
    req.set("_agent", std::move(a));
    Json settings = req["settings"].is_object() ? req["settings"] : Json::object();
    settings.set("permission_mode", "ask");
    req.set("settings", std::move(settings));
    req.erase("auto_allow");
}

Json env_state(app::Services& svc, const std::string& aid) {
    std::map<std::string, Json> rows;
    if (auto rs = svc.db().query("SELECT * FROM st_env WHERE agent_id=?", {aid}))
        for (const auto& r : *rs) rows[std::string(r.text_or("env", ""))] = row_json(r);
    Json environments = Json::array();
    for (const auto& e : envs()) {
        const Json row = rows.contains(e) ? rows[e] : Json::object();
        environments.push_back(Json::object({{"env", e}, {"version", row["version"]}, {"updated", row["updated"]}, {"vars", env_vars(svc, aid, e)}}));
    }
    auto hist = svc.db().query("SELECT env, version, previous, action, ts, by FROM st_env_history WHERE agent_id=? ORDER BY id DESC LIMIT 30", {aid});
    Json live;
    if (has_table(svc, "agent_publish"))
        if (auto r = svc.db().one("SELECT live_version FROM agent_publish WHERE agent_id=?", {aid}); r && *r) live = row_json(**r)["live_version"];
    return Json::object({{"environments", std::move(environments)}, {"versions", pub_versions(svc, aid)}, {"live_version", std::move(live)},
                         {"history", hist ? rows_json(*hist) : Json::array()}});
}


// db.get_session: the stored conversation with user_id from the row; null when missing or unreadable.
Json get_session(app::Services& svc, const std::string& sid) {
    auto r = svc.db().one("SELECT transcript, user_id FROM sessions WHERE id=?", {sid});
    if (!r || !*r) return Json();
    auto chat = Json::parse((**r).text_or("transcript", "{}"));
    if (!chat || !chat->is_object()) return Json();
    chat->set("user_id", row_json(**r)["user_id"]);
    return std::move(*chat);
}

// ---------------------------------------------------------------- solutions
#if ASTRALA_ST_WITH_KNOWLEDGE
feat_knowledge::KnowledgeStore* knowledge_of(app::Services& svc) { return svc.find<feat_knowledge::KnowledgeStore>().get(); }
#endif

// kb_files_of: the pasted texts and uploads of the agent's knowledge bases, read from the knowledge files folder only
// (a source naming anything else is skipped), at most kMaxKbFileBytes each and kMaxKbFilesTotal together.
Json kb_files_of(app::Services& svc, const Json& agent) {
    Json out = Json::array();
#if ASTRALA_ST_WITH_KNOWLEDGE
    auto* kn = knowledge_of(svc);
    if (kn == nullptr) return out;
    std::error_code ec;
    const std::filesystem::path root = std::filesystem::weakly_canonical(svc.paths().kb_files, ec);
    if (ec) return out;
    std::uintmax_t total = 0;
    std::int64_t i = -1;
    for (const auto& kb : agent["knowledge"].items()) {
        ++i;
        if (!kb.is_object() || !kb["id"].is_string()) continue;
        auto srcs = kn->sources(kb["id"].str());
        if (!srcs) continue;
        for (const auto& src : srcs->items()) {
            const std::string kind = std::string(src["kind"].string_or(""));
            if (kind != "text" && kind != "upload") continue;
            const std::filesystem::path path = std::filesystem::weakly_canonical(src["ref"].string_or(""), ec);
            if (ec) continue;
            auto [rend, pend] = std::ranges::mismatch(root, path);
            if (rend != root.end() || pend == path.end() || !std::filesystem::is_regular_file(path, ec)) continue;   // root not a parent
            const std::uintmax_t size = std::filesystem::file_size(path, ec);
            if (ec || size > kMaxKbFileBytes || total + size > kMaxKbFilesTotal) continue;
            auto bytes = fs::read_file(path, kMaxKbFileBytes);
            if (!bytes) continue;
            total += size;
            const std::string title = src["title"].truthy() ? py::to_str(src["title"]) : path.filename().string();
            out.push_back(Json::object({{"kb_index", i}, {"kind", kind}, {"title", title}, {"data", encoding::base64_encode(*bytes)}}));
        }
    }
#else
    (void)svc;
    (void)agent;
#endif
    return out;
}

// Whether a knowledge base nobody is recorded for holds content (fails closed: true when it cannot be checked).
bool kb_has_content(app::Services& svc, std::string_view kid) {
#if ASTRALA_ST_WITH_KNOWLEDGE
    if (auto* kn = knowledge_of(svc)) {
        auto srcs = kn->sources(kid);
        auto stats = kn->stats(kid);
        if (!srcs || !stats) return true;
        return srcs->size() > 0 || (*stats)["chunks"].truthy();
    }
#endif
    if (auto n = svc.find<feat_agent::AgentNormalizers>(); n && n->kb_sources) return n->kb_sources(kid).size() > 0;
    return true;
}

// server._vet_agent_body: what this account may put into an agent (owner, host-tool grants, working folder, custom
// tool code, knowledge-base ownership). The agent package keeps its copy private, so this is the same port.
std::expected<Json, HttpError> vet_agent_body(app::Services& svc, const Principal& p, const Json& raw, const Json* old) {
    const bool server = svc.config().is_server();
    Json body = Json::object();
    for (const auto& [k, v] : raw.members())
        if (k != "owner_id" && k != "host_tools" && k != "icon_image" && k != "mine") body.set(k, v);
    const Json none = Json::object();
    const Json& o = old != nullptr ? *old : none;
    if (server) {
        const app::ToolPolicy pol = app::tool_policy(svc.config(), &p);
        if (!pol.author_code) {
            const Json before = o["custom_tools"].truthy() ? o["custom_tools"] : Json::array();
            const Json now = body["custom_tools"].truthy() ? body["custom_tools"] : Json::array();
            if (body.contains("custom_tools") && python_json_dumps(now, {.sort_keys = true}) != python_json_dumps(before, {.sort_keys = true}))
                return err(403, "Only an administrator can add or change custom tool code.");
            body.set("custom_tools", before);
        }
        if (!pol.auto_mode && body["permission_mode"] == Json("auto")) body.set("permission_mode", "ask");
        if (!p.is_admin()) body.set("cwd", o["cwd"].truthy() ? o["cwd"] : Json(""));
    }
    if (body["cwd"].truthy() && body["cwd"] != o["cwd"]) {
        if (!body["cwd"].is_string()) return err(400, "Choose a folder.");
        if (auto why = feat_agent::folder_refusal(body["cwd"].str(), svc.paths().data)) return err(400, *why);
    }
    for (std::string_view keep : {"host_tools", "icon_image", "branding"})
        if (old != nullptr && o.contains(keep) && !o[keep].is_null() && !body.contains(keep)) body.set(keep, o[keep]);
    std::set<std::string> mine;
    for (const auto& k : o["knowledge"].items())
        if (k.is_object()) mine.insert(py::to_str(k["id"]));
    auto studio = svc.find<feat_agent::StudioStore>();
    for (const auto& kb : body["knowledge"].items()) {
        if (!kb.is_object() || !kb["id"].truthy()) continue;
        const std::string kid = py::to_str(kb["id"]);
        if (mine.contains(kid)) continue;
        auto other = (studio && valid_id(kid)) ? studio->owner_of_kb(kid) : std::nullopt;
        if (other && (*other)["id"] != o["id"]) return err(403, "That knowledge base belongs to another agent.");
        std::optional<std::string> temp_user;
        bool temp = false;
        if (has_table(svc, "kbx_temp"))
            if (auto r = svc.db().one("SELECT user_id FROM kbx_temp WHERE kb_id=?", {kid}); r && *r) {
                temp = true;
                temp_user = std::string((**r).text_or("user_id", ""));
            }
        std::optional<std::string> made_by;
        if (auto made = svc.db().kv_get_text("kb_creator:" + kid); made && *made)
            if (auto j = Json::parse(**made); j && j->is_object() && (*j)["user"].truthy()) made_by = py::to_str((*j)["user"]);
        bool allowed = false;
        if (temp || kid.starts_with("tmp")) allowed = temp && temp_user == p.id;
        else if (made_by) allowed = *made_by == p.id;
        else allowed = !server || p.is_admin() || !kb_has_content(svc, kid);
        if (!allowed) return err(403, "That knowledge base is not yours to attach.");
    }
    return body;
}

// mine_by_name: the caller's own agents (every agent for an administrator) with this name, case and spaces ignored.
Json mine_by_name(app::Services& svc, const Principal& p, std::string_view name) {
    Json out = Json::array();
    auto studio = svc.find<feat_agent::StudioStore>();
    if (!studio) return out;
    auto list = studio->list_for(p.is_admin() ? std::nullopt : std::optional<std::string>(p.id));
    if (!list) return out;
    const std::string want = py::lower(py::strip(name));
    for (const auto& a : list->items()) {
        if (!p.is_admin() && a["owner_id"].string_or("") != p.id) continue;   // include_org=False
        if (py::lower(py::strip(a["name"].string_or(""))) != want || !app::can_edit_agent(a, p)) continue;
        out.push_back(Json::object({{"id", a["id"]}, {"name", a["name"]}}));
    }
    return out;
}

// Python len(x or []) for an untrusted value: list, object and text sizes; anything else counts as empty.
std::size_t len_of(const Json& v) {
    if (!v.truthy()) return 0;
    if (v.is_string()) return py::len(v.str());
    if (v.is_array() || v.is_object()) return v.size();
    return 0;
}

std::expected<Solution, HttpError> parse_body_solution(const Json& body) {
    auto sol = parse_solution(body["solution"]);
    if (!sol) return std::unexpected(http_error(400, sol.error().message));
    return std::move(*sol);
}

// set_env: the environment's version, a history row and, for production, the version the published agent serves.
Status set_env(app::Services& svc, const Principal& p, const std::string& aid, const std::string& env, std::int64_t version,
               std::string_view action) {
    const auto prev = env_version(svc, aid, env);
    const double now = svc.clock().now();
    auto w = svc.db().execute("INSERT INTO st_env (agent_id, env, version, updated, updated_by) VALUES (?,?,?,?,?) ON CONFLICT(agent_id, env) "
                              "DO UPDATE SET version=excluded.version, updated=excluded.updated, updated_by=excluded.updated_by",
                              {aid, env, version, now, p.id});
    if (!w) return std::unexpected(w.error());
    auto h = svc.db().insert("st_env_history", {{"agent_id", aid}, {"env", env}, {"version", version},
                                                {"previous", prev ? db::Value(*prev) : db::Value()}, {"action", std::string(action)},
                                                {"ts", now}, {"by", p.id}});
    if (!h) return std::unexpected(h.error());
    if (env == "production" && has_table(svc, "agent_publish"))   // Publisher.rollback; no publish row: only the label moves
        (void)svc.db().execute("UPDATE agent_publish SET live_version=?, updated=? WHERE agent_id=?", {version, now, aid});
    return {};
}

// visible_sessions: the agent's stored conversations its builder may read: the owner's, and published-agent ones.
Json visible_sessions(app::Services& svc, const Json& agent, std::int64_t limit) {
    Json out = Json::array();
    const std::string owner = agent["owner_id"].truthy() ? py::to_str(agent["owner_id"]) : std::string("owner");
    auto rows = svc.db().query("SELECT id, updated, channel FROM sessions WHERE agent_id=? AND (user_id=? OR channel IS NOT NULL) "
                               "ORDER BY updated DESC LIMIT ?", {agent["id"].string_or(""), owner, limit});
    if (!rows) return out;
    for (const auto& r : *rows) {
        const Json row = row_json(r);
        Json chat = get_session(svc, std::string(row["id"].string_or("")));
        if (!chat.is_object()) continue;
        chat.set("id", row["id"]);
        chat.set("updated", row["updated"]);
        chat.set("channel", row["channel"]);
        out.push_back(std::move(chat));
    }
    return out;
}


}   // namespace

std::expected<std::unique_ptr<app::RunHandle>, HttpError> StudioTestService::test_chat(const Principal& p, std::string_view aid_in,
                                                                                         Json body, bool unattended_run) {
    const std::string aid(aid_in);
    auto agent = editable(*svc_, p, aid);
    if (!agent) return std::unexpected(agent.error());
    const Json& msgs = body["messages"];
    if (!msgs.is_array() || msgs.size() == 0 || msgs.size() > kMaxPaneMessages) return err(400, "messages must be a non-empty list.");
    Json clean = Json::array();
    for (const auto& m : msgs.items()) {
        const std::string_view role = m["role"].string_or("");
        if (!m.is_object() || (role != "user" && role != "assistant" && role != "tool" && role != "notice")) return err(400, "Bad message.");
        Json c = Json::object();
        for (const auto& [k, v] : m.members()) {
            if (k == "role" || k == "content" || k == "tool_calls" || k == "tool_call_id" || k == "name" || k == "reasoning_content") c.set(k, v);
        }
        clean.push_back(std::move(c));
    }
    const Json& last = clean.items().back();
    if (last["role"].string_or("") != "user" || !last["content"].is_string()) return err(400, "The last message must be the user's.");
    auto target = resolve_target(*svc_, *agent, body["target"]);
    if (!target) return std::unexpected(target.error());
    std::string env = target->env;
    if (body["env"].is_string() && std::ranges::find(envs(), body["env"].str()) != envs().end()) env = body["env"].str();
    auto model = check_model(body["model"]);
    if (!model) return std::unexpected(model.error());
    const bool analytics = body["include_in_analytics"].truthy();
    auto req = base_request(*svc_, p, target->agent, aid, *model, env, analytics);
    if (!req) return std::unexpected(req.error());
    if (unattended_run) unattended(*svc_, *req);
    req->set("messages", clean);
    req->set("topic_state", body["topic_state"].is_object() ? body["topic_state"] : Json());
    app::RunSpec spec;
    spec.request_id = svc_->runs().request_id("st-" + new_id());
    spec.owner = p;
    spec.kind = "test";
    std::weak_ptr<StudioTestService> weak = weak_from_this();
    spec.body = [weak, req = std::move(*req), query = last["content"].str(), label = target->label, env, analytics, unattended_run,
                 p](const app::EmitFn& emit, std::stop_token stop) -> Status {
        auto self = weak.lock();
        if (!self) return fail("unavailable", "The test pane is not available.", 503);
        Trace trace(query);
        std::mutex mu;
        trace.live = [&emit](Json ev) { (void)emit(std::move(ev)); };   // kb_search events, live
        Json run_req = req;
        const std::string token = self->register_trace(&trace, &mu);
        run_req.set("_st_trace", token);
        const app::EmitFn inner = [&](app::Event ev) -> bool {
            {
                std::scoped_lock l(mu);
                trace.feed(ev);
            }
            if (unattended_run && ev["type"].string_or("") == "permission")
                (void)self->svc_->agent().resolve_permission(ev["id"].string_or(""), "deny", p, Json());
            if (ev["type"].string_or("") != "done" || ev["parent"].truthy()) return emit(std::move(ev));
            return true;
        };
        auto st = self->svc_->agent().run(run_req, inner, stop);   // guarded once, by this package's RunGuard
        self->unregister_trace(token);
        Json result;
        {
            std::scoped_lock l(mu);
            result = trace.result();
        }
        result.set("target", label);
        result.set("environment", env);
        result.set("test_session", !analytics);
        if (!st) (void)emit(Json::object({{"type", "error"}, {"message", st.error().message}}));
        (void)emit(Json::object({{"type", "trace"}, {"trace", std::move(result)}}));
        (void)emit(Json::object({{"type", "done"}}));
        return {};
    };
    auto h = svc_->runs().start(std::move(spec));
    if (!h) return std::unexpected(app::to_http_error(h.error()));
    return std::move(*h);
}

Status StudioTestService::install(app::Routes& r) {
    app::Services& svc = *svc_;
    std::weak_ptr<StudioTestService> weak = weak_from_this();
    auto self_of = [weak]() { return weak.lock(); };

    // ------------------------------------------------------------------ status
    if (auto s = r.get("/api/studiotest/status", [](Context&) -> HandlerResult {
            Json kinds = Json::array();
            for (const auto& k : expect_kinds()) kinds.push_back(Json::object({{"kind", k}, {"label", expect_label(k)}}));
            Json et = Json::array(), pii = Json::array();
            for (const auto& e : envs()) et.push_back(e);
            for (const auto& t : guard::pii_types()) pii.push_back(t);
            return json(Json::object({{"post_tool_replaces", true}, {"enforcement", true}, {"envs", std::move(et)},
                                      {"expect_kinds", std::move(kinds)}, {"pii_types", std::move(pii)}}));
        }); !s) return s;

    // ------------------------------------------------------------------ 1. test pane
    if (auto s = r.post("/api/studiotest/agents/{aid}/chat", [self_of](Context& ctx) -> HandlerResult {
            auto self = self_of();
            if (!self) return err(503, "The test pane is not available.");
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            auto h = self->test_chat(ctx.me(), ctx.path_param("aid"), std::move(*body), false);
            if (!h) return std::unexpected(h.error());
            return app::Reply(app::StreamReply{std::move(*h), {}, false});
        }, app::RouteOptions{.stream = true}); !s) return s;

    if (auto s = r.post("/api/studiotest/agents/{aid}/cases/from-chat", [&svc](Context& ctx) -> HandlerResult {
            const std::string aid(ctx.path_param("aid"));
            if (auto a = editable(svc, ctx.me(), aid); !a) return std::unexpected(a.error());
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            auto c = case_from_transcript((*body)["messages"].truthy() ? (*body)["messages"] : Json::array(),
                                          (*body)["traces"].truthy() ? (*body)["traces"] : Json::array(),
                                          (*body)["name"].truthy() ? py::to_str((*body)["name"]) : std::string());
            if (!c) return bad(c.error());
            if ((*body)["suite_id"].truthy()) {
                auto sr = suite_row(svc, ctx.me(), py::to_str((*body)["suite_id"]));
                if (!sr) return std::unexpected(sr.error());
                if (sr->row["agent_id"].string_or("") != aid) return err(404, "No such suite");
                Json suite = sr->suite;
                if (suite["cases"].size() >= kMaxCases) return err(400, std::format("A suite holds at most {} cases.", kMaxCases));
                if (!suite["cases"].is_array()) suite.set("cases", Json::array());
                suite.find_mutable("cases")->push_back(*c);
                if (auto p = put_suite(svc, sr->row["id"].str(), suite); !p) return bad(p.error());
            }
            return json(Json::object({{"case", *c}}));
        }); !s) return s;

    // ------------------------------------------------------------------ 2. suites
    if (auto s = r.get("/api/studiotest/agents/{aid}/suites", [&svc](Context& ctx) -> HandlerResult {
            const std::string aid(ctx.path_param("aid"));
            if (auto a = editable(svc, ctx.me(), aid); !a) return std::unexpected(a.error());
            auto rows = svc.db().query("SELECT id, name, data, updated FROM st_suites WHERE agent_id=? ORDER BY updated DESC", {aid});
            if (!rows) return db_err(rows.error());
            Json out = Json::array();
            for (const auto& row : *rows) {
                const Json d = parse_or(row.text_or("data", "{}"), Json::object());
                auto last = svc.db().one("SELECT id, status, started, finished, passed, failed, total, target, model FROM st_runs WHERE suite_id=? "
                                         "ORDER BY started DESC LIMIT 1", {std::string(row.text_or("id", ""))});
                const Json r0 = row_json(row);
                out.push_back(Json::object({{"id", r0["id"]}, {"name", r0["name"]}, {"cases", d["cases"].size()}, {"updated", r0["updated"]},
                                            {"last_run", (last && *last) ? row_json(**last) : Json()}}));
            }
            return json(Json::object({{"suites", std::move(out)}}));
        }); !s) return s;

    auto new_suite = [&svc](Context& ctx, bool import) -> HandlerResult {
        const std::string aid(ctx.path_param("aid"));
        if (auto a = editable(svc, ctx.me(), aid); !a) return std::unexpected(a.error());
        auto body = ctx.json_object();
        if (!body) return std::unexpected(body.error());
        Json suite = *body;
        if (import) {
            auto imp = suite_import(*body);
            if (!imp) return bad(imp.error());
            suite = std::move(*imp);
        }
        auto c = create_suite(svc, ctx.me(), aid, suite);
        if (!c) return bad(c.error());
        return json(std::move(*c));
    };
    if (auto s = r.post("/api/studiotest/agents/{aid}/suites", [new_suite](Context& ctx) { return new_suite(ctx, false); }); !s) return s;
    if (auto s = r.post("/api/studiotest/agents/{aid}/suites/import", [new_suite](Context& ctx) { return new_suite(ctx, true); }); !s) return s;

    if (auto s = r.get("/api/studiotest/suites/{sid}", [&svc](Context& ctx) -> HandlerResult {
            auto sr = suite_row(svc, ctx.me(), ctx.path_param("sid"));
            if (!sr) return std::unexpected(sr.error());
            return json(std::move(sr->suite));
        }); !s) return s;

    if (auto s = r.put("/api/studiotest/suites/{sid}", [&svc](Context& ctx) -> HandlerResult {
            auto sr = suite_row(svc, ctx.me(), ctx.path_param("sid"));
            if (!sr) return std::unexpected(sr.error());
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            auto p = put_suite(svc, sr->row["id"].str(), *body);
            if (!p) return bad(p.error());
            p->set("id", sr->row["id"]);
            p->set("agent_id", sr->row["agent_id"]);
            return json(std::move(*p));
        }); !s) return s;

    if (auto s = r.del("/api/studiotest/suites/{sid}", [&svc](Context& ctx) -> HandlerResult {
            auto sr = suite_row(svc, ctx.me(), ctx.path_param("sid"));
            if (!sr) return std::unexpected(sr.error());
            const std::string sid = sr->row["id"].str();
            if (auto d = svc.db().execute("DELETE FROM st_runs WHERE suite_id=?", {sid}); !d) return db_err(d.error());
            if (auto d = svc.db().execute("DELETE FROM st_suites WHERE id=?", {sid}); !d) return db_err(d.error());
            return json(Json::object({{"ok", true}}));
        }); !s) return s;

    if (auto s = r.get("/api/studiotest/suites/{sid}/export", [&svc](Context& ctx) -> HandlerResult {
            auto sr = suite_row(svc, ctx.me(), ctx.path_param("sid"));
            if (!sr) return std::unexpected(sr.error());
            const std::string name = file_name(sr->suite["name"].string_or(""), "suite");
            return app::Reply(app::download_reply(python_json_dumps(suite_export(sr->suite), {.ensure_ascii = false, .indent = 1}),
                                                  "application/json", name + ".astrala-tests.json"));
        }); !s) return s;

    if (auto s = r.post("/api/studiotest/suites/{sid}/run", [&svc, self_of](Context& ctx) -> HandlerResult {
            auto self = self_of();
            if (!self) return err(503, "Test runs are not available.");
            const Principal& p = ctx.me();
            auto sr = suite_row(svc, p, ctx.path_param("sid"));
            if (!sr) return std::unexpected(sr.error());
            auto agent = editable(svc, p, sr->row["agent_id"].str());
            if (!agent) return std::unexpected(agent.error());
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            {
                auto running = svc.db().one("SELECT 1 FROM st_runs WHERE user_id=? AND status='running'", {p.id});
                bool alive = false;
                {
                    std::scoped_lock l(self->mu_);
                    for (const auto& [_, t] : self->tasks_) alive = alive || !t->done;
                }
                if (running && *running && alive) return err(409, "A test run of yours is still going. Wait for it or cancel it.");
            }
            const Json& ids = (*body)["case_ids"];
            Json cases = Json::array();
            for (const auto& c : sr->suite["cases"].items()) {
                bool wanted = !ids.truthy();
                if (!wanted && ids.is_array())
                    for (const auto& i : ids.items()) wanted = wanted || i == c["id"];
                if (wanted) cases.push_back(c);
            }
            if (cases.size() == 0) return err(400, "No cases to run.");
            auto target = resolve_target(svc, *agent, (*body)["target"]);
            if (!target) return std::unexpected(target.error());
            auto model = check_model((*body)["model"]);
            if (!model) return std::unexpected(model.error());
            auto base = base_request(svc, p, target->agent, (*agent)["id"].str(), *model, target->env, false);
            if (!base) return std::unexpected(base.error());
            // AG-3: nobody watches a suite run: unattended policy (narrowed with the caller's), approvals refused.
            unattended(svc, *base);
            const std::string run_id = new_id();
            std::string label_model = model->value_or("");
            if (label_model.empty()) label_model = target->agent["model"].string_or("");
            if (label_model.empty()) label_model = svc.models().default_model();
            auto ins = svc.db().insert("st_runs", {{"id", run_id}, {"suite_id", sr->row["id"].str()}, {"agent_id", (*agent)["id"].str()},
                                                   {"user_id", p.id}, {"target", target->label}, {"model", label_model}, {"status", "running"},
                                                   {"started", svc.clock().now()}, {"total", static_cast<std::int64_t>(cases.size())},
                                                   {"results", "[]"}});
            if (!ins) return db_err(ins.error());
            auto task = std::make_shared<Task>();
            task->user = p.id;
            {
                std::scoped_lock l(self->mu_);
                self->tasks_[run_id] = task;
            }
            std::weak_ptr<StudioTestService> w = self;
            auto st = svc.background().submit("studiotest-run", [w, run_id, suite = sr->suite, cases, base = std::move(*base),
                                                                 model = model->value_or(""), p, task](std::stop_token bg) {
                std::stop_callback cb(bg, [task] { task->stop.request_stop(); });
                if (auto s2 = w.lock()) s2->execute_run(run_id, suite, cases, base, model, p, task);
            });
            if (!st) {
                {
                    std::scoped_lock l(self->mu_);
                    self->tasks_.erase(run_id);
                }
                (void)svc.db().execute("UPDATE st_runs SET status='error', finished=?, error=? WHERE id=?",
                                       {svc.clock().now(), "RuntimeError: " + st.error().message, run_id});
                return std::unexpected(app::to_http_error(st.error()));
            }
            return json(Json::object({{"run_id", run_id}, {"status", "running"}, {"total", cases.size()}}));
        }); !s) return s;

    if (auto s = r.get("/api/studiotest/runs/{rid}", [&svc](Context& ctx) -> HandlerResult {
            auto row = run_row(svc, ctx.me(), ctx.path_param("rid"));
            if (!row) return std::unexpected(row.error());
            return json(std::move(*row));
        }); !s) return s;

    if (auto s = r.post("/api/studiotest/runs/{rid}/cancel", [&svc, self_of](Context& ctx) -> HandlerResult {
            auto row = run_row(svc, ctx.me(), ctx.path_param("rid"));
            if (!row) return std::unexpected(row.error());
            if (auto self = self_of()) {
                std::scoped_lock l(self->mu_);
                if (auto it = self->tasks_.find((*row)["id"].str()); it != self->tasks_.end() && !it->second->done) it->second->stop.request_stop();
            }
            return json(Json::object({{"ok", true}}));
        }); !s) return s;

    if (auto s = r.get("/api/studiotest/suites/{sid}/runs", [&svc](Context& ctx) -> HandlerResult {
            auto sr = suite_row(svc, ctx.me(), ctx.path_param("sid"));
            if (!sr) return std::unexpected(sr.error());
            auto rows = svc.db().query("SELECT id, status, target, model, started, finished, passed, failed, total, error FROM st_runs "
                                       "WHERE suite_id=? ORDER BY started DESC LIMIT 50", {sr->row["id"].str()});
            if (!rows) return db_err(rows.error());
            return json(Json::object({{"runs", rows_json(*rows)}}));
        }); !s) return s;

    // ------------------------------------------------------------------ 3. guardrails
    if (auto s = r.get("/api/studiotest/agents/{aid}/guardrails", [&svc, self_of](Context& ctx) -> HandlerResult {
            const std::string aid(ctx.path_param("aid"));
            if (auto a = editable(svc, ctx.me(), aid); !a) return std::unexpected(a.error());
            const Json defaults = *guard::normalize(guard::defaults());
            auto self = self_of();
            auto cfg = self ? self->guardrails(aid) : std::nullopt;
            return json(Json::object({{"config", cfg ? *cfg : defaults}, {"defaults", defaults}}));
        }); !s) return s;

    if (auto s = r.put("/api/studiotest/agents/{aid}/guardrails", [&svc](Context& ctx) -> HandlerResult {
            const std::string aid(ctx.path_param("aid"));
            if (auto a = editable(svc, ctx.me(), aid); !a) return std::unexpected(a.error());
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            auto cfg = guard::normalize(body->contains("config") ? (*body)["config"] : *body);
            if (!cfg) return bad(cfg.error());
            auto w = svc.db().execute("INSERT INTO st_guardrails (agent_id, config, updated, updated_by) VALUES (?,?,?,?) ON CONFLICT(agent_id) "
                                      "DO UPDATE SET config=excluded.config, updated=excluded.updated, updated_by=excluded.updated_by",
                                      {aid, dumps(*cfg), svc.clock().now(), ctx.me().id});
            if (!w) return db_err(w.error());
            return json(Json::object({{"config", *cfg}}));
        }); !s) return s;

    if (auto s = r.post("/api/studiotest/agents/{aid}/guardrails/check", [&svc, self_of](Context& ctx) -> HandlerResult {
            const std::string aid(ctx.path_param("aid"));
            if (auto a = editable(svc, ctx.me(), aid); !a) return std::unexpected(a.error());
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            Json cfg;
            if ((*body)["config"].is_object()) {
                auto c = guard::normalize((*body)["config"]);
                if (!c) return bad(c.error());
                cfg = std::move(*c);
            } else {
                auto self = self_of();
                auto saved = self ? self->guardrails(aid) : std::nullopt;
                cfg = saved ? *saved : *guard::normalize(Json::object());
            }
            const Json& text = (*body)["text"];
            if (!text.is_string() || py::len(text.str()) > kMaxCheckText) return err(400, "text must be up to 200000 characters.");
            cfg.set("enabled", true);
            Json inj = Json::array();
            for (const auto& x : guard::injection_signals(text.str())) inj.push_back(x);
            return json(Json::object({{"input", guard::check_input(cfg, text.str())},
                                      {"output", guard::check_output(cfg, text.str(), (*body)["used_knowledge"].truthy())},
                                      {"injection", std::move(inj)}}));
        }); !s) return s;

    if (auto s = r.get("/api/studiotest/agents/{aid}/guardrails/events", [&svc](Context& ctx) -> HandlerResult {
            const std::string aid(ctx.path_param("aid"));
            if (auto a = editable(svc, ctx.me(), aid); !a) return std::unexpected(a.error());
            auto days = ctx.query_float("days");
            if (!days) return std::unexpected(days.error());
            auto tests = ctx.query_bool("include_tests");
            if (!tests) return std::unexpected(tests.error());
            const double d = std::max(0.0, std::min(days->value_or(28.0), 365.0));
            const double since = svc.clock().now() - d * 86400.0;
            const std::string cond = tests->value_or(false) ? "" : " AND test=0";
            auto counts = svc.db().query("SELECT kind, action, COUNT(*) n FROM st_guardrail_events WHERE agent_id=? AND ts>=?" + cond +
                                         " GROUP BY kind, action ORDER BY n DESC", {aid, since});
            if (!counts) return db_err(counts.error());
            auto recent = svc.db().query("SELECT ts, stage, kind, rule, action, detail, channel, test FROM st_guardrail_events "
                                         "WHERE agent_id=? AND ts>=?" + cond + " ORDER BY ts DESC LIMIT 50", {aid, since});
            if (!recent) return db_err(recent.error());
            std::int64_t total = 0;
            for (const auto& c : *counts) total += c.int_or("n", 0);
            return json(Json::object({{"counts", rows_json(*counts)}, {"total", total}, {"recent", rows_json(*recent)}}));
        }); !s) return s;

    // ------------------------------------------------------------------ 4. templates
    if (auto s = r.get("/api/studiotest/templates", [&svc](Context&) -> HandlerResult {
            Json out = Json::array();
            for (const auto& t : load_templates(std::filesystem::path(svc.paths().root) / "resources" / "agent_templates").items())
                out.push_back(template_summary(t));
            return json(Json::object({{"templates", std::move(out)}}));
        }); !s) return s;

    if (auto s = r.post("/api/studiotest/templates/{tid}/create", [&svc](Context& ctx) -> HandlerResult {
            const std::string tid(ctx.path_param("tid"));
            Json t;
            for (const auto& x : load_templates(std::filesystem::path(svc.paths().root) / "resources" / "agent_templates").items()) {
                if (x["id"].string_or("") == tid) t = x;
            }
            if (t.is_null()) return err(404, "No such template");
            auto body = ctx.json_any();
            const Json b = (body && body->is_object()) ? *body : Json::object();
            auto store = svc.find<feat_agent::StudioStore>();
            if (!store) return err(503, "Agents are not available.");
            const Principal& p = ctx.me();
            Json data = t["agent"];
            if (b["name"].is_string() && !py::strip(b["name"].str()).empty()) data.set("name", std::string(py::prefix(py::strip(b["name"].str()), 60)));
            std::set<std::string> known;
            for (const auto& x : svc.tools().describe(Json::array()).items()) known.insert(x["name"].string_or("").empty() ? std::string() : x["name"].str());
            Json suggested = Json::array();
            std::vector<std::string> missing;
            for (const auto& n : t["suggested_tools"].items()) {
                if (n.is_string() && known.contains(n.str())) suggested.push_back(n);
                else missing.push_back(py::to_str(n));
            }
            data.set("tools", t.contains("suggested_tools") && !t["suggested_tools"].is_null() ? suggested : Json());
            data.set("permission_mode", "ask");
            data.erase("custom_tools");
            auto agent = store->create(data, p.id);
            if (!agent) return bad(agent.error());
            const std::string aid = (*agent)["id"].str();
            Json notes = Json::array();
            if (t["guardrails"].truthy()) {
                if (auto g = guard::normalize(t["guardrails"])) {
                    (void)svc.db().execute("INSERT INTO st_guardrails (agent_id, config, updated, updated_by) VALUES (?,?,?,?) ON CONFLICT(agent_id) "
                                           "DO UPDATE SET config=excluded.config, updated=excluded.updated, updated_by=excluded.updated_by",
                                           {aid, dumps(*g), svc.clock().now(), p.id});
                    notes.push_back("Guardrails from the template are on (Test tab → Guardrails).");
                }
            }
            if (t["suite"].truthy()) {
                if (create_suite(svc, p, aid, t["suite"])) notes.push_back("A starter test suite was added (Test tab → Suites).");
            }
            if (t["env_vars"].is_object() && t["env_vars"].size() > 0) {
                if (auto v = clean_env_vars(Json::object({{"dev", t["env_vars"]}}))) {
                    const Json values = (*v)["dev"];
                    for (const auto& e : envs())
                        (void)svc.db().execute("INSERT OR IGNORE INTO st_env_vars (agent_id, env, data, updated) VALUES (?,?,?,?)",
                                               {aid, e, dumps(values), svc.clock().now()});
                    std::vector<std::string> names;
                    for (const auto& [k, _] : values.members()) names.push_back(k);
                    std::ranges::sort(names);
                    std::string joined;
                    for (const auto& n : names) joined += (joined.empty() ? "" : ", ") + n;
                    notes.push_back("Placeholder values for " + joined + " were set in every environment "
                                    "(Test tab → Environments): replace them with yours.");
                }
            }
            if (!missing.empty()) {
                std::string joined;
                for (const auto& n : missing) joined += (joined.empty() ? "" : ", ") + n;
                notes.push_back("Suggested tools not available here: " + joined + ".");
            }
            if (t["needs_knowledge"].truthy()) notes.push_back("Add a knowledge base with your documents (Knowledge tab) before testing.");
            return json(Json::object({{"agent", *agent}, {"notes", std::move(notes)}}));
        }); !s) return s;

    // ------------------------------------------------------------------ 5. solutions and environments
    if (auto s = r.get("/api/studiotest/agents/{aid}/solution", [&svc, self_of](Context& ctx) -> HandlerResult {
            const std::string aid(ctx.path_param("aid"));
            auto agent = editable(svc, ctx.me(), aid);
            if (!agent) return std::unexpected(agent.error());
            auto files = ctx.query_bool("files");
            if (!files) return std::unexpected(files.error());
            auto store = svc.find<feat_agent::StudioStore>();
            if (!store) return err(503, "Agents are not available.");
            auto exp = store->export_agent(aid);
            if (!exp) return db_err(exp.error());
            Json suites = Json::array();
            if (auto rows = svc.db().query("SELECT data FROM st_suites WHERE agent_id=?", {aid}))
                for (const auto& row : *rows) suites.push_back(parse_or(row.text_or("data", "{}"), Json::object()));
            Json vars = Json::object();
            for (const auto& e : envs()) {
                Json v = env_vars(svc, aid, e);
                if (v.size() > 0) vars.set(e, std::move(v));
            }
            auto self = self_of();
            auto g = self ? self->guardrails(aid) : std::nullopt;
            const Json sol = build_solution(exp->value_or(Json::object()), g ? *g : Json(), suites, vars,
                                            files->value_or(false) ? kb_files_of(svc, *agent) : Json::array());
            const std::string name = file_name((*agent)["name"].string_or(""), "agent");
            return app::Reply(app::download_reply(python_json_dumps(sol, {.ensure_ascii = false, .indent = 1}), "application/json",
                                                  name + ".astrala-solution.json"));
        }); !s) return s;

    if (auto s = r.post("/api/studiotest/solutions/preview", [&svc](Context& ctx) -> HandlerResult {
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            auto sol = parse_body_solution(*body);
            if (!sol) return std::unexpected(sol.error());
            const Principal& p = ctx.me();
            const Json& a = sol->agent;
            std::int64_t host_sources = 0;
            for (const auto& kb : a["knowledge"].items())
                if (kb.is_object())
                    for (const auto& src : kb["sources"].items()) host_sources += src.is_object() ? 1 : 0;
            Json notes(Json::Array{Json("Permission mode is set to Ask on import."),
                                   Json("Values masked as [REDACTED] in the file must be entered again (secrets belong in the vault).")});
            const std::size_t n_tools = a["custom_tools"].truthy() ? len_of(a["custom_tools"]) : 0;
            if (a["custom_tools"].truthy())
                notes.push_back(std::format("{} custom tool(s) arrive untrusted: review each before it can run.", n_tools));
            if (svc.config().is_server() && !p.is_admin()) {
                if (host_sources > 0)
                    notes.push_back(std::format("{} knowledge source(s) the server would read (files, folders, addresses) are left "
                                                "out (administrators only); files packed into the solution are kept.", host_sources));
                if (a["cwd"].truthy()) notes.push_back("The working directory in the file is ignored (administrators only).");
                if (a["custom_tools"].truthy() && !app::tool_policy(svc.config(), &p).author_code)
                    notes.push_back("Custom tools are left out: only an administrator can add tool code.");
            }
            Json tool_names = Json::array();
            for (const auto& t : a["custom_tools"].items())
                if (t.is_object()) tool_names.push_back(t["name"]);
            std::int64_t cases = 0;
            for (const auto& su : sol->suites.items()) cases += static_cast<std::int64_t>(su["cases"].size());
            Json env_names = Json::object();
            for (const auto& [env, values] : sol->env_vars.members()) {
                std::vector<std::string> keys;
                for (const auto& [k, _] : values.members()) keys.push_back(k);
                std::ranges::sort(keys);
                Json arr = Json::array();
                for (auto& k : keys) arr.push_back(std::move(k));
                env_names.set(env, std::move(arr));
            }
            Json counts = Json::object({{"topics", static_cast<std::int64_t>(len_of(a["topics"]))},
                                        {"custom_tools", std::move(tool_names)},
                                        {"knowledge", static_cast<std::int64_t>(len_of(a["knowledge"]))},
                                        {"files", static_cast<std::int64_t>(sol->kb_files.size())},
                                        {"suites", static_cast<std::int64_t>(sol->suites.size())}, {"cases", cases},
                                        {"guardrails", sol->guardrails.is_object() && sol->guardrails.size() > 0 && sol->guardrails["enabled"].truthy()},
                                        {"env_vars", std::move(env_names)}});
            return json(Json::object({{"name", sol->name}, {"conflicts", mine_by_name(svc, p, sol->name)}, {"notes", std::move(notes)},
                                      {"counts", std::move(counts)}}));
        }); !s) return s;

    if (auto s = r.post("/api/studiotest/solutions/import", [&svc](Context& ctx) -> HandlerResult {
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            auto sol = parse_body_solution(*body);
            if (!sol) return std::unexpected(sol.error());
            const std::string mode = (*body)["on_conflict"].truthy() ? py::to_str((*body)["on_conflict"]) : std::string("new");
            if (mode != "new" && mode != "replace") return err(400, "on_conflict must be new or replace.");
            const Principal& p = ctx.me();
            auto studio = svc.find<feat_agent::StudioStore>();
            if (!studio) return err(503, "Agents are not available.");
            Json data = sol->agent;   // a solution file is untrusted input: vetted as saving an agent is
            std::vector<std::string> notes;
            const bool restricted = svc.config().is_server() && !p.is_admin();
            const bool may_code = !svc.config().is_server() || app::tool_policy(svc.config(), &p).author_code;
            for (std::string_view k : {"owner_id", "host_tools", "icon_image", "mine"}) data.erase(k);
            for (auto& n : feat_agent::sanitize_import(data)) notes.push_back(std::move(n));   // no management tools, private, no folder
            if (restricted) {
                data.set("cwd", "");
                Json kbs = Json::array();
                for (const auto& kb : data["knowledge"].items()) {
                    if (!kb.is_object()) continue;
                    Json k = kb;
                    k.set("sources", Json::array());
                    kbs.push_back(std::move(k));
                }
                data.set("knowledge", std::move(kbs));
            }
            Json agent;
            if (mode == "replace") {
                auto target = editable(svc, p, (*body)["target_id"].truthy() ? py::to_str((*body)["target_id"]) : std::string());
                if (!target) return std::unexpected(target.error());
                data.erase("knowledge");
                data.set("id", (*target)["id"]);
                data.set("knowledge", (*target)["knowledge"].truthy() ? (*target)["knowledge"] : Json::array());
                data.set("created", (*target)["created"]);
                data.set("permission_mode", "ask");
                data.set("cwd", (*target)["cwd"].truthy() ? (*target)["cwd"] : Json(""));
                if (data["custom_tools"].is_array()) {
                    Json tools = Json::array();
                    for (const auto& t0 : data["custom_tools"].items()) {
                        Json t = t0;
                        if (t.is_object()) t.set("trusted", false);
                        tools.push_back(std::move(t));
                    }
                    data.set("custom_tools", std::move(tools));
                }
                if (!may_code) {
                    if (data["custom_tools"].truthy()) notes.emplace_back("Custom tools in the file were left out: only an administrator can add tool code.");
                    data.set("custom_tools", (*target)["custom_tools"].truthy() ? (*target)["custom_tools"] : Json::array());
                }
                auto vetted = vet_agent_body(svc, p, data, &*target);   // non-admin: the working folder stays what it was
                if (!vetted) return std::unexpected(vetted.error());
                data = std::move(*vetted);
                for (std::string_view k : {"icon_image", "branding", "host_tools"}) {
                    if (target->contains(k) && !(*target)[k].is_null()) data.set(k, (*target)[k]);
                    else if (k != "branding") data.erase(k);
                }
                auto saved = studio->store(data, std::nullopt, std::string("private"));
                if (!saved) return bad(saved.error());
                agent = std::move(*saved);
                notes.emplace_back("The agent was updated in place; its knowledge bases were kept. Permission mode is Ask.");
            } else {
                if (mine_by_name(svc, p, sol->name).size() > 0) data.set("name", std::string(py::prefix(sol->name, 48)) + " (imported)");
                if (!may_code && data["custom_tools"].truthy()) {
                    data.set("custom_tools", Json::array());
                    notes.emplace_back("Custom tools were left out: only an administrator can add tool code.");
                }
                if (data["knowledge"].is_array()) {
                    Json kbs = Json::array();
                    for (const auto& kb0 : data["knowledge"].items()) {
                        Json kb = kb0;
                        if (kb.is_object()) kb.erase("id");   // an import always gets knowledge bases of its own
                        kbs.push_back(std::move(kb));
                    }
                    data.set("knowledge", std::move(kbs));
                }
                auto vetted = vet_agent_body(svc, p, data, nullptr);
                if (!vetted) return std::unexpected(vetted.error());
                auto imported = studio->import_agent(Json::object({{"agent", std::move(*vetted)}}));
                if (!imported) return bad(imported.error());
                auto saved = studio->store(imported->first, p.id, std::nullopt);
                if (!saved) return bad(saved.error());
                agent = std::move(*saved);
                for (auto& n : imported->second) notes.push_back(std::move(n));
                std::int64_t added = 0;
#if ASTRALA_ST_WITH_KNOWLEDGE
                auto* kn = knowledge_of(svc);
                const Json kbs = agent["knowledge"].is_array() ? agent["knowledge"] : Json::array();
                for (const auto& f : sol->kb_files) {
                    if (kn == nullptr || f.kb_index < 0 || static_cast<std::size_t>(f.kb_index) >= kbs.size()) continue;
                    const std::string kid = std::string(kbs.items()[static_cast<std::size_t>(f.kb_index)]["id"].string_or(""));
                    auto r2 = f.kind == "text" ? kn->add_source(kid, "text", text::repair_utf8(f.data), f.title)
                                               : kn->add_source(kid, "upload", "", f.title, std::string_view(f.data));
                    if (r2) ++added;
                    else notes.push_back("A knowledge file was not added: " + r2.error().message);
                }
#endif
                if (added > 0) notes.push_back(std::format("{} knowledge file(s) added; open each knowledge base and index it.", added));
            }
            const std::string aid = std::string(agent["id"].string_or(""));
            const double now = svc.clock().now();
            if (sol->guardrails.is_object() && sol->guardrails.size() > 0) {
                auto w = svc.db().execute("INSERT INTO st_guardrails (agent_id, config, updated, updated_by) VALUES (?,?,?,?) ON CONFLICT(agent_id) "
                                          "DO UPDATE SET config=excluded.config, updated=excluded.updated, updated_by=excluded.updated_by",
                                          {aid, dumps(sol->guardrails), now, p.id});
                if (!w) return db_err(w.error());
            }
            std::map<std::string, std::string> existing;
            if (auto rows = svc.db().query("SELECT id, name FROM st_suites WHERE agent_id=?", {aid}))
                for (const auto& row : *rows) existing[std::string(row.text_or("name", ""))] = std::string(row.text_or("id", ""));
            for (const auto& su0 : sol->suites.items()) {
                Json su = su0;
                const std::string name = std::string(su["name"].string_or(""));
                if (existing.contains(name) && mode == "replace") {
                    if (auto u = put_suite(svc, existing[name], su); !u) {
                        if (u.error().code != "invalid") return db_err(u.error());
                        return err(400, u.error().message);   // Python lets the ValueError through: an error answer
                    }
                    continue;
                }
                if (existing.contains(name)) su.set("name", std::string(py::prefix(name, 100)) + " (imported)");
                if (auto c = create_suite(svc, p, aid, su); !c) {
                    if (c.error().code != "invalid") return db_err(c.error());
                    notes.push_back(c.error().message);
                }
            }
            for (const auto& [env, values] : sol->env_vars.members()) {
                Json merged = env_vars(svc, aid, env);
                for (const auto& [k, v] : values.members()) merged.set(k, v);
                auto w = svc.db().execute("INSERT INTO st_env_vars (agent_id, env, data, updated) VALUES (?,?,?,?) ON CONFLICT(agent_id, env) "
                                          "DO UPDATE SET data=excluded.data, updated=excluded.updated", {aid, env, dumps(merged), now});
                if (!w) return db_err(w.error());
            }
            Json n = Json::array();
            for (auto& x : notes) n.push_back(std::move(x));
            return json(Json::object({{"agent", Json::object({{"id", aid}, {"name", agent["name"]}})}, {"notes", std::move(n)}}));
        }); !s) return s;

    if (auto s = r.get("/api/studiotest/agents/{aid}/environments", [&svc](Context& ctx) -> HandlerResult {
            const std::string aid(ctx.path_param("aid"));
            if (auto a = editable(svc, ctx.me(), aid); !a) return std::unexpected(a.error());
            return json(env_state(svc, aid));
        }); !s) return s;
    if (auto s = r.post("/api/studiotest/agents/{aid}/environments/{env}/promote", [&svc](Context& ctx) -> HandlerResult {
            const std::string aid(ctx.path_param("aid"));
            if (auto a = editable(svc, ctx.me(), aid); !a) return std::unexpected(a.error());
            const std::string env(ctx.path_param("env"));
            if (std::ranges::find(envs(), env) == envs().end()) return err(404, "No such environment");
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            Json v = (*body)["version"];
            if (v.is_null() && (*body)["from"].is_string() && std::ranges::find(envs(), (*body)["from"].str()) != envs().end()) {
                auto from = env_version(svc, aid, (*body)["from"].str());
                v = from ? Json(*from) : Json();
            }
            if (!v.is_int() || v.is_bool()) return err(400, "Give the version to promote (or from: dev|test).");
            const std::int64_t version = v.int_or(0);
            if (auto snap = snapshot_or_404(svc, aid, version); !snap) return std::unexpected(snap.error());
            if (auto st = set_env(svc, ctx.me(), aid, env, version, "promote"); !st) return db_err(st.error());
            return json(env_state(svc, aid));
        }); !s) return s;
    if (auto s = r.post("/api/studiotest/agents/{aid}/environments/{env}/rollback", [&svc](Context& ctx) -> HandlerResult {
            const std::string aid(ctx.path_param("aid"));
            if (auto a = editable(svc, ctx.me(), aid); !a) return std::unexpected(a.error());
            const std::string env(ctx.path_param("env"));
            if (std::ranges::find(envs(), env) == envs().end()) return err(404, "No such environment");
            const auto cur = env_version(svc, aid, env);
            auto rows = svc.db().query("SELECT version FROM st_env_history WHERE agent_id=? AND env=? AND action='promote' ORDER BY id DESC",
                                       {aid, env});
            if (!rows) return db_err(rows.error());
            std::optional<std::int64_t> prev;
            for (const auto& row : *rows) {
                if (row.is_null("version")) continue;
                const std::int64_t v = row.int_or("version", 0);
                if (cur && v == *cur) continue;
                auto snap = pub_snapshot(svc, aid, v);
                if (snap && snap->truthy()) {
                    prev = v;
                    break;
                }
            }
            if (!prev) return err(400, "There is no earlier version to roll back to.");
            if (auto st = set_env(svc, ctx.me(), aid, env, *prev, "rollback"); !st) return db_err(st.error());
            return json(env_state(svc, aid));
        }); !s) return s;

    if (auto s = r.put("/api/studiotest/agents/{aid}/environments/{env}/vars", [&svc](Context& ctx) -> HandlerResult {
            const std::string aid(ctx.path_param("aid"));
            if (auto a = editable(svc, ctx.me(), aid); !a) return std::unexpected(a.error());
            const std::string env(ctx.path_param("env"));
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            auto clean = clean_env_vars(Json::object({{env, (*body)["vars"].is_object() ? (*body)["vars"] : Json::object()}}));
            if (!clean) return bad(clean.error());
            auto w = svc.db().execute("INSERT INTO st_env_vars (agent_id, env, data, updated) VALUES (?,?,?,?) ON CONFLICT(agent_id, env) "
                                      "DO UPDATE SET data=excluded.data, updated=excluded.updated",
                                      {aid, env, dumps((*clean)[env]), svc.clock().now()});
            if (!w) return db_err(w.error());
            return json(env_state(svc, aid));
        }); !s) return s;

    // ------------------------------------------------------------------ 6. satisfaction and gaps
    if (auto s = r.get("/api/studiotest/agents/{aid}/insights", [&svc](Context& ctx) -> HandlerResult {
            const std::string aid(ctx.path_param("aid"));
            auto agent = editable(svc, ctx.me(), aid);
            if (!agent) return std::unexpected(agent.error());
            Json fb = Json::array();
            if (has_table(svc, "feedback"))
                if (auto rows = svc.db().query("SELECT ts, session_id, message_id, channel, rating, comment FROM feedback WHERE agent_id=? "
                                               "ORDER BY ts DESC LIMIT ?", {aid, kInsightFeedback}))
                    fb = rows_json(*rows);
            const Json sessions = visible_sessions(svc, *agent, kInsightSessions);
            std::map<std::string, Json> by_id;
            for (const auto& se : sessions.items()) by_id.emplace(py::to_str(se["id"]), se);
            Json feedback = Json::array();
            std::int64_t up = 0;
            for (const auto& f0 : fb.items()) {
                Json f = f0;
                const std::string sid = std::string(f["session_id"].string_or(""));
                Json chat = by_id.contains(sid) ? by_id[sid] : get_session(svc, sid);
                if (!chat.is_object()) chat = Json::object();
                if (chat.size() > 0 && !chat["agent_id"].is_null() && chat["agent_id"] != Json(aid)) chat = Json::object();   // another agent's
                const Json msgs = chat["messages"].is_array() ? chat["messages"] : Json::array();
                std::optional<std::size_t> idx;
                for (std::size_t i = 0; i < msgs.size(); ++i)
                    if (msgs.items()[i].is_object() && msgs.items()[i]["id"] == f["message_id"]) {
                        idx = i;
                        break;
                    }
                Json reply;
                if (idx) {
                    const Json& c = msgs.items()[*idx]["content"];
                    if (!c.truthy()) reply = Json("");
                    else if (c.is_string()) reply = Json(std::string(py::prefix(c.str(), kInsightReplyChars)));
                    else if (c.is_array()) {
                        Json part = Json::array();
                        for (std::size_t k = 0; k < c.size() && k < kInsightReplyChars; ++k) part.push_back(c.items()[k]);
                        reply = std::move(part);
                    } else reply = c;
                }
                f.set("reply", std::move(reply));
                Json question;
                if (idx && *idx > 0)
                    for (std::size_t k = *idx; k-- > 0;)
                        if (msgs.items()[k].is_object() && msgs.items()[k]["role"] == Json("user")) {
                            question = msgs.items()[k]["content"];
                            break;
                        }
                f.set("question", std::move(question));
                if (f["rating"] == Json("up")) ++up;
                feedback.push_back(std::move(f));
            }
            Json gaps = scan_gaps(sessions);
            if (auto rows = svc.db().query("SELECT ts, session_id, kind, rule, question FROM st_guardrail_events WHERE agent_id=? AND test=0 "
                                           "AND action='block' AND stage='input' AND question IS NOT NULL ORDER BY ts DESC LIMIT ?",
                                           {aid, kInsightRefusals}))
                for (const auto& r0 : *rows) {
                    const Json row = row_json(r0);
                    gaps.push_back(Json::object({{"session_id", row["session_id"]}, {"ts", row["ts"]}, {"question", row["question"]}, {"reply", Json()},
                                                 {"reason", "guardrail_refusal"},
                                                 {"detail", py::to_str(row["kind"]) + ": " + py::to_str(row["rule"])}}));
                }
            std::vector<Json> sorted(gaps.items().begin(), gaps.items().end());
            std::ranges::stable_sort(sorted, std::greater<>(), [](const Json& g) { return g["ts"].truthy() ? g["ts"].double_or(0) : 0.0; });
            Json out_gaps = Json::array();
            for (std::size_t i = 0; i < sorted.size() && i < kInsightGaps; ++i) out_gaps.push_back(std::move(sorted[i]));
            const auto total = static_cast<std::int64_t>(feedback.size());
            return json(Json::object({{"feedback", std::move(feedback)}, {"up", up}, {"down", total - up}, {"gaps", std::move(out_gaps)}}));
        }); !s) return s;

    if (auto s = r.post("/api/studiotest/agents/{aid}/gaps/to-case", [&svc](Context& ctx) -> HandlerResult {
            const std::string aid(ctx.path_param("aid"));
            if (auto a = editable(svc, ctx.me(), aid); !a) return std::unexpected(a.error());
            auto body = ctx.json_object();
            if (!body) return std::unexpected(body.error());
            const Json& q = (*body)["question"];
            if (!q.is_string() || py::strip(q.str()).empty()) return err(400, "question is required.");
            const std::string criterion = (*body)["criterion"].truthy() ? py::to_str((*body)["criterion"])
                                                                        : std::string("The reply answers the question directly and correctly.");
            Json expect(Json::Array{Json::object({{"kind", "not_contains"}, {"value", "I don't know"}}),
                                    Json::object({{"kind", "judge"}, {"value", criterion}})});
            auto c = normalize_case(Json::object({{"name", std::string(py::prefix(q.str(), 60))},
                                                  {"turns", Json(Json::Array{Json::object({{"user", q}, {"expect", expect}})})}}), false);
            if (!c) return bad(c.error());
            const Principal& p = ctx.me();
            if ((*body)["suite_id"].truthy()) {
                auto sr = suite_row(svc, p, py::to_str((*body)["suite_id"]));
                if (!sr) return std::unexpected(sr.error());
                if (sr->row["agent_id"].string_or("") != aid) return err(404, "No such suite");
                Json suite = sr->suite;
                if (!suite["cases"].is_array()) suite.set("cases", Json::array());
                suite.find_mutable("cases")->push_back(*c);
                if (auto w = put_suite(svc, sr->row["id"].str(), suite); !w) return bad(w.error());
            } else {
                auto row = svc.db().one("SELECT id FROM st_suites WHERE agent_id=? AND name='Unanswered questions'", {aid});
                if (!row) return db_err(row.error());
                if (*row) {
                    auto sr = suite_row(svc, p, (**row).text_or("id", ""));
                    if (!sr) return std::unexpected(sr.error());
                    Json suite = sr->suite;
                    if (!suite["cases"].is_array()) suite.set("cases", Json::array());
                    suite.find_mutable("cases")->push_back(*c);
                    if (auto w = put_suite(svc, sr->row["id"].str(), suite); !w) return bad(w.error());
                } else {
                    auto cs = create_suite(svc, p, aid, Json::object({{"name", "Unanswered questions"}, {"cases", Json(Json::Array{*c})}}));
                    if (!cs) return bad(cs.error());
                }
            }
            return json(Json::object({{"case", *c}}));
        }); !s) return s;

    return {};
}

}   // namespace astrala::feat_studiotest
