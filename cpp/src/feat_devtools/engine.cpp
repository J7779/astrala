// WP-16 feat_devtools: the workbench engine. Python reference: astrala/devtools.py (2026-12-09), with
// astrala/workspace.py validate_cwd and the round-6 folder guards (tools.inside_any, codeenv.refusal).
#include "astrala/feat_devtools/devtools.hpp"

#if ASTRALA_WINDOWS
#include <windows.h>
#else
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <chrono>
#include <format>
#include <fstream>
#include <map>
#include <set>
#include <system_error>

#include "astrala/base/encoding.hpp"
#include "astrala/base/fs.hpp"
#include "astrala/base/text.hpp"
#include "astrala/crypto/hash.hpp"
#include "astrala/db/database.hpp"
#include "astrala/db/json.hpp"
#include "astrala/feat_agent/tools.hpp"
#include "astrala/feat_devtools/gitops.hpp"
#include "astrala/textlib/diff.hpp"
#include "astrala/textlib/glob.hpp"
#include "astrala/textlib/regex.hpp"
#include "internal.hpp"

namespace astrala::feat_devtools {

namespace fs = std::filesystem;

namespace {

constexpr std::string_view kSchema = R"(
CREATE TABLE IF NOT EXISTS devtools_roots (
    id INTEGER PRIMARY KEY AUTOINCREMENT, user_id TEXT NOT NULL, path TEXT NOT NULL, created REAL NOT NULL);
CREATE INDEX IF NOT EXISTS devtools_roots_user ON devtools_roots(user_id);
CREATE TABLE IF NOT EXISTS devtools_review (
    user_id TEXT NOT NULL, session_id TEXT NOT NULL, path TEXT NOT NULL, existed INTEGER NOT NULL, base BLOB,
    updated REAL NOT NULL, PRIMARY KEY (user_id, session_id, path));
)";

std::unexpected<Error> invalid(std::string message, int status = 400) {
    return std::unexpected<Error>(Error{"invalid", std::move(message), status});
}

constexpr std::string_view kSecretNames[] = {".env", ".env.*", "*.env", "*.pem", "*.key", "*.p12", "*.pfx", "id_rsa*",
                                             "id_ed25519*", "id_ecdsa*", ".netrc", ".npmrc", ".pypirc", "credentials",
                                             "credentials.*", "*.keystore", ".htpasswd", "secrets.*", "*secret*.json",
                                             "*.kdbx", ".git-credentials"};

constexpr std::pair<std::string_view, std::string_view> kLangs[] = {
    {".py", "python"}, {".js", "js"}, {".mjs", "js"}, {".cjs", "js"}, {".ts", "ts"}, {".tsx", "ts"}, {".jsx", "js"},
    {".json", "json"}, {".rs", "rust"}, {".go", "go"}, {".rb", "ruby"}, {".java", "java"}, {".kt", "kotlin"},
    {".swift", "swift"}, {".c", "c"}, {".h", "c"}, {".cc", "cpp"}, {".cpp", "cpp"}, {".hpp", "cpp"}, {".cs", "cs"},
    {".php", "php"}, {".sh", "sh"}, {".zsh", "sh"}, {".bash", "sh"}, {".yml", "yaml"}, {".yaml", "yaml"},
    {".toml", "toml"}, {".ini", "ini"}, {".sql", "sql"}, {".md", "markdown"}, {".html", "html"}, {".css", "css"},
    {".r", "r"}, {".pl", "perl"}, {".lua", "lua"}, {".dart", "dart"}, {".scala", "scala"}};

const std::string kLargeNote = "More than 20,000 lines: accept or reject this file as a whole (or review it in the Git panel).";

#if ASTRALA_WINDOWS
// The same questions on Windows (links followed except by is_link, which also answers for junctions).
bool path_exists(const fs::path& p) {
    std::error_code ec;
    return fs::exists(fs::status(p, ec));
}
bool is_dir(const fs::path& p) {
    std::error_code ec;
    return fs::is_directory(fs::status(p, ec));
}
bool is_file(const fs::path& p) {
    std::error_code ec;
    return fs::is_regular_file(fs::status(p, ec));
}
bool is_link(const fs::path& p) {
    const DWORD a = ::GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}
std::optional<std::uint64_t> size_of(const fs::path& p) {
    std::error_code ec;
    const auto n = fs::file_size(p, ec);
    if (ec) return std::nullopt;
    return static_cast<std::uint64_t>(n);
}
#else
bool path_exists(const fs::path& p) {
    struct stat st {};
    return ::stat(p.c_str(), &st) == 0;
}
bool is_dir(const fs::path& p) {
    struct stat st {};
    return ::stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}
bool is_file(const fs::path& p) {
    struct stat st {};
    return ::stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}
bool is_link(const fs::path& p) {
    struct stat st {};
    return ::lstat(p.c_str(), &st) == 0 && S_ISLNK(st.st_mode);
}
std::optional<std::uint64_t> size_of(const fs::path& p) {
    struct stat st {};
    if (::stat(p.c_str(), &st) != 0) return std::nullopt;
    return static_cast<std::uint64_t>(st.st_size);
}
#endif

std::optional<std::string> read_bytes(const fs::path& p, std::size_t cap = std::size_t{1} << 31) {
    auto r = read_file(p, cap, true);
    if (!r) return std::nullopt;
    return std::move(*r);
}

std::string py_lower(std::string_view s) { return to_lower_ascii(s); }

double now_seconds() {
    return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
}

textlib::Regex rx(std::string_view pattern, unsigned flags = 0, bool lookaround = false) {
    auto r = textlib::Regex::compile(pattern, textlib::RegexOptions{flags, lookaround});
    if (!r) std::abort();   // fixed patterns of this file; a failure is a programming error caught by the tests
    return std::move(*r);
}

std::vector<std::string_view> split_keep(std::string_view s) { return textlib::split_lines(s, true, true); }

bool has_nul_prefix(std::string_view b, std::size_t n) { return b.substr(0, n).find('\0') != std::string_view::npos; }

}   // namespace

std::string_view schema_sql() noexcept { return kSchema; }

// ------------------------------------------------------------------------------------------------ settings

Json default_settings() {
    return Json::object({{"default_cwd", ""},
                         {"features", Json::object({{"files", true}, {"git", true}, {"review", true}, {"terminal", true},
                                                    {"project", true}})},
                         {"commit_style", "conventional"},
                         {"limits", Json::object({{"command_timeout", 300}, {"max_output_kb", 1024}, {"max_file_kb", 2048}})}});
}

namespace {
struct LimitRange {
    std::string_view key;
    std::int64_t lo, hi;
};
constexpr LimitRange kLimits[] = {{"command_timeout", 5, 3600}, {"max_output_kb", 16, 16384}, {"max_file_kb", 16, 20480}};

// Python int(v) for JSON values: ints, floats (truncated), numeric strings; else nullopt.
std::optional<std::int64_t> py_int(const Json& v) {
    if (v.is_bool()) return v.bool_or(false) ? 1 : 0;
    if (v.is_int()) return v.int_or(0);
    if (v.is_number()) {
        const double d = v.double_or(0);
        if (!(d > -9e18 && d < 9e18)) return std::nullopt;
        return static_cast<std::int64_t>(d);
    }
    if (v.is_string()) {
        const std::string t(trim(v.str()));
        std::size_t i = (t.starts_with("-") || t.starts_with("+")) ? 1 : 0;
        if (i >= t.size() || t.size() > 18) return std::nullopt;
        std::int64_t acc = 0;
        for (; i < t.size(); ++i) {
            if (t[i] == '_' ) continue;
            if (t[i] < '0' || t[i] > '9') return std::nullopt;
            acc = acc * 10 + (t[i] - '0');
        }
        return t.starts_with("-") ? -acc : acc;
    }
    return std::nullopt;
}
}   // namespace

Result<Json> clean_settings(const Json& body) {
    Json out = default_settings();
    if (!body.is_object()) return invalid("Settings must be an object.");
    if (body.contains("default_cwd")) {
        const Json& v = body["default_cwd"];
        if (!v.is_string() || utf8_length(v.str()) > kMaxCwdLength || v.str().find('\0') != std::string::npos)
            return invalid("default_cwd must be a folder path.");
        out.set("default_cwd", std::string(trim(v.str())));
    }
    if (const Json* f = body.find("features"); f && f->truthy()) {
        if (!f->is_object()) return invalid("Settings must be an object.");
        Json feats = out["features"];
        for (const auto& [k, v] : f->members()) {
            if (feats.contains(k)) feats.set(k, v.truthy());
        }
        out.set("features", feats);
    }
    if (const Json* cs = body.find("commit_style"); cs && !cs->is_null()) {
        const std::string s = cs->is_string() ? cs->str() : std::string();
        if (s != "conventional" && s != "plain" && s != "detailed")
            return invalid("commit_style must be one of conventional, plain, detailed");
        out.set("commit_style", s);
    }
    if (const Json* l = body.find("limits"); l && l->truthy()) {
        if (!l->is_object()) return invalid("Settings must be an object.");
        Json lim = out["limits"];
        for (const auto& [k, v] : l->members()) {
            for (const auto& r : kLimits) {
                if (r.key != k) continue;
                auto n = py_int(v);
                if (!n) return invalid(std::format("limits.{} must be a number.", k));
                lim.set(k, std::clamp(*n, r.lo, r.hi));
            }
        }
        out.set("limits", lim);
    }
    return out;
}

Json load_settings(db::Database& db) {
    auto raw = db::kv_get(db, kSettingsKey, Json());
    Json v = raw ? *raw : Json();
    if (v.is_string()) {
        auto p = Json::parse(v.str());
        v = p ? *p : Json();
    }
    auto c = clean_settings(v.is_object() ? v : Json::object());
    return c ? *c : default_settings();
}

Result<Json> save_settings(db::Database& db, const Json& body, const fs::path& data_dir) {
    if (!body.is_object()) return invalid("Settings must be an object.");
    const Json cur = load_settings(db);
    Json merged = cur;
    for (const auto& [k, v] : body.members()) {
        if (cur.contains(k)) merged.set(k, v);
    }
    Json feats = cur["features"];
    if (const Json* f = body.find("features"); f && f->is_object())
        for (const auto& [k, v] : f->members()) feats.set(k, v);
    merged.set("features", feats);
    Json lim = cur["limits"];
    if (const Json* l = body.find("limits"); l && l->is_object())
        for (const auto& [k, v] : l->members()) lim.set(k, v);
    merged.set("limits", lim);
    auto clean = clean_settings(merged);
    if (!clean) return clean;
    if (!(*clean)["default_cwd"].str().empty()) {
        auto v = validate_dir((*clean)["default_cwd"], data_dir);
        if (!v) return std::unexpected(Error{"invalid", v.error().message, 400});
        clean->set("default_cwd", v->string());
    }
    if (auto st = db::kv_set(db, kSettingsKey, *clean); !st) return std::unexpected(st.error());
    return clean;
}

// ------------------------------------------------------------------------------------------------ roots

Result<fs::path> validate_dir(const Json& path, const fs::path& data_dir) {
    // workspace.validate_cwd
    if (path.is_null() || (path.is_string() && path.str().empty())) return invalid("Choose a folder.");
    if (!path.is_string() || utf8_length(path.str()) > kMaxCwdLength || path.str().find('\0') != std::string::npos)
        return invalid("The working directory must be a folder path.");
    const std::string given = path.str();
    const fs::path p(feat_agent::expand_user(trim(given)));
    if (!p.is_absolute()) return invalid("The working directory must be an absolute path.");
    std::error_code ec;
    const fs::path rp = fs::canonical(p, ec);
    if (ec) return invalid(std::format("The working directory does not exist: {}", given));
    if (!is_dir(rp)) return invalid(std::format("Not a folder: {}", given));
    if (feat_agent::is_root(rp)) return invalid("The file-system root cannot be a working directory.");
    if (feat_agent::inside_any(rp, {data_dir})) return invalid("Astrala's data folder cannot be a working directory.");
    // The agent package's folder rules (AG-2 / AG-6): protected folders by file identity; fails closed.
    if (auto why = feat_agent::folder_refusal(rp.string(), data_dir)) return invalid(*why);
    return rp;
}

Result<Json> list_roots(db::Database& db, std::string_view user, std::string_view default_cwd, const fs::path& data_dir) {
    auto rows = db.query("SELECT id, path, created FROM devtools_roots WHERE user_id=? ORDER BY id", {std::string(user)});
    if (!rows) return std::unexpected(rows.error());
    if (rows->empty() && !default_cwd.empty()) {
        if (!add_root(db, user, Json(default_cwd), data_dir)) return Json::array();
        rows = db.query("SELECT id, path, created FROM devtools_roots WHERE user_id=? ORDER BY id", {std::string(user)});
        if (!rows) return std::unexpected(rows.error());
    }
    Json out = Json::array();
    for (const auto& r : *rows) {
        const std::string path(r.text_or("path", ""));
        std::string name = fs::path(path).filename().string();
        if (name.empty()) name = path;
        out.push_back(Json::object({{"id", r.int_or("id", 0)}, {"path", path}, {"created", r.double_or("created", 0)},
                                    {"name", name}, {"exists", is_dir(path)}}));
    }
    return out;
}

Result<Json> add_root(db::Database& db, std::string_view user, const Json& path, const fs::path& data_dir) {
    auto v = validate_dir(path, data_dir);
    if (!v) return std::unexpected(v.error());
    const std::string vs = v->string();
    auto row = db.one("SELECT id FROM devtools_roots WHERE user_id=? AND path=?", {std::string(user), vs});
    if (!row) return std::unexpected(row.error());
    if (*row) return Json::object({{"id", (*row)->int_or("id", 0)}, {"path", vs}});
    auto n = db.one("SELECT COUNT(*) AS n FROM devtools_roots WHERE user_id=?", {std::string(user)});
    if (!n) return std::unexpected(n.error());
    if (*n && std::cmp_greater_equal((*n)->int_or("n", 0), kMaxRoots)) return invalid("At most 50 working directories.");
    auto id = db.insert("devtools_roots", {{"user_id", std::string(user)}, {"path", vs}, {"created", now_seconds()}});
    if (!id) return std::unexpected(id.error());
    return Json::object({{"id", *id}, {"path", vs}});
}

Result<bool> remove_root(db::Database& db, std::string_view user, std::int64_t rid) {
    auto r = db.execute("DELETE FROM devtools_roots WHERE id=? AND user_id=?", {rid, std::string(user)});
    if (!r) return std::unexpected(r.error());
    return r->rowcount > 0;
}

Result<fs::path> get_root(db::Database& db, std::string_view user, const Json& rid, const fs::path& data_dir) {
    std::optional<std::int64_t> id;
    if (rid.is_int()) id = rid.int_or(0);
    else if (rid.is_string() || rid.is_number() || rid.is_bool()) id = py_int(rid);
    if (!id) return invalid("Choose a working directory.", 400);
    auto row = db.one("SELECT path FROM devtools_roots WHERE id=? AND user_id=?", {*id, std::string(user)});
    if (!row) return std::unexpected(row.error());
    if (!*row) return invalid("No such working directory.", 404);
    return validate_dir(Json(std::string((*row)->text_or("path", ""))), data_dir);
}

Result<fs::path> resolve_in(const fs::path& root, const Json& rel, const fs::path& data_dir, bool must_exist) {
    if (rel.is_null() || (rel.is_string() && (rel.str().empty() || rel.str() == "."))) return root;
    if (!rel.is_string() || rel.str().find('\0') != std::string::npos || utf8_length(rel.str()) > kMaxRelPath ||
        rel.str().starts_with("/") || rel.str().starts_with("~"))
        return invalid("Paths are relative to the working directory.");
    const fs::path p = detail::resolved(root / rel.str());
    if (!detail::under_or_equal(p, root)) return invalid("That path is outside the working directory.", 403);
    if (feat_agent::inside_any(p, {data_dir})) return invalid("Astrala's data folder is not readable here.", 403);
    if (must_exist && !path_exists(p)) return invalid("No such file.", 404);
    return p;
}

namespace {
std::string rel_of(const fs::path& root, const fs::path& p) {
    if (p == root) return {};
    return p.lexically_relative(root).generic_string();
}
}   // namespace

// ------------------------------------------------------------------------------------------------ tree, viewer

bool is_secret_name(std::string_view name) {
    const std::string low = py_lower(name);
    if (low == ".env.example" || low == ".env.sample" || low == ".env.template") return false;
    return std::ranges::any_of(kSecretNames, [&](std::string_view pat) { return textlib::fnmatchcase(low, pat); });
}

std::string lang_of(std::string_view name) {
    const std::string low = py_lower(name);
    if (low == "makefile" || low == "gnumakefile") return "make";
    if (low == "dockerfile") return "dockerfile";
    const std::string ext = fs::path(low).extension().string();
    for (auto [k, v] : kLangs) {
        if (k == ext) return std::string(v);
    }
    return "text";
}

namespace {

std::set<std::string> ignored_paths(const fs::path& root, const std::vector<std::string>& rels) {
    if (rels.empty() || !git::toplevel(root)) return {};
    std::string input;
    for (std::size_t i = 0; i < rels.size(); ++i) {
        if (i) input += '\0';
        input += rels[i];
    }
    git::GitOptions o;
    o.stdin_data = std::move(input);
    o.check = false;
    o.timeout = std::chrono::seconds(kIgnoreGitTimeout);
    o.literal = false;
    auto r = git::git(root, {"check-ignore", "-z", "--stdin"}, o);
    if (!r) return {};
    std::set<std::string> out;
    std::string_view rest = r->out;
    while (!rest.empty()) {
        const auto z = rest.find('\0');
        if (z != 0) out.emplace(rest.substr(0, z));
        if (z == std::string_view::npos) break;
        rest = rest.substr(z + 1);
    }
    return out;
}

}   // namespace

Result<Json> list_dir(const fs::path& root, const Json& rel, bool show_ignored, const fs::path& data_dir) {
    auto d = resolve_in(root, rel, data_dir);
    if (!d) return std::unexpected(d.error());
    if (!is_dir(*d)) return invalid("Not a folder.");
    struct Entry {
        std::string name;
        bool dir_nofollow;
    };
    std::vector<Entry> names;
#if ASTRALA_WINDOWS
    {
        std::error_code ec;
        for (auto it = fs::directory_iterator(*d, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
            const std::string n = it->path().filename().string();
            std::error_code sec;
            const auto st = it->symlink_status(sec);
            const DWORD a = ::GetFileAttributesW(it->path().c_str());
            const bool dir = !sec && fs::is_directory(st) && a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_REPARSE_POINT) == 0;
            names.push_back({n, dir});
        }
        if (ec) return invalid(std::format("Cannot list this folder: {}", ec.message()));
    }
#else
    {
        DIR* raw = ::opendir(d->c_str());
        if (raw == nullptr) return invalid(std::format("Cannot list this folder: {}", std::strerror(errno)));
        while (dirent* e = ::readdir(raw)) {
            const std::string n(e->d_name, ::strnlen(e->d_name, sizeof(e->d_name)));
            if (n == "." || n == "..") continue;
            struct stat st {};
            const bool dir = ::lstat((*d / n).c_str(), &st) == 0 && S_ISDIR(st.st_mode);
            names.push_back({n, dir});
        }
        ::closedir(raw);
    }
#endif
    std::ranges::sort(names, [](const Entry& a, const Entry& b) {
        if (a.dir_nofollow != b.dir_nofollow) return a.dir_nofollow;
        return py_lower(a.name) < py_lower(b.name);
    });
    Json entries = Json::array();
    std::vector<std::string> keys;
    for (std::size_t i = 0; i < names.size() && i < kTreeScan; ++i) {
        const auto& e = names[i];
        if (e.name == ".git") continue;
        const fs::path full = *d / e.name;
        const fs::path target = detail::resolved(full);
        const bool outside = !detail::under_or_equal(target, root) || feat_agent::inside_any(target, {data_dir});
        const bool dir = is_dir(full) && !outside;
        Json size;
        if (is_file(full) && !outside) size = Json(static_cast<std::int64_t>(size_of(full).value_or(0)));
        const std::string path = rel_of(root, *d / e.name);
        entries.push_back(Json::object({{"name", repair_utf8(e.name)}, {"path", repair_utf8(path)}, {"dir", dir},
                                        {"link", is_link(full)}, {"outside", outside},
                                        {"secret", !dir && is_secret_name(e.name)}, {"size", size}}));
        keys.push_back(path + (dir ? "/" : ""));
    }
    const std::set<std::string> ignored = show_ignored ? std::set<std::string>() : ignored_paths(root, keys);
    Json shown = Json::array();
    std::size_t kept = 0;
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const Json& x = entries[i];
        const std::string& path = x["path"].str();
        if (ignored.contains(keys[i]) || ignored.contains(path)) continue;
        ++kept;
        if (shown.size() < kTreeShown) shown.push_back(x);
    }
    return Json::object({{"path", repair_utf8(rel_of(root, *d))}, {"entries", shown},
                         {"hidden", static_cast<std::int64_t>(entries.size() - kept)},
                         {"truncated", entries.size() > kTreeShown}});
}

Result<Json> read_text(const fs::path& root, const Json& rel, bool reveal, std::int64_t max_kb, const fs::path& data_dir) {
    auto p = resolve_in(root, rel, data_dir);
    if (!p) return std::unexpected(p.error());
    if (is_dir(*p)) return invalid("That is a folder.");
    const auto size = size_of(*p);
    if (!size) return std::unexpected(Error{"io", "No such file.", 400});
    const std::string name = p->filename().string();
    Json out = Json::object({{"path", repair_utf8(rel_of(root, *p))}, {"size", static_cast<std::int64_t>(*size)},
                             {"lang", lang_of(name)}, {"secret", is_secret_name(name)}});
    if (out["secret"].bool_or(false) && !reveal) {
        out.set("hidden", true);
        return out;
    }
    if (std::cmp_greater(*size, max_kb * 1024)) {
        out.set("too_large", true);
        return out;
    }
    auto data = read_bytes(*p, static_cast<std::size_t>(*size) + 1);
    if (!data) return std::unexpected(Error{"io", "That file cannot be read.", 400});
    if (has_nul_prefix(*data, kBinarySniff)) {
        out.set("binary", true);
        return out;
    }
    const std::string text = repair_utf8(*data);
    out.set("text", text);
    out.set("crlf", text.find("\r\n") != std::string::npos);
    out.set("lines", static_cast<std::int64_t>(std::ranges::count(text, '\n') + 1));
    return out;
}

Result<Json> search(const fs::path& root, const Json& query, std::string_view glob, bool regex, bool case_sensitive,
                    const Json& sub, const fs::path& data_dir) {
    if (!query.is_string() || query.str().empty() || utf8_length(query.str()) > kSearchMaxQuery)
        return invalid("Type something to search for (at most 500 characters).");
    std::string pattern;
    if (regex) {
        pattern = query.str();
    } else {
        // re.escape: every character except ASCII letters, digits and '_' is escaped (non-ASCII kept).
        for (const char ch : query.str()) {
            const auto c = static_cast<unsigned char>(ch);
            if (!(std::isalnum(c) || c == '_' || c >= 0x80)) pattern += '\\';
            pattern += static_cast<char>(c);
        }
    }
    if (auto c = textlib::Regex::compile(pattern); !c) return invalid(std::format("Bad regular expression: {}", c.error().message));
    auto base = resolve_in(root, sub, data_dir);
    if (!base) return std::unexpected(base.error());
    Json args = Json::object({{"pattern", pattern}, {"path", base->string()}, {"case_insensitive", !case_sensitive}});
    if (!glob.empty()) {
        if (utf8_length(glob) > kSearchMaxGlob || glob.find('/') != std::string_view::npos)
            return invalid("The file filter is a name pattern like *.py");
        args.set("glob", std::string(glob));
    }
    feat_agent::ToolEnv env;
    env.cwd = root.string();
    env.data_dir = data_dir;
    auto raw = feat_agent::run_builtin("grep", args, env);
    if (!raw) return std::unexpected(raw.error());
    static const textlib::Regex line_rx = rx(R"(^(.*?):(\d+): (.*)$)");
    Json hits = Json::array();
    for (auto ln : textlib::split_lines(raw->text)) {
        auto m = line_rx.match(ln);
        if (!m || !*m) continue;
        const fs::path p(std::string(*(*m)->group(1)));
        const fs::path rp = detail::resolved(p);
        if (!(detail::under_or_equal(rp, root) && rp != root) || is_secret_name(p.filename().string())) continue;
        std::int64_t line = 0;
        for (char c : *(*m)->group(2)) line = line < (std::int64_t{1} << 50) ? line * 10 + (c - '0') : line;
        std::string text(*(*m)->group(3));
        hits.push_back(Json::object({{"path", rel_of(root, p)}, {"line", line}, {"text", detail::cut_chars(text, kSearchHitChars)}}));
        if (hits.size() >= kSearchMaxHits) break;
    }
    return hits;
}

// ------------------------------------------------------------------------------------------------ hunks

bool too_large(const std::optional<std::string>& base, const std::optional<std::string>& cur) {
    for (const auto* x : {&base, &cur}) {
        if (*x && std::cmp_greater(std::ranges::count(**x, '\n'), kReviewMaxLines)) return true;
    }
    return false;
}

namespace {

Status budget(std::string_view base, std::string_view cur) {
    if (too_large(std::string(base), std::string(cur))) return std::unexpected(Error{"invalid", kLargeNote, 413});
    return {};
}

struct Grouped {
    std::vector<std::string_view> a, b;
    std::vector<std::vector<textlib::Opcode>> groups;
};

Grouped grouped(std::string_view base, std::string_view cur) {
    Grouped g;
    g.a = split_keep(base);
    g.b = split_keep(cur);
    textlib::SequenceMatcher sm(g.a, g.b, false);
    for (auto& grp : sm.grouped_opcodes(3)) {
        if (std::ranges::any_of(grp, [](const textlib::Opcode& o) { return o.tag != textlib::DiffTag::equal; }))
            g.groups.push_back(std::move(grp));
    }
    return g;
}

std::string splice(const std::vector<std::string_view>& src,
                   std::vector<std::tuple<std::size_t, std::size_t, std::vector<std::string_view>>> repl) {
    std::ranges::stable_sort(repl, [](const auto& x, const auto& y) { return std::get<0>(x) < std::get<0>(y); });
    std::string out;
    std::size_t pos = 0;
    for (const auto& [i1, i2, nw] : repl) {
        for (std::size_t k = pos; k < i1 && k < src.size(); ++k) out += src[k];
        for (auto s : nw) out += s;
        pos = i2;
    }
    for (std::size_t k = pos; k < src.size(); ++k) out += src[k];
    return out;
}

std::string show_line(std::string_view line) {
    std::string s = repair_utf8(line);
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n')) s.pop_back();
    return s;
}

}   // namespace

Result<std::vector<std::vector<HunkOp>>> text_hunks(std::string_view base, std::string_view cur) {
    if (auto st = budget(base, cur); !st) return std::unexpected(st.error());
    const Grouped g = grouped(base, cur);
    std::vector<std::vector<HunkOp>> out;
    for (const auto& grp : g.groups) {
        std::vector<HunkOp> ops;
        for (const auto& o : grp) {
            if (o.tag != textlib::DiffTag::equal) ops.push_back({o.i1, o.i2, o.j1, o.j2});
        }
        out.push_back(std::move(ops));
    }
    return out;
}

Result<std::string> apply_hunk(std::string_view base, std::string_view cur, std::int64_t index) {
    auto hunks = text_hunks(base, cur);
    if (!hunks) return std::unexpected(hunks.error());
    if (index < 0 || std::cmp_greater_equal(index, hunks->size())) return invalid("No such hunk.", 404);
    const auto a = split_keep(base), b = split_keep(cur);
    std::vector<std::tuple<std::size_t, std::size_t, std::vector<std::string_view>>> repl;
    for (const auto& o : (*hunks)[static_cast<std::size_t>(index)])
        repl.emplace_back(o.i1, o.i2, std::vector<std::string_view>(b.begin() + static_cast<std::ptrdiff_t>(o.j1),
                                                                    b.begin() + static_cast<std::ptrdiff_t>(o.j2)));
    return splice(a, std::move(repl));
}

Result<std::string> revert_hunk(std::string_view base, std::string_view cur, std::int64_t index) {
    auto hunks = text_hunks(base, cur);
    if (!hunks) return std::unexpected(hunks.error());
    if (index < 0 || std::cmp_greater_equal(index, hunks->size())) return invalid("No such hunk.", 404);
    const auto a = split_keep(base), b = split_keep(cur);
    std::vector<std::tuple<std::size_t, std::size_t, std::vector<std::string_view>>> repl;
    for (const auto& o : (*hunks)[static_cast<std::size_t>(index)])
        repl.emplace_back(o.j1, o.j2, std::vector<std::string_view>(a.begin() + static_cast<std::ptrdiff_t>(o.i1),
                                                                    a.begin() + static_cast<std::ptrdiff_t>(o.i2)));
    return splice(b, std::move(repl));
}

Result<Json> render_hunks(std::string_view base, std::string_view cur) {
    if (auto st = budget(base, cur); !st) return std::unexpected(st.error());
    const Grouped g = grouped(base, cur);
    Json out = Json::array();
    for (const auto& grp : g.groups) {
        Json rows = Json::array();
        std::int64_t added = 0, removed = 0;
        auto add = [&](Json row) {
            const std::string t = row["t"].str();
            if (t == "+") ++added;
            if (t == "-") ++removed;
            if (rows.size() < kReviewRowsPerHunk) rows.push_back(std::move(row));
        };
        for (const auto& o : grp) {
            if (o.tag == textlib::DiffTag::equal) {
                for (std::size_t k = 0; k < o.i2 - o.i1; ++k)
                    add(Json::object({{"t", " "}, {"a", static_cast<std::int64_t>(o.i1 + k + 1)},
                                      {"b", static_cast<std::int64_t>(o.j1 + k + 1)}, {"s", show_line(g.a[o.i1 + k])}}));
                continue;
            }
            for (std::size_t i = o.i1; i < o.i2; ++i)
                add(Json::object({{"t", "-"}, {"a", static_cast<std::int64_t>(i + 1)}, {"s", show_line(g.a[i])},
                                  {"nl", g.a[i].ends_with("\n")}}));
            for (std::size_t j = o.j1; j < o.j2; ++j)
                add(Json::object({{"t", "+"}, {"b", static_cast<std::int64_t>(j + 1)}, {"s", show_line(g.b[j])},
                                  {"nl", g.b[j].ends_with("\n")}}));
        }
        const auto& g0 = grp.front();
        const auto& g1 = grp.back();
        out.push_back(Json::object({{"header", std::format("@@ -{},{} +{},{} @@", g0.i1 + 1, g1.i2 - g0.i1, g0.j1 + 1, g1.j2 - g0.j1)},
                                    {"rows", rows}, {"added", added}, {"removed", removed}}));
    }
    return out;
}

std::string unified(std::string_view base, std::string_view cur, std::string_view path) {
    if (too_large(std::string(base), std::string(cur))) return std::format("--- a/{}\n+++ b/{}\n[{}]", path, path, kLargeNote);
    std::vector<std::string> lines;
    if (auto hs = render_hunks(base, cur)) {
        for (const auto& h : hs->items()) {
            lines.push_back(h["header"].str());
            for (const auto& r : h["rows"].items()) lines.push_back(r["t"].str() + r["s"].str());
        }
    }
    std::string out = std::format("--- a/{}\n+++ b/{}\n", path, path);
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (i) out += '\n';
        out += lines[i];
    }
    return out;
}

std::string pair_hash(const std::optional<std::string>& base, const std::optional<std::string>& cur) {
    crypto::Sha1 h;
    for (const auto* x : {&base, &cur}) {
        if (!*x) {
            h.update(std::string_view("\x01", 1));
        } else {
            const auto d = crypto::sha1(**x);
            std::string part(1, '\0');
            part.append(reinterpret_cast<const char*>(d.data()), d.size());   // digest bytes (C API boundary)
            h.update(part);
        }
    }
    const auto d = h.finish();
    return hex_encode(std::string(reinterpret_cast<const char*>(d.data()), d.size())).substr(0, 16);
}

// ------------------------------------------------------------------------------------------------ review

namespace {

struct Base {
    std::int64_t existed = 0;
    std::optional<std::string> base;
    bool ok = true;
};

std::optional<std::string> blob_of(const db::Value& v) {
    if (v.is_null()) return std::nullopt;
    if (const auto* b = v.as_blob()) return std::string(b->bytes.begin(), b->bytes.end());
    if (const auto* t = v.as_text()) return *t;
    return std::string();
}

Result<std::vector<std::pair<std::string, Base>>> review_bases(db::Database& db, std::string_view user,
                                                               std::string_view session_id, double since) {
    auto rows = db.query("SELECT path, existed, before, ts, id FROM checkpoints WHERE session_id=? AND ts>=? ORDER BY ts, id",
                         {std::string(session_id), since});
    if (!rows) return std::unexpected(rows.error());
    std::vector<std::pair<std::string, Base>> out;
    std::map<std::string, std::size_t> index;
    for (const auto& r : *rows) {
        const std::string path(r.text_or("path", ""));
        if (index.contains(path)) continue;
        Base b;
        b.existed = r.int_or("existed", 0);
        b.base = blob_of(r["before"]);
        b.ok = !(b.existed && !b.base);
        index[path] = out.size();
        out.emplace_back(path, std::move(b));
    }
    auto mine = db.query("SELECT path, existed, base FROM devtools_review WHERE user_id=? AND session_id=?",
                         {std::string(user), std::string(session_id)});
    if (!mine) return std::unexpected(mine.error());
    for (const auto& r : *mine) {
        auto it = index.find(std::string(r.text_or("path", "")));
        if (it == index.end()) continue;
        out[it->second].second = Base{r.int_or("existed", 0), blob_of(r["base"]), true};
    }
    return out;
}

std::optional<std::string> cur_bytes(const fs::path& p) {
    if (!is_file(p)) return std::nullopt;
    return read_bytes(p);
}

bool is_binary(const std::optional<std::string>& b) { return b && !b->empty() && has_nul_prefix(*b, kBinarySniff); }

}   // namespace

Result<Json> review(db::Database& db, std::string_view user, std::string_view session_id, double since,
                    const fs::path& data_dir) {
    auto bases = review_bases(db, user, session_id, since);
    if (!bases) return std::unexpected(bases.error());
    Json files = Json::array();
    for (const auto& [path, b] : *bases) {
        const fs::path p(path);
        const std::optional<std::string> cur =
            feat_agent::inside_any(p, {data_dir}) || !p.is_absolute() ? std::nullopt : cur_bytes(p);
        Json entry = Json::object({{"path", repair_utf8(path)}, {"name", repair_utf8(p.filename().string())},
                                   {"created", !b.existed}, {"deleted", !cur && b.existed != 0}, {"reviewable", b.ok}});
        if (!b.ok) {
            entry.set("pending", true);
            entry.set("note", "Too large to keep a checkpoint: review it in the Git panel.");
            files.push_back(std::move(entry));
            continue;
        }
        const std::string b0 = b.existed ? b.base.value_or("") : std::string();
        const std::string c0 = cur.value_or("");
        if ((!cur && !b.existed) || (b.existed && cur == b.base)) continue;
        entry.set("hash", pair_hash(b.existed ? b.base : std::nullopt, cur));
        if (is_binary(b0) || is_binary(c0)) {
            entry.set("binary", true);
            entry.set("hunks", Json::array());
        } else if (too_large(b0, c0)) {
            entry.set("large", true);
            entry.set("hunks", Json::array());
            entry.set("note", kLargeNote);
        } else {
            auto hs = render_hunks(b0, c0);
            entry.set("hunks", hs ? *hs : Json::array());
        }
        std::int64_t added = 0, removed = 0;
        for (const auto& h : entry["hunks"].items()) {
            added += h["added"].int_or(0);
            removed += h["removed"].int_or(0);
        }
        entry.set("added", added);
        entry.set("removed", removed);
        files.push_back(std::move(entry));
    }
    return files;
}

Result<Json> review_action(db::Database& db, std::string_view user, std::string_view session_id, const Json& path_in,
                           const Json& action_in, const Json& hunk, const Json& expect, double since, const fs::path& data_dir) {
    auto bases = review_bases(db, user, session_id, since);
    if (!bases) return std::unexpected(bases.error());
    const std::string path = path_in.is_string() ? path_in.str() : std::string();
    const Base* found = nullptr;
    if (path_in.is_string()) {
        for (const auto& [k, b] : *bases) {
            if (k == path) found = &b;
        }
    }
    if (found == nullptr) return invalid("That file is not part of this run.", 404);
    const Base b = *found;
    if (!b.ok) return invalid("No checkpoint was kept for this file (too large).", 409);
    const fs::path p(path);
    if (!p.is_absolute() || feat_agent::inside_any(p, {data_dir})) return invalid("That file cannot be changed from here.", 403);
    const std::optional<std::string> cur = cur_bytes(p);
    if (expect.truthy() && (!expect.is_string() || pair_hash(b.existed ? b.base : std::nullopt, cur) != expect.str()))
        return invalid("The file changed since the review was shown. Refresh and try again.", 409);
    const std::string b0 = b.existed ? b.base.value_or("") : std::string();
    const std::string c0 = cur.value_or("");

    auto set_base = [&](const std::optional<std::string>& nb, std::int64_t ne) -> Status {
        db::Value blob = nb ? db::Value(db::Blob{std::vector<std::uint8_t>(nb->begin(), nb->end())}) : db::Value();
        auto r = db.execute("INSERT INTO devtools_review(user_id, session_id, path, existed, base, updated) VALUES (?,?,?,?,?,?) "
                            "ON CONFLICT(user_id, session_id, path) DO UPDATE SET existed=excluded.existed, base=excluded.base, "
                            "updated=excluded.updated",
                            {std::string(user), std::string(session_id), path, ne, std::move(blob), now_seconds()});
        if (!r) return std::unexpected(r.error());
        return {};
    };
    auto write = [&](const std::optional<std::string>& content) -> Status {
        if (!content) {
#if ASTRALA_WINDOWS
            std::error_code rec;
            const auto st = fs::symlink_status(p, rec);
            const DWORD a = ::GetFileAttributesW(p.c_str());
            const bool link = a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
            if (fs::is_regular_file(st) || link) {   // a link (junction too) is removed itself, never what it points to
                if (!fs::remove(p, rec) || rec) return std::unexpected(Error{"io", rec.message(), 400});
            }
#else
            struct stat st {};
            if (::lstat(p.c_str(), &st) == 0 && (S_ISREG(st.st_mode) || S_ISLNK(st.st_mode))) {
                if (::unlink(p.c_str()) != 0) return std::unexpected(Error{"io", std::strerror(errno), 400});
            }
#endif
            return {};
        }
        std::error_code ec;
        fs::create_directories(p.parent_path(), ec);
        std::ofstream f(p, std::ios::binary | std::ios::trunc);
#if ASTRALA_WINDOWS
        // A virus scanner or an editor may hold a file that has just changed for a moment.
        for (int attempt = 0; !f && attempt < 50 && ::GetLastError() == ERROR_SHARING_VIOLATION; ++attempt) {
            ::Sleep(20);
            f.clear();
            f.open(p, std::ios::binary | std::ios::trunc);
        }
#endif
        if (!f) return std::unexpected(Error{"io", "That file cannot be written.", 400});
        f.write(content->data(), static_cast<std::streamsize>(content->size()));
        if (!f) return std::unexpected(Error{"io", "That file cannot be written.", 400});
        return {};
    };

    const std::string action = action_in.is_string() ? action_in.str() : std::string();
    if (action == "accept_file") {
        if (auto st = set_base(cur, cur ? 1 : 0); !st) return std::unexpected(st.error());
    } else if (action == "reject_file") {
        if (auto st = write(b.existed ? b.base : std::nullopt); !st) return std::unexpected(st.error());
    } else if (action == "accept" || action == "reject") {
        if (is_binary(b0) || is_binary(c0)) return invalid("Binary files are accepted or rejected as a whole.");
        if (auto st = budget(b0, c0); !st) return std::unexpected(st.error());
        std::optional<std::int64_t> idx;
        if (hunk.is_int()) idx = hunk.int_or(0);
        else if (!hunk.is_null() && !hunk.is_array() && !hunk.is_object()) idx = py_int(hunk);
        if (!idx) return invalid("Choose a hunk.");
        if (action == "accept") {
            auto nb = apply_hunk(b0, c0, *idx);
            if (!nb) return std::unexpected(nb.error());
            if (auto st = set_base(*nb, 1); !st) return std::unexpected(st.error());
        } else {
            auto nw = revert_hunk(b0, c0, *idx);
            if (!nw) return std::unexpected(nw.error());
            bool remove = false;
            if (!b.existed && nw->empty() && cur) {
                auto rest = text_hunks(b0, *nw);
                remove = rest && rest->empty();
            }
            if (auto st = write(remove ? std::nullopt : std::optional<std::string>(*nw)); !st) return std::unexpected(st.error());
        }
    } else {
        return invalid("Unknown action.");
    }
    return Json::object({{"ok", true}, {"path", repair_utf8(path)}});
}

Result<Json> review_all(db::Database& db, std::string_view user, std::string_view session_id, std::string_view action,
                        double since, const fs::path& data_dir) {
    auto files = review(db, user, session_id, since, data_dir);
    if (!files) return files;
    Json done = Json::array();
    for (const auto& f : files->items()) {
        if (!f["reviewable"].truthy()) continue;
        auto r = review_action(db, user, session_id, f["path"], Json(action == "accept_all" ? "accept_file" : "reject_file"),
                               Json(), Json(), since, data_dir);
        if (!r) return std::unexpected(r.error());
        done.push_back(f["path"]);
    }
    return Json::object({{"ok", true}, {"paths", done}});
}

// ------------------------------------------------------------------------------------------------ project

Json detect_commands(const fs::path& root) {
    Json out = Json::array();
    auto add = [&](std::string_view kind, std::vector<std::string> argv, std::string_view source) {
        for (const auto& c : out.items()) {
            if (c["kind"].str() == kind) return;
        }
        Json a = Json::array();
        std::string cmd;
        for (std::size_t i = 0; i < argv.size(); ++i) {
            a.push_back(argv[i]);
            if (i) cmd += ' ';
            cmd += argv[i];
        }
        out.push_back(Json::object({{"kind", std::string(kind)}, {"argv", a}, {"command", cmd}, {"source", std::string(source)}}));
    };
    const fs::path pkg = root / "package.json";
    if (is_file(pkg) && size_of(pkg).value_or(kPackageJsonMax) < kPackageJsonMax) {
        Json scripts = Json::object();
        if (auto data = read_bytes(pkg, kPackageJsonMax)) {
            auto j = Json::parse(repair_utf8(*data));
            if (j && j->is_object()) scripts = (*j)["scripts"];
        }
        const std::string runner = path_exists(root / "pnpm-lock.yaml") ? "pnpm" : path_exists(root / "yarn.lock") ? "yarn" : "npm";
        static const textlib::Regex name_rx = rx(R"([\w:.\-]{1,60})");
        static const std::pair<std::string_view, std::vector<std::string_view>> kKinds[] = {
            {"test", {"test"}}, {"lint", {"lint", "check"}}, {"build", {"build"}}, {"typecheck", {"typecheck", "tsc"}}};
        for (const auto& [kind, names] : kKinds) {
            for (auto n : names) {
                auto fm = name_rx.fullmatch(n);
                if (scripts.is_object() && scripts.contains(n) && fm && *fm) {
                    add(kind, {runner, "run", std::string(n)}, "package.json");
                    break;
                }
            }
        }
    }
    const fs::path py = root / "pyproject.toml";
    std::string pytxt;
    if (is_file(py)) {
        if (auto d = read_bytes(py, 64u << 20)) pytxt = detail::cut_chars(repair_utf8(*d), kPyprojectChars);
    }
    bool any_py = false;
    if (is_dir(root / "tests")) {
        std::error_code ec;
        for (const auto& e : fs::directory_iterator(root, ec)) {
            if (e.path().extension() == ".py") {
                any_py = true;
                break;
            }
        }
    }
    if (!pytxt.empty() || path_exists(root / "pytest.ini") || path_exists(root / "setup.cfg") || (is_dir(root / "tests") && any_py)) {
        const std::string python = path_exists(root / ".venv" / "bin" / "python") ? ".venv/bin/python" : "python3";
        if (pytxt.find("pytest") != std::string::npos || path_exists(root / "pytest.ini") || is_dir(root / "tests"))
            add("test", {python, "-m", "pytest", "-q"}, !pytxt.empty() ? "pyproject.toml" : "tests/");
        if (pytxt.find("[tool.ruff") != std::string::npos) add("lint", {python, "-m", "ruff", "check", "."}, "pyproject.toml");
    }
    const fs::path mk = root / "Makefile";
    if (is_file(mk) && size_of(mk).value_or(kMakefileMax) < kMakefileMax) {
        std::set<std::string> targets;
        if (auto d = read_bytes(mk, kMakefileMax)) {
            static const textlib::Regex target_rx = rx(R"(^([A-Za-z][\w\-]*)\s*:(?!=))", textlib::kMultiline, true);
            (void)target_rx.for_each(repair_utf8(*d), [&](const textlib::Match& m) {
                targets.emplace(*m.group(1));
                return true;
            });
        }
        static const std::pair<std::string_view, std::vector<std::string_view>> kMk[] = {
            {"test", {"test", "check"}}, {"lint", {"lint"}}, {"build", {"build", "all"}}};
        for (const auto& [kind, names] : kMk) {
            for (auto n : names) {
                if (targets.contains(std::string(n))) {
                    add(kind, {"make", std::string(n)}, "Makefile");
                    break;
                }
            }
        }
    }
    if (is_file(root / "Cargo.toml")) {
        add("test", {"cargo", "test"}, "Cargo.toml");
        add("lint", {"cargo", "clippy"}, "Cargo.toml");
        add("build", {"cargo", "build"}, "Cargo.toml");
    }
    if (is_file(root / "go.mod")) {
        add("test", {"go", "test", "./..."}, "go.mod");
        add("lint", {"go", "vet", "./..."}, "go.mod");
        add("build", {"go", "build", "./..."}, "go.mod");
    }
    return out;
}

Json parse_summary(std::string_view output, std::optional<int> code) {
    Json s = Json::object({{"passed", 0}, {"failed", 0}, {"errors", 0}, {"skipped", 0}, {"ok", code && *code == 0},
                           {"runner", Json()}});
    const std::string tail = detail::last_chars(output, kSummaryTail);
    auto bump = [&](std::string_view key, std::string_view num) {
        std::int64_t n = 0;
        for (char c : num) n = n < (std::int64_t{1} << 50) ? n * 10 + (c - '0') : n;
        s.set(key, s[key].int_or(0) + n);
    };
    auto all = [](const textlib::Regex& r, std::string_view t) {
        std::vector<textlib::Match> v;
        if (auto m = r.find_all(t)) v = std::move(*m);
        return v;
    };
    static const textlib::Regex pytest_rx = rx(R"(=+ (.*?(?:passed|failed|error|errors|skipped|no tests ran).*?) in [\d.]+s)");
    static const textlib::Regex count_rx = rx(R"((\d+) (passed|failed|errors?|skipped))");
    static const textlib::Regex jest_head = rx(R"(^Tests:\s)", textlib::kMultiline);
    static const textlib::Regex jest_line = rx(R"(^Tests:\s+(.*)$)", textlib::kMultiline);
    static const textlib::Regex jest_count = rx(R"((\d+) (passed|failed|skipped))");
    static const textlib::Regex cargo_count = rx(R"((\d+) (passed|failed|ignored))");
    static const textlib::Regex ut_head = rx(R"(^Ran \d+ tests? in)", textlib::kMultiline);
    static const textlib::Regex ut_fail = rx(R"(failures=(\d+))");
    static const textlib::Regex ut_err = rx(R"(errors=(\d+))");
    static const textlib::Regex ut_ran = rx(R"(^Ran (\d+) tests?)", textlib::kMultiline);
    static const textlib::Regex go_head = rx(R"(^(ok|FAIL|---) )", textlib::kMultiline);
    static const textlib::Regex go_pass = rx(R"(^--- PASS)", textlib::kMultiline);
    static const textlib::Regex go_fail = rx(R"(^--- FAIL)", textlib::kMultiline);
    auto has = [&](const textlib::Regex& r) {
        auto c = r.contains(tail);
        return c && *c;
    };
    if (auto m = all(pytest_rx, tail); !m.empty()) {
        s.set("runner", "pytest");
        const std::string last(*m.back().group(1));
        for (const auto& c : all(count_rx, last)) {
            std::string w(*c.group(2));
            if (w == "error") w = "errors";
            bump(w, *c.group(1));
        }
    } else if (has(jest_head)) {
        s.set("runner", "jest");
        auto lines = all(jest_line, tail);
        if (!lines.empty()) {
            const std::string line(*lines.back().group(1));
            for (const auto& c : all(jest_count, line)) bump(*c.group(2), *c.group(1));
        }
    } else if (tail.find("test result:") != std::string::npos) {
        s.set("runner", "cargo");
        for (const auto& c : all(cargo_count, tail)) bump(*c.group(2) == "ignored" ? "skipped" : *c.group(2), *c.group(1));
    } else if (has(ut_head)) {
        s.set("runner", "unittest");
        std::int64_t failed = 0, errors = 0, total = 0;
        auto num = [](std::string_view t) {
            std::int64_t n = 0;
            for (char c : t) n = n < (std::int64_t{1} << 50) ? n * 10 + (c - '0') : n;
            return n;
        };
        for (const auto& c : all(ut_fail, tail)) failed += num(*c.group(1));
        for (const auto& c : all(ut_err, tail)) errors += num(*c.group(1));
        if (auto r = all(ut_ran, tail); !r.empty()) total = num(*r.back().group(1));
        s.set("failed", failed);
        s.set("errors", errors);
        s.set("passed", std::max<std::int64_t>(0, total - failed - errors));
    } else if (has(go_head)) {
        s.set("runner", "go");
        s.set("passed", static_cast<std::int64_t>(all(go_pass, tail).size()));
        s.set("failed", static_cast<std::int64_t>(all(go_fail, tail).size()));
    }
    return s;
}

namespace {

const std::map<std::string, std::vector<textlib::Regex>>& outline_rules() {
    static const auto rules = [] {
        std::map<std::string, std::vector<std::string>> src;
        src["python"] = {R"(^(\s*)(?:async\s+)?(def|class)\s+([A-Za-z_]\w*))"};
        src["js"] = {R"(^(\s*)(?:export\s+)?(?:default\s+)?(?:async\s+)?(function\*?|class)\s+([A-Za-z_$][\w$]*))",
                     R"(^(\s*)(?:export\s+)?(const|let|var)\s+([A-Za-z_$][\w$]*)\s*=\s*(?:async\s*)?(?:\([^)]*\)|[A-Za-z_$][\w$]*)\s*=>)"};
        src["go"] = {R"(^()(func)\s+(?:\([^)]*\)\s*)?([A-Za-z_]\w*))", R"(^()(type)\s+([A-Za-z_]\w*)\s+(?:struct|interface))"};
        src["rust"] = {R"(^(\s*)(?:pub(?:\([^)]*\))?\s+)?(?:async\s+)?(fn|struct|enum|trait|mod)\s+([A-Za-z_]\w*))",
                       R"(^(\s*)(impl)(?:<[^>]*>)?\s+([A-Za-z_][\w:<>, ]*))"};
        src["ruby"] = {R"(^(\s*)(def|class|module)\s+([A-Za-z_][\w.:?!]*))"};
        src["java"] = {R"(^(\s*)(?:(?:public|private|protected|static|final|abstract)\s+)*(class|interface|enum|record)\s+([A-Za-z_]\w*))",
                       R"(^(\s+)(?:(?:public|private|protected|static|final|synchronized)\s+)+[\w<>\[\], ]+\s+()([a-z_]\w*)\s*\()"};
        src["c"] = {R"(^()()[A-Za-z_][\w \*]*?\b([A-Za-z_]\w*)\s*\([^;]*\)\s*\{?\s*$)"};
        src["sh"] = {R"(^(\s*)(function\s+)?([A-Za-z_][\w\-]*)\s*\(\)\s*\{)"};
        src["ts"] = src["js"];
        src["ts"].push_back(R"(^(\s*)(?:export\s+)?(interface|type|enum)\s+([A-Za-z_$][\w$]*))");
        src["cpp"] = src["c"];
        src["cpp"].push_back(R"(^(\s*)(class|struct|namespace)\s+([A-Za-z_]\w*))");
        src["kotlin"] = {R"(^(\s*)(?:[a-z]+\s+)*(fun|class|object|interface)\s+([A-Za-z_]\w*))"};
        src["swift"] = {R"(^(\s*)(?:[a-z]+\s+)*(func|class|struct|enum|protocol|extension)\s+([A-Za-z_]\w*))"};
        src["cs"] = src["java"];
        src["php"] = {R"(^(\s*)(?:[a-z]+\s+)*(function|class|interface|trait)\s+([A-Za-z_]\w*))"};
        std::map<std::string, std::vector<textlib::Regex>> out;
        for (const auto& [k, v] : src) {
            for (const auto& p : v) out[k].push_back(rx(p));
        }
        return out;
    }();
    return rules;
}

std::size_t expanded_width(std::string_view indent) {   // len(s.expandtabs(4))
    std::size_t col = 0;
    for (char c : indent) col = c == '\t' ? (col / 4 + 1) * 4 : col + 1;
    return col;
}

}   // namespace

Result<Json> outline(const fs::path& root, const Json& rel, const fs::path& data_dir) {
    auto f = read_text(root, rel, false, 2048, data_dir);
    if (!f) return f;
    if (!f->contains("text")) return Json::object({{"path", (*f)["path"]}, {"symbols", Json::array()}, {"lang", (*f)["lang"]}});
    const auto& rules = outline_rules();
    auto it = rules.find((*f)["lang"].str());
    Json syms = Json::array();
    const std::string& text = (*f)["text"].str();
    std::size_t i = 0;
    for (auto line : textlib::split_lines(text)) {
        ++i;
        if (it == rules.end()) break;
        if (utf8_length(line) > kOutlineMaxLine) continue;
        for (const auto& r : it->second) {
            auto m = r.match(line);
            if (!m || !*m) continue;
            const std::string name(trim((*m)->group(3).value_or("")));
            const std::string g3((*m)->group(3).value_or(""));
            if (g3 == "if" || g3 == "for" || g3 == "while" || g3 == "switch" || g3 == "return" || g3 == "else" || g3 == "catch")
                continue;
            std::string kind(trim((*m)->group(2).value_or("")));
            if ((*m)->group(2).value_or("").empty()) kind = "fn";
            syms.push_back(Json::object({{"name", name}, {"kind", kind}, {"line", static_cast<std::int64_t>(i)},
                                         {"depth", static_cast<std::int64_t>(expanded_width((*m)->group(1).value_or("")) / 2)}}));
            break;
        }
        if (syms.size() >= kOutlineMaxSymbols) break;
    }
    return Json::object({{"path", (*f)["path"]}, {"lang", (*f)["lang"]}, {"symbols", syms}});
}

namespace {

std::vector<fs::path> project_files(const fs::path& root) {
    if (auto top = git::toplevel(root); top && *top == root) {
        git::GitOptions o;
        o.timeout = std::chrono::seconds(kTodoGitTimeout);
        if (auto r = git::git(root, {"ls-files", "-z", "--cached", "--others", "--exclude-standard"}, o)) {
            std::vector<fs::path> out;
            std::string_view rest = r->out;
            while (!rest.empty() && out.size() < kTodoFiles) {
                const auto z = rest.find('\0');
                if (z != 0) out.push_back(root / std::string(rest.substr(0, z)));
                if (z == std::string_view::npos) break;
                rest = rest.substr(z + 1);
            }
            return out;
        }
    }
    static constexpr std::string_view kSkip[] = {".git", "node_modules", ".venv", "venv", "__pycache__", ".cache",
                                                 "Library", ".Trash"};   // tools.SKIP_DIRS
    std::vector<fs::path> out;
    std::error_code ec;
    fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end;
    for (; !ec && it != end && out.size() < kTodoFiles; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (it->is_directory(ec) && !it->is_symlink(ec)) {
            if (name.starts_with(".") || std::ranges::find(kSkip, name) != std::end(kSkip)) it.disable_recursion_pending();
            continue;
        }
        out.push_back(it->path());
    }
    return out;
}

}   // namespace

Json todos(const fs::path& root, const fs::path& data_dir) {
    Json hits = Json::array();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(kTodoSeconds);
    static const textlib::Regex todo_rx = rx(R"(\b(TODO|FIXME|XXX|HACK|BUG)\b[:(\s]?(.{0,200}))", textlib::kAscii);
    for (const auto& p : project_files(root)) {
        if (std::chrono::steady_clock::now() > deadline || hits.size() >= kTodoMax) break;
        const fs::path rp = detail::resolved(p);
        if (!(detail::under_or_equal(rp, root) && rp != root) || feat_agent::inside_any(rp, {data_dir}) ||
            is_secret_name(p.filename().string()) || !is_file(rp) || size_of(rp).value_or(kTodoMaxFileBytes + 1) > kTodoMaxFileBytes)
            continue;
        auto data = read_bytes(rp, kTodoMaxFileBytes + 1);
        if (!data || has_nul_prefix(*data, 4096)) continue;
        std::size_t lineno = 0;
        std::string_view rest = *data;
        while (true) {
            ++lineno;
            const auto n = rest.find('\n');
            const std::string line = repair_utf8(rest.substr(0, n));
            if (auto m = todo_rx.search(line); m && *m) {
                std::string t(trim((*m)->group(2).value_or("")));
                t = std::string(trim(trim_chars(t, "*/#-")));
                hits.push_back(Json::object({{"path", rel_of(root, p)}, {"line", static_cast<std::int64_t>(lineno)},
                                             {"tag", std::string(*(*m)->group(1))}, {"text", detail::cut_chars(t, 200)}}));
                if (hits.size() >= kTodoMax) break;
            }
            if (n == std::string_view::npos) break;
            rest = rest.substr(n + 1);
        }
    }
    return hits;
}

}   // namespace astrala::feat_devtools
