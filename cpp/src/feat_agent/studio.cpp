// Stored agents, topics, custom-tool definitions. Matches astrala/studio.py (normalize, _clean_settings,
// _clean_topic, sanitize_import, Studio, match_topic, render, render_args), astrala/customtools.py (validate,
// schema_for, result_text, TEMPLATE, TEMPLATE_SCHEMA, RESERVED), astrala/store.py (valid_id, set_subagents) and
// astrala/db.py import_agent_files.
#include <algorithm>
#include <ctime>
#include <filesystem>
#include <format>
#include <fstream>
#include <set>

#include "astrala/helperkit/customtool.hpp"
#include "astrala/base/ids.hpp"
#include "astrala/base/text.hpp"
#include "astrala/db/database.hpp"
#include "astrala/feat_agent/studio.hpp"
#include "astrala/feat_agent/tools.hpp"
#include "astrala/feat_providers/modelinfo.hpp"   // is_reasoning_setting (header only)
#include "astrala/textlib/regex.hpp"
#include "internal.hpp"
#include "service.hpp"

namespace astrala::feat_agent {
using detail::cp_head;
using detail::py_str;
using detail::py_strip;

namespace {

constexpr std::string_view kSettingKeys[] = {"temperature", "top_p", "top_k", "max_tokens", "reasoning", "max_steps"};
constexpr std::string_view kStepTypes[] = {"say", "ask", "tool", "model"};
constexpr std::string_view kFiller[] = {"a", "an", "the", "to", "of", "for", "my", "me", "i", "is", "are", "do", "does",
                                        "can", "could", "would", "please", "you", "your", "how", "what", "and", "or",
                                        "in", "on", "it", "this", "that"};
constexpr std::size_t kMaxSubagents = 64;

std::string hex12() { return ids::uuid4_hex().substr(0, 12); }

std::string sval(const Json& v, std::string_view fallback = "") {
    return v.truthy() ? py_str(v) : std::string(fallback);
}

const textlib::Regex& rx(std::string_view pattern, unsigned flags = 0) {
    // Patterns are constants of this file; compiled once per pattern text.
    static std::mutex mu;
    static std::vector<std::pair<std::string, std::unique_ptr<textlib::Regex>>> cache;
    std::scoped_lock lock(mu);
    const std::string key = std::string(pattern) + "/" + std::to_string(flags);
    for (auto& [k, r] : cache) {
        if (k == key) return *r;
    }
    auto c = textlib::Regex::compile(pattern, {flags});
    cache.emplace_back(key, std::make_unique<textlib::Regex>(std::move(*c)));
    return *cache.back().second;
}

Json clean_settings(const Json& raw) {
    Json out = Json::object();
    if (!raw.is_object()) return out;
    for (auto k : kSettingKeys) {
        const Json& v = raw[k];
        if (v.is_null() || (v.is_string() && v.str().empty())) continue;
        if (k == "reasoning") {
            if (v.is_string() && feat_providers::is_reasoning_setting(v.str()))
                out.set(k, v);
        } else if (k == "top_k" || k == "max_tokens" || k == "max_steps") {
            if (auto i = detail::py_int(v)) out.set(k, *i);
        } else if (v.is_number() || v.is_bool()) {
            out.set(k, v.double_or(v.bool_or(false) ? 1.0 : 0.0));
        } else if (v.is_string()) {
            if (auto d = text::parse_double(text::trim(v.str()))) out.set(k, *d);
        }
    }
    return out;
}

Json str_list(const Json& v) {
    if (!v.is_array()) return Json();
    Json out = Json::array();
    for (const auto& x : v.items()) out.push_back(py_str(x));
    return out;
}

Json default_normalize_kb(const Json& kb) {
    Json out = kb.is_object() ? kb : Json::object();
    out.set("id", sval(kb["id"], hex12()));
    out.set("name", std::string(cp_head(sval(kb["name"], "Knowledge base"), 80)));
    std::int64_t top_k = 5;
    if (auto i = detail::py_int(kb["top_k"]); i && *i != 0) top_k = *i;
    out.set("top_k", std::clamp<std::int64_t>(top_k, 1, 20));
    if (!out.contains("embedded_with")) out.set("embedded_with", Json());
    return out;
}

Json default_clean_flows(const Json& raw) {
    Json out = Json::array();
    if (!raw.is_array()) return out;
    for (const auto& f : raw.items()) {
        if (f.is_object()) out.push_back(f);
    }
    return out;
}

std::string norm_text(std::string_view text) {
    std::string low = text::to_lower_ascii(text);
    std::string a = rx(R"([^\w\s])").sub(" ", low).value_or(low);
    std::string b = rx(R"(\s+)").sub(" ", a).value_or(a);
    return std::string(py_strip(b));
}

}   // namespace

bool valid_id(std::string_view id) noexcept {
    if (id.empty() || id.size() > 64) return false;
    return std::ranges::all_of(id, [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
    });
}

const Json& studio_icons() {
    static const Json v(Json::Array{"smart_toy", "support_agent", "code", "science", "travel_explore", "school", "edit_note",
                                    "analytics", "terminal", "psychology", "auto_awesome", "menu_book", "bug_report",
                                    "translate", "rocket_launch", "public"});
    return v;
}
const Json& studio_colors() {
    static const Json v(Json::Array{"#6f5bd7", "#0b8f87", "#c2571a", "#b3306b", "#2f6fd6", "#5b7a1e", "#8a5a00", "#6b6f7b"});
    return v;
}
std::string_view custom_tool_template() noexcept {
    // JavaScript since the no-Python move (helperkit/customtool.hpp): one object argument, a JSON-representable result.
    return "function run(args) {\n"
           "  // Return the text repeated. Replace this with your own logic.\n"
           "  // Arguments arrive as one object matching the JSON schema (args.text, args.times).\n"
           "  // Return a string, or anything JSON can represent. console.log output goes to the tool log;\n"
           "  // http.get(url) / http.post(url, body) reach public web addresses.\n"
           "  return Array(args.times || 1).fill(args.text).join(\" \");\n"
           "}\n";
}
const Json& custom_tool_template_schema() {
    static const Json v = Json::object(
        {{"type", "object"},
         {"properties", Json::object({{"text", Json::object({{"type", "string"}, {"description", "Text to repeat."}})},
                                      {"times", Json::object({{"type", "integer"}, {"description", "How many times (default 1)."}})}})},
         {"required", Json(Json::Array{"text"})}});
    return v;
}

Result<Json> validate_custom_tool(const Json& tool, const std::vector<std::string>& existing, CustomToolRunner* checker) {
    const std::string name(py_strip(sval(tool["name"])));
    if (!rx(R"(^[A-Za-z_][A-Za-z0-9_]{0,47}$)").fullmatch(name).value_or(std::nullopt))
        return fail("invalid", "Tool name '" + name + "' must start with a letter and use only letters, digits and underscores.", 400);
    static const std::set<std::string, std::less<>> reserved = [] {
        std::set<std::string, std::less<>> s{"todo_write", "delegate", "knowledge_search"};
        for (const auto& [n, t] : builtin_tools()) s.insert(n);
        return s;
    }();
    if (reserved.contains(name)) return fail("invalid", "'" + name + "' is the name of a built-in tool; pick another.", 400);
    if (std::ranges::find(existing, name) != existing.end()) return fail("invalid", "Two custom tools are named '" + name + "'.", 400);
    Json params = tool["parameters"];
    if (params.is_string()) {
        auto p = Json::parse(params.str().empty() ? std::string_view("{}") : std::string_view(params.str()));
        if (!p) return fail("invalid", name + ": the parameter schema is not valid JSON (" + p.error().message + ").", 400);
        params = std::move(*p);
    }
    if (!params.truthy()) params = Json::object({{"type", "object"}, {"properties", Json::object()}});
    if (!params.is_object() || params["type"] != Json("object"))
        return fail("invalid", name + ": the parameter schema must be a JSON schema of type 'object'.", 400);
    const std::string code = sval(tool["code"]);
    if (checker != nullptr) {
        if (auto why = checker->syntax_problem(code)) return fail("invalid", name + ": " + *why, 400);
    }
    if (helperkit::customtool::looks_like_python(code))
        return fail("invalid", name + ": " + std::string(helperkit::customtool::kPythonToolMessage), 400);
    if (!helperkit::customtool::defines_run(code))
        return fail("invalid", name + ": the code must define function run(args).", 400);
    std::int64_t timeout = kCustomToolDefaultTimeout;
    if (tool["timeout"].truthy()) {
        auto t = detail::py_int(tool["timeout"]);
        timeout = t ? std::clamp<std::int64_t>(*t, 1, kCustomToolMaxTimeout) : kCustomToolDefaultTimeout;
    }
    return Json::object({{"name", name},
                         {"description", std::string(cp_head(sval(tool["description"]), 2000))},
                         {"parameters", params},
                         {"code", code},
                         {"timeout", timeout},
                         {"needs_approval", tool.contains("needs_approval") ? tool["needs_approval"].truthy() : true},
                         {"enabled", tool.contains("enabled") ? tool["enabled"].truthy() : true},
                         {"trusted", tool.contains("trusted") ? tool["trusted"].truthy() : true}});
}

Json custom_tool_schema(const Json& tool) {
    Json params = tool["parameters"].truthy() ? tool["parameters"] : Json::object({{"type", "object"}, {"properties", Json::object()}});
    return Json::object({{"type", "function"},
                         {"function", Json::object({{"name", tool["name"]},
                                                    {"description", tool["description"].truthy() ? tool["description"] : tool["name"]},
                                                    {"parameters", params}})}});
}

std::pair<std::string, bool> custom_tool_result_text(const Json& res) {
    const std::string out_s(py_strip(res["stdout"].string_or("")));
    if (res["ok"].truthy()) {
        const Json& v = res["result"];
        std::string text = v.is_string() ? v.str() : python_json_dumps(v, {.ensure_ascii = false, .indent = 1});
        if (!out_s.empty()) text += "\n\n[printed output]\n" + out_s;
        return {clip(text.empty() ? std::string("[no result]") : text, kMaxResultChars), false};
    }
    std::string text = res["error"].truthy() ? py_str(res["error"]) : std::string("The tool failed.");
    if (res["traceback"].truthy()) text += "\n" + std::string(detail::cp_tail(py_str(res["traceback"]), 1500));
    if (!out_s.empty()) text += "\n[printed output]\n" + std::string(detail::cp_tail(out_s, 1500));
    // Clipped like a result: a huge error message (a tool may throw megabytes) must not overflow the model's context,
    // which would break this chat for every later turn too (the result is kept in its history).
    return {clip(text, kMaxResultChars), true};
}

Json clean_topic(const Json& t) {
    Json steps = Json::array();
    for (const auto& s : t["steps"].items()) {
        if (!s.is_object()) continue;
        const std::string type = s["type"].is_string() ? s["type"].str() : std::string();
        if (std::ranges::find(kStepTypes, type) == std::end(kStepTypes)) continue;
        const std::string var_raw = sval(s["var"]);
        const std::string var = rx(R"(\W+)").sub("_", var_raw).value_or(std::string());
        Json step = Json::object({{"type", type}, {"text", std::string(cp_head(sval(s["text"]), 8000))},
                                  {"var", std::string(cp_head(var, 40))}});
        if (type == "tool") {
            step.set("tool", std::string(cp_head(sval(s["tool"]), 120)));
            Json args = s["args"];
            if (args.is_string()) {
                auto p = Json::parse(args.str().empty() ? std::string_view("{}") : std::string_view(args.str()));
                args = p ? std::move(*p) : Json::object();
            }
            step.set("args", args.is_object() ? args : Json::object());
        }
        steps.push_back(std::move(step));
    }
    Json triggers = Json::array();
    for (const auto& x : t["triggers"].items()) {
        const std::string s(py_strip(py_str(x)));
        if (!s.empty() && triggers.size() < 40) triggers.push_back(std::string(cp_head(s, 200)));
    }
    const std::string regex(cp_head(sval(t["regex"]), 300));
    return Json::object({{"id", sval(t["id"], ids::uuid4_hex().substr(0, 10))},
                         {"name", std::string(cp_head(sval(t["name"], "Topic"), 80))},
                         {"enabled", t.contains("enabled") ? t["enabled"].truthy() : true},
                         {"triggers", std::move(triggers)},
                         {"regex", textlib::regex_problem(regex) ? std::string() : regex},
                         {"kind", t["kind"] == Json("script") ? "script" : "instructions"},
                         {"instructions", std::string(cp_head(sval(t["instructions"]), 20000))},
                         {"steps", std::move(steps)}});
}

Result<Json> normalize_agent(const Json& agent, bool keep_id, double now, const AgentNormalizers& norms,
                             CustomToolRunner* checker) {
    Json tools = Json::array();
    std::vector<std::string> existing;
    for (const auto& t : agent["custom_tools"].items()) {
        auto clean = validate_custom_tool(t.is_object() ? t : Json::object(), existing, checker);
        if (!clean) return std::unexpected(clean.error());
        existing.push_back((*clean)["name"].str());
        tools.push_back(std::move(*clean));
    }
    const std::string id_in = py_str(agent["id"].truthy() ? agent["id"] : Json(""));
    const std::string color = sval(agent["color"]);
    const bool color_ok = rx(R"(^#[0-9a-fA-F]{6}$)").search(color).value_or(std::nullopt).has_value() &&
                          !color.ends_with("\n");
    const std::string pm = agent["permission_mode"].is_string() ? agent["permission_mode"].str() : std::string();
    Json topics = Json::array();
    for (const auto& t : agent["topics"].items()) {
        if (t.is_object()) topics.push_back(clean_topic(t));
    }
    Json knowledge = Json::array();
    for (const auto& k : agent["knowledge"].items()) {
        if (!k.is_object()) continue;
        knowledge.push_back(norms.normalize_kb ? norms.normalize_kb(k) : default_normalize_kb(k));
    }
    const std::string kb_mode = agent["kb_mode"].is_string() ? agent["kb_mode"].str() : std::string();
    Json starters = Json::array();
    for (const auto& s : agent["starters"].items()) {
        const std::string v(py_strip(py_str(s)));
        if (!v.empty() && starters.size() < 8) starters.push_back(std::string(cp_head(v, 300)));
    }
    const Json& rd = agent["retention_days"];
    const bool rd_ok = rd.is_int() && (rd.int_or(-1) == 7 || rd.int_or(-1) == 28 || rd.int_or(-1) == 90 || rd.int_or(-1) == 0);
    // flows.clean_flows when the flows package is in the build; Python's TypeError on a hostile shape is a 500 there
    // (the normalizer answers null), and nothing is stored.
    Json flows = norms.clean_flows ? norms.clean_flows(agent["flows"]) : default_clean_flows(agent["flows"]);
    if (!flows.is_array()) return std::unexpected(Error{"internal", "Internal Server Error", 500});
    std::string name(py_strip(sval(agent["name"], "New agent")));
    name = std::string(cp_head(name, 60));
    if (name.empty()) name = "New agent";
    return Json::object({
        {"id", keep_id && valid_id(id_in) ? id_in : hex12()},
        {"name", name},
        {"icon", std::string(cp_head(sval(agent["icon"], "smart_toy"), 40))},
        {"color", color_ok ? agent["color"] : studio_colors()[0]},
        {"description", std::string(cp_head(sval(agent["description"]), 500))},
        {"instructions", std::string(cp_head(sval(agent["instructions"]), 60000))},
        {"model", sval(agent["model"])},
        {"settings", clean_settings(agent["settings"])},
        {"permission_mode", (pm == "ask" || pm == "auto" || pm == "plan") ? pm : std::string("ask")},
        {"tools_enabled", agent.contains("tools_enabled") ? agent["tools_enabled"].truthy() : true},
        {"tools", str_list(agent["tools"])},
        {"subagents", str_list(agent["subagents"])},
        {"custom_tools", std::move(tools)},
        {"topics", std::move(topics)},
        {"flows", std::move(flows)},
        {"knowledge", std::move(knowledge)},
        {"kb_mode", (kb_mode == "auto" || kb_mode == "tool" || kb_mode == "both") ? kb_mode : std::string("auto")},
        {"starters", std::move(starters)},
        {"cwd", sval(agent["cwd"])},
        {"retention_days", rd_ok ? rd : Json()},
        {"created", agent["created"].truthy() ? agent["created"] : Json(now)},
        {"updated", now},
    });
}

std::vector<std::string> sanitize_import(Json& data) {
    std::vector<std::string> notes;
    if (data["tools"].is_array()) {
        Json kept = Json::array();
        for (const auto& t : data["tools"].items()) {
            if (t.is_string() && !t.str().starts_with("astrala_")) kept.push_back(t);
        }
        if (kept.size() != data["tools"].size()) notes.emplace_back("Management tools were left out; switch them on in the Tools tab.");
        data.set("tools", std::move(kept));
    }
    const Json& vis = data["visibility"];
    if (!(vis.is_null() || vis == Json("private"))) notes.emplace_back("The agent is private to you; share it again if you want to.");
    data.set("visibility", "private");
    if (data["cwd"].truthy()) notes.emplace_back("The working folder in the file was left out.");
    data.set("cwd", "");
    data.erase("host_tools");
    return notes;
}

Json match_topic(const Json& topics, std::string_view text) {
    const std::string norm = norm_text(text);
    std::set<std::string, std::less<>> words;
    for (auto w : text::split_whitespace(norm)) words.emplace(w);
    double best_score = 0;
    const Json* best = nullptr;
    std::string best_trigger;
    const std::string_view capped = detail::cp_head(text, kMatchTextChars);
    for (const auto& t : topics.items()) {
        if (!t.is_object() || (t.contains("enabled") && !t["enabled"].truthy())) continue;
        if (t["regex"].truthy() && t["regex"].is_string()) {
            const std::string& pat = t["regex"].str();
            if (!textlib::regex_problem(pat)) {
                auto r = textlib::Regex::compile(pat, {textlib::kIgnoreCase});
                if (r) {
                    auto m = r->search(capped, 0, textlib::Match::npos, textlib::MatchLimits{20'000'000});
                    if (m && m->has_value()) {
                        if (best == nullptr || 2.0 > best_score) {
                            best_score = 2.0;
                            best = &t;
                            best_trigger = "/" + pat + "/";
                        }
                        continue;
                    }
                }
            }
        }
        for (const auto& phrase : t["triggers"].items()) {
            const std::string p = norm_text(py_str(phrase));
            if (p.empty()) continue;
            double score = 0;
            if (norm.find(p) != std::string::npos) {
                score = 1.0 + static_cast<double>(detail::cp_len(p)) / 1000;
            } else {
                std::vector<std::string_view> key;
                auto all = text::split_whitespace(p);
                for (auto w : all) {
                    if (std::ranges::find(kFiller, w) == std::end(kFiller)) key.push_back(w);
                }
                if (key.empty()) key = all;
                if (key.size() >= 2 && std::ranges::all_of(key, [&](std::string_view w) { return words.contains(w); }))
                    score = 0.8 + static_cast<double>(key.size()) / 1000;
            }
            if (score > 0 && (best == nullptr || score > best_score)) {
                best_score = score;
                best = &t;
                best_trigger = py_str(phrase);
            }
        }
    }
    if (best == nullptr) return Json();
    return Json::object({{"topic", *best}, {"trigger", best_trigger}});
}

std::string render_template(std::string_view tmpl, const Json& variables) {
    auto r = rx(R"(\{\{\s*(\w+)\s*\}\})").sub(
        [&](const textlib::Match& m) {
            const Json& v = variables[m.group(1).value_or("")];
            return v.is_null() && !variables.contains(m.group(1).value_or("")) ? std::string() : py_str(v);
        },
        tmpl);
    return r ? *r : std::string(tmpl);
}

Json render_args(const Json& args, const Json& variables) {
    if (args.is_string()) return render_template(args.str(), variables);
    if (args.is_object()) {
        Json out = Json::object();
        for (const auto& [k, v] : args.members()) out.set(k, render_args(v, variables));
        return out;
    }
    if (args.is_array()) {
        Json out = Json::array();
        for (const auto& v : args.items()) out.push_back(render_args(v, variables));
        return out;
    }
    return args.is_null() ? Json::object() : args;
}

const Json& default_subagents() {
    static const Json v(Json::Array{
        Json::object({{"id", "explorer"}, {"name", "explorer"}, {"enabled", true}, {"model", ""},
                      {"description", "Read-only codebase and file explorer. Use it to locate files, read code and report findings without changing anything."},
                      {"system_prompt", "You are a fast, read-only explorer. Use the search and read tools to answer the task you were given. "
                                        "Never modify anything. Finish with a short report: what you found, with file paths and line numbers."},
                      {"tools", Json(Json::Array{"read_file", "list_directory", "glob", "grep"})}}),
        Json::object({{"id", "coder"}, {"name", "coder"}, {"enabled", true}, {"model", ""},
                      {"description", "Implements a well-defined coding task: edits files, runs commands and tests, then reports what changed."},
                      {"system_prompt", "You are a careful software engineer. Read the relevant files before editing, make the smallest change that "
                                        "solves the task, and run it or its tests when you can. Finish with a summary of the files you changed and "
                                        "anything that still fails."},
                      {"tools", Json(Json::Array{"read_file", "write_file", "edit_file", "list_directory", "glob", "grep", "run_command", "todo_write"})}}),
        Json::object({{"id", "researcher"}, {"name", "researcher"}, {"enabled", true}, {"model", ""},
                      {"description", "Web researcher. Searches the web, reads pages and returns a sourced summary."},
                      {"system_prompt", "You are a web researcher. Search, open the most relevant pages, and cross-check claims. "
                                        "Finish with a concise summary and a list of the URLs you relied on. Say so when sources disagree or are thin."},
                      {"tools", Json(Json::Array{"web_search", "web_fetch", "read_file"})}}),
    });
    return v;
}

Json clean_subagents(const Json& items) {
    Json out = Json::array();
    std::set<std::string> seen;
    for (const auto& it : items.items()) {
        if (!it.is_object() || out.size() >= kMaxSubagents) continue;
        std::string low = text::to_lower_ascii(sval(it["name"]));
        std::string name = rx(R"([^a-z0-9_-]+)").sub("-", low).value_or(std::string());
        name = std::string(text::trim_chars(name, "-"));
        name = std::string(cp_head(name, 40));
        if (name.empty() || seen.contains(name)) continue;
        seen.insert(name);
        Json tools;
        if (!it["tools"].is_null()) {
            tools = Json::array();
            for (const auto& t : it["tools"].items()) tools.push_back(py_str(t));
        }
        out.push_back(Json::object({{"id", name}, {"name", name},
                                    {"enabled", it.contains("enabled") ? it["enabled"].truthy() : true},
                                    {"description", std::string(cp_head(sval(it["description"]), 2000))},
                                    {"system_prompt", std::string(cp_head(sval(it["system_prompt"]), 20000))},
                                    {"tools", std::move(tools)},
                                    {"model", sval(it["model"])}}));
    }
    return out;
}

// ------------------------------------------------------------------------------------------------- StudioStore

StudioStore::StudioStore(app::Services& svc, db::Database& db) : svc_(&svc), db_(&db) {}

AgentNormalizers StudioStore::normalizers() const {
    if (auto n = svc_->find<AgentNormalizers>()) return *n;
    return default_normalizers(*svc_).value_or(AgentNormalizers{});
}

CustomToolRunner* StudioStore::checker() const {
    if (auto r = svc_->find<CustomToolRunner>()) {
        std::scoped_lock lock(checker_mu_);
        provided_checker_ = std::move(r);   // kept alive while in use
        return provided_checker_.get();
    }
    std::scoped_lock lock(checker_mu_);
    if (!fallback_checker_) fallback_checker_ = helper_tool_runner(*svc_);   // the custom_tool helper
    return fallback_checker_.get();
}

namespace {
std::optional<Json> row_to_agent(const db::Row& row) {
    const std::string* data = row["data"].as_text();
    if (data == nullptr) return std::nullopt;
    auto a = Json::parse(*data);
    if (!a || !a->is_object()) return std::nullopt;
    a->set("owner_id", row["owner_id"].as_text() ? *row["owner_id"].as_text() : std::string("owner"));
    a->set("visibility", row["visibility"].as_text() ? *row["visibility"].as_text() : std::string("private"));
    return std::move(*a);
}
std::string dumps(const Json& j) { return python_json_dumps(j, {.ensure_ascii = false}); }
}   // namespace

std::optional<Json> StudioStore::find(std::string_view agent_id) const {
    if (agent_id.empty() || agent_id == "default" || !valid_id(agent_id)) return std::nullopt;
    auto row = db_->one("SELECT * FROM agents WHERE id=?", {std::string(agent_id)});
    if (!row || !*row) return std::nullopt;
    return row_to_agent(**row);
}

Result<Json> StudioStore::list_for(const std::optional<std::string>& user) const {
    auto rows = user ? db_->query("SELECT * FROM agents WHERE owner_id=? OR visibility='org'", {*user})
                     : db_->query("SELECT * FROM agents");
    if (!rows) return std::unexpected(rows.error());
    std::vector<Json> out;
    for (const auto& row : *rows) {
        auto a = row_to_agent(row);
        if (!a) continue;
        const Json& x = *a;
        out.push_back(Json::object({{"id", x["id"]}, {"name", x["name"]}, {"icon", x["icon"]}, {"color", x["color"]},
                                    {"icon_image", x["icon_image"]}, {"description", x["description"]},
                                    {"model", x["model"]}, {"permission_mode", x["permission_mode"]},
                                    {"updated", x["updated"]}, {"starters", x["starters"].truthy() ? x["starters"] : Json::array()},
                                    {"owner_id", x["owner_id"]}, {"visibility", x["visibility"]},
                                    {"mine", !user || x["owner_id"].str() == *user},
                                    {"counts", Json::object({{"tools", x["custom_tools"].size()},
                                                             {"topics", x["topics"].size()},
                                                             {"knowledge", x["knowledge"].size()}})}}));
    }
    std::ranges::stable_sort(out, [](const Json& a, const Json& b) {
        return text::to_lower_ascii(a["name"].string_or("")) < text::to_lower_ascii(b["name"].string_or(""));
    });
    Json arr = Json::array();
    for (auto& a : out) arr.push_back(std::move(a));
    return arr;
}

Result<Json> StudioStore::store(const Json& agent, const std::optional<std::string>& owner,
                                const std::optional<std::string>& visibility) {
    auto clean = normalize_agent(agent, true, detail::now(), normalizers(), checker());
    if (!clean) return std::unexpected(clean.error());
    for (std::string_view extra : {"icon_image", "branding", "host_tools"}) {
        if (agent.contains(extra) && !agent[extra].is_null()) clean->set(extra, agent[extra]);
    }
    const std::string id = (*clean)["id"].str();
    auto old = db_->one("SELECT owner_id, visibility FROM agents WHERE id=?", {id});
    if (!old) return std::unexpected(old.error());
    std::string owner_id = owner && !owner->empty() ? *owner
                                                    : (*old && (**old)["owner_id"].as_text() && !(**old)["owner_id"].as_text()->empty()
                                                           ? *(**old)["owner_id"].as_text() : std::string("owner"));
    std::string vis;
    if (visibility && !visibility->empty()) vis = *visibility;
    else if (agent["visibility"].truthy()) vis = py_str(agent["visibility"]);
    else if (*old && (**old)["visibility"].as_text()) vis = *(**old)["visibility"].as_text();
    if (vis != "private" && vis != "org") vis = "private";
    auto ex = db_->execute(
        "INSERT INTO agents (id, owner_id, visibility, data, created, updated) VALUES (?,?,?,?,?,?) "
        "ON CONFLICT(id) DO UPDATE SET owner_id=excluded.owner_id, visibility=excluded.visibility, data=excluded.data, "
        "updated=excluded.updated",
        {id, owner_id, vis, dumps(*clean), (*clean)["created"].double_or(0), (*clean)["updated"].double_or(0)});
    if (!ex) return std::unexpected(ex.error());
    Json out = std::move(*clean);
    out.set("owner_id", owner_id);
    out.set("visibility", vis);
    return out;
}

Result<Json> StudioStore::create(const Json& agent, const std::optional<std::string>& owner) {
    Json base = agent.is_object() ? agent : Json::object();
    base.erase("id");
    if (!base.contains("color")) {
        auto all = list_for(std::nullopt);
        const std::size_t n = all ? all->size() : 0;
        base.set("color", studio_colors()[n % studio_colors().size()]);
    }
    auto norm = normalize_agent(base, false, detail::now(), normalizers(), checker());
    if (!norm) return std::unexpected(norm.error());
    if (base.contains("visibility")) norm->set("visibility", base["visibility"]);
    return store(*norm, owner, std::nullopt);
}

Result<bool> StudioStore::erase(std::string_view agent_id) {
    auto agent = find(agent_id);
    if (!agent) return false;
    const auto norms = normalizers();
    if (norms.delete_kb) {
        for (const auto& kb : (*agent)["knowledge"].items()) norms.delete_kb(kb["id"].string_or(""));
    }
    if (auto d = db_->execute("DELETE FROM agents WHERE id=?", {std::string(agent_id)}); !d) return std::unexpected(d.error());
    return true;
}

Result<std::optional<Json>> StudioStore::duplicate(std::string_view agent_id) {
    auto src = find(agent_id);
    if (!src) return std::optional<Json>();
    Json copy = *src;
    copy.set("name", std::string(cp_head((*src)["name"].string_or("") + std::string(" copy"), 60)));
    copy.erase("id");
    copy.erase("created");
    const auto norms = normalizers();
    if (Json* kbs = copy.find_mutable("knowledge"); kbs != nullptr && kbs->is_array()) {
        for (auto& kb : *kbs->mutable_items()) {
            const std::string old = kb["id"].string_or("").data();
            const std::string fresh = hex12();
            kb.set("id", fresh);
            if (norms.copy_kb) norms.copy_kb(old, fresh);
        }
    }
    auto norm = normalize_agent(copy, false, detail::now(), norms, checker());
    if (!norm) return std::unexpected(norm.error());
    auto saved = store(*norm, std::nullopt, std::nullopt);
    if (!saved) return std::unexpected(saved.error());
    return std::optional<Json>(std::move(*saved));
}

Result<std::optional<Json>> StudioStore::export_agent(std::string_view agent_id) {
    auto agent = find(agent_id);
    if (!agent) return std::optional<Json>();
    Json data = *agent;
    for (std::string_view k : {"id", "created", "updated"}) data.erase(k);
    const auto norms = normalizers();
    if (Json* kbs = data.find_mutable("knowledge"); kbs != nullptr && kbs->is_array()) {
        for (auto& kb : *kbs->mutable_items()) {
            Json sources = Json::array();
            if (norms.kb_sources) {
                for (const auto& s : norms.kb_sources(kb["id"].string_or("")).items()) {
                    const std::string kind = s["kind"].string_or("").data();
                    const bool keep_ref = kind == "url" || kind == "file" || kind == "folder";
                    sources.push_back(Json::object({{"kind", s["kind"]}, {"ref", keep_ref ? s["ref"] : Json()}, {"title", s["title"]}}));
                }
            }
            kb.set("sources", std::move(sources));
            kb.erase("embedded_with");
        }
    }
    std::time_t t = std::time(nullptr);
    std::tm tm{};
#if ASTRALA_WINDOWS
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    std::array<char, 32> buf{};
    const std::size_t n = std::strftime(buf.data(), buf.size(), "%Y-%m-%dT%H:%M:%S", &tm);
    return std::optional<Json>(Json::object({{"astrala_agent", 1}, {"exported", std::string(buf.data(), n)}, {"agent", std::move(data)}}));
}

Result<std::pair<Json, std::vector<std::string>>> StudioStore::import_agent(const Json& payload) {
    if (!payload.is_object() || !payload.contains("agent") || !payload["agent"].is_object())
        return fail("invalid", "That file is not an Astrala agent export.", 400);
    Json data = payload["agent"];
    Json kbs = Json::array();
    for (const auto& kb : data["knowledge"].items()) {
        if (!kb.is_object()) continue;
        Json k = kb;
        Json srcs = Json::array();
        for (const auto& s : kb["sources"].items()) {
            if (s.is_object()) srcs.push_back(s);
        }
        k.set("sources", std::move(srcs));
        kbs.push_back(std::move(k));
    }
    data.set("knowledge", std::move(kbs));
    std::vector<std::string> notes;
    if (data["permission_mode"] != Json("ask"))
        notes.push_back("Permission mode was '" + py_str(data["permission_mode"]) + "' in the file; set to Ask.");
    data.set("permission_mode", "ask");
    if (Json* ct = data.find_mutable("custom_tools"); ct != nullptr && ct->is_array()) {
        for (auto& t : *ct->mutable_items()) {
            if (t.is_object()) t.set("trusted", false);
        }
        if (ct->size() > 0)
            notes.push_back(std::format("{} custom tool(s) imported as untrusted. Review the code and enable each one before it can run.", ct->size()));
    }
    for (auto& n : sanitize_import(data)) notes.push_back(std::move(n));
    std::vector<std::pair<std::string, Json>> pending;
    std::size_t host_paths = 0;
    if (Json* list = data.find_mutable("knowledge"); list != nullptr) {
        for (auto& kb : *list->mutable_items()) {
            const std::string id = hex12();
            kb.set("id", id);
            kb.set("embedded_with", Json());
            Json srcs = kb["sources"];
            kb.erase("sources");
            Json keep = Json::array();
            for (const auto& s : srcs.items()) {
                const std::string kind(s["kind"].string_or(""));
                if (kind == "file" || kind == "folder") ++host_paths;
                else keep.push_back(s);
            }
            pending.emplace_back(id, std::move(keep));
        }
    }
    if (host_paths > 0)
        notes.push_back(std::format("{} file or folder source(s) were left out; add them again in the knowledge base.", host_paths));
    auto agent = create(data, std::nullopt);
    if (!agent) return std::unexpected(agent.error());
    std::size_t missing = 0;
    const auto norms = normalizers();
    for (const auto& [kb_id, sources] : pending) {
        for (const auto& s : sources.items()) {
            if (s["ref"].truthy() && norms.add_source) {
                if (!norms.add_source(kb_id, s["kind"].string_or(""), py_str(s["ref"]), s["title"].string_or(""))) ++missing;
            } else {
                ++missing;
            }
        }
    }
    if (!pending.empty())
        notes.push_back("Knowledge bases were imported without their index; open each one and re-index." +
                        (missing ? std::format(" {} source(s) (pasted text or uploads) were not in the file.", missing) : std::string()));
    return std::pair{std::move(*agent), std::move(notes)};
}

std::optional<Json> StudioStore::owner_of_kb(std::string_view kb_id) const {
    auto rows = db_->query("SELECT * FROM agents WHERE data LIKE ?", {"%\"" + std::string(kb_id) + "\"%"});
    if (!rows) return std::nullopt;
    for (const auto& row : *rows) {
        auto a = row_to_agent(row);
        if (!a) continue;
        for (const auto& k : (*a)["knowledge"].items()) {
            if (k["id"].is_string() && k["id"].str() == kb_id) return a;
        }
    }
    return std::nullopt;
}

Status StudioStore::set_kb_embedded(std::string_view agent_id, std::string_view kb_id, const std::optional<std::string>& model) {
    auto agent = find(agent_id);
    if (!agent) return {};
    Json kbs = Json::array();
    for (Json k : (*agent)["knowledge"].items()) {
        if (k.is_object() && k["id"].is_string() && k["id"].str() == kb_id) k.set("embedded_with", model ? Json(*model) : Json());
        kbs.push_back(std::move(k));
    }
    if ((*agent).contains("knowledge")) agent->set("knowledge", std::move(kbs));
    agent->erase("owner_id");
    agent->erase("visibility");
    auto r = db_->execute("UPDATE agents SET data=? WHERE id=?", {dumps(*agent), std::string(agent_id)});
    if (!r) return std::unexpected(r.error());
    return {};
}

Result<int> StudioStore::import_agent_files(const std::string& agents_dir) {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (agents_dir.empty() || !fs::is_directory(agents_dir, ec)) return 0;
    std::vector<fs::path> files;
    for (fs::directory_iterator it(agents_dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->path().extension() == ".json" && it->is_regular_file()) files.push_back(it->path());
    }
    std::ranges::sort(files);
    int n = 0;
    for (const auto& f : files) {
        std::ifstream in(f, std::ios::binary);
        std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        in.close();   // Windows renames no open file
        auto a = Json::parse(text);
        if (!a || !(*a)["id"].is_string()) continue;
        auto have = db_->one("SELECT id FROM agents WHERE id=?", {(*a)["id"].str()});
        if (have && !*have) {
            auto ins = db_->execute("INSERT INTO agents (id, owner_id, visibility, data, created, updated) VALUES (?,?,?,?,?,?)",
                                    {(*a)["id"].str(), "owner", "private", dumps(*a),
                                     (*a)["created"].is_number() ? db::Value((*a)["created"].double_or(0)) : db::Value(),
                                     (*a)["updated"].is_number() ? db::Value((*a)["updated"].double_or(0)) : db::Value()});
            if (ins) ++n;
        }
        fs::path to = f;
        to.replace_extension(".json.imported");
        fs::rename(f, to, ec);
    }
    return n;
}

void StudioStore::notify_deleted(std::string_view agent_id) {
    std::vector<std::function<void(std::string_view)>> hooks;
    {
        std::scoped_lock lock(mu_);
        hooks = deleted_;
    }
    for (auto& h : hooks) h(agent_id);
}

// app::Studio
Result<Json> StudioStore::get(std::string_view agent_id) const {
    auto a = find(agent_id);
    if (!a) return fail("not_found", "No such agent", 404);
    return std::move(*a);
}
Result<Json> StudioStore::list(const app::Principal& viewer) const {
    if (!svc_->config().is_server()) return list_for(std::nullopt);
    return list_for(viewer.id);
}
Result<Json> StudioStore::save(const app::Principal& editor, Json agent) {
    const std::string id = agent["id"].is_string() ? agent["id"].str() : std::string();
    if (!id.empty()) {
        auto old = find(id);
        if (old && svc_->config().is_server() && !app::can_edit_agent(*old, editor)) return fail("not_found", "No such agent", 404);
        if (old) return store(agent, std::nullopt, std::nullopt);
    }
    return create(agent, editor.id);
}
Status StudioStore::remove(const app::Principal& editor, std::string_view agent_id) {
    auto old = find(agent_id);
    if (!old || (svc_->config().is_server() && !app::can_edit_agent(*old, editor))) return fail("not_found", "No such agent", 404);
    auto r = erase(agent_id);
    if (!r) return std::unexpected(r.error());
    notify_deleted(agent_id);
    return {};
}
Json StudioStore::match_topic(const Json& topics, std::string_view text) const { return feat_agent::match_topic(topics, text); }
void StudioStore::on_deleted(std::function<void(std::string_view agent_id)> callback) {
    std::scoped_lock lock(mu_);
    deleted_.push_back(std::move(callback));
}

}   // namespace astrala::feat_agent
