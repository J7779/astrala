// Python reference: astrala/selftools.py — the catalogue (every @tool, in order, with its schema and flags) and the
// tools' work: shared helpers (_agent, _vet, _grantable, _agent_view, _save_agent, _kb, _job_view, _start) and each
// tool body. Every tool reaches the app through call_route (the route handler the UI calls, as the caller) except
// astrala_test_message (StudioTest::test_chat, unattended) and astrala_usage (the usage ledger and auth quotas).
#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <format>
#include <set>
#include <span>
#include <thread>

#include "astrala/app/policy.hpp"
#include "astrala/db/database.hpp"
#include "astrala/feat_agent/agent.hpp"
#include "astrala/feat_agent/studio.hpp"
#include "astrala/feat_agent/tools.hpp"
#include "astrala/feat_mcp/mcp.hpp"
#include "astrala/feat_providers/modelinfo.hpp"
#include "astrala/feat_providers/usage.hpp"
#include "astrala/feat_studiotest/api.hpp"
#include "astrala/netclient/guard.hpp"
#include "selftools.hpp"

namespace astrala::feat_selftools {

namespace fs = std::filesystem;
using app::Role;

// ------------------------------------------------------------------------------------------------ Tool methods
Json Tool::input_schema() const {
    Json req = Json::array();
    for (const auto& r : required) req.push_back(r);
    return Json::object({{"type", "object"}, {"properties", props}, {"required", std::move(req)}, {"additionalProperties", false}});
}
Json Tool::openai_schema() const {
    return Json::object({{"type", "function"},
                         {"function", Json::object({{"name", name}, {"description", description}, {"parameters", input_schema()}})}});
}
Json Tool::pub() const {
    return Json::object({{"name", name}, {"area", area}, {"title", title}, {"description", description}, {"mutating", mutating},
                         {"always_ask", always_ask}, {"min_role", std::string(app::role_name(min_role))},
                         {"feature", feature.empty() ? Json() : Json(feature)}, {"mcp", mcp}});
}

namespace {

// ------------------------------------------------------------------------------------------------ small helpers
Json obj(std::initializer_list<Json::Member> m) { return Json::object(m); }
Json arr() { return Json::array(); }
std::string s_of(const Json& v) { return v.is_string() ? v.str() : (v.is_null() ? std::string() : py_str(v)); }
TR<Out> value(Json v, std::optional<std::string> target = std::nullopt) { return Out{std::move(v), false, std::move(target)}; }
TR<Out> text(std::string t, std::optional<std::string> target = std::nullopt) { return Out{Json(std::move(t)), true, std::move(target)}; }
TR<Described> ret(std::string summary, std::optional<std::string> target) { return Described{std::move(summary), std::move(target)}; }
Json pick(const Json& src, std::initializer_list<std::string_view> keys, bool only_present = true) {
    Json o = Json::object();
    for (auto k : keys)
        if (!only_present || src.contains(k)) o.set(k, src[k]);
    return o;
}
std::string lower(std::string s) {
    std::ranges::transform(s, s.begin(), [](char ch) { return (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch; });
    return s;
}
std::string strip(std::string_view s) {
    const auto b = s.find_first_not_of(" \t\n\r\f\v");
    if (b == std::string_view::npos) return {};
    return std::string(s.substr(b, s.find_last_not_of(" \t\n\r\f\v") - b + 1));
}
#define TRY(var, expr)                                         \
    auto var##_r = (expr);                                     \
    if (!var##_r) return std::unexpected(var##_r.error());     \
    auto var = std::move(*var##_r)
#define CHECK_OK(expr)                                         \
    do {                                                       \
        auto ck_ = (expr);                                     \
        if (!ck_) return std::unexpected(ck_.error());         \
    } while (false)

// ------------------------------------------------------------------------------------------------ _agent
TR<Json> get_agent(Caller& c, const Json& ref_in, bool edit = false) {
    const std::string ref = strip(s_of(ref_in));
    Json a;
    bool have = false;
    if (feat_agent::valid_id(ref)) {
        auto r = call_route(c, "GET", "/api/agents/" + ref);
        if (r) a = std::move(*r), have = true;
        else if (r.error().outcome != "error") return std::unexpected(r.error());
    }
    if (!have) {
        TRY(list, call_route(c, "GET", "/api/agents"));
        std::vector<Json> hit;
        for (const auto& x : list["agents"].items())
            if (lower(s_of(x["name"])) == lower(ref)) hit.push_back(x);
        if (hit.size() != 1)
            return failed(hit.empty() ? std::format("No agent named '{}' that you can use.", cp_head(ref, 80))
                                      : std::string("Several agents have that name; use the id."));
        TRY(full, call_route(c, "GET", "/api/agents/" + s_of(hit[0]["id"])));
        a = std::move(full);
    }
    if (edit && (a["read_only"].truthy() || (c.server() && !app::can_edit_agent(a, c.p)))) return refused("You may not change that agent.");
    return a;
}

std::set<std::string> known_tools(Caller& c) {
    std::set<std::string> out;
    for (const auto& t : c.svc->tools().describe(Json::array()).items())
        if (t["name"].is_string()) out.insert(t["name"].str());
    return out;
}
Json policy_for(Caller& c, const Json& agent) { return feat_agent::policy_for(*c.svc, c.p, agent); }

// _grantable
TR<Json> grantable(Caller& c, const Json* agent, const Json& names) {
    std::set<std::string> old, custom;
    if (agent != nullptr && (*agent)["tools"].is_array())
        for (const auto& n : (*agent)["tools"].items()) old.insert(s_of(n));
    if (agent != nullptr)
        for (const auto& t : (*agent)["custom_tools"].items())
            if (t.is_object()) custom.insert(s_of(t["name"]));
    std::set<std::string> known = known_tools(c);
    known.insert("knowledge_search");
    known.insert("delegate");
    const Json pol = c.server() ? policy_for(c, agent ? *agent : Json()) : Json();
    Json out = Json::array();
    std::set<std::string> seen;
    for (const auto& nj : names.items()) {
        const std::string n = s_of(nj);
        if (n.starts_with(kPrefix) && !old.contains(n)) return refused("Management tools can only be switched on by a person in the agent editor.");
        if (!known.contains(n) && !custom.contains(n)) return refused("Unknown tool: " + cp_head(n, 60));
        if (!pol.is_null() && !pol["all"].truthy() && !old.contains(n) && !custom.contains(n)) {
            std::set<std::string> allowed;
            for (const auto& x : pol["names"].items()) allowed.insert(s_of(x));
            if (allowed.contains("knowledge")) allowed.insert("knowledge_search");
            if (!(allowed.contains(n) || (n.starts_with("mcp__") && pol["mcp"].truthy())))
                return refused("Your role may not give an agent the tool " + cp_head(n, 60) + ".");
        }
        if (seen.insert(n).second) out.push_back(n);
    }
    return out;
}

// _vet
TR<Json> vet(Caller& c, const Json& fields, const Json* old) {
    Json out = fields;
    if (out.contains("permission_mode") && out["permission_mode"] != Json("ask") && out["permission_mode"] != Json("plan"))
        return refused("Tools can set Ask or Plan only; Auto needs a person in the agent editor.");
    if (out.contains("tools")) {
        TRY(g, grantable(c, old, out["tools"]));
        out.set("tools", std::move(g));
    } else if (old == nullptr && c.server()) {
        const Json pol = policy_for(c, Json());
        if (!pol["all"].truthy()) {
            std::set<std::string> known = known_tools(c);
            known.insert("knowledge_search");
            std::set<std::string> want{"knowledge_search"};
            for (const auto& x : pol["names"].items()) want.insert(s_of(x));
            Json t = Json::array();
            for (const auto& n : want)
                if (known.contains(n)) t.push_back(n);
            out.set("tools", std::move(t));
        }
    }
    if (out["cwd"].truthy()) {
        const bool ctx_restricted = c.ctx != nullptr && c.ctx->policy() != nullptr && !c.ctx->policy()->all;
        if (!c.admin() || c.via == "mcp" || ctx_restricted) return refused("Only callers who may use host tools can set a working folder.");
        std::string p = out["cwd"].str();
        if (p == "~" || p.starts_with("~/")) {
            const char* home = std::getenv("HOME");   // NOLINT(concurrency-mt-unsafe): read-only
            if (home != nullptr) p = std::string(home) + p.substr(1);
        }
        std::error_code ec;
        fs::path real = fs::weakly_canonical(fs::absolute(p, ec), ec);
        if (ec || !fs::is_directory(real, ec)) return failed("That working folder does not exist.");
        if (auto why = feat_agent::folder_refusal(real.string(), c.svc->paths().data)) return refused(*why);
        out.set("cwd", real.string());
    }
    if (out["model"].truthy()) {
        auto models = c.svc->models().list_models(false, c.stop);
        bool hit = false;
        if (models)
            for (const auto& m : (models->is_array() ? *models : (*models)["models"]).items()) hit = hit || m["id"] == out["model"];
        if (!hit) return failed(std::format("Unknown model: {}. Use astrala_model_list.", cp_head(out["model"].str(), 80)));
    }
    return out;
}

Json agent_view(const Json& a, bool admin) {
    Json out = Json::object();
    for (std::string_view k : {"id", "name", "description", "model", "settings", "permission_mode", "tools", "starters", "visibility", "kb_mode"})
        out.set(k, a[k]);
    out.set("instructions", short_text(Json(a["instructions"].is_string() ? a["instructions"].str() : std::string()), 4000));
    Json topics = Json::array(), kbs = Json::array();
    for (const auto& t : a["topics"].items()) topics.push_back(obj({{"id", t["id"]}, {"name", t["name"]}, {"enabled", t["enabled"]}}));
    for (const auto& k : a["knowledge"].items()) kbs.push_back(obj({{"id", k["id"]}, {"name", k["name"]}}));
    out.set("topics", std::move(topics));
    out.set("knowledge", std::move(kbs));
    if (a["read_only"].truthy()) out.set("read_only", true);
    if (admin && a["cwd"].truthy()) out.set("cwd", a["cwd"]);
    Json kept = Json::object();
    for (const auto& [k, v] : out.members()) {
        const bool empty = v.is_null() || (v.is_array() && v.size() == 0) || (v.is_string() && v.str().empty());
        if (!empty) kept.set(k, v);
    }
    return kept;
}

TR<Json> save_agent(Caller& c, const Json& old, const Json& changes) {
    Json body = Json::object();
    for (const auto& [k, v] : old.members())
        if (k != "read_only" && k != "mine" && k != "owner_id" && k != "visibility") body.set(k, v);
    for (const auto& [k, v] : changes.members()) body.set(k, v);
    return call_route(c, "PUT", "/api/agents/" + s_of(old["id"]), body);
}

DescribeFn d_agent(std::string verb) {
    return [verb](Caller& c, const Json& args) -> TR<Described> {
        TRY(a, get_agent(c, args["agent"], true));
        return ret(std::format("{} agent '{}' ({})", verb, s_of(a["name"]), s_of(a["id"])), s_of(a["id"]));
    };
}

// _kb
TR<std::pair<Json, Json>> get_kb(Caller& c, const Json& args) {
    TRY(a, get_agent(c, args["agent"], true));
    for (const auto& k : a["knowledge"].items())
        if (k["id"] == args["kb"]) return std::pair{a, k};
    return failed("That agent has no such knowledge base.");
}
DescribeFn d_kb(std::string verb) {
    return [verb](Caller& c, const Json& args) -> TR<Described> {
        TRY(ak, get_kb(c, args));
        return ret(std::format("{} knowledge base '{}' of agent '{}'", verb, s_of(ak.second["name"]), s_of(ak.first["name"])), s_of(ak.second["id"]));
    };
}

// ------------------------------------------------------------------------------------------------ create helpers
struct Gen {
    std::string_view kind, feature, jobs, results, key;
};
constexpr Gen kGen[] = {{"image", "imagegen", "/api/imagegen/jobs", "/api/imagegen/images", "images"},
                        {"music", "audiogen", "/api/audiogen/jobs", "/api/audiogen/items", "items"},
                        {"video", "videogen", "/api/videogen/jobs", "/api/videogen/videos", "videos"}};
const Gen& gen_of(std::string_view kind) {
    for (const auto& g : kGen)
        if (g.kind == kind) return g;
    return kGen[0];
}
TR<std::string> rid(const Json& v, std::string_view what = "job") {
    if (!v.is_string() || !valid_id_text(v.str())) return failed(std::format("No such {}.", what));
    return v.str();
}
TR<void> gen_loaded(Caller& c, std::string_view kind) {
    auto st = state_of(*c.svc);
    if (!st || !st->feature_loaded || !st->feature_loaded(gen_of(kind).feature)) return refused("That generator is not available in this Astrala.");
    return {};
}
Json results_of(std::string_view kind, const Json& j) {
    Json out = Json::array();
    if (kind == "image") {
        std::size_t i = 0;
        for (const auto& x : j["images"].items())
            if (i++ < 8) out.push_back(obj({{"id", x["id"]}, {"url", x["url"]}}));
    } else if (kind == "video") {
        if (j["video"].truthy()) out.push_back(obj({{"id", j["video"]["id"]}, {"url", j["video"]["url"]}, {"poster", j["video"]["poster"]}}));
    } else if (j["item"].truthy()) {
        out.push_back(obj({{"id", j["item"]["id"]}, {"url", j["item"]["url"]}, {"m4a_url", j["item"]["m4a_url"]}}));
    }
    return out;
}
bool terminal(const Json& s) { return s == Json("done") || s == Json("error") || s == Json("cancelled"); }
bool is_num(const Json& v) { return v.is_number() || v.is_bool(); }
Json job_view(std::string_view kind, const Json& j) {
    const Json status = j["status"];
    Json pct = j["percent"];
    if (pct.is_null()) {
        const bool audio = kind == "music";
        const Json done = audio ? j["done"] : j["step"];
        const Json total = audio ? j["total"] : j["steps"];
        if (is_num(done) && is_num(total) && total.double_or(0) > 0) {
            double p = done.double_or(0) / total.double_or(1) * 100;
            const double n = j["n"].truthy() ? j["n"].double_or(1) : 1;
            if (kind == "image" && n > 1) p = ((j["index"].truthy() ? j["index"].double_or(0) : 0) + done.double_or(0) / total.double_or(1)) / n * 100;
            pct = Json(p);
        }
    }
    if (status == Json("done")) pct = Json(100);
    Json percent;
    if (is_num(pct)) percent = Json(std::round(std::clamp(pct.double_or(0), 0.0, 100.0) * 10.0) / 10.0);
    Json out = obj({{"job", j["id"]}, {"kind", kind}, {"status", status}, {"phase", j["phase"].truthy() ? j["phase"] : j["stage"]},
                    {"percent", percent}, {"position", j["position"].truthy() ? j["position"] : Json(0)}});
    if (j["error"].truthy()) out.set("error", short_text(j["error"], 300));
    if (status == Json("done")) out.set("results", results_of(kind, j));
    else if (!terminal(status))
        out.set("next", std::format("Still working: call astrala_create_job_status with kind '{}' and job '{}' later.", kind, s_of(j["id"])));
    return out;
}
TR<Out> start_gen(Caller& c, std::string_view kind, const Json& body) {
    CHECK_OK(gen_loaded(c, kind));
    CHECK_OK(before_start(c, "generate", obj({{"model", body["model"]}, {"user", c.p.id}, {"kind", kind}})));
    const std::string jobs(gen_of(kind).jobs);
    TRY(j0, call_route(c, "POST", jobs, body));
    Json j = std::move(j0);
    TRY(jid, rid(Json(s_of(j["id"]))));
    const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(kQuickWait);
    while (!terminal(j["status"]) && std::chrono::steady_clock::now() < end && !c.stop.stop_requested()) {
        std::this_thread::sleep_for(std::chrono::duration<double>(kPollInterval));
        TRY(j2, call_route(c, "GET", jobs + "/" + jid));
        j = std::move(j2);
    }
    return value(job_view(kind, j), jid);
}
DescribeFn d_gen(std::string what, std::string key) {
    return [what, key](Caller&, const Json& a) -> TR<Described> {
        return ret(std::format("generate {}: {}", what, short_text(Json(a[key].truthy() ? s_of(a[key]) : std::string()), 200)), std::nullopt);
    };
}
Json ready_models(const Json& rows, std::initializer_list<std::string_view> keys) {
    Json out = Json::array();
    std::size_t i = 0;
    for (const auto& m : rows.items()) {
        if (i++ >= 30) break;
        if (m.is_object()) out.push_back(pick(m, keys));
    }
    return out;
}

// ------------------------------------------------------------------------------------------------ catalogue build
struct Opt {
    bool mutating = false;
    bool always_ask = false;
    Role min_role = Role::user;
    DescribeFn describe;
    std::string feature;
    bool creates = false;
    bool host = false;
    bool mcp = true;
};
void add(std::vector<Tool>& v, std::string_view name, std::string_view area, std::string_view title, std::string_view desc, Json props,
         std::vector<std::string> required, RunFn run, Opt o = {}) {
    Tool t;
    t.name = std::string(kPrefix) + std::string(name);
    t.area = area, t.title = title, t.description = desc;
    t.props = props.is_null() ? Json::object() : std::move(props);
    t.required = std::move(required);
    t.run = std::move(run);
    t.mutating = o.mutating, t.always_ask = o.always_ask, t.min_role = o.min_role, t.describe = std::move(o.describe);
    t.feature = std::move(o.feature), t.creates = o.creates, t.host = o.host, t.mcp = o.mcp;
    v.push_back(std::move(t));
}
Json merge(std::initializer_list<Json> parts) {
    Json o = Json::object();
    for (const auto& p : parts)
        for (const auto& [k, v] : p.members()) o.set(k, v);
    return o;
}
Json enum_of(std::span<const std::string_view> xs) {
    Json a = Json::array();
    for (auto x : xs) a.push_back(x);
    return obj({{"enum", a}});
}
Json enum_of(std::initializer_list<std::string_view> xs) { return enum_of(std::span(xs.begin(), xs.size())); }
Json array_of(std::int64_t max, Json items, std::string_view desc = {}) {
    Json a = obj({{"type", "array"}, {"maxItems", max}, {"items", std::move(items)}});
    if (!desc.empty()) a.set("description", desc);
    return a;
}
const Json kBool = Json::object({{"type", "boolean"}});
Json ID() { return S(64, "Id from a list tool.", obj({{"pattern", "^[A-Za-z0-9_-]{1,64}$"}})); }
Json AGENT() { return S(80, "Agent id (or exact name) from astrala_agent_list."); }
Json PAGE() { return obj({{"offset", I(0, 100000, "Skip this many (default 0).")}, {"limit", I(1, 50, "How many (default 20, max 50).")}}); }
Json KB() { return S(64, "Knowledge base id from astrala_kb_list."); }
Json agent_props() {
    Json num2 = obj({{"type", "number"}, {"minimum", 0}, {"maximum", 2}});
    Json num1 = obj({{"type", "number"}, {"minimum", 0}, {"maximum", 1}});
    Json settings = obj({{"type", "object"}, {"additionalProperties", false},
                         {"properties", obj({{"temperature", num2}, {"top_p", num1}, {"top_k", I(0, 500)}, {"max_tokens", I(1, 65536)},
                                             {"max_steps", I(1, 100)}, {"reasoning", S(10, {}, enum_of(feat_providers::kReasoningSettings))}})}});
    return obj({{"name", S(60, "Short name.")},
                {"description", S(500, "One sentence: what the agent is for.")},
                {"instructions", S(20000, "The agent's instructions (system prompt), stored as plain text.")},
                {"model", S(200, "Model id from astrala_model_list (empty = the default model).")},
                {"settings", settings},
                {"starters", array_of(8, S(300), "Example first messages.")},
                {"permission_mode", S(10, "ask (default) or plan.", enum_of({"ask", "plan"}))},
                {"tools", array_of(64, S(120), "Tool names the agent may use (see astrala_tools_list).")},
                {"cwd", S(1000, "Working folder on this machine (administrators only).")}});
}
Json topic_props() {
    return obj({{"name", S(80)}, {"triggers", array_of(40, S(200), "Phrases that start the topic.")},
                {"instructions", S(20000, "What the agent does in this topic (plain text).")}, {"enabled", kBool}});
}
Json sched_view(const Json& s) {
    Json o = Json::object();
    for (std::string_view k : {"id", "name", "schedule", "describe", "tz", "enabled", "agent_id", "model", "next_run", "last_run"})
        if (!s[k].is_null()) o.set(k, s[k]);
    return o;
}
Json trig_view(const Json& t) {
    Json o = Json::object();
    for (std::string_view k : {"id", "name", "kind", "enabled", "schedule", "paused_reason", "last_run"})
        if (!t[k].is_null()) o.set(k, t[k]);
    return o;
}
Json without(const Json& a, std::string_view key) {
    Json o = Json::object();
    for (const auto& [k, v] : a.members())
        if (k != key) o.set(k, v);
    return o;
}
std::int64_t arg_int(const Json& args, std::string_view k, std::int64_t def) { return args[k].truthy() ? args[k].int_or(def) : def; }

// ------------------------------------------------------------------------------------------------ the catalogue
std::vector<Tool> build() {
    std::vector<Tool> v;
    const Json AP = agent_props();

    // ---- agents
    add(v, "agent_list", "agents", "List agents", "List the agents you can use or edit. Returns id, name, description, model.", PAGE(), {},
        [](Caller& c, const Json& args) -> TR<Out> {
            TRY(r, call_route(c, "GET", "/api/agents"));
            Json rows = Json::array();
            for (const auto& a : r["agents"].items()) {
                const std::string owner = a["owner_id"].truthy() ? s_of(a["owner_id"]) : std::string("owner");
                rows.push_back(obj({{"id", a["id"]}, {"name", a["name"]}, {"description", short_text(Json(s_of(a["description"])), 160)},
                                    {"model", a["model"].truthy() ? a["model"] : Json("")},
                                    {"mine", a.contains("mine") ? a["mine"] : Json(owner == c.p.id)}}));
            }
            return value(page(rows, args));
        });
    add(v, "agent_get", "agents", "Read an agent", "Read one agent's settings: instructions, model, tools, topics, knowledge bases.",
        obj({{"agent", AGENT()}}), {"agent"}, [](Caller& c, const Json& args) -> TR<Out> {
            TRY(a, get_agent(c, args["agent"]));
            return text(std::string(kDataNote) + "\n" + dump(agent_view(a, c.admin())), s_of(a["id"]));
        });
    add(v, "agent_create", "agents", "Create an agent",
        "Create a new agent. It starts in Ask mode; give at least a name and instructions. Returns the new agent's id.", AP, {"name"},
        [](Caller& c, const Json& args) -> TR<Out> {
            TRY(body, vet(c, args, nullptr));
            if (!body.contains("permission_mode")) body.set("permission_mode", "ask");
            TRY(a, call_route(c, "POST", "/api/agents", body));
            return value(obj({{"created", a["id"]}, {"name", a["name"]}, {"permission_mode", a["permission_mode"]}}), s_of(a["id"]));
        },
        {.mutating = true, .min_role = Role::builder,
         .describe = [](Caller&, const Json& a) -> TR<Described> {
             return ret(std::format("create agent '{}' with {}", py_str(a["name"]), diff_text(Json::object(), without(a, "name"))), std::nullopt);
         },
         .creates = true});
    add(v, "agent_update", "agents", "Change an agent",
        "Change some settings of an agent you own: name, description, instructions, model, settings, starters, "
        "permission_mode (ask or plan), tools. Send only the fields to change in `changes`.",
        obj({{"agent", AGENT()},
             {"changes", obj({{"type", "object"}, {"additionalProperties", false}, {"properties", AP}, {"description", "Only the fields to change."}})}}),
        {"agent", "changes"},
        [](Caller& c, const Json& args) -> TR<Out> {
            TRY(old, get_agent(c, args["agent"], true));
            TRY(changes, vet(c, args["changes"].is_object() ? args["changes"] : Json::object(), &old));
            if (changes.size() == 0) return refused("Nothing to change.");
            TRY(a, save_agent(c, old, changes));
            Json keys = Json::array();
            std::vector<std::string> ks;
            for (const auto& [k, x] : changes.members()) ks.push_back(k);
            std::ranges::sort(ks);
            for (auto& k : ks) keys.push_back(k);
            return value(obj({{"updated", a["id"]}, {"changed", keys}}), s_of(a["id"]));
        },
        {.mutating = true, .min_role = Role::builder,
         .describe = [](Caller& c, const Json& a) -> TR<Described> {
             TRY(old, get_agent(c, a["agent"], true));
             return ret(std::format("change agent '{}': {}", s_of(old["name"]), diff_text(old, a["changes"].is_object() ? a["changes"] : Json::object())),
                        s_of(old["id"]));
         }});
    add(v, "agent_duplicate", "agents", "Duplicate an agent",
        "Make a private copy of an agent you can edit (management tools and Auto mode are not copied).", obj({{"agent", AGENT()}}), {"agent"},
        [](Caller& c, const Json& args) -> TR<Out> {
            TRY(src, get_agent(c, args["agent"], true));
            TRY(copy, call_route(c, "POST", "/api/agents/" + s_of(src["id"]) + "/duplicate"));
            Json fix = Json::object();
            if (copy["tools"].is_array()) {
                bool any = false;
                Json kept = Json::array();
                for (const auto& n : copy["tools"].items()) {
                    if (s_of(n).starts_with(kPrefix)) any = true;
                    else kept.push_back(n);
                }
                if (any) fix.set("tools", kept);
            }
            if (copy["permission_mode"] == Json("auto")) fix.set("permission_mode", "ask");
            if (fix.size() > 0) {
                TRY(c2, save_agent(c, copy, fix));
                copy = std::move(c2);
            }
            return value(obj({{"created", copy["id"]}, {"name", copy["name"]}}), s_of(copy["id"]));
        },
        {.mutating = true, .min_role = Role::builder, .describe = d_agent("duplicate"), .creates = true});
    add(v, "agent_delete", "agents", "Delete an agent", "Delete an agent you own, with its knowledge bases. Always asks first.",
        obj({{"agent", AGENT()}}), {"agent"},
        [](Caller& c, const Json& args) -> TR<Out> {
            TRY(a, get_agent(c, args["agent"], true));
            if (auto aid = c.agent_id(); aid && !aid->empty() && s_of(a["id"]) == *aid) return refused("An agent cannot delete itself.");
            CHECK_OK(call_route(c, "DELETE", "/api/agents/" + s_of(a["id"])));
            return value(obj({{"deleted", a["id"]}}), s_of(a["id"]));
        },
        {.mutating = true, .always_ask = true, .min_role = Role::builder, .describe = d_agent("DELETE")});
    add(v, "agent_export", "agents", "Export an agent", "Export an agent you can edit as JSON (no secrets).", obj({{"agent", AGENT()}}), {"agent"},
        [](Caller& c, const Json& args) -> TR<Out> {
            TRY(a, get_agent(c, args["agent"], true));
            TRY(data, call_route(c, "GET", "/api/agents/" + s_of(a["id"]) + "/export"));
            return text(std::string(kDataNote) + "\n" + dump(data), s_of(a["id"]));
        },
        {.min_role = Role::builder});

    // ---- topics
    add(v, "topic_list", "agents", "List topics", "List an agent's topics with their trigger phrases.", obj({{"agent", AGENT()}}), {"agent"},
        [](Caller& c, const Json& args) -> TR<Out> {
            TRY(a, get_agent(c, args["agent"], true));
            Json ts = Json::array();
            for (const auto& t : a["topics"].items()) {
                Json trig = Json::array();
                std::size_t i = 0;
                for (const auto& x : t["triggers"].items())
                    if (i++ < 10) trig.push_back(x);
                ts.push_back(obj({{"id", t["id"]}, {"name", t["name"]}, {"enabled", t["enabled"]}, {"kind", t["kind"]}, {"triggers", trig}}));
            }
            return value(obj({{"agent", a["id"]}, {"topics", ts}}));
        },
        {.min_role = Role::builder});
    add(v, "topic_add", "agents", "Add a topic",
        "Add an instructions topic to an agent: when a message matches a trigger phrase, the topic's instructions apply.",
        merge({obj({{"agent", AGENT()}}), topic_props()}), {"agent", "name", "triggers"},
        [](Caller& c, const Json& args) -> TR<Out> {
            TRY(a, get_agent(c, args["agent"], true));
            if (std::cmp_greater_equal(a["topics"].size(), kMaxTopics)) return refused("An agent holds at most 50 topics through tools.");
            Json t = feat_agent::clean_topic(obj({{"name", args["name"]}, {"triggers", args["triggers"]},
                                                  {"instructions", args["instructions"].truthy() ? args["instructions"] : Json("")},
                                                  {"enabled", args.contains("enabled") ? args["enabled"] : Json(true)}, {"kind", "instructions"}}));
            Json topics = a["topics"].is_array() ? a["topics"] : Json::array();
            topics.push_back(t);
            TRY(saved, save_agent(c, a, obj({{"topics", topics}})));
            return value(obj({{"agent", saved["id"]}, {"topic", t["id"]}}), s_of(a["id"]));
        },
        {.mutating = true, .min_role = Role::builder, .describe = d_agent("add a topic to")});
    add(v, "topic_update", "agents", "Change a topic", "Change a topic's name, trigger phrases, instructions or on/off.",
        merge({obj({{"agent", AGENT()}, {"topic", S(40, "Topic id from astrala_topic_list.")}}), topic_props()}), {"agent", "topic"},
        [](Caller& c, const Json& args) -> TR<Out> {
            TRY(a, get_agent(c, args["agent"], true));
            Json topics = Json::array();
            std::optional<std::size_t> hit;
            for (const auto& t : a["topics"].items()) {
                if (!hit && t["id"] == args["topic"]) hit = topics.size();
                topics.push_back(t);
            }
            if (!hit) return failed("No such topic.");
            Json h = topics[*hit];
            if (h["kind"] == Json("script")) return refused("Scripted topics are changed in the agent editor only.");
            for (std::string_view k : {"name", "triggers", "instructions", "enabled"})
                if (args.contains(k)) h.set(k, args[k]);
            (*topics.mutable_items())[*hit] = h;
            CHECK_OK(save_agent(c, a, obj({{"topics", topics}})));
            return value(obj({{"agent", a["id"]}, {"topic", h["id"]}}), s_of(a["id"]));
        },
        {.mutating = true, .min_role = Role::builder, .describe = d_agent("change a topic of")});
    add(v, "topic_remove", "agents", "Remove a topic", "Remove a topic from an agent.", obj({{"agent", AGENT()}, {"topic", S(40)}}), {"agent", "topic"},
        [](Caller& c, const Json& args) -> TR<Out> {
            TRY(a, get_agent(c, args["agent"], true));
            Json topics = Json::array();
            for (const auto& t : a["topics"].items())
                if (t["id"] != args["topic"]) topics.push_back(t);
            if (topics.size() == a["topics"].size()) return failed("No such topic.");
            CHECK_OK(save_agent(c, a, obj({{"topics", topics}})));
            return value(obj({{"agent", a["id"]}, {"removed", args["topic"]}}), s_of(a["id"]));
        },
        {.mutating = true, .min_role = Role::builder, .describe = d_agent("remove a topic of")});
    add(v, "subagent_list", "agents", "List subagents", "List the subagents an agent can delegate to.", PAGE(), {},
        [](Caller& c, const Json& args) -> TR<Out> {
            TRY(r, call_route(c, "GET", "/api/subagents"));
            Json rows = Json::array();
            for (const auto& s : r["subagents"].items())
                rows.push_back(obj({{"id", s["id"]}, {"name", s["name"]}, {"description", short_text(Json(s_of(s["description"])))}, {"enabled", s["enabled"]}}));
            return value(page(rows, args));
        });

    // ---- knowledge
    add(v, "kb_list", "knowledge", "List knowledge bases", "List an agent's knowledge bases with source and chunk counts.",
        obj({{"agent", AGENT()}}), {"agent"},
        [](Caller& c, const Json& args) -> TR<Out> {
            TRY(a, get_agent(c, args["agent"], true));
            Json out = Json::array();
            for (const auto& k : a["knowledge"].items()) {
                TRY(info, call_route(c, "GET", "/api/kb/" + s_of(k["id"])));
                Json srcs = Json::array();
                std::size_t i = 0;
                for (const auto& s : info["sources"].items())
                    if (i++ < 30) srcs.push_back(obj({{"id", s["id"]}, {"kind", s["kind"]}, {"title", s["title"]}}));
                out.push_back(obj({{"id", k["id"]}, {"name", k["name"]}, {"sources", srcs}, {"chunks", info["chunks"]}}));
            }
            return value(obj({{"agent", a["id"]}, {"knowledge", out}}));
        },
        {.min_role = Role::builder});
    add(v, "kb_create", "knowledge", "Create a knowledge base", "Create an empty knowledge base on an agent you own.",
        obj({{"agent", AGENT()}, {"name", S(80)}}), {"agent", "name"},
        [](Caller& c, const Json& args) -> TR<Out> {
            TRY(a, get_agent(c, args["agent"], true));
            if (std::cmp_greater_equal(a["knowledge"].size(), kMaxKbs)) return refused("An agent holds at most 10 knowledge bases through tools.");
            TRY(kb, call_route(c, "POST", "/api/kb/new", obj({{"name", args["name"]}})));
            Json ks = a["knowledge"].is_array() ? a["knowledge"] : Json::array();
            ks.push_back(kb);
            CHECK_OK(save_agent(c, a, obj({{"knowledge", ks}})));
            return value(obj({{"agent", a["id"]}, {"kb", kb["id"]}}), s_of(kb["id"]));
        },
        {.mutating = true, .min_role = Role::builder,
         .describe = [](Caller& c, const Json& args) -> TR<Described> {
             TRY(a, get_agent(c, args["agent"], true));
             return ret(std::format("create knowledge base '{}' on agent '{}'", s_of(args["name"]), s_of(a["name"])), s_of(a["id"]));
         },
         .creates = true});
    add(v, "kb_add_text", "knowledge", "Add text to a knowledge base",
        "Add a piece of text (a note, a FAQ) as a knowledge source. Run astrala_kb_reindex afterwards.",
        obj({{"agent", AGENT()}, {"kb", KB()}, {"title", S(120)}, {"text", S(100000)}}), {"agent", "kb", "text"},
        [](Caller& c, const Json& args) -> TR<Out> {
            TRY(ak, get_kb(c, args));
            TRY(src, call_route(c, "POST", "/api/kb/" + s_of(ak.second["id"]) + "/sources",
                                obj({{"agent_id", ak.first["id"]}, {"kind", "text"}, {"ref", args["text"]},
                                     {"title", args["title"].truthy() ? args["title"] : Json("Note")}})));
            return value(obj({{"kb", ak.second["id"]}, {"source", src["id"]}}), s_of(ak.second["id"]));
        },
        {.mutating = true, .min_role = Role::builder, .describe = d_kb("add text to")});
    add(v, "kb_add_url", "knowledge", "Add a web page to a knowledge base",
        "Add a public web page (http/https) as a knowledge source. Run astrala_kb_reindex afterwards.",
        obj({{"agent", AGENT()}, {"kb", KB()}, {"url", S(2000)}, {"title", S(120)}}), {"agent", "kb", "url"},
        [](Caller& c, const Json& args) -> TR<Out> {
            TRY(ak, get_kb(c, args));
            // urllib.parse.urlparse: scheme, then the hostname of the netloc (lower-cased, no userinfo, no port).
            const std::string url = args["url"].str();
            const auto colon = url.find(':');
            const std::string scheme = colon == std::string::npos ? std::string() : lower(url.substr(0, colon));
            std::string host;
            if (colon != std::string::npos && url.compare(colon, 3, "://") == 0) {
                std::string netloc = url.substr(colon + 3);
                netloc = netloc.substr(0, netloc.find_first_of("/?#"));
                if (auto at = netloc.rfind('@'); at != std::string::npos) netloc = netloc.substr(at + 1);
                if (netloc.starts_with("[")) host = netloc.substr(1, netloc.find(']') == std::string::npos ? std::string::npos : netloc.find(']') - 1);
                else host = netloc.substr(0, netloc.find(':'));
                host = lower(host);
            }
            if ((scheme != "http" && scheme != "https") || host.empty()) return failed("Give a full http(s) URL.");
            auto resolver = netclient::system_resolver();
            if (!resolver || !netclient::resolve_public(host, scheme == "https" ? 443 : 80, *resolver)) return refused("That address is not allowed.");
            TRY(src, call_route(c, "POST", "/api/kb/" + s_of(ak.second["id"]) + "/sources",
                                obj({{"agent_id", ak.first["id"]}, {"kind", "url"}, {"ref", args["url"]},
                                     {"title", args["title"].truthy() ? args["title"] : Json("")}})));
            return value(obj({{"kb", ak.second["id"]}, {"source", src["id"]}}), s_of(ak.second["id"]));
        },
        {.mutating = true, .min_role = Role::builder,
         .describe = [](Caller& c, const Json& args) -> TR<Described> {
             TRY(ak, get_kb(c, args));
             return ret(std::format("add {} to knowledge base '{}'", cp_head(args["url"].str(), 200), s_of(ak.second["name"])), s_of(ak.second["id"]));
         }});
    add(v, "kb_add_file", "knowledge", "Add a file to a knowledge base", "Add a file from the working folder (a relative path) as a knowledge source.",
        obj({{"agent", AGENT()}, {"kb", KB()}, {"path", S(1000, "Path relative to the working folder.")}}), {"agent", "kb", "path"},
        [](Caller& c, const Json& args) -> TR<Out> {
            TRY(ak, get_kb(c, args));
            if (c.ctx == nullptr || !c.admin()) return refused("Files can be added from an agent run's working folder only.");
            std::error_code ec;
#if ASTRALA_WINDOWS
            // UTF-8 names (std::filesystem's narrow strings are the ANSI code page here); containment by path
            // components (either separator, drive letters, case as the file system stored it).
            const std::string arg = args["path"].str();
            const fs::path root = fs::weakly_canonical(fs::absolute(c.ctx->cwd(), ec), ec);
            const fs::path real = fs::weakly_canonical(root / fs::path(std::u8string(arg.begin(), arg.end())), ec);
            const fs::path rel = real.lexically_relative(root);
            if (rel.empty() || rel.is_absolute() || rel.has_root_name() || *rel.begin() == "..")
                return refused("That file is outside the working folder.");
            const auto re8 = real.u8string();
            const std::string re(re8.begin(), re8.end());
#else
            const fs::path root = fs::weakly_canonical(fs::absolute(c.ctx->cwd(), ec), ec);
            const fs::path real = fs::weakly_canonical(root / args["path"].str(), ec);
            const std::string rs = root.string(), re = real.string();
            std::string rootdir = rs;
            while (rootdir.size() > 1 && rootdir.ends_with("/")) rootdir.pop_back();
            if (!(re == rs || re.starts_with(rootdir + "/"))) return refused("That file is outside the working folder.");
#endif
            if (feat_agent::inside_any(real, {fs::path(c.svc->paths().data)})) return refused("Astrala's data folder cannot be added to a knowledge base.");
            if (!fs::is_regular_file(real, ec)) return failed("No such file.");
            if (fs::file_size(real, ec) > kMaxKbFile) return refused("The file is larger than 20 MB.");
            TRY(src, call_route(c, "POST", "/api/kb/" + s_of(ak.second["id"]) + "/sources",
                                obj({{"agent_id", ak.first["id"]}, {"kind", "file"}, {"ref", re}})));
            return value(obj({{"kb", ak.second["id"]}, {"source", src["id"]}}), s_of(ak.second["id"]));
        },
        {.mutating = true, .min_role = Role::admin,
         .describe = [](Caller& c, const Json& args) -> TR<Described> {
             TRY(ak, get_kb(c, args));
             return ret(std::format("add the file '{}' to knowledge base '{}' of agent '{}'", cp_head(s_of(args["path"]), 200),
                                    s_of(ak.second["name"]), s_of(ak.first["name"])),
                        s_of(ak.second["id"]));
         },
         .host = true, .mcp = false});
    add(v, "kb_search", "knowledge", "Search a knowledge base", "Search an agent's knowledge base; returns the best excerpts.",
        obj({{"agent", AGENT()}, {"kb", KB()}, {"query", S(2000)}, {"top_k", I(1, 20)}}), {"agent", "kb", "query"},
        [](Caller& c, const Json& args) -> TR<Out> {
            TRY(ak, get_kb(c, args));
            TRY(res, call_route(c, "POST", "/api/kb/" + s_of(ak.second["id"]) + "/query",
                                obj({{"agent_id", ak.first["id"]}, {"q", args["query"]}, {"top_k", args["top_k"].truthy() ? args["top_k"] : Json(5)}})));
            Json rows = Json::array();
            std::size_t i = 0;
            for (const auto& r : res["results"].items()) {
                if (i++ >= 20) break;
                const double sc = r["score"].truthy() ? r["score"].double_or(0) : 0.0;
                rows.push_back(obj({{"score", std::round(sc * 10000.0) / 10000.0}, {"source", r["title"].truthy() ? r["title"] : r["source"]},
                                    {"text", short_text(Json(s_of(r["text"])), 600)}}));
            }
            return text(std::string(kDataNote) + "\n" + dump(obj({{"results", rows}})), s_of(ak.second["id"]));
        },
        {.min_role = Role::builder});
    add(v, "kb_remove_source", "knowledge", "Remove a knowledge source", "Remove one source (and its chunks) from a knowledge base.",
        obj({{"agent", AGENT()}, {"kb", KB()}, {"source", S(64, {}, obj({{"pattern", "^[A-Za-z0-9_-]{1,64}$"}}))}}), {"agent", "kb", "source"},
        [](Caller& c, const Json& args) -> TR<Out> {
            TRY(ak, get_kb(c, args));
            const std::string kb = s_of(ak.second["id"]);
            TRY(info, call_route(c, "GET", "/api/kb/" + kb));
            bool hit = false;
            for (const auto& s : info["sources"].items()) hit = hit || s["id"] == args["source"];
            if (!hit) return failed("No such source.");
            CHECK_OK(call_route(c, "DELETE", "/api/kb/" + kb + "/sources/" + s_of(args["source"])));
            return value(obj({{"kb", ak.second["id"]}, {"removed", args["source"]}}), kb);
        },
        {.mutating = true, .min_role = Role::builder, .describe = d_kb("remove a source from")});
    add(v, "kb_reindex", "knowledge", "Re-index a knowledge base", "Index (or re-index) a knowledge base's sources so searches find them.",
        obj({{"agent", AGENT()}, {"kb", KB()}}), {"agent", "kb"},
        [](Caller& c, const Json& args) -> TR<Out> {
            TRY(ak, get_kb(c, args));
            TRY(r, call_route(c, "POST", "/api/kb/" + s_of(ak.second["id"]) + "/index", obj({{"agent_id", ak.first["id"]}})));
            return value(obj({{"kb", ak.second["id"]}, {"started", true}, {"status", r.is_object() ? r["status"] : Json()}}), s_of(ak.second["id"]));
        },
        {.mutating = true, .min_role = Role::builder, .describe = d_kb("re-index")});
    add(v, "kb_delete", "knowledge", "Delete a knowledge base", "Delete a knowledge base and everything in it. Always asks first.",
        obj({{"agent", AGENT()}, {"kb", KB()}}), {"agent", "kb"},
        [](Caller& c, const Json& args) -> TR<Out> {
            TRY(ak, get_kb(c, args));
            Json ks = Json::array();
            for (const auto& k : ak.first["knowledge"].items())
                if (k["id"] != ak.second["id"]) ks.push_back(k);
            CHECK_OK(save_agent(c, ak.first, obj({{"knowledge", ks}})));
            return value(obj({{"agent", ak.first["id"]}, {"deleted", ak.second["id"]}}), s_of(ak.second["id"]));
        },
        {.mutating = true, .always_ask = true, .min_role = Role::builder, .describe = d_kb("DELETE")});

    // ---- testing
    add(v, "test_message", "testing", "Test an agent",
        "Send one test message to an agent's draft and get its reply plus a short trace (topic, tools used, knowledge used). "
        "Tools that would ask are declined in the test.",
        obj({{"agent", AGENT()}, {"message", S(8000)}}), {"agent", "message"},
        [](Caller& c, const Json& args) -> TR<Out> {
            TRY(a, get_agent(c, args["agent"], true));
            if (auto aid = c.agent_id(); aid && !aid->empty() && s_of(a["id"]) == *aid) return refused("An agent cannot test itself.");
            std::string model;
            if (key_of(c)) {
                model = c.svc->models().resolve(a["model"].truthy() ? s_of(a["model"]) : std::string());
                CHECK_OK(check_key_model(c, model));
            }
            auto st = c.svc->find<feat_studiotest::StudioTest>();
            if (!st) return failed("That is not available in this Astrala.");
            CHECK_OK(before_start(c, "run", obj({{"agent_id", a["id"]}, {"user", c.p.id}})));
            // Nobody watches the nested run: unattended (no host tools, no Auto, nothing that would ask), narrowed by
            // the caller's own policy inside test_chat (AG-3).
            auto handle = st->test_chat(c.p, s_of(a["id"]),
                                        obj({{"messages", Json(Json::Array{obj({{"role", "user"}, {"content", args["message"]}})})}}), true);
            if (!handle) {
                const auto& e = handle.error();
                const std::string d = e.detail.is_string() ? e.detail.str() : python_json_dumps(e.detail);
                if (e.status == 401 || e.status == 403) return refused(cp_head(d, 500));
                return failed(cp_head(d, 500));
            }
            std::string reply;
            Json trace = Json::object(), declined = Json::array();
            std::int64_t pt = 0, ot = 0;
            const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(kTestTimeout);
            bool done = false;
            while (!done) {
                const auto now = std::chrono::steady_clock::now();
                if (now >= end || c.stop.stop_requested()) {
                    (*handle)->request_stop();
                    return failed("The test took too long.");
                }
                auto ev = (*handle)->events().pop(std::chrono::milliseconds(200), c.stop);
                if (!ev) continue;
                const std::string type = s_of((*ev)["type"]);
                if (type == "stats") pt += (*ev)["prompt_tokens"].int_or(0), ot += (*ev)["output_tokens"].int_or(0);
                if (type == "text" && !(*ev)["parent"].truthy()) reply += s_of((*ev)["text"]);
                else if (type == "permission") {
                    declined.push_back((*ev)["name"]);
                    (void)c.svc->agent().resolve_permission(s_of((*ev)["id"]), "deny", c.p, Json());
                } else if (type == "trace") trace = (*ev)["trace"].truthy() ? (*ev)["trace"] : Json::object();
                done = type == "done";
            }
            if (key_of(c)) {   // the key's own token budget counts this run
                if (auto gate = c.svc->find<feat_mcp::V1Gate>())
                    gate->record(c.p, trace["model"].truthy() ? s_of(trace["model"]) : model,
                                 obj({{"prompt_tokens", pt}, {"output_tokens", ot}}), 0);
            }
            const std::string r = strip(reply);
            Json tools = Json::array(), errors = Json::array();
            std::size_t i = 0;
            for (const auto& x : trace["tools"].items())
                if (i++ < 20) tools.push_back(obj({{"name", x["name"]}, {"ok", !x["is_error"].truthy()}}));
            i = 0;
            for (const auto& e : trace["errors"].items())
                if (i++ < 5) errors.push_back(short_text(e, 200));
            const Json& topic = trace["topic"];
            Json out = obj({{"reply", short_text(Json(!r.empty() ? r : s_of(trace["reply"])), 2000)},
                            {"topic", topic.is_object() ? topic["name"] : topic},
                            {"tools", tools},
                            {"knowledge", short_text(trace["knowledge"].truthy() ? trace["knowledge"] : Json::array(), 800)},
                            {"model", trace["model"]},
                            {"declined_tools", declined},
                            {"errors", errors}});
            return text(std::string(kDataNote) + "\n" + dump(out), s_of(a["id"]));
        },
        {.mutating = true, .min_role = Role::builder,
         .describe = [](Caller& c, const Json& args) -> TR<Described> {
             TRY(a, get_agent(c, args["agent"], true));
             return ret(std::format("send a test message to agent '{}' ({}): {}", s_of(a["name"]), s_of(a["id"]), cp_head(s_of(args["message"]), 200)),
                        s_of(a["id"]));
         },
         .feature = "studiotest"});
    add(v, "test_suite_list", "testing", "List test suites", "List an agent's test suites with case counts and last results.",
        obj({{"agent", AGENT()}}), {"agent"},
        [](Caller& c, const Json& args) -> TR<Out> {
            TRY(a, get_agent(c, args["agent"], true));
            TRY(r, call_route(c, "GET", "/api/studiotest/agents/" + s_of(a["id"]) + "/suites"));
            Json out = Json::array();
            for (const auto& s : r["suites"].items()) {
                Json last;
                if (s["last_run"].truthy()) last = pick(s["last_run"], {"status", "passed", "failed", "total"}, false);
                out.push_back(obj({{"id", s["id"]}, {"name", s["name"]}, {"cases", s["cases"]}, {"last_run", last}}));
            }
            return value(obj({{"agent", a["id"]}, {"suites", out}}));
        },
        {.min_role = Role::builder, .feature = "studiotest"});
    add(v, "test_suite_create", "testing", "Create a test suite", "Create an empty test suite for an agent.",
        obj({{"agent", AGENT()}, {"name", S(120)}}), {"agent", "name"},
        [](Caller& c, const Json& args) -> TR<Out> {
            TRY(a, get_agent(c, args["agent"], true));
            TRY(s, call_route(c, "POST", "/api/studiotest/agents/" + s_of(a["id"]) + "/suites", obj({{"name", args["name"]}, {"cases", arr()}})));
            return value(obj({{"suite", s["id"]}}), s_of(s["id"]));
        },
        {.mutating = true, .min_role = Role::builder, .describe = d_agent("create a test suite for"), .feature = "studiotest"});
    add(v, "test_case_add", "testing", "Add a test case",
        "Add a one-message test case to a suite, with what the reply must contain and/or a tool it must call.",
        obj({{"suite", ID()}, {"name", S(120)}, {"message", S(8000)}, {"expect_contains", S(2000)}, {"expect_tool", S(120)}}), {"suite", "message"},
        [](Caller& c, const Json& args) -> TR<Out> {
            const std::string sid = s_of(args["suite"]);
            TRY(suite, call_route(c, "GET", "/api/studiotest/suites/" + sid));
            Json expect = Json::array();
            if (args["expect_contains"].truthy()) expect.push_back(obj({{"kind", "contains"}, {"value", args["expect_contains"]}}));
            if (args["expect_tool"].truthy())
                expect.push_back(obj({{"kind", "tool"}, {"value", args["expect_tool"]}, {"tool", args["expect_tool"]}}));
            Json kase = obj({{"name", args["name"].truthy() ? args["name"] : Json(cp_head(s_of(args["message"]), 60))},
                             {"turns", Json(Json::Array{obj({{"user", args["message"]}, {"expect", expect}})})}});
            Json body = suite;
            Json cases = suite["cases"].is_array() ? suite["cases"] : Json::array();
            cases.push_back(kase);
            body.set("cases", cases);
            TRY(saved, call_route(c, "PUT", "/api/studiotest/suites/" + sid, body));
            return value(obj({{"suite", args["suite"]}, {"cases", static_cast<std::int64_t>(saved["cases"].size())}}), sid);
        },
        {.mutating = true, .min_role = Role::builder,
         .describe = [](Caller&, const Json& a) -> TR<Described> {
             return ret(std::format("add test case '{}' to suite {}", a["name"].truthy() ? s_of(a["name"]) : cp_head(s_of(a["message"]), 60), s_of(a["suite"])),
                        s_of(a["suite"]));
         },
         .feature = "studiotest"});
    add(v, "test_suite_run", "testing", "Run a test suite",
        "Start a run of a test suite against the agent's draft. Returns a run id; read the summary with astrala_test_run_get.",
        obj({{"suite", ID()}}), {"suite"},
        [](Caller& c, const Json& args) -> TR<Out> {
            CHECK_OK(before_start(c, "run", obj({{"suite", args["suite"]}, {"user", c.p.id}})));
            TRY(r, call_route(c, "POST", "/api/studiotest/suites/" + s_of(args["suite"]) + "/run", Json::object()));
            return value(obj({{"run", r["run_id"]}, {"status", r["status"]}, {"total", r["total"]}}), s_of(args["suite"]));
        },
        {.mutating = true, .min_role = Role::builder,
         .describe = [](Caller&, const Json& a) -> TR<Described> { return ret("run test suite " + s_of(a["suite"]), s_of(a["suite"])); },
         .feature = "studiotest"});
    add(v, "test_run_get", "testing", "Read a test run", "Read a test run's status and summary (passed / failed per case).", obj({{"run", ID()}}), {"run"},
        [](Caller& c, const Json& args) -> TR<Out> {
            TRY(r, call_route(c, "GET", "/api/studiotest/runs/" + s_of(args["run"])));
            Json cases = Json::array();
            std::size_t i = 0;
            for (const auto& x : r["results"].items())
                if (i++ < 50) cases.push_back(obj({{"case", x["name"].truthy() ? x["name"] : x["case_id"]}, {"passed", x["passed"]}}));
            return value(obj({{"run", r["id"]}, {"status", r["status"]}, {"passed", r["passed"]}, {"failed", r["failed"]}, {"total", r["total"]},
                              {"cases", cases}}));
        },
        {.min_role = Role::builder, .feature = "studiotest"});

    // ---- versions and publishing
    add(v, "env_list", "versions", "List versions and environments",
        "Show which saved version each environment (dev, test, production) of an agent runs, and the published versions.",
        obj({{"agent", AGENT()}}), {"agent"},
        [](Caller& c, const Json& args) -> TR<Out> {
            TRY(a, get_agent(c, args["agent"], true));
            TRY(st, call_route(c, "GET", "/api/studiotest/agents/" + s_of(a["id"]) + "/environments"));
            Json keep = pick(st, {"environments", "versions", "envs"});
            return text(dump(keep.size() > 0 ? keep : st), s_of(a["id"]));
        },
        {.min_role = Role::builder, .feature = "studiotest"});
    add(v, "env_promote", "versions", "Promote a version",
        "Point an environment (dev, test, production) of an agent at a saved version. Production is what the published agent "
        "serves. Always asks first.",
        obj({{"agent", AGENT()}, {"env", S(12, {}, enum_of({"dev", "test", "production"}))}, {"version", I(1, 1000000)},
             {"from", S(12, "Promote what this environment runs.", enum_of({"dev", "test"}))}}),
        {"agent", "env"},
        [](Caller& c, const Json& args) -> TR<Out> {
            TRY(a, get_agent(c, args["agent"], true));
            Json body = !args["version"].is_null() ? obj({{"version", args["version"]}})
                                                   : obj({{"from", args["from"].truthy() ? args["from"] : Json("dev")}});
            CHECK_OK(call_route(c, "POST", "/api/studiotest/agents/" + s_of(a["id"]) + "/environments/" + s_of(args["env"]) + "/promote", body));
            return value(obj({{"agent", a["id"]}, {"env", args["env"]}, {"promoted", true}}), s_of(a["id"]));
        },
        {.mutating = true, .always_ask = true, .min_role = Role::builder,
         .describe = [](Caller& c, const Json& args) -> TR<Described> {
             TRY(a, get_agent(c, args["agent"], true));
             const std::string src = !args["version"].is_null() ? "version " + py_str(args["version"])
                                                                : "what " + (args["from"].truthy() ? s_of(args["from"]) : std::string("dev")) + " runs";
             return ret(std::format("promote {} of agent '{}' to {}", src, s_of(a["name"]), s_of(args["env"])), s_of(a["id"]));
         },
         .feature = "studiotest"});
    add(v, "publish_status", "versions", "Publishing status", "Show whether an agent is published and its saved versions.", obj({{"agent", AGENT()}}),
        {"agent"},
        [](Caller& c, const Json& args) -> TR<Out> {
            TRY(a, get_agent(c, args["agent"], true));
            TRY(st, call_route(c, "GET", "/api/publish/" + s_of(a["id"])));
            Json out = pick(st, {"published", "slug", "version", "versions", "live_version", "status", "updated"});
            if (out["versions"].is_array()) {
                Json vs = Json::array();
                std::size_t i = 0;
                for (const auto& x : out["versions"].items()) {
                    if (i++ >= 20) break;
                    if (x.is_object()) vs.push_back(pick(x, {"version", "note", "created", "published_at"}));
                }
                out.set("versions", vs);
            }
            return value(out, s_of(a["id"]));
        },
        {.min_role = Role::builder});
    add(v, "publish", "versions", "Publish an agent",
        "Save the agent's current draft as a new version and publish it (its hosted page and web keys serve it). Always asks first.",
        obj({{"agent", AGENT()}, {"note", S(200)}}), {"agent"},
        [](Caller& c, const Json& args) -> TR<Out> {
            TRY(a, get_agent(c, args["agent"], true));
            TRY(st, call_route(c, "POST", "/api/publish/" + s_of(a["id"]) + "/publish", obj({{"note", args["note"].truthy() ? args["note"] : Json("")}})));
            Json out = obj({{"agent", a["id"]}, {"published", true}});
            for (std::string_view k : {"version", "live_version"})
                if (st.contains(k)) out.set(k, st[k]);
            return value(out, s_of(a["id"]));
        },
        {.mutating = true, .always_ask = true, .min_role = Role::builder, .describe = d_agent("PUBLISH")});
    add(v, "unpublish", "versions", "Unpublish an agent", "Stop serving the published agent. Always asks first.", obj({{"agent", AGENT()}}), {"agent"},
        [](Caller& c, const Json& args) -> TR<Out> {
            TRY(a, get_agent(c, args["agent"], true));
            CHECK_OK(call_route(c, "POST", "/api/publish/" + s_of(a["id"]) + "/unpublish"));
            return value(obj({{"agent", a["id"]}, {"published", false}}), s_of(a["id"]));
        },
        {.mutating = true, .always_ask = true, .min_role = Role::builder, .describe = d_agent("UNPUBLISH")});

    // ---- automation
    add(v, "schedule_list", "automation", "List schedules", "List your scheduled runs (a prompt run on a schedule).", PAGE(), {},
        [](Caller& c, const Json& args) -> TR<Out> {
            TRY(r, call_route(c, "GET", "/api/runs/schedules"));
            Json rows = Json::array();
            for (const auto& s : r["schedules"].items()) rows.push_back(sched_view(s));
            return value(page(rows, args));
        },
        {.feature = "runs"});
    add(v, "schedule_create", "automation", "Create a schedule",
        "Run a prompt on a schedule (in Ask mode, with no pre-approved tools). Optionally with one of your agents.",
        obj({{"name", S(120)}, {"prompt", S(8000, "What the run is asked to do.")},
             {"schedule", S(200, "When, e.g. 'every day at 09:00', 'every monday at 8:30', 'every 2 hours'.")}, {"agent", AGENT()},
             {"model", S(200)}, {"enabled", kBool}}),
        {"name", "prompt", "schedule"},
        [](Caller& c, const Json& args) -> TR<Out> {
            Json body = obj({{"name", args["name"]}, {"prompt", args["prompt"]}, {"schedule", args["schedule"]}, {"mode", "ask"},
                             {"preapproved", arr()}, {"enabled", args.contains("enabled") ? args["enabled"] : Json(true)}});
            if (args["agent"].truthy()) {
                TRY(a, get_agent(c, args["agent"]));
                body.set("agent_id", a["id"]);
            }
            if (args["model"].truthy()) body.set("model", args["model"]);
            TRY(s, call_route(c, "POST", "/api/runs/schedules", body));
            return value(merge({obj({{"created", s["id"]}}), sched_view(s)}), s_of(s["id"]));
        },
        {.mutating = true,
         .describe = [](Caller&, const Json& a) -> TR<Described> {
             return ret(std::format("schedule '{}' {}: \"{}\"", py_str(a["name"]), py_str(a["schedule"]), short_text(Json(s_of(a["prompt"])), 160)),
                        a["schedule_id"].is_null() ? std::nullopt : std::optional<std::string>(s_of(a["schedule_id"])));
         },
         .feature = "runs"});
    add(v, "schedule_update", "automation", "Change a schedule", "Change a schedule's name, prompt, timing or on/off.",
        obj({{"schedule_id", ID()}, {"name", S(120)}, {"prompt", S(8000)}, {"schedule", S(200)}, {"enabled", kBool}}), {"schedule_id"},
        [](Caller& c, const Json& args) -> TR<Out> {
            TRY(s, call_route(c, "PUT", "/api/runs/schedules/" + s_of(args["schedule_id"]), pick(args, {"name", "prompt", "schedule", "enabled"})));
            return value(sched_view(s), s_of(args["schedule_id"]));
        },
        {.mutating = true,
         .describe = [](Caller&, const Json& a) -> TR<Described> {
             return ret(std::format("change schedule {}: {}", s_of(a["schedule_id"]), diff_text(Json::object(), without(a, "schedule_id"))),
                        s_of(a["schedule_id"]));
         },
         .feature = "runs"});
    add(v, "schedule_delete", "automation", "Delete a schedule", "Delete a schedule.", obj({{"schedule_id", ID()}}), {"schedule_id"},
        [](Caller& c, const Json& args) -> TR<Out> {
            CHECK_OK(call_route(c, "DELETE", "/api/runs/schedules/" + s_of(args["schedule_id"])));
            return value(obj({{"deleted", args["schedule_id"]}}), s_of(args["schedule_id"]));
        },
        {.mutating = true,
         .describe = [](Caller&, const Json& a) -> TR<Described> { return ret("delete schedule " + s_of(a["schedule_id"]), s_of(a["schedule_id"])); },
         .feature = "runs"});
    add(v, "schedule_run", "automation", "Run a schedule now", "Start a schedule's run now.", obj({{"schedule_id", ID()}}), {"schedule_id"},
        [](Caller& c, const Json& args) -> TR<Out> {
            CHECK_OK(before_start(c, "run", obj({{"schedule_id", args["schedule_id"]}, {"user", c.p.id}})));
            TRY(r, call_route(c, "POST", "/api/runs/schedules/" + s_of(args["schedule_id"]) + "/run"));
            return value(obj({{"run", r["id"]}}), s_of(args["schedule_id"]));
        },
        {.mutating = true,
         .describe = [](Caller&, const Json& a) -> TR<Described> { return ret("run schedule " + s_of(a["schedule_id"]) + " now", s_of(a["schedule_id"])); },
         .feature = "runs"});
    add(v, "trigger_list", "automation", "List triggers",
        "List an agent's triggers (schedule, webhook, folder) - names and states, never their URLs or secrets.", obj({{"agent", AGENT()}}), {"agent"},
        [](Caller& c, const Json& args) -> TR<Out> {
            TRY(a, get_agent(c, args["agent"], true));
            TRY(st, call_route(c, "GET", "/api/actions/agents/" + s_of(a["id"])));
            Json ts = Json::array();
            std::size_t i = 0;
            for (const auto& t : st["triggers"].items())
                if (i++ < 50) ts.push_back(trig_view(t));
            return value(obj({{"agent", a["id"]}, {"triggers", ts}}), s_of(a["id"]));
        },
        {.min_role = Role::builder, .feature = "actions"});
    add(v, "trigger_update", "automation", "Change a trigger", "Rename a trigger, change its prompt or schedule, or switch it on/off.",
        obj({{"trigger", ID()}, {"name", S(120)}, {"prompt", S(8000)}, {"schedule", S(200)}, {"enabled", kBool}}), {"trigger"},
        [](Caller& c, const Json& args) -> TR<Out> {
            TRY(t, call_route(c, "PUT", "/api/actions/triggers/" + s_of(args["trigger"]), pick(args, {"name", "prompt", "schedule", "enabled"})));
            return value(trig_view(t), s_of(args["trigger"]));
        },
        {.mutating = true, .min_role = Role::builder,
         .describe = [](Caller&, const Json& a) -> TR<Described> {
             return ret(std::format("change trigger {}: {}", s_of(a["trigger"]), diff_text(Json::object(), without(a, "trigger"))), s_of(a["trigger"]));
         },
         .feature = "actions"});
    add(v, "trigger_delete", "automation", "Delete a trigger", "Delete a trigger and its run history.", obj({{"trigger", ID()}}), {"trigger"},
        [](Caller& c, const Json& args) -> TR<Out> {
            CHECK_OK(call_route(c, "DELETE", "/api/actions/triggers/" + s_of(args["trigger"])));
            return value(obj({{"deleted", args["trigger"]}}), s_of(args["trigger"]));
        },
        {.mutating = true, .min_role = Role::builder,
         .describe = [](Caller&, const Json& a) -> TR<Described> { return ret("delete trigger " + s_of(a["trigger"]), s_of(a["trigger"])); },
         .feature = "actions"});
    add(v, "trigger_run", "automation", "Run a trigger now", "Run a trigger once now.", obj({{"trigger", ID()}}), {"trigger"},
        [](Caller& c, const Json& args) -> TR<Out> {
            CHECK_OK(before_start(c, "run", obj({{"trigger", args["trigger"]}, {"user", c.p.id}})));
            TRY(r, call_route(c, "POST", "/api/actions/triggers/" + s_of(args["trigger"]) + "/run"));
            return value(obj({{"run", r["run_id"]}}), s_of(args["trigger"]));
        },
        {.mutating = true, .min_role = Role::builder,
         .describe = [](Caller&, const Json& a) -> TR<Described> { return ret("run trigger " + s_of(a["trigger"]) + " now", s_of(a["trigger"])); },
         .feature = "actions"});
    add(v, "flow_get", "automation", "Read an agent's flows", "List an agent's flows (name, trigger, number of steps).", obj({{"agent", AGENT()}}),
        {"agent"},
        [](Caller& c, const Json& args) -> TR<Out> {
            TRY(a, get_agent(c, args["agent"], true));
            TRY(st, call_route(c, "GET", "/api/flows/" + s_of(a["id"])));
            Json fl = Json::array();
            std::size_t i = 0;
            for (const auto& f : (st.is_object() ? st["flows"] : Json()).items()) {
                if (i++ >= 50) break;
                const Json& steps = f["steps"].truthy() ? f["steps"] : f["nodes"];
                fl.push_back(obj({{"id", f["id"]}, {"name", f["name"]}, {"enabled", f["enabled"]}, {"steps", static_cast<std::int64_t>(steps.size())}}));
            }
            return value(obj({{"agent", a["id"]}, {"flows", fl}}), s_of(a["id"]));
        },
        {.min_role = Role::builder, .feature = "flows"});

    // ---- models
    add(v, "model_list", "models", "List models", "List installed models: id, whether loaded, vision/tools/embedding.", PAGE(), {},
        [](Caller& c, const Json& args) -> TR<Out> {
            TRY(rows, call_route(c, "GET", "/api/models"));
            const Json items = rows.is_object() ? rows["models"] : rows;
            Json out = Json::array();
            for (const auto& m : items.items())
                out.push_back(obj({{"id", m["id"]}, {"label", m["label"]}, {"loaded", m["loaded"].truthy()}, {"vision", m["vision"].truthy()},
                                   {"embedding", m["embedding"].truthy()}, {"tools", m["tools"]}}));
            return value(page(out, args, 30));
        });
    add(v, "model_status", "models", "Model and engine status", "Which models are loaded and what they are doing.", Json::object(), {},
        [](Caller& c, const Json&) -> TR<Out> {
            TRY(st, call_route(c, "GET", "/api/status"));
            Json loaded = Json::array();
            std::size_t i = 0;
            for (const auto& x : st["loaded"].items())
                if (i++ < 20) loaded.push_back(obj({{"model", x["model"]}, {"state", x["state"]}, {"generating", x["generating"]}}));
            return value(obj({{"default_model", st["default_model"]}, {"mode", st["mode"]}, {"loaded", loaded}}));
        });
    add(v, "model_load", "models", "Load a model", "Load a model into memory (non-administrators only when it does not push out a model in use).",
        obj({{"model", S(200)}}), {"model"},
        [](Caller& c, const Json& args) -> TR<Out> {
            CHECK_OK(before_start(c, "load", obj({{"model", args["model"]}, {"user", c.p.id}})));
            TRY(r, call_route(c, "POST", "/api/models/load", obj({{"model", args["model"]}})));
            return value(obj({{"loading", r["model"]}}), s_of(args["model"]));
        },
        {.mutating = true,
         .describe = [](Caller&, const Json& a) -> TR<Described> { return ret("load model " + s_of(a["model"]), s_of(a["model"])); }});
    add(v, "model_unload", "models", "Unload a model", "Unload a model (it may be in use by other people). Always asks first.",
        obj({{"model", S(200)}}), {"model"},
        [](Caller& c, const Json& args) -> TR<Out> {
            TRY(r, call_route(c, "POST", "/api/models/unload", obj({{"model", args["model"]}})));
            return value(obj({{"unloaded", r["unloaded"]}}), s_of(args["model"]));
        },
        {.mutating = true, .always_ask = true, .min_role = Role::admin,
         .describe = [](Caller&, const Json& a) -> TR<Described> { return ret("UNLOAD model " + s_of(a["model"]), s_of(a["model"])); }});

    // ---- conversations
    add(v, "chat_list", "chats", "List conversations", "List or search your own conversations (newest first).",
        merge({obj({{"query", S(200, "Words to search for.")}, {"agent", S(80, "Only this agent's conversations (id).")}}), PAGE()}), {},
        [](Caller& c, const Json& args) -> TR<Out> {
            const std::int64_t off = arg_int(args, "offset", 0);
            TRY(r, call_route(c, "GET", "/api/chats", Json(),
                              obj({{"q", args["query"]}, {"agent_id", args["agent"]}, {"limit", arg_int(args, "limit", 20)}, {"offset", off}})));
            Json items = Json::array();
            for (const auto& x : r["chats"].items())
                items.push_back(obj({{"id", x["id"]}, {"title", x["title"]}, {"agent_id", x["agent_id"]}, {"updated", x["updated"]}}));
            return value(obj({{"items", items}, {"offset", off}}));
        });
    add(v, "chat_read", "chats", "Read a conversation", "Read messages of one of your conversations.", merge({obj({{"chat", ID()}}), PAGE()}), {"chat"},
        [](Caller& c, const Json& args) -> TR<Out> {
            TRY(ch, call_route(c, "GET", "/api/chats/" + s_of(args["chat"])));
            Json msgs = Json::array();
            for (const auto& m : ch["messages"].items()) {
                if (m["role"] != Json("user") && m["role"] != Json("assistant")) continue;
                msgs.push_back(obj({{"role", m["role"]}, {"content", short_text(Json(m["content"].is_string() ? m["content"].str() : std::string()), 1500)}}));
            }
            return text(std::string(kDataNote) + "\n" + dump(merge({obj({{"title", ch["title"]}}), page(msgs, args)})), s_of(args["chat"]));
        });
    add(v, "chat_rename", "chats", "Rename a conversation", "Give one of your conversations a new title.", obj({{"chat", ID()}, {"title", S(120)}}),
        {"chat", "title"},
        [](Caller& c, const Json& args) -> TR<Out> {
            const std::string id = s_of(args["chat"]);
            TRY(ch, call_route(c, "GET", "/api/chats/" + id));
            Json body = Json::object();
            for (const auto& [k, x] : ch.members())
                if (k != "id" && k != "user_id" && k != "channel") body.set(k, x);
            body.set("title", args["title"]);
            CHECK_OK(call_route(c, "PUT", "/api/chats/" + id, body));
            return value(obj({{"chat", args["chat"]}, {"title", args["title"]}}), id);
        },
        {.mutating = true,
         .describe = [](Caller&, const Json& a) -> TR<Described> {
             return ret(std::format("rename conversation {} to \"{}\"", s_of(a["chat"]), s_of(a["title"])), s_of(a["chat"]));
         }});
    add(v, "chat_delete", "chats", "Delete a conversation", "Delete one of your conversations. Always asks first.", obj({{"chat", ID()}}), {"chat"},
        [](Caller& c, const Json& args) -> TR<Out> {
            const std::string id = s_of(args["chat"]);
            if (auto sid = c.session_id(); sid && *sid == id) return refused("This conversation cannot delete itself.");
            CHECK_OK(call_route(c, "GET", "/api/chats/" + id));   // 404 unless it is the caller's
            CHECK_OK(call_route(c, "DELETE", "/api/chats/" + id));
            return value(obj({{"deleted", args["chat"]}}), id);
        },
        {.mutating = true, .always_ask = true,
         .describe = [](Caller&, const Json& a) -> TR<Described> { return ret("DELETE conversation " + s_of(a["chat"]), s_of(a["chat"])); }});

    // ---- memory, prompts, projects
    add(v, "memory_list", "memory", "List memories", "List what Astrala remembers about you (optionally matching words).",
        merge({obj({{"query", S(200)}}), PAGE()}), {},
        [](Caller& c, const Json& args) -> TR<Out> {
            TRY(r, call_route(c, "GET", "/api/workspace/memory", Json(),
                              obj({{"q", args["query"].truthy() ? args["query"] : Json("")}, {"all", 1}, {"limit", 200}})));
            Json rows = Json::array();
            for (const auto& m : r["memories"].items()) rows.push_back(obj({{"id", m["id"]}, {"text", short_text(Json(s_of(m["text"])), 300)}}));
            return text(std::string(kDataNote) + "\n" + dump(page(rows, args)));
        },
        {.feature = "workspace"});
    add(v, "memory_add", "memory", "Remember something", "Add a memory: a short fact about you or your preferences.", obj({{"text", S(1000)}}), {"text"},
        [](Caller& c, const Json& args) -> TR<Out> {
            TRY(m, call_route(c, "POST", "/api/workspace/memory", obj({{"text", args["text"]}})));
            return value(obj({{"memory", m["id"]}}), py_str(m["id"]));
        },
        {.mutating = true,
         .describe = [](Caller&, const Json& a) -> TR<Described> { return ret(std::format("remember \"{}\"", short_text(a["text"], 200)), std::nullopt); },
         .feature = "workspace"});
    add(v, "memory_update", "memory", "Change a memory", "Change the text of a memory.",
        obj({{"memory", I(1, std::int64_t{1} << 62)}, {"text", S(1000)}}), {"memory", "text"},
        [](Caller& c, const Json& args) -> TR<Out> {
            CHECK_OK(call_route(c, "PUT", "/api/workspace/memory/" + py_str(args["memory"]), obj({{"text", args["text"]}})));
            return value(obj({{"memory", args["memory"]}, {"updated", true}}), py_str(args["memory"]));
        },
        {.mutating = true,
         .describe = [](Caller&, const Json& a) -> TR<Described> {
             return ret(std::format("change memory {} to \"{}\"", py_str(a["memory"]), short_text(a["text"], 200)), py_str(a["memory"]));
         },
         .feature = "workspace"});
    add(v, "memory_delete", "memory", "Forget a memory", "Delete a memory.", obj({{"memory", I(1, std::int64_t{1} << 62)}}), {"memory"},
        [](Caller& c, const Json& args) -> TR<Out> {
            CHECK_OK(call_route(c, "DELETE", "/api/workspace/memory/" + py_str(args["memory"])));
            return value(obj({{"memory", args["memory"]}, {"deleted", true}}), py_str(args["memory"]));
        },
        {.mutating = true,
         .describe = [](Caller&, const Json& a) -> TR<Described> { return ret("forget memory " + py_str(a["memory"]), py_str(a["memory"])); },
         .feature = "workspace"});
    add(v, "prompt_list", "memory", "List saved prompts", "List your prompt library (title and start of the text).",
        merge({obj({{"query", S(200)}}), PAGE()}), {},
        [](Caller& c, const Json& args) -> TR<Out> {
            TRY(r, call_route(c, "GET", "/api/prompts", Json(), obj({{"q", args["query"].truthy() ? args["query"] : Json("")}})));
            Json rows = Json::array();
            for (const auto& p : r["prompts"].items())
                rows.push_back(obj({{"id", p["id"]}, {"title", p["title"]}, {"text", short_text(Json(s_of(p["text"])), 200)}}));
            return text(std::string(kDataNote) + "\n" + dump(page(rows, args)));
        },
        {.feature = "chatx"});
    add(v, "prompt_add", "memory", "Save a prompt", "Save a prompt to your library (private to you).", obj({{"title", S(200)}, {"text", S(20000)}}),
        {"title", "text"},
        [](Caller& c, const Json& args) -> TR<Out> {
            TRY(p, call_route(c, "POST", "/api/prompts", obj({{"title", args["title"]}, {"text", args["text"]}, {"shared", false}})));
            return value(obj({{"prompt", p["id"]}}), p["id"].is_null() ? std::nullopt : std::optional<std::string>(py_str(p["id"])));
        },
        {.mutating = true,
         .describe = [](Caller&, const Json& a) -> TR<Described> { return ret(std::format("save prompt \"{}\"", s_of(a["title"])), std::nullopt); },
         .feature = "chatx"});
    add(v, "project_list", "memory", "List projects", "List your projects (name, description, number of conversations).", PAGE(), {},
        [](Caller& c, const Json& args) -> TR<Out> {
            TRY(r, call_route(c, "GET", "/api/workspace/projects"));
            Json rows = Json::array();
            for (const auto& p : r["projects"].items())
                rows.push_back(obj({{"id", p["id"]}, {"name", p["name"]}, {"description", short_text(Json(s_of(p["description"])), 160)}}));
            return value(page(rows, args));
        },
        {.feature = "workspace"});
    add(v, "project_create", "memory", "Create a project", "Create a project (a group of conversations with shared instructions).",
        obj({{"name", S(80)}, {"description", S(500)}, {"instructions", S(8000)}}), {"name"},
        [](Caller& c, const Json& args) -> TR<Out> {
            TRY(p, call_route(c, "POST", "/api/workspace/projects", pick(args, {"name", "description", "instructions"})));
            return value(obj({{"project", p["id"]}}), p["id"].is_null() ? std::nullopt : std::optional<std::string>(py_str(p["id"])));
        },
        {.mutating = true,
         .describe = [](Caller&, const Json& a) -> TR<Described> { return ret(std::format("create project \"{}\"", s_of(a["name"])), std::nullopt); },
         .feature = "workspace"});
    add(v, "project_update", "memory", "Change a project", "Change a project's name, description or instructions.",
        obj({{"project", ID()}, {"name", S(80)}, {"description", S(500)}, {"instructions", S(8000)}}), {"project"},
        [](Caller& c, const Json& args) -> TR<Out> {
            Json body = pick(args, {"name", "description", "instructions"});
            TRY(p, call_route(c, "PUT", "/api/workspace/projects/" + s_of(args["project"]), body));
            std::vector<std::string> ks;
            for (const auto& [k, x] : body.members()) ks.push_back(k);
            std::ranges::sort(ks);
            Json keys = Json::array();
            for (auto& k : ks) keys.push_back(k);
            return value(obj({{"project", p["id"]}, {"updated", keys}}), s_of(args["project"]));
        },
        {.mutating = true,
         .describe = [](Caller&, const Json& a) -> TR<Described> {
             return ret(std::format("change project {}: {}", s_of(a["project"]), diff_text(Json::object(), without(a, "project"))), s_of(a["project"]));
         },
         .feature = "workspace"});

    // ---- app
    static constexpr std::string_view kSafe[] = {"theme", "default_model", "permission_mode", "temperature", "top_p", "max_tokens",
                                                 "reasoning", "auto_compact", "preload_on_open", "tools_enabled", "subagents_enabled", "max_steps"};
    add(v, "settings_get", "app", "Read settings", "Read your Astrala preferences (theme, default model, default permission mode...).", Json::object(),
        {},
        [](Caller& c, const Json&) -> TR<Out> {
            TRY(st, call_route(c, "GET", "/api/settings"));
            Json out = Json::object();
            for (auto k : kSafe)
                if (st.contains(k)) out.set(k, st[k]);
            return value(out);
        });
    add(v, "settings_set", "app", "Change preferences",
        "Change a few harmless preferences: theme, default model, and the default permission mode (Ask or Plan only).",
        obj({{"theme", S(10, {}, enum_of({"auto", "light", "dark"}))}, {"default_model", S(200)}, {"permission_mode", S(10, {}, enum_of({"ask", "plan"}))}}), {},
        [](Caller& c, const Json& args) -> TR<Out> {
            if (args.size() == 0) return refused("Nothing to change.");
            if (args["default_model"].truthy()) {
                auto models = c.svc->models().list_models(false, c.stop);
                bool hit = false;
                if (models)
                    for (const auto& m : (models->is_array() ? *models : (*models)["models"]).items()) hit = hit || m["id"] == args["default_model"];
                if (!hit) return failed("Unknown model. Use astrala_model_list.");
            }
            TRY(st, call_route(c, "PUT", "/api/settings", args));
            Json out = Json::object();
            for (const auto& [k, x] : args.members()) out.set(k, st[k]);
            return value(out);
        },
        {.mutating = true,
         .describe = [](Caller& c, const Json& args) -> TR<Described> {
             TRY(st, call_route(c, "GET", "/api/settings"));
             Json old = Json::object();
             for (const auto& [k, x] : args.members()) old.set(k, st[k]);
             return ret("change settings: " + diff_text(old, args), std::nullopt);
         }});
    add(v, "usage", "app", "Usage and quota", "Your token use today and your daily quota (if any).", Json::object(), {},
        [](Caller& c, const Json&) -> TR<Out> {
            auto used = feat_providers::usage_tokens_used(c.svc->db(), c.p.id, c.svc->clock().now());
            Json out = obj({{"tokens_today", used ? Json(*used) : Json(0)}});
            if (c.server()) {
                const Json q = c.svc->auth().quotas_for(c.p);
                Json qq = Json::object();
                for (std::string_view k : {"tokens_day", "requests_minute", "requests_day"})
                    if (!q[k].is_null()) qq.set(k, q[k]);
                out.set("quota", qq);
            }
            return value(out);
        });
    add(v, "status", "app", "Astrala status", "Health of this Astrala: version, mode, default model, loaded models.", Json::object(), {},
        [](Caller& c, const Json&) -> TR<Out> {
            TRY(st, call_route(c, "GET", "/api/status"));
            Json out = pick(st, {"app", "version", "mode", "default_model", "retention_days"}, false);
            Json loaded = Json::array();
            std::size_t i = 0;
            for (const auto& x : st["loaded"].items())
                if (i++ < 20) loaded.push_back(x["model"]);
            out.set("loaded", loaded);
            return value(out);
        });
    add(v, "tools_list", "app", "List tools",
        "List the tools agents can use (names, on/off) and, for administrators, the connected MCP servers (names and states).", PAGE(), {},
        [](Caller& c, const Json& args) -> TR<Out> {
            TRY(r, call_route(c, "GET", "/api/tools"));
            Json rows = Json::array();
            for (const auto& t : r["tools"].items())
                rows.push_back(obj({{"name", t["name"]}, {"enabled", t["enabled"]}, {"asks", t["needs_approval"]}, {"writes", !t["read_only"].truthy()}}));
            Json out = page(rows, args, 50);
            if (c.admin()) {
                if (auto m = call_route(c, "GET", "/api/mcp")) {
                    Json servers = Json::array();
                    std::size_t i = 0;
                    for (const auto& s : (*m)["servers"].items())
                        if (i++ < 50) servers.push_back(obj({{"name", s["name"]}, {"status", s["status"]}}));
                    out.set("mcp_servers", servers);
                }
            }
            return value(out);
        });
    add(v, "help", "app", "What can I do", "List the management tools you can use here, by area.", Json::object(), {},
        [](Caller& c, const Json&) -> TR<Out> {
            Json out = Json::object();
            for (const auto& t : catalogue()) {
                if (!gate(c, t)) continue;
                const std::string label(area_label(t.area));
                Json list = out[label].is_array() ? out[label] : Json::array();
                list.push_back(t.name + (t.mutating ? " (asks)" : "") + (t.always_ask ? " (always asks)" : ""));
                out.set(label, list);
            }
            return value(out);
        });

    // ---- create
    add(v, "image_generate", "create", "Generate an image",
        "Make one image from a text prompt with this machine's image model. Returns the job; when it finishes quickly, the gallery "
        "item id and its URL (else call astrala_create_job_status).",
        obj({{"prompt", S(4000)}, {"size", S(12, "WIDTHxHEIGHT, e.g. 1024x1024 (default: the model's).")}, {"steps", I(1, 100)},
             {"seed", I(-1, 2147483647, "-1 = random.")}, {"model", S(200, "Model id from astrala_create_models.")}}),
        {"prompt"},
        [](Caller& c, const Json& args) -> TR<Out> {
            Json body = pick(args, {"prompt", "size", "steps", "seed", "model"});
            body.set("n", 1);
            return start_gen(c, "image", body);
        },
        {.mutating = true, .describe = d_gen("an image", "prompt"), .feature = "imagegen"});
    add(v, "music_generate", "create", "Generate music",
        "Make a piece of music from a description (style, instruments, mood, tempo), with optional lyrics. Returns the job; when "
        "done, the audio item id and its URL.",
        obj({{"caption", S(1000)}, {"lyrics", S(4000)}, {"seconds", obj({{"type", "number"}, {"minimum", 5}, {"maximum", 600}})},
             {"model", S(80, "Music model id from astrala_create_models.")}}),
        {"caption"},
        [](Caller& c, const Json& args) -> TR<Out> {
            Json body = merge({obj({{"kind", "music"}}), pick(args, {"caption", "lyrics", "model"})});
            if (args.contains("seconds")) body.set("duration", args["seconds"]);
            return start_gen(c, "music", body);
        },
        {.mutating = true, .describe = d_gen("music", "caption"), .feature = "audiogen"});
    add(v, "video_generate", "create", "Generate a video",
        "Make a short video clip from a text prompt (text to video only). Slow: returns the job id at once; call "
        "astrala_create_job_status to follow it.",
        obj({{"prompt", S(2000)}, {"frames", I(5, 121)}, {"size", S(12, "WIDTHxHEIGHT, e.g. 832x480.")}, {"seed", I(-1, 2147483647)},
             {"model", S(80, "Video model id from astrala_create_models.")}}),
        {"prompt"},
        [](Caller& c, const Json& args) -> TR<Out> { return start_gen(c, "video", pick(args, {"prompt", "frames", "size", "seed", "model"})); },
        {.mutating = true, .describe = d_gen("a video", "prompt"), .feature = "videogen"});
    const Json KIND = S(10, "What kind: image, music or video.", enum_of({"image", "music", "video"}));
    const Json JOB = S(64, "Job id returned by a generate tool.");
    add(v, "create_job_status", "create", "Read a generation job",
        "Phase, percent and, when done, the result ids and URLs of one of your generation jobs.", obj({{"kind", KIND}, {"job", JOB}}), {"kind", "job"},
        [](Caller& c, const Json& args) -> TR<Out> {
            const std::string kind = s_of(args["kind"]);
            CHECK_OK(gen_loaded(c, kind));
            TRY(jid, rid(args["job"]));
            TRY(j, call_route(c, "GET", std::string(gen_of(kind).jobs) + "/" + jid));
            return value(job_view(kind, j), s_of(args["job"]));
        });
    add(v, "create_job_cancel", "create", "Cancel a generation job", "Stop one of your queued or running generation jobs.",
        obj({{"kind", KIND}, {"job", JOB}}), {"kind", "job"},
        [](Caller& c, const Json& args) -> TR<Out> {
            const std::string kind = s_of(args["kind"]);
            CHECK_OK(gen_loaded(c, kind));
            TRY(jid, rid(args["job"]));
            CHECK_OK(call_route(c, "POST", std::string(gen_of(kind).jobs) + "/" + jid + "/cancel"));
            return value(obj({{"cancelled", args["job"]}}), s_of(args["job"]));
        },
        {.mutating = true,
         .describe = [](Caller&, const Json& a) -> TR<Described> {
             return ret(std::format("cancel {} job {}", s_of(a["kind"]), s_of(a["job"])), s_of(a["job"]));
         }});
    add(v, "create_list", "create", "List my creations", "Your recent results of one kind, newest first: id, prompt or title, URL, created.",
        merge({obj({{"kind", KIND}}), PAGE()}), {"kind"},
        [](Caller& c, const Json& args) -> TR<Out> {
            const std::string kind = s_of(args["kind"]);
            CHECK_OK(gen_loaded(c, kind));
            const Gen& g = gen_of(kind);
            const std::int64_t off = arg_int(args, "offset", 0), lim = arg_int(args, "limit", 20);
            std::vector<std::string> subs;
            const bool merged = kind == "music";
            if (merged) subs = {"music", "song"};
            else subs = {std::string()};
            std::vector<Json> rows;
            std::int64_t total = 0;
            for (const auto& sub : subs) {
                Json q = merged ? obj({{"offset", 0}, {"limit", off + lim}}) : obj({{"offset", off}, {"limit", lim}});
                if (!sub.empty()) q.set("kind", sub);
                TRY(r, call_route(c, "GET", std::string(g.results), Json(), q));
                for (const auto& x : r[g.key].items()) rows.push_back(x);
                total += (r["total"].is_int() && !r["total"].is_bool()) ? r["total"].int_or(0) : static_cast<std::int64_t>(r[g.key].size());
            }
            if (merged) {
                std::ranges::stable_sort(rows, [](const Json& a, const Json& b) {
                    return (a["created"].truthy() ? a["created"].double_or(0) : 0.0) > (b["created"].truthy() ? b["created"].double_or(0) : 0.0);
                });
                std::vector<Json> cut;
                for (std::int64_t i = off; i < static_cast<std::int64_t>(rows.size()) && i < off + lim; ++i) cut.push_back(rows[static_cast<std::size_t>(i)]);
                rows = std::move(cut);
            }
            Json items = Json::array();
            for (std::size_t i = 0; i < rows.size() && std::cmp_less(i, lim); ++i) {
                const Json& x = rows[i];
                const Json& t = x["title"].truthy() ? x["title"] : (x["prompt"].truthy() ? x["prompt"] : x["text"]);
                Json it = obj({{"id", x["id"]}, {"title", short_text(Json(t.truthy() ? s_of(t) : std::string()), 160)},
                               {"url", x["url"].truthy() ? x["url"] : x["preview"]}, {"created", x["created"]}});
                items.push_back(it);
            }
            const auto n = static_cast<std::int64_t>(items.size());
            return text(dump(obj({{"total", total}, {"offset", off}, {"items", items}, {"more", off + n < total}}), true));
        });
    add(v, "create_models", "create", "Which generators are ready",
        "Which generators (image, music, video) and models are ready on this machine, and which need setup by an "
        "administrator (setup is not done through tools).",
        Json::object(), {},
        [](Caller& c, const Json&) -> TR<Out> {
            auto st = state_of(*c.svc);
            auto loaded = [&](std::string_view f) { return st && st->feature_loaded && st->feature_loaded(f); };
            const std::string setup = "Not ready: an administrator can set it up on the Create page.";
            auto status = [&](const std::string& path) -> std::optional<Json> {
                auto r = call_route(c, "GET", path);
                if (!r || !r->truthy()) return std::nullopt;
                return *r;
            };
            Json out = Json::object();
            if (loaded("imagegen")) {
                if (auto s = status("/api/imagegen/status")) {
                    Json ms = ready_models((*s)["models"], {"id", "label", "ready"});
                    bool any = false;
                    for (const auto& m : ms.items()) any = any || m["ready"].truthy();
                    const Json& eng = (*s)["engine"];
                    const bool ready = any && (eng.contains("installed") ? eng["installed"].truthy() : true);
                    Json o = obj({{"ready", ready}, {"default", (*s)["default"]}, {"models", ms}});
                    if (!ready) o.set("note", setup);
                    out.set("image", o);
                }
            }
            if (loaded("audiogen")) {
                if (auto s = status("/api/audiogen/status")) {
                    Json rows = Json::array();
                    for (const auto& m : (*s)["models"].items())
                        if (m["kind"] == Json("music")) rows.push_back(m);
                    Json ms = ready_models(rows, {"id", "label", "ready", "lyrics", "default_duration", "max_duration"});
                    bool ready = false;
                    for (const auto& m : ms.items()) ready = ready || m["ready"].truthy();
                    Json o = obj({{"ready", ready}, {"models", ms}});
                    if (!ready) o.set("note", setup);
                    out.set("music", o);
                }
            }
            if (loaded("videogen")) {
                if (auto s = status("/api/videogen/status")) {
                    const bool ready = (*s)["available"].truthy();
                    Json o = obj({{"ready", ready}, {"default", (*s)["default"]}, {"models", ready_models((*s)["models"], {"id", "label", "ready"})}});
                    if (!ready) o.set("note", setup);
                    out.set("video", o);
                }
            }
            return value(out);
        });
    return v;
}

}   // namespace

const std::vector<Tool>& catalogue() {
    static const std::vector<Tool> tools = build();
    return tools;
}
const Tool* find_tool(std::string_view name) noexcept {
    for (const auto& t : catalogue())
        if (t.name == name) return &t;
    return nullptr;
}

}   // namespace astrala::feat_selftools
