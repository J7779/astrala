// Restore preview and apply: port of astrala/dataops.py (_counts, _dir_summary, _kv_json, _command_text, _db_powers,
// _config_powers, installs, preview, _atomic_copy, _same_or_holds, _restore_plan, apply, _keep_secret_files).
//
// Order of apply (nothing live changes until every check has passed):
//   1. the restore plan of files/ is checked (refusals: never-restored names, case-folded duplicates, destinations
//      that are or hold the backups / runtime / logs folders, the database, the config, the staging folder or the
//      safety backup, compared by device and inode);
//   2. the staged database passes PRAGMA integrity_check (stricter than Python, which would fail later);
//   3. the staged database is edited (secrets, automations, transient rows) and then copied into the live database
//      with the SQLite online-backup API in one write transaction (readers see the old or the new database);
//   4. config.json and models.ini are replaced atomically (rename), then each top-level folder (rename).
#include <format>

#include <algorithm>
#include <map>
#include <set>

#include "astrala/base/fs.hpp"
#include "astrala/crypto/hash.hpp"
#include "astrala/db/backup.hpp"
#include "astrala/db/database.hpp"
#include "astrala/db/schema.hpp"
#include "astrala/feat_dataops/redact.hpp"
#include "astrala/textlib/shlex.hpp"
#include "dataops.hpp"
#include "osfile.hpp"

namespace astrala::feat_dataops {

namespace {

constexpr std::string_view kCountTables[] = {"users", "sessions", "agents", "prompts", "kb_sources", "kb_chunks", "replies",
                                             "permission_rules", "memories"};
constexpr std::string_view kTransient[] = {"auth_sessions", "oidc_states", "rate_events"};
constexpr std::string_view kNeverDirsSorted[] = {"backups", "logs", "runtime"};
constexpr std::string_view kNeverFilesSorted[] = {"astrala.db", "astrala.db-journal", "astrala.db-shm", "astrala.db-wal", "astrala.toml",
                                                  "config.json", "models.ini", "orrery.db", "orrery.db-shm", "orrery.db-wal", "server.log"};
constexpr std::size_t kMaxIniBytes = 16ULL * 1024 * 1024;

Json value_json(const db::Value& v) {
    if (v.is_null()) return Json();
    if (const auto* s = v.as_text()) return Json(*s);
    if (v.as_blob() != nullptr) return Json();
    if (v.type() == db::Type::real) return Json(v.as_double().value_or(0));
    return Json(v.as_int().value_or(0));
}

Result<db::Database> open_ro(const stdfs::path& p) {
    return db::Database::open(p, db::OpenOptions{.read_only = true, .create = false, .app_pragmas = false});
}

std::set<std::string> table_names(db::Database& con) {
    std::set<std::string> out;
    if (auto rows = con.query("SELECT name FROM sqlite_master WHERE type='table'")) {
        for (const auto& r : *rows) out.insert(std::string(r.text_or("name", "")));
    }
    return out;
}

bool lexists(const stdfs::path& p) { return osf::lstat(p).has_value(); }

Json counts(const stdfs::path& db_path) {
    Json out = Json::object();
    if (!lexists(db_path)) return out;
    auto con = open_ro(db_path);
    if (!con) return out;
    const auto tables = table_names(*con);
    for (const std::string_view t : kCountTables) {
        if (!tables.contains(std::string(t))) continue;
        if (auto r = con->one(std::format("SELECT COUNT(*) AS n FROM {}", t)); r && *r) out.set(t, (**r).int_or("n", 0));
    }
    out.set("_schema", con->user_version().value_or(0));
    return out;
}

Json dir_summary(const stdfs::path& root) {
    Json out = Json::object();
    std::error_code ec;
    if (!stdfs::is_directory(root, ec)) return out;
    for (stdfs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (name.starts_with('.') || is_symlink_path(it->path())) continue;
        if (stdfs::is_directory(it->path(), ec) && name != "backups" && name != "runtime" && name != "logs") {
            std::vector<stdfs::path> files;
            walk_regular_files(it->path(), files);
            std::int64_t bytes = 0;
            for (const auto& f : files) {
                std::error_code e2;
                bytes += static_cast<std::int64_t>(stdfs::file_size(f, e2));
            }
            out.set(name, Json::object({{"files", static_cast<std::int64_t>(files.size())}, {"bytes", bytes}}));
        }
    }
    return out;
}

Json kv_json(db::Database& con, std::string_view key) {
    auto row = con.one("SELECT v FROM kv WHERE k=?", {db::Value(key)});
    if (!row || !*row) return Json();
    const std::string* s = (**row)["v"].as_text();
    if (s == nullptr) return Json();
    auto j = Json::parse(*s);
    return j ? std::move(*j) : Json();
}

// _command_text: one line for a person to read (secrets masked, 400 code points).
std::string command_text(const Json& command, const Json& args) {
    std::vector<std::string> words;
    if (command.is_string()) words.push_back(command.str());
    else if (command.is_array()) {
        for (const Json& a : command.items()) words.push_back(py::str(a));
    }
    std::string text;
    if (command.is_string() && !args.truthy()) {
        text = command.str();
    } else {
        if (args.is_array()) {
            for (const Json& a : args.items()) words.push_back(py::str(a));
        } else if (args.is_object()) {
            for (const auto& [k, ignored] : args.members()) words.push_back(k);
        } else if (args.is_string()) {
            for (const char c : args.str()) words.emplace_back(1, c);
        }
        text = textlib::shlex_join(words);
    }
    return py::head(redact(text), 400);
}

Json db_powers(const stdfs::path& db_path) {
    Json out = Json::object({{"admins", Json::array()}, {"hooks", Json::array()}, {"stdio_servers", Json::array()},
                             {"custom_tools", Json::array()}, {"connections", 0},
                             {"triggers", Json::object({{"total", 0}, {"enabled", 0}})}, {"app_lock", Json()}});
    if (!lexists(db_path)) return out;
    auto con = open_ro(db_path);
    if (!con) return out;
    const auto tables = table_names(*con);
    if (tables.contains("users")) {
        auto cols = con->columns("users");
        if (cols && std::ranges::find(*cols, "role") != cols->end()) {
            if (auto rows = con->query("SELECT * FROM users WHERE role='admin' LIMIT 200")) {
                for (const auto& r : *rows) {
                    const Json email = r.truthy("email") ? value_json(r["email"]) : Json("");
                    const Json name = r.truthy("name") ? value_json(r["name"]) : Json("");
                    out.find_mutable("admins")->push_back(Json::object({{"id", py::str(value_json(r["id"]))}, {"email", email},
                                                                        {"name", name}, {"has_password", r.truthy("password_hash")},
                                                                        {"disabled", r.truthy("disabled")}}));
                }
            }
        }
    }
    const bool kv = tables.contains("kv");
    const Json hooks = kv ? kv_json(*con, kHooksKey) : Json();
    if (hooks.is_array()) {
        std::size_t i = 0;
        for (const Json& h : hooks.items()) {
            if (i++ >= 100) break;
            if (!h.is_object()) continue;
            out.find_mutable("hooks")->push_back(Json::object({
                {"event", py::head(h["event"].truthy() ? py::str(h["event"]) : "", 40)},
                {"command", command_text(h["command"], Json())},
                {"shell", h["shell"].is_bool() && h["shell"].bool_or(false)},
                {"enabled", h["enabled"].truthy()}}));
        }
    }
    const Json stdio = kv ? kv_json(*con, kStdioKey) : Json();
    std::vector<const Json*> servers;
    if (stdio.is_array()) {
        for (const Json& x : stdio.items()) servers.push_back(&x);
    } else if (stdio.is_object()) {
        for (const auto& [k, x] : stdio.members()) servers.push_back(&x);
    }
    if (servers.size() > 100) servers.resize(100);
    for (const Json* xp : servers) {
        const Json& x = *xp;
        if (!x.is_object()) continue;
        Json env = Json::array();
        if (x["env"].is_object()) {
            std::vector<std::string> names;
            for (const auto& [k, ignored] : x["env"].members()) names.push_back(py::head(k, 60));
            std::ranges::sort(names);
            if (names.size() > 40) names.resize(40);
            for (auto& n : names) env.push_back(Json(std::move(n)));
        }
        const Json* en = x.find("enabled");
        out.find_mutable("stdio_servers")->push_back(Json::object({
            {"name", py::head(x["name"].truthy() ? py::str(x["name"]) : "", 60)},
            {"command", command_text(x["command"], x["args"])}, {"env", std::move(env)},
            {"enabled", !(en != nullptr && en->is_bool() && !en->bool_or(true))}}));
    }
    if (tables.contains("agents")) {
        if (auto rows = con->query("SELECT id, owner_id, data FROM agents LIMIT 5000")) {
            for (const auto& r : *rows) {
                const std::string* data = r["data"].as_text();
                auto a = Json::parse(data != nullptr && !data->empty() ? std::string_view(*data) : std::string_view("{}"));
                if (!a || !a->is_object()) continue;
                Json tools = Json::array();
                if ((*a)["custom_tools"].is_array()) {
                    for (const Json& t : (*a)["custom_tools"].items()) {
                        if (t.is_object()) tools.push_back(t);
                    }
                }
                if (tools.items().empty()) continue;
                Json names = Json::array();
                std::size_t i = 0;
                for (const Json& t : tools.items()) {
                    if (i++ >= 50) break;
                    names.push_back(Json(py::head(t["name"].truthy() ? py::str(t["name"]) : "?", 60)));
                }
                const Json agent = (*a)["name"].truthy() ? (*a)["name"] : value_json(r["id"]);
                out.find_mutable("custom_tools")->push_back(Json::object({
                    {"agent", py::head(py::str(agent), 80)}, {"owner", py::str(value_json(r["owner_id"]))}, {"tools", std::move(names)},
                    {"sig", crypto::sha256_hex(py::dumps_sorted(tools))}}));
            }
        }
    }
    if (tables.contains("act_connections")) {
        if (auto r = con->one("SELECT COUNT(*) AS n FROM act_connections"); r && *r) out.set("connections", (**r).int_or("n", 0));
    }
    if (tables.contains("act_triggers")) {
        auto t = con->one("SELECT COUNT(*) AS n FROM act_triggers");
        auto e = con->one("SELECT COUNT(*) AS n FROM act_triggers WHERE enabled=1");
        if (t && *t && e && *e) out.set("triggers", Json::object({{"total", (**t).int_or("n", 0)}, {"enabled", (**e).int_or("n", 0)}}));
    }
    const Json lock = kv ? kv_json(*con, kLockKey) : Json();
    if (lock.is_object()) out.set("app_lock", Json::object({{"enabled", lock["enabled"].truthy()}, {"has_passphrase", lock["hash"].truthy()}}));
    return out;
}

Json config_powers(const stdfs::path& path) {
    Json out = Json::object({{"mcp_servers", Json::array()}, {"providers", Json::array()}});
    auto text = fs::read_file(path, kMaxConfigBytes);
    if (!text) return out;
    auto cfg = Json::parse(*text);
    if (!cfg || !cfg->is_object()) return out;
    if ((*cfg)["mcp_servers"].is_array()) {
        std::size_t i = 0;
        for (const Json& m : (*cfg)["mcp_servers"].items()) {
            if (i++ >= 100) break;
            if (!m.is_object()) continue;
            out.find_mutable("mcp_servers")->push_back(Json::object({
                {"name", py::head(m["name"].truthy() ? py::str(m["name"]) : "", 60)},
                {"url", py::head(redact(m["url"].truthy() ? py::str(m["url"]) : ""), 300)},
                {"command", m["command"].truthy() ? command_text(m["command"], m["args"]) : std::string()}}));
        }
    }
    if ((*cfg)["providers"].is_object()) {
        std::size_t i = 0;
        for (const auto& [pid, v] : (*cfg)["providers"].members()) {
            if (i++ >= 100) break;
            if (!v.is_object()) continue;
            out.find_mutable("providers")->push_back(Json::object({{"id", py::head(pid, 60)},
                                                                   {"url", py::head(redact(v["url"].truthy() ? py::str(v["url"]) : ""), 300)}}));
        }
    }
    return out;
}

Json mark(Json theirs, const Json& mine, std::initializer_list<std::string_view> keys) {
    auto sig = [&](const Json& x) {
        Json l = Json::array();
        for (auto k : keys) l.push_back(x[k]);
        return py::dumps_sorted(l);
    };
    std::set<std::string> seen;
    for (const Json& x : mine.items()) seen.insert(sig(x));
    if (auto* items = theirs.mutable_items()) {
        for (Json& x : *items) {
            x.set("new", !seen.contains(sig(x)));
            (void)x.erase("sig");
        }
    }
    return theirs;
}

Json installs(const Staged& st, const Env& env) {
    const stdfs::path content = st.dir / "content";
    const bool secrets_in = st.manifest["secrets"].truthy();
    Json b = db_powers(content / "db" / "astrala.db");
    const Json c = db_powers(env.data / "astrala.db");
    std::set<std::string> have, have_email;
    for (const Json& a : c["admins"].items()) {
        have.insert(a["id"].str());
        if (a["email"].truthy()) have_email.insert(py::fold(py::str(a["email"])));   // casefold (fold also NFKC-normalises)
    }
    Json admins = b["admins"];
    for (Json& a : *admins.mutable_items()) {
        const bool known = have.contains(a["id"].str());
        const bool email_known = a["email"].truthy() && have_email.contains(py::fold(py::str(a["email"])));
        a.set("new", !known && !email_known);
        a.set("password_from", secrets_in && a["has_password"].truthy() ? "backup" : known ? "this instance" : "none");
    }
    Json out = Json::object({
        {"admins", std::move(admins)},
        {"hooks", mark(b["hooks"], c["hooks"], {"event", "command", "shell"})},
        {"stdio_servers", mark(b["stdio_servers"], c["stdio_servers"], {"name", "command"})},
        {"custom_tools", mark(b["custom_tools"], c["custom_tools"], {"agent", "owner", "sig"})},
        {"connections", Json::object({{"backup", b["connections"]}, {"current", c["connections"]}})},
        {"triggers", Json::object({{"backup", b["triggers"]}, {"current", c["triggers"]}})},
    });
    if (lexists(content / "config" / "config.json")) {
        const Json bc = config_powers(content / "config" / "config.json"), cc = config_powers(env.data / "config.json");
        out.set("mcp_servers", mark(bc["mcp_servers"], cc["mcp_servers"], {"name", "url", "command"}));
        out.set("providers", mark(bc["providers"], cc["providers"], {"id", "url"}));
    } else {
        out.set("mcp_servers", Json::array());
        out.set("providers", Json::array());
    }
    const Json& lock_b = b["app_lock"];
    const Json& lock_c = c["app_lock"];
    Json after;
    if (!secrets_in) {
        after = lock_c.truthy() ? lock_c : lock_b.truthy() ? Json::object({{"enabled", false}, {"has_passphrase", false}}) : Json();
    } else {
        after = lock_b;
    }
    const Json off = Json::object({{"enabled", false}});
    const bool changes = !((lock_c.truthy() ? lock_c : off) == (after.truthy() ? after : off)) && (lock_c.truthy() || after.truthy());
    out.set("app_lock", Json::object({{"current", lock_c}, {"after", after}, {"changes", changes}}));
    std::string tag = "bundled";
    if (auto t = fs::read_file(env.data / "runtime" / "llama-runtime.json", 1024 * 1024)) {
        if (auto j = Json::parse(*t); j && j->is_object()) tag = j->find("tag") != nullptr ? py::str((*j)["tag"]) : "bundled";
    }
    std::int64_t presets = 0;
    if (auto ini = fs::read_file(content / "config" / "models.ini", kMaxIniBytes)) {
        std::size_t start = 0;
        const std::string& s = *ini;
        while (start <= s.size()) {
            std::size_t e = s.find_first_of("\r\n", start);
            if (e == std::string::npos) e = s.size();
            std::string_view line(s.data() + start, e - start);
            while (!line.empty() && (line.front() == ' ' || line.front() == '\t' || line.front() == '\f' || line.front() == '\v')) line.remove_prefix(1);
            if (line.starts_with('[')) ++presets;
            if (e >= s.size()) break;
            start = e + ((s[e] == '\r' && e + 1 < s.size() && s[e + 1] == '\n') ? 2 : 1);
        }
    }
    out.set("llama_runtime", Json::object({
        {"selected", py::head(tag, 40)}, {"changed", false}, {"presets", presets},
        {"note", presets != 0 ? "The selected llama.cpp runtime is not part of a backup and stays as it is; the model presets (models.ini) are replaced."
                              : "The selected llama.cpp runtime is not part of a backup and stays as it is."}}));
    bool runs = !out["hooks"].items().empty() || !out["stdio_servers"].items().empty() || !out["custom_tools"].items().empty();
    for (const Json& m : out["mcp_servers"].items()) runs = runs || m["command"].truthy();
    out.set("runs_commands", runs);
    return out;
}

// _same_or_holds: by device and inode, never by spelling.
bool same_or_holds(const stdfs::path& dst, const stdfs::path& guarded) {
    const auto lg = osf::lstat(guarded);
    if (!lg) return false;
    const auto ld = osf::lstat(dst);
    if (!ld) return true;   // cannot tell: refuse
    if (ld->dev == lg->dev && ld->ino == lg->ino) return true;
    if (ld->kind == osf::Kind::link) return false;
    const auto sd = osf::stat(dst), sg = osf::stat(guarded);
    if (!sd || !sg) return true;
    if (sd->dev == sg->dev && sd->ino == sg->ino) return true;
    std::error_code e1, e2;
    const auto rd = stdfs::canonical(dst, e1), rg = stdfs::canonical(guarded, e2);
    if (e1 || e2) return true;
    const std::string d = rd.generic_string(), g = rg.generic_string();   // '/' separators on every system
    std::string dprefix = d;
    while (dprefix.ends_with('/')) dprefix.pop_back();
    return d == g || g.starts_with(dprefix + "/");
}

Result<std::vector<std::pair<stdfs::path, stdfs::path>>> restore_plan(const stdfs::path& files, const stdfs::path& data, const stdfs::path& st_dir,
                                                                       const std::vector<stdfs::path>& protect) {
    std::vector<stdfs::path> guarded;
    for (auto d : kNeverDirsSorted) guarded.push_back(data / d);
    for (auto f : kNeverFilesSorted) guarded.push_back(data / f);
    guarded.push_back(st_dir);
    guarded.insert(guarded.end(), protect.begin(), protect.end());
    std::vector<std::pair<stdfs::path, stdfs::path>> plan;
    std::set<std::string> seen;
    std::vector<std::string> names;
    std::error_code ec;
    for (stdfs::directory_iterator it(files, ec), end; !ec && it != end; it.increment(ec)) names.push_back(it->path().filename().string());
    std::ranges::sort(names);
    for (const std::string& name : names) {
        const stdfs::path entry = files / name;
        const auto le = osf::lstat(entry);
        const std::string h = py::head(name, 80);
        if (!le || !(le->kind == osf::Kind::dir || le->kind == osf::Kind::file)) {
            return std::unexpected(backup_error(std::format("Refused: {} in the staged backup is not a plain file or folder.", h)));
        }
        const bool is_file = le->kind == osf::Kind::file;
        if (never_restored_name(name, is_file) || seen.contains(py::fold(name))) {
            return std::unexpected(backup_error(std::format("Refused: {} is never restored from files/. Nothing was changed.", h)));
        }
        seen.insert(py::fold(name));
        const stdfs::path dst = data / name;
        if (lexists(dst)) {
            for (const auto& g : guarded) {
                if (same_or_holds(dst, g)) {
                    return std::unexpected(backup_error(std::format("Refused: {} would replace {}, which a restore never touches. Nothing was changed.",
                                                                    h, g.filename().string())));
                }
            }
            const auto ld = osf::lstat(dst);
            if (is_file && ld && ld->kind == osf::Kind::dir) {
                return std::unexpected(backup_error(std::format("Refused: {} is a file in the backup and a folder here. Nothing was changed.", h)));
            }
        }
        plan.emplace_back(entry, dst);
    }
    return plan;
}

std::int64_t keep_secret_files(const stdfs::path& old, const stdfs::path& fresh) {
    std::vector<stdfs::path> files;
    walk_regular_files(old, files);
    std::int64_t n = 0;
    for (const auto& f : files) {
        if (!sub_secret_file_name(f.filename().string())) continue;
        const stdfs::path target = fresh / f.lexically_relative(old);
        if (lexists(target)) continue;
        if (!fs::create_directories(target.parent_path(), 0700)) continue;
        auto data = fs::read_file(f, SIZE_MAX, false);
        if (!data || !fs::write_file_atomic(target, *data, 0600)) continue;
        ++n;
    }
    return n;
}

Status sql_ok(const Result<db::ExecResult>& r) {
    if (!r) return std::unexpected(r.error());
    return {};
}

}   // namespace

Result<Json> preview(const Staged& st, const Env& env) {
    const stdfs::path content = st.dir / "content";
    const Json a_counts = counts(content / "db" / "astrala.db"), c_counts = counts(env.data / "astrala.db");
    const Json a_dirs = dir_summary(content / "files"), c_dirs = dir_summary(env.data);
    const Json& m = st.manifest;
    std::vector<std::string> replaced, kept;
    for (const auto& [d, v] : a_dirs.members()) replaced.push_back(d);
    for (const auto& [d, v] : c_dirs.members()) {
        if (!a_dirs.contains(d)) kept.push_back(d);
    }
    std::ranges::sort(replaced);
    std::ranges::sort(kept);
    Json tables = Json::array();
    for (const std::string_view t : kCountTables) {
        if (a_counts.contains(t) || c_counts.contains(t)) {
            tables.push_back(Json::object({{"table", t}, {"backup", a_counts[t]}, {"current", c_counts[t]}}));
        }
    }
    Json folders = Json::array();
    for (const auto& d : replaced) folders.push_back(Json::object({{"folder", d}, {"backup", a_dirs[d]}, {"current", c_dirs[d]}, {"action", "replace"}}));
    for (const auto& d : kept) folders.push_back(Json::object({{"folder", d}, {"backup", Json()}, {"current", c_dirs[d]}, {"action", "keep"}}));
    Json backup = Json::object();
    for (const std::string_view k : {"app_version", "schema_version", "created_at", "kind", "note", "options", "secrets", "encrypted"}) backup.set(k, m[k]);
    const std::int64_t sv = m["schema_version"].truthy() ? py::to_int(m["schema_version"]).value_or(0) : 0;
    const bool uploaded = st.source.starts_with("uploaded-") || (m["kind"].is_string() && m["kind"].str() == "uploaded");
    return Json::object({
        {"token", st.token}, {"source", st.source}, {"backup", std::move(backup)},
        {"current", Json::object({{"app_version", env.app_version}, {"schema_version", env.schema_version}})},
        {"migrate", sv < env.schema_version}, {"tables", std::move(tables)}, {"folders", std::move(folders)},
        {"config", lexists(content / "config" / "config.json")}, {"presets", lexists(content / "config" / "models.ini")},
        {"secrets_note", m["secrets"].truthy() ? Json()
                         : Json("This backup has no secrets: passwords, API keys, web keys and provider keys of accounts and providers that "
                                "also exist here are kept from this instance; others must be set again.")},
        {"installs", installs(st, env)},
        {"automations_default", uploaded ? "off" : "keep"},
    });
}

Result<Json> apply(const Staged& st, const Env& env, const ApplyHooks& hooks, const std::vector<stdfs::path>& protect, bool automations_off) {
    const stdfs::path content = st.dir / "content";
    Json report = Json::object({{"steps", Json::array()}});
    auto step = [&](std::string s) { report.find_mutable("steps")->push_back(Json(std::move(s))); };
    const bool no_secrets = !st.manifest["secrets"].truthy();
    const stdfs::path files = content / "files";
    std::vector<std::pair<stdfs::path, stdfs::path>> plan;
    std::error_code ec;
    if (stdfs::is_directory(files, ec) && !is_symlink_path(files)) {
        auto p = restore_plan(files, env.data, st.dir, protect);   // refuses before anything changes
        if (!p) return std::unexpected(p.error());
        plan = std::move(*p);
    }
    const stdfs::path sdb = content / "db" / "astrala.db";
    if (auto v = db::verify_file(sdb); !v) {
        return std::unexpected(backup_error(std::format("Refused: the backup's database is damaged ({}). Nothing was changed.", v.error().message)));
    }
    {
        auto con = db::Database::open(sdb, db::OpenOptions{.read_only = false, .create = false, .app_pragmas = false});
        if (!con) return std::unexpected(con.error());
        // The core migration (Python: DB(paths.DB_PATH) inside _after_db) runs on the staged copy, before the live
        // database is touched: a backup whose database cannot be upgraded is refused and nothing changes. Python
        // would migrate after the swap and answer 500 with the data already replaced.
        if (auto m = db::apply_core_schema(*con); !m) {
            return std::unexpected(backup_error(std::format("Refused: the backup's database could not be upgraded ({}). Nothing was changed.",
                                                            m.error().message)));
        } else {
            Json migrated = Json::array();
            for (auto n : m->migrated) migrated.push_back(n);
            report.set("migrated", std::move(migrated));
        }
        auto tx = con->transaction();
        if (!tx) return std::unexpected(tx.error());
        if (no_secrets) {
            auto dropped = strip_db_secrets(*con, false);
            if (!dropped) return std::unexpected(dropped.error());
            report.set("secrets_dropped", *dropped);
            auto kept = merge_db_secrets(*con, env.data / "astrala.db");
            if (!kept) return std::unexpected(kept.error());
            report.set("secrets_kept", *kept);
            auto off = switch_off(*con, std::nullopt, true);
            if (!off) return std::unexpected(off.error());
            if (*off != 0) step(std::format("{} hook(s) / stdio server(s) with masked secrets switched off: set them again", *off));
        }
        if (automations_off) {
            auto off = switch_off(*con, env.data / "astrala.db", false);
            if (!off) return std::unexpected(off.error());
            report.set("automations_off", *off);
            if (*off != 0) step(std::format("{} new hook(s) / stdio server(s) restored switched off: review and enable them", *off));
        }
        const auto tables = table_names(*con);
        for (const std::string_view t : kTransient) {
            if (tables.contains(std::string(t))) {
                if (auto s = sql_ok(con->execute(std::format("DELETE FROM {}", t))); !s) return std::unexpected(s.error());
            }
        }
        if (auto s = tx->commit(); !s) return std::unexpected(s.error());
    }
    // The live database: the server's open connection (hooks.live) or a connection opened here.
    std::optional<db::Database> own;
    db::Database* live = hooks.live;
    if (live == nullptr) {
        auto o = db::Database::open(env.data / "astrala.db", db::OpenOptions{.busy_timeout_ms = 60000});
        if (!o) return std::unexpected(o.error());
        own.emplace(std::move(*o));
        live = &*own;
    }
    if (auto s = db::restore_from(*live, sdb); !s) return std::unexpected(s.error());
    {
        const auto tables = table_names(*live);
        for (const std::string_view t : kTransient) {
            if (tables.contains(std::string(t))) (void)live->execute(std::format("DELETE FROM {}", t));
        }
    }
    step("database restored");
    if (hooks.after_db) {   // every feature's schema and the end of every login session (dataops._after_db)
        auto r = hooks.after_db();
        if (!r) return std::unexpected(r.error());
    } else {
        auto r = db::apply_core_schema(*live);   // already migrated on the staged copy: a no-op
        if (!r) return std::unexpected(r.error());
    }
    own.reset();

    const stdfs::path cfg_src = content / "config" / "config.json";
    if (lexists(cfg_src)) {
        auto text = fs::read_file(cfg_src, kMaxConfigBytes);
        if (!text) return std::unexpected(text.error());
        auto restored = Json::parse(*text, Json::ParseOptions{.max_depth = 512, .max_bytes = kMaxConfigBytes});
        if (!restored) return std::unexpected(backup_error(std::format("The backup's settings are not valid JSON ({}).", restored.error().message)));
        Json cfg = std::move(*restored);
        if (no_secrets) {
            Json current = Json::object();
            if (auto ct = fs::read_file(env.data / "config.json", kMaxConfigBytes)) {
                if (auto cj = Json::parse(*ct)) current = std::move(*cj);
            }
            cfg = merge_config_secrets(scrub(cfg).first, current);
        }
        if (auto s = fs::write_file_atomic(env.data / "config.json", py::dumps_utf8(cfg, 1), 0600); !s) return std::unexpected(s.error());
        step("settings restored");
    }
    const stdfs::path ini = content / "config" / "models.ini";
    if (lexists(ini)) {
        auto text = fs::read_file(ini, kMaxIniBytes, false);
        if (!text) return std::unexpected(text.error());
        if (auto s = fs::write_file_atomic(env.data / "models.ini", *text, 0600); !s) return std::unexpected(s.error());
        step("model presets restored");
    }
    if (!plan.empty()) {
        const stdfs::path trash = st.dir / "replaced";
        stdfs::create_directory(trash, ec);
        for (const auto& [entry, dst] : plan) {
            if (is_symlink_path(dst)) stdfs::remove(dst, ec);
            const auto le = osf::lstat(entry);
            if (!le) continue;
            if (le->kind == osf::Kind::dir) {
                std::optional<stdfs::path> old;
                if (lexists(dst)) {
                    old = trash / entry.filename();
                    stdfs::rename(dst, *old, ec);
                    if (ec) return std::unexpected(Error{"io", std::format("could not move {} aside: {}", dst.string(), ec.message()), 500});
                }
                stdfs::rename(entry, dst, ec);
                if (ec) return std::unexpected(Error{"io", std::format("could not restore {}: {}", dst.string(), ec.message()), 500});
                if (old && no_secrets && stdfs::is_directory(*old, ec)) (void)keep_secret_files(*old, dst);
                step(std::format("{}/ restored", entry.filename().string()));
            } else if (le->kind == osf::Kind::file) {
                stdfs::rename(entry, dst, ec);
                if (ec) return std::unexpected(Error{"io", std::format("could not restore {}: {}", dst.string(), ec.message()), 500});
                osf::set_mode(dst, 0600);
                step(std::format("{} restored", entry.filename().string()));
            }
        }
    }
    (void)fs::remove_tree(st.dir);
    return report;
}

}   // namespace astrala::feat_dataops
