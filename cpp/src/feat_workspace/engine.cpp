// Workspace engine: paths, preferences, projects, memory. Python reference: astrala/workspace.py (validate_cwd,
// _inside_data, PREF_DEFAULTS/get_prefs/set_prefs, projects, memory, SECRET_PATTERNS/looks_secret, digest).
#include <algorithm>
#include <cmath>
#include <format>
#include <map>
#include <set>
#include <system_error>

#include "astrala/base/text.hpp"
#include "astrala/db/database.hpp"
#include "astrala/feat_agent/tools.hpp"
#include "astrala/feat_workspace/workspace.hpp"
#include "internal.hpp"

namespace astrala::feat_workspace {

namespace fs = std::filesystem;
using detail::invalid;
using db::Value;

namespace {
constexpr std::string_view kProjectCols =
    "id, user_id, name, description, icon, color, cwd, instructions, default_model, default_agent, default_mode, knowledge, "
    "created, updated";

Value opt_text(std::string_view s) { return s.empty() ? Value() : Value(std::string(s)); }

Json project_row(Json r) {
    if (r.is_null()) return r;
    auto parsed = Json::parse(r["knowledge"].string_or("[]").empty() ? "[]" : r["knowledge"].str());
    r.set("knowledge", parsed ? *parsed : Json::array());
    return r;
}
}   // namespace

// ------------------------------------------------------------------ paths
bool inside_data(const fs::path& p, const fs::path& data_dir) {
    std::error_code ec;
    const auto data = fs::weakly_canonical(data_dir, ec);
    if (ec) return true;
    return feat_agent::inside_any(p, {data});
}

Result<std::string> validate_cwd(const Json& path, const fs::path& data_dir) {
    if (path.is_null() || (path.is_string() && path.str().empty())) return std::string();
    if (!path.is_string() || length(path.str()) > 1024 || path.str().find('\0') != std::string::npos)
        return std::unexpected(invalid("The working directory must be a folder path."));
    const fs::path p(feat_agent::expand_user(detail::py_strip(path.str())));
    if (!p.is_absolute()) return std::unexpected(invalid("The working directory must be an absolute path."));
    std::error_code ec;
    const fs::path rp = fs::canonical(p, ec);
    if (ec) return std::unexpected(invalid(std::format("The working directory does not exist: {}", path.str())));
    if (!fs::is_directory(rp, ec)) return std::unexpected(invalid(std::format("Not a folder: {}", path.str())));
    if (rp == rp.root_path() || feat_agent::is_root(rp))
        return std::unexpected(invalid("The file-system root cannot be a working directory."));
    if (inside_data(rp, data_dir)) return std::unexpected(invalid("Astrala's data folder cannot be a working directory."));
    // C++ addition (lead, AG-6): the working-folder deny list is applied when the folder is saved, not only at use.
    if (auto why = feat_agent::folder_refusal(rp.string(), data_dir)) return std::unexpected(invalid(*why));
    return rp.string();
}

// ------------------------------------------------------------------ preferences
namespace {
Json pref_defaults() {
    return Json::object({{"memory_enabled", true}, {"auto_memory", false}, {"digest_tokens", kDigestTokens},
                         {"skills_enabled", true}, {"disabled_builtin_skills", Json::array()}});
}
}   // namespace

Json get_prefs(db::Database& db, std::string_view user) {
    const Json raw = detail::kv_get(db, std::format("ws_prefs:{}", user));
    Json out = pref_defaults();
    if (raw.is_object()) {
        for (const auto& [k, v] : pref_defaults().members())
            if (const Json* x = raw.find(k)) out.set(k, *x);
    }
    return out;
}

Result<Json> set_prefs(db::Database& db, std::string_view user, const Json& patch) {
    if (!patch.is_object()) return std::unexpected(invalid("Send an object."));
    Json cur = get_prefs(db, user);
    for (std::string_view k : {"memory_enabled", "auto_memory", "skills_enabled"}) {
        if (const Json* v = patch.find(k)) {
            if (!v->is_bool()) return std::unexpected(invalid(std::format("{} must be true or false.", k)));
            cur.set(k, *v);
        }
    }
    if (const Json* v = patch.find("digest_tokens")) {
        // int(v): ints, bools, integral-valued strings, floats truncated toward zero.
        std::optional<std::int64_t> n;
        if (v->is_bool()) n = v->bool_or(false) ? 1 : 0;
        else if (v->is_int()) n = v->int_or(0);
        else if (v->is_number()) {
            const double d = v->double_or(0.0);
            if (std::isfinite(d)) n = static_cast<std::int64_t>(std::clamp(d, -9.0e18, 9.0e18));
        } else if (v->is_string()) {
            std::string s(detail::py_strip(v->str()));
            std::erase(s, '_');
            if (auto parsed = parse_int<std::int64_t>(s)) n = *parsed;
        }
        if (!n) return std::unexpected(invalid("digest_tokens must be a number."));
        cur.set("digest_tokens", std::clamp(*n, kDigestMin, kDigestMax));
    }
    if (const Json* v = patch.find("disabled_builtin_skills")) {
        bool ok = v->is_array();
        std::set<std::string> names;
        for (const auto& x : v->items()) {
            if (!x.is_string() || !builtin_skill_table().contains(x.str())) ok = false;
            else names.insert(x.str());
        }
        if (!ok) return std::unexpected(invalid("disabled_builtin_skills lists built-in skill names."));
        Json list = Json::array();
        for (const auto& n : names) list.push_back(n);
        cur.set("disabled_builtin_skills", std::move(list));
    }
    if (auto st = detail::kv_set(db, std::format("ws_prefs:{}", user), cur); !st) return std::unexpected(st.error());
    return cur;
}

// ------------------------------------------------------------------ projects
Result<Json> clean_project(const Json& body, bool partial) {
    if (!body.is_object()) return std::unexpected(invalid("Send an object."));
    Json out = Json::object();
    if (!partial || body.contains("name")) {
        auto v = clean_text(body["name"], "Name", 80, true);
        if (!v) return std::unexpected(v.error());
        out.set("name", *v);
    }
    if (body.contains("description")) {
        auto v = clean_text(body["description"], "Description", 500);
        if (!v) return std::unexpected(v.error());
        out.set("description", *v);
    }
    if (body.contains("icon")) {
        auto v = clean_text(body["icon"], "Icon", 40);
        if (!v) return std::unexpected(v.error());
        std::string icon = v->empty() ? "folder" : *v;
        if (!detail::re_match(R"(^[a-z0-9_]{1,40}$)", icon)) return std::unexpected(invalid("Icon must be a Material Symbols name."));
        out.set("icon", icon);
    }
    if (body.contains("color")) {
        auto v = clean_text(body["color"], "Colour", 7);
        if (!v) return std::unexpected(v.error());
        if (!v->empty() && !detail::re_match(R"(^#[0-9a-fA-F]{6}$)", *v)) return std::unexpected(invalid("Colour must look like #3366cc."));
        out.set("color", *v);
    }
    if (body.contains("instructions")) {
        auto v = clean_text(body["instructions"], "Instructions", kMaxInstructions);
        if (!v) return std::unexpected(v.error());
        out.set("instructions", *v);
    }
    if (body.contains("default_model")) {
        auto v = clean_text(body["default_model"], "Default model", 200);
        if (!v) return std::unexpected(v.error());
        out.set("default_model", *v);
    }
    if (body.contains("default_agent")) {
        auto v = clean_text(body["default_agent"], "Default agent", 64);
        if (!v) return std::unexpected(v.error());
        if (!v->empty() && !valid_id(*v)) return std::unexpected(invalid("Default agent must be an agent id."));
        out.set("default_agent", *v);
    }
    if (body.contains("default_mode")) {
        auto v = clean_text(body["default_mode"], "Default permission mode", 8);
        if (!v) return std::unexpected(v.error());
        if (*v != "" && *v != "ask" && *v != "plan" && *v != "auto")
            return std::unexpected(invalid("Default permission mode must be ask, plan or auto."));
        out.set("default_mode", *v);
    }
    return out;
}

Result<Json> list_projects(db::Database& db, std::string_view user) {
    auto rows = detail::rows_json(db, std::format("SELECT {} FROM ws_projects WHERE user_id=? ORDER BY updated DESC", kProjectCols),
                                  {Value(user)});
    if (!rows) return rows;
    auto counts = detail::rows_json(db, "SELECT project_id, COUNT(*) AS n FROM ws_project_chats WHERE user_id=? GROUP BY project_id",
                                    {Value(user)});
    if (!counts) return counts;
    std::map<std::string, std::int64_t, std::less<>> n;
    for (const auto& c : counts->items()) n[c["project_id"].str()] = c["n"].int_or(0);
    Json out = Json::array();
    for (const auto& r : rows->items()) {
        Json p = project_row(r);
        auto it = n.find(p["id"].str());
        p.set("chats", it == n.end() ? std::int64_t{0} : it->second);
        out.push_back(std::move(p));
    }
    return out;
}

Result<Json> get_project(db::Database& db, std::string_view user, std::string_view pid) {
    if (!valid_id(pid)) return Json();
    auto r = detail::row_json(db, std::format("SELECT {} FROM ws_projects WHERE id=? AND user_id=?", kProjectCols),
                              {Value(pid), Value(user)});
    if (!r) return r;
    return project_row(std::move(*r));
}

namespace {
Value json_value(const Json& v) {
    if (v.is_null()) return Value();
    if (v.is_bool()) return Value(v.bool_or(false));
    if (v.is_int()) return Value(v.int_or(0));
    if (v.is_number()) return Value(v.double_or(0.0));
    if (v.is_string()) return Value(v.str());
    return Value(python_json_dumps(v));   // json.dumps(knowledge) (ensure_ascii default)
}
}   // namespace

Result<Json> create_project(db::Database& db, std::string_view user, const Json& fields) {
    auto n = detail::count(db, "SELECT COUNT(*) AS n FROM ws_projects WHERE user_id=?", {Value(user)});
    if (!n) return std::unexpected(n.error());
    if (*n >= kMaxProjects) return std::unexpected(invalid(std::format("At most {} projects per account.", kMaxProjects)));
    const double t = detail::now();
    Json row = Json::object({{"id", new_id()}, {"user_id", user}, {"description", ""}, {"icon", "folder"}, {"color", ""},
                             {"cwd", ""}, {"instructions", ""}, {"default_model", ""}, {"default_agent", ""},
                             {"default_mode", ""}, {"knowledge", "[]"}});
    for (const auto& [k, v] : fields.members()) row.set(k, v);
    row.set("created", t);
    row.set("updated", t);
    db::NamedParams params;
    for (const auto& [k, v] : row.members()) params.emplace_back(k, json_value(v));
    if (auto r = db.insert("ws_projects", params); !r) return std::unexpected(r.error());
    return get_project(db, user, row["id"].str());
}

Result<Json> update_project(db::Database& db, std::string_view user, std::string_view pid, const Json& fields) {
    auto cur = get_project(db, user, pid);
    if (!cur) return cur;
    if (cur->is_null()) return std::unexpected(Error{"not_found", "No such project", 404});
    if (fields.size() > 0) {
        static const std::set<std::string_view> allowed = {"name", "description", "icon", "color", "cwd", "instructions",
                                                           "default_model", "default_agent", "default_mode", "knowledge"};
        std::string sets;
        std::vector<Value> params;
        for (const auto& [k, v] : fields.members()) {
            if (!allowed.contains(k)) return std::unexpected(invalid("unknown project field"));
            sets += k + "=?, ";
            params.push_back(json_value(v));
        }
        params.emplace_back(detail::now());
        params.emplace_back(pid);
        params.emplace_back(user);
        auto r = db.execute(std::format("UPDATE ws_projects SET {}updated=? WHERE id=? AND user_id=?", sets),
                            std::span<const Value>(params));
        if (!r) return std::unexpected(r.error());
    }
    return get_project(db, user, pid);
}

Result<bool> delete_project(db::Database& db, std::string_view user, std::string_view pid) {
    auto cur = get_project(db, user, pid);
    if (!cur) return std::unexpected(cur.error());
    if (cur->is_null()) return false;
    for (std::string_view table : {"ws_project_chats", "ws_memory", "ws_skills", "ws_commands"}) {
        if (auto r = db.execute(std::format("DELETE FROM {} WHERE user_id=? AND project_id=?", table), {Value(user), Value(pid)}); !r)
            return std::unexpected(r.error());
    }
    if (auto r = db.execute("DELETE FROM ws_projects WHERE id=? AND user_id=?", {Value(pid), Value(user)}); !r)
        return std::unexpected(r.error());
    return true;
}

Status attach_chat(db::Database& db, std::string_view user, std::string_view pid, std::string_view session_id) {
    auto r = db.execute("INSERT INTO ws_project_chats(session_id, user_id, project_id, added) VALUES (?,?,?,?) "
                        "ON CONFLICT(session_id) DO UPDATE SET project_id=excluded.project_id, added=excluded.added "
                        "WHERE ws_project_chats.user_id=excluded.user_id",
                        {Value(session_id), Value(user), Value(pid), Value(detail::now())});
    if (!r) return std::unexpected(r.error());
    return {};
}

Status detach_chat(db::Database& db, std::string_view user, std::string_view session_id) {
    auto r = db.execute("DELETE FROM ws_project_chats WHERE session_id=? AND user_id=?", {Value(session_id), Value(user)});
    if (!r) return std::unexpected(r.error());
    return {};
}

Result<std::string> project_of_chat(db::Database& db, std::string_view user, std::string_view session_id) {
    if (session_id.empty()) return std::string();
    auto r = detail::row_json(db, "SELECT project_id FROM ws_project_chats WHERE session_id=? AND user_id=?",
                              {Value(session_id), Value(user)});
    if (!r) return std::unexpected(r.error());
    return std::string((*r)["project_id"].str());
}

Result<Json> project_chats(db::Database& db, std::string_view user, std::string_view pid, std::int64_t limit) {
    return detail::rows_json(
        db,
        "SELECT s.id, s.title, s.updated, s.message_count FROM ws_project_chats c JOIN sessions s ON s.id = c.session_id "
        "WHERE c.user_id=? AND c.project_id=? AND COALESCE(s.user_id, 'owner')=? ORDER BY s.updated DESC LIMIT ?",
        {Value(user), Value(pid), Value(user), Value(limit)});
}

// ------------------------------------------------------------------ memory
bool looks_secret(std::string_view text) {
    static constexpr std::string_view kPatterns[] = {
        R"(\bsk-(?:ant-|proj-)?[A-Za-z0-9_-]{16,})",
        R"(\bgh[pousr]_[A-Za-z0-9]{20,})",
        R"(\bgithub_pat_[A-Za-z0-9_]{20,})",
        R"(\b(?:AKIA|ASIA)[0-9A-Z]{16}\b)",
        R"(\bxox[abposr]-[A-Za-z0-9-]{10,})",
        R"(\bhf_[A-Za-z0-9]{20,})",
        R"(\bAIza[0-9A-Za-z_-]{30,})",
        R"(\bglpat-[A-Za-z0-9_-]{16,})",
        R"(-----BEGIN [A-Z ]*PRIVATE KEY-----)",
        R"(\beyJ[A-Za-z0-9_-]{8,}\.[A-Za-z0-9_-]{8,}\.[A-Za-z0-9_-]{6,})",
        R"((?i)\b(?:password|passwd|passphrase|pwd|api[_ -]?key|secret|access[_ -]?token|auth[_ -]?token|bearer)\b\s*(?:[:=]|is\b)\s*["']?[^\s"']{6,})",
        R"((?i)\b[a-z][a-z0-9+.-]*://[^\s:/@]+:[^\s/@]+@)",
    };
    for (auto p : kPatterns)
        if (detail::re_search(p, text)) return true;
    bool found = false;
    (void)detail::rx(R"([A-Za-z0-9+/_=-]{32,})").for_each(text, [&](const textlib::Match& m) {
        const std::string_view tok = *m.group(0);
        const bool lower = std::ranges::any_of(tok, [](char c) { return c >= 'a' && c <= 'z'; });
        const bool upper = std::ranges::any_of(tok, [](char c) { return c >= 'A' && c <= 'Z'; });
        const bool digit = std::ranges::any_of(tok, [](char c) { return c >= '0' && c <= '9'; });
        if (lower && upper && digit) {
            std::map<char, std::size_t> counts;
            for (char c : tok) ++counts[c];
            double entropy = 0.0;
            const auto len = static_cast<double>(tok.size());
            for (const auto& [c, n] : counts) {
                const double pr = static_cast<double>(n) / len;
                entropy -= pr * std::log2(pr);
            }
            if (entropy >= 4.0) found = true;
        }
        return !found;
    });
    return found;
}

Result<std::string> clean_memory_text(const Json& text) {
    auto t = clean_text(text, "Memory", kMaxMemoryChars, true);
    if (!t) return t;
    auto collapsed = detail::rx(R"(\s+)").sub(" ", *t);
    std::string s = collapsed ? *collapsed : *t;
    if (looks_secret(s)) return std::unexpected(invalid("This looks like a password, key or token. Secrets are never stored in memory."));
    return s;
}

namespace {
std::pair<std::string, std::vector<Value>> scope_sql(std::string_view project_id) {
    if (project_id.empty()) return {"project_id IS NULL", {}};
    return {"project_id=?", {Value(project_id)}};
}
}   // namespace

Result<Json> get_memory(db::Database& db, std::string_view user, std::int64_t mid) {
    return detail::row_json(db, "SELECT id, project_id, text, source, created, updated FROM ws_memory WHERE id=? AND user_id=?",
                            {Value(mid), Value(user)});
}

Result<Json> add_memory(db::Database& db, std::string_view user, const Json& text, std::string_view project_id,
                        std::string_view source, std::int64_t max_memories) {
    auto t = clean_memory_text(text);
    if (!t) return std::unexpected(t.error());
    auto [where, args] = scope_sql(project_id);
    std::vector<Value> p{Value(user)};
    p.insert(p.end(), args.begin(), args.end());
    std::vector<Value> pd = p;
    pd.emplace_back(*t);
    auto dup = detail::row_json(db, std::format("SELECT id FROM ws_memory WHERE user_id=? AND {} AND text=?", where), pd);
    if (!dup) return dup;
    if (!dup->is_null()) return get_memory(db, user, (*dup)["id"].int_or(0));
    auto n = detail::count(db, std::format("SELECT COUNT(*) AS n FROM ws_memory WHERE user_id=? AND {}", where), p);
    if (!n) return std::unexpected(n.error());
    if (*n >= max_memories)
        return std::unexpected(invalid(std::format("Memory is full ({} entries in this scope). Delete some first.", max_memories)));
    const double t0 = detail::now();
    auto id = db.insert("ws_memory", db::NamedParams{{"user_id", Value(user)}, {"project_id", opt_text(project_id)},
                                                     {"text", Value(*t)}, {"source", Value(source)}, {"created", Value(t0)},
                                                     {"updated", Value(t0)}});
    if (!id) return std::unexpected(id.error());
    return get_memory(db, user, *id);
}

Result<Json> update_memory(db::Database& db, std::string_view user, std::int64_t mid, const Json& text) {
    auto m = get_memory(db, user, mid);
    if (!m || m->is_null()) return m;
    auto t = clean_memory_text(text);
    if (!t) return std::unexpected(t.error());
    if (auto r = db.execute("UPDATE ws_memory SET text=?, updated=? WHERE id=? AND user_id=?",
                            {Value(*t), Value(detail::now()), Value(mid), Value(user)});
        !r)
        return std::unexpected(r.error());
    return get_memory(db, user, mid);
}

Result<bool> delete_memory(db::Database& db, std::string_view user, std::int64_t mid,
                           const std::optional<std::vector<std::string>>& projects) {
    auto m = get_memory(db, user, mid);
    if (!m) return std::unexpected(m.error());
    if (m->is_null()) return false;
    if (projects) {
        const std::string scope((*m)["project_id"].str());
        if (std::ranges::find(*projects, scope) == projects->end()) return false;
    }
    if (auto r = db.execute("DELETE FROM ws_memory WHERE id=? AND user_id=?", {Value(mid), Value(user)}); !r)
        return std::unexpected(r.error());
    return true;
}

Result<Json> list_memory(db::Database& db, std::string_view user, std::string_view project_id, std::string_view q,
                         MemoryScope scope, std::int64_t limit) {
    std::vector<Value> args{Value(user)};
    std::string sql = "SELECT id, project_id, text, source, created, updated FROM ws_memory WHERE user_id=?";
    if (scope == MemoryScope::both) {
        sql += project_id.empty() ? " AND (project_id IS NULL)" : " AND (project_id IS NULL OR project_id=?)";
        if (!project_id.empty()) args.emplace_back(project_id);
    } else if (scope == MemoryScope::scope) {
        auto [w, a] = scope_sql(project_id);
        sql += " AND " + w;
        args.insert(args.end(), a.begin(), a.end());
    }
    std::vector<std::string> words;
    const std::string lq = to_lower_ascii(q);
    (void)detail::rx(R"(\w+)").for_each(lq, [&](const textlib::Match& m) {
        std::string w(*m.group(0));
        if (length(w) > 1) words.push_back(std::move(w));
        return words.size() < 8;
    });
    if (!words.empty()) {
        sql += " AND (";
        for (std::size_t i = 0; i < words.size(); ++i) {
            sql += i ? " OR LOWER(text) LIKE ?" : "LOWER(text) LIKE ?";
            args.emplace_back("%" + words[i] + "%");
        }
        sql += ")";
    }
    args.emplace_back(words.empty() ? limit : std::int64_t{5000});
    auto rows = detail::rows_json(db, sql + " ORDER BY updated DESC LIMIT ?", args);
    if (!rows) return rows;
    Json::Array items = rows->items();
    if (!words.empty()) {
        auto score = [&](const Json& r) {
            const std::string t = to_lower_ascii(r["text"].str());
            return std::ranges::count_if(words, [&](const std::string& w) { return t.find(w) != std::string::npos; });
        };
        std::ranges::stable_sort(items, [&](const Json& a, const Json& b) {
            const auto sa = score(a), sb = score(b);
            if (sa != sb) return sa > sb;
            return a["updated"].double_or(0.0) > b["updated"].double_or(0.0);
        });
    }
    if (std::cmp_greater(items.size(), std::max<std::int64_t>(limit, 0))) items.resize(static_cast<std::size_t>(std::max<std::int64_t>(limit, 0)));
    return Json(std::move(items));
}

Result<std::int64_t> clear_memory(db::Database& db, std::string_view user, std::string_view project_id, bool everything) {
    Result<db::ExecResult> r;
    if (everything) {
        r = db.execute("DELETE FROM ws_memory WHERE user_id=?", {Value(user)});
    } else {
        auto [w, a] = scope_sql(project_id);
        std::vector<Value> p{Value(user)};
        p.insert(p.end(), a.begin(), a.end());
        r = db.execute(std::format("DELETE FROM ws_memory WHERE user_id=? AND {}", w), std::span<const Value>(p));
    }
    if (!r) return std::unexpected(r.error());
    return std::max<std::int64_t>(r->rowcount, 0);
}

std::string digest(const Json& rows_project, const Json& rows_personal, std::int64_t budget_tokens) {
    const std::string head =
        "# Memory\nFacts saved in earlier chats (by you or the user). Use them when relevant; use memory_search for more, "
        "memory_save to remember something new the user wants kept, memory_delete when one is wrong.\n";
    if (rows_project.size() == 0 && rows_personal.size() == 0) return "";
    std::int64_t used = est_tokens(head);
    std::vector<std::string> lines;
    std::int64_t left = 0;
    for (int g = 0; g < 2; ++g) {
        const Json& rows = g == 0 ? rows_project : rows_personal;
        for (const auto& r : rows.items()) {
            const std::string id = detail::py_str(r["id"]);
            const std::string line = g == 1 ? std::format("- [{}] {}", id, r["text"].str())
                                            : std::format("- [{}] (project) {}", id, r["text"].str());
            const std::int64_t cost = est_tokens(line) + 1;
            if (used + cost > budget_tokens) {
                ++left;
                continue;
            }
            used += cost;
            lines.push_back(line);
        }
    }
    if (lines.empty() && left == 0) return "";
    const std::string tail = left ? std::format("\n({} more saved; search them with memory_search.)", left) : "";
    return head + join(lines, "\n") + tail;
}

}   // namespace astrala::feat_workspace
