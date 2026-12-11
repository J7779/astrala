// Per-user export and "delete my data": port of astrala/dataops.py (USER_SKIP, SECRET_COLUMNS, EXPORT_CAP,
// _owner_column, _md_chat, _UPLOAD_RE, export_user, KEEP_ON_DELETE, delete_user_data), astrala/db.py (DB.clear with
// user=, delete_session), astrala/vault.py (Vault.delete_owner, Vault.audit) and astrala/media.py (_safe_user).
#include <format>

#include <algorithm>
#include <set>

#include "astrala/app/services.hpp"
#include "astrala/db/database.hpp"
#include "astrala/db/schema.hpp"
#include "astrala/docs/zip.hpp"
#include "astrala/feat_dataops/redact.hpp"
#include "astrala/textlib/regex.hpp"
#include "dataops.hpp"
#include "osfile.hpp"

namespace astrala::feat_dataops {

namespace {

constexpr std::string_view kUserSkip[] = {"auth_sessions", "oidc_states", "rate_events", "invitations"};
constexpr std::string_view kSecretColumns[] = {"password_hash", "totp_secret", "key_hash", "token_hash", "id_hash", "csrf",
                                               "state_hash", "code_verifier"};
constexpr std::string_view kKeepOnDelete[] = {"users", "identities", "auth_sessions", "api_keys", "audit_log", "rate_events",
                                              "oidc_states", "invitations", "agents", "kv", "act_audit", "mcpx_audit",
                                              "st_guardrail_events", "api_requests", "engine_history", "downloads",
                                              "usage_ledger", "videogen_usage", "threed_ledger"};
constexpr std::string_view kHandledByClear[] = {"sessions", "replies", "tool_events", "approvals", "checkpoints"};
constexpr std::uint32_t kWritestrAttr = 0600u << 16;

bool in(std::span<const std::string_view> set, std::string_view x) { return std::ranges::find(set, x) != set.end(); }

std::string quote_ident(std::string_view name) {
    std::string out = "\"";
    for (const char c : name) {
        out.push_back(c);
        if (c == '"') out.push_back('"');
    }
    return out + "\"";
}

Result<std::vector<std::string>> tables_of(db::Database& con) {
    auto rows = con.query("SELECT name FROM sqlite_master WHERE type='table'");
    if (!rows) return std::unexpected(rows.error());
    std::vector<std::string> out;
    for (const auto& r : *rows) out.emplace_back(r.text_or("name", ""));
    std::ranges::sort(out);
    return out;
}

// A column value as the export writes it (dict(row) then the JSON-looking strings decoded; blobs dropped).
Json export_value(const db::Value& v, bool decode_json) {
    if (v.is_null() || v.as_blob() != nullptr) return Json();
    if (const auto* s = v.as_text()) {
        if (decode_json && (s->empty() || s->front() == '[' || s->front() == '{')) {
            if (auto j = Json::parse(*s)) return std::move(*j);
        }
        return Json(*s);
    }
    if (v.type() == db::Type::real) return Json(v.as_double().value_or(0));
    return Json(v.as_int().value_or(0));
}

std::string safe_id(const std::string& id) {
    std::string out;
    std::size_t i = 0, n = 0;
    while (i < id.size() && n < 80) {
        const auto c = static_cast<unsigned char>(id[i]);
        std::size_t len = 1;
        if (c >= 0xF0) len = 4;
        else if (c >= 0xE0) len = 3;
        else if (c >= 0xC0) len = 2;
        const bool ok = len == 1 && ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-');
        out.push_back(ok ? static_cast<char>(c) : '_');
        i += std::min(len, id.size() - i);
        ++n;
    }
    return out;
}

std::string md_chat(const Json& chat) {
    std::vector<std::string> lines;
    lines.push_back("# " + (chat["title"].truthy() ? py::str(chat["title"]) : std::string("Conversation")));
    lines.emplace_back();
    if (chat["messages"].is_array()) {
        for (const Json& m : chat["messages"].items()) {
            const std::string role = m["role"].truthy() ? py::str(m["role"]) : "?";
            const Json& content = m["content"];
            std::string text;
            if (content.is_array()) {
                bool first = true;
                for (const Json& p : content.items()) {
                    if (!p.is_object()) continue;
                    if (!first) text += "\n";
                    first = false;
                    text += p.contains("text") ? py::str(p["text"]) : "";
                }
            } else {
                text = content.truthy() ? py::str(content) : "";
            }
            lines.push_back("## " + role);
            lines.emplace_back();
            lines.push_back(std::move(text));
            lines.emplace_back();
        }
    }
    std::string out;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (i != 0) out += "\n";
        out += lines[i];
    }
    return out;
}

docs::ZipEntryOptions writestr_opts() {
    const double t = py::now();
    const auto tt = static_cast<std::time_t>(t);
    const std::tm tm = osf::local_tm(tt);
    return docs::ZipEntryOptions{.method = docs::ZipMethod::deflated, .level = 6,
                                 .mtime = docs::DosTime{tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec},
                                 .external_attr = kWritestrAttr};
}

std::int64_t count_files(const stdfs::path& root) {
    std::int64_t n = 0;
    std::error_code ec;
    for (stdfs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code e2;
        if (stdfs::is_regular_file(it->path(), e2)) ++n;
    }
    return n;
}

// Removes <root>/<safe_user(user)> when it is a real folder directly inside root; the number of files it held.
std::optional<std::int64_t> remove_user_folder(const stdfs::path& root, std::string_view user) {
    const stdfs::path folder = root / py::safe_user(user);
    std::error_code ec;
    if (!stdfs::is_directory(folder, ec)) return std::nullopt;
    const auto rf = stdfs::canonical(folder, ec);
    if (ec) return std::nullopt;
    const auto rr = stdfs::canonical(root, ec);
    if (ec || rf.parent_path() != rr) return std::nullopt;
    const std::int64_t n = count_files(folder);
    (void)fs::remove_tree(folder);
    return n;
}

}   // namespace

Result<std::pair<std::string, Json>> export_user(const stdfs::path& db_path, std::string_view user_id, bool redact_secrets,
                                                 const stdfs::path& uploads, std::string_view app_version) {
    auto con = db::Database::open(db_path, db::OpenOptions{.read_only = true, .create = false, .app_pragmas = false});
    if (!con) return std::unexpected(con.error());
    auto scrubbed = [&](const Json& v) { return redact_secrets ? redact_obj(v) : v; };
    static const auto upload_re = textlib::Regex::compile(R"(([0-9a-f]{40}\.[A-Za-z0-9]{1,8}))");
    if (!upload_re) return std::unexpected(upload_re.error());
    Json counts = Json::object();
    std::set<std::string> referenced;
    auto zw = docs::ZipWriter::to_memory();
    auto tables = tables_of(*con);
    if (!tables) return std::unexpected(tables.error());
    for (const std::string& table : *tables) {
        if (in(kUserSkip, table) || table.starts_with("sqlite_")) continue;
        auto all_cols = con->columns(table);
        if (!all_cols) return std::unexpected(all_cols.error());
        std::string col;
        if (table == "users") col = "id";
        else if (std::ranges::find(*all_cols, "user_id") != all_cols->end()) col = "user_id";
        else if (std::ranges::find(*all_cols, "owner_id") != all_cols->end()) col = "owner_id";
        if (col.empty()) continue;
        std::string sel;
        for (const auto& c : *all_cols) {
            if (in(kSecretColumns, c)) continue;
            if (!sel.empty()) sel += ", ";
            sel += quote_ident(c);
        }
        auto rows = con->query(std::format("SELECT {} FROM {} WHERE {}=? LIMIT ?", sel, quote_ident(table), quote_ident(col)),
                               {db::Value(user_id), db::Value(kExportCap)});
        if (!rows) return std::unexpected(rows.error());
        if (table == "sessions") {
            for (const auto& r : *rows) {
                Json d = Json::object();
                Json chat = Json::object();
                const auto names = r.names();
                for (std::size_t i = 0; i < names.size(); ++i) {
                    if (names[i] == "transcript") {
                        const std::string* t = r.at(i).as_text();
                        if (t != nullptr && !t->empty()) {
                            if (auto j = Json::parse(*t)) chat = std::move(*j);
                        }
                        continue;
                    }
                    if (names[i] == "text") continue;
                    d.set(names[i], export_value(r.at(i), false));
                }
                (void)upload_re->for_each(py::dumps(chat), [&](const textlib::Match& m) {
                    referenced.insert(std::string(m.group(1).value_or("")));
                    return true;
                });
                const std::string safe = safe_id(py::str(d["id"]));
                Json doc = d;
                doc.set("chat", chat);
                if (auto s = zw.add(std::format("chats/{}.json", safe), py::dumps_utf8(scrubbed(doc), 1), writestr_opts()); !s) return std::unexpected(s.error());
                const std::string md = md_chat(chat.is_object() ? chat : Json::object());
                if (auto s = zw.add(std::format("chats/{}.md", safe), redact_secrets ? redact(md) : md, writestr_opts()); !s) return std::unexpected(s.error());
            }
            counts.set("sessions", static_cast<std::int64_t>(rows->size()));
            continue;
        }
        Json data = Json::array();
        for (const auto& r : *rows) {
            Json d = Json::object();
            const auto names = r.names();
            for (std::size_t i = 0; i < names.size(); ++i) d.set(names[i], export_value(r.at(i), true));
            data.push_back(std::move(d));
        }
        if (table == "users") {
            const Json acct = data.items().empty() ? Json::object() : data[0];
            if (auto s = zw.add("account.json", py::dumps_utf8(scrubbed(acct), 1), writestr_opts()); !s) return std::unexpected(s.error());
            continue;
        }
        if (data.items().empty()) continue;
        counts.set(table, static_cast<std::int64_t>(data.items().size()));
        if (auto s = zw.add(table + ".json", py::dumps_utf8(scrubbed(data), 1), writestr_opts()); !s) return std::unexpected(s.error());
    }
    Json listed = Json::array();
    for (const std::string& n : referenced) {
        const stdfs::path p = uploads / n;
        const auto st = osf::lstat(p);
        if (st && st->kind == osf::Kind::file) {
            listed.push_back(Json::object({{"name", n}, {"bytes", static_cast<std::int64_t>(st->size)}}));
        }
    }
    if (auto s = zw.add("uploads.json", python_json_dumps(listed, PythonDumpOptions{.indent = 1}), writestr_opts()); !s) return std::unexpected(s.error());
    counts.set("uploads", static_cast<std::int64_t>(listed.items().size()));
    if (std::ranges::find(*tables, "act_secrets") != tables->end()) {
        auto rows = con->query("SELECT name, created, updated, used FROM act_secrets WHERE scope='user' AND owner=? ORDER BY name LIMIT ?",
                               {db::Value(user_id), db::Value(kExportCap)});
        if (!rows) return std::unexpected(rows.error());
        if (!rows->empty()) {
            Json names = Json::array();
            for (const auto& r : *rows) {
                Json d = Json::object();
                const auto cols = r.names();
                for (std::size_t i = 0; i < cols.size(); ++i) d.set(cols[i], export_value(r.at(i), false));
                names.push_back(std::move(d));
            }
            if (auto s = zw.add("vault_secrets.json", python_json_dumps(names, PythonDumpOptions{.indent = 1}), writestr_opts()); !s) return std::unexpected(s.error());
            counts.set("vault_secrets", static_cast<std::int64_t>(rows->size()));
        }
    }
    const std::string readme = std::format("# Astrala data export\n\nAccount `{}`, exported {} by Astrala {}.\n\n{}", user_id,
                                           py::strftime_local("%Y-%m-%d %H:%M:%S", py::now()), app_version,
                                           redact_secrets ? "Secrets (keys, tokens, passwords) found in the text were replaced by [REDACTED].\n" : "");
    if (auto s = zw.add("README.md", readme, writestr_opts()); !s) return std::unexpected(s.error());
    if (auto s = zw.finish(); !s) return std::unexpected(s.error());
    return std::pair<std::string, Json>{zw.take(), std::move(counts)};
}

Result<Json> delete_user_data(db::Database& db, std::string_view user_id, const stdfs::path& data, app::Audit* audit) {
    Json counts = Json::object();
    auto rowcount = [](const Result<db::ExecResult>& r) { return r ? std::max<std::int64_t>(r->rowcount, 0) : 0; };
    {
        auto lock = db.hold();   // DB.clear(user=...) under the connection lock
        auto ids = db.query("SELECT id FROM sessions WHERE user_id=?", {db::Value(user_id)});
        if (!ids) return std::unexpected(ids.error());
        auto del = db.execute("DELETE FROM sessions WHERE user_id=?", {db::Value(user_id)});
        if (!del) return std::unexpected(del.error());
        counts.set("sessions", rowcount(del));
        for (const std::string_view t : db::history_tables()) {
            auto r = db.execute(std::format("DELETE FROM {} WHERE user_id=?", t), {db::Value(user_id)});
            if (!r) return std::unexpected(r.error());
            counts.set(t, rowcount(r));
        }
        for (const auto& r : *ids) {
            if (auto x = db.execute("DELETE FROM checkpoints WHERE session_id=?", {r["id"]}); !x) return std::unexpected(x.error());
        }
    }
    auto tables = tables_of(db);
    if (!tables) return std::unexpected(tables.error());
    for (const std::string& t : *tables) {
        if (in(kKeepOnDelete, t) || in(kHandledByClear, t) || t.starts_with("sqlite_")) continue;
        auto cols = db.columns(t);
        if (!cols) return std::unexpected(cols.error());
        if (std::ranges::find(*cols, "user_id") == cols->end()) continue;
        const bool scoped = std::ranges::find(*cols, "scope") != cols->end();
        auto r = db.execute(std::format("DELETE FROM {} WHERE user_id=?{}", quote_ident(t), scoped ? " AND COALESCE(scope, '') != 'deployment'" : ""),
                            {db::Value(user_id)});
        if (!r) return std::unexpected(r.error());
        counts.set(t, rowcount(r));
    }
    if (std::ranges::find(*tables, "act_secrets") != tables->end()) {
        std::int64_t n = 0;
        if (!user_id.empty() && user_id != "*") {   // Vault.delete_owner
            auto r = db.execute("DELETE FROM act_secrets WHERE scope='user' AND owner=?", {db::Value(user_id)});
            if (!r) return std::unexpected(r.error());
            n = rowcount(r);
            if (n != 0 && audit != nullptr) {   // Vault.audit(actor or owner, "secret.delete_all", "user:<owner>", "<n> secrets")
                audit->write(app::AuditEntry{"act_audit", Json::object({{"ts", py::now()}, {"user_id", std::string(user_id)},
                                                                         {"kind", "secret.delete_all"},
                                                                         {"target", py::head(std::format("user:{}", user_id), 200)},
                                                                         {"detail", std::format("{} secrets", n)}})});
            }
        }
        counts.set("act_secrets", n);
    }
    if (auto n = remove_user_folder(data / "media", user_id)) counts.set("media_files", *n);
    // Cloned voices were removed on 2026-12-10; an older data folder may still hold the account's voice samples.
    if (auto n = remove_user_folder(data / "audiogen" / "voices", user_id)) counts.set("voice_files", *n);
    return counts;
}

}   // namespace astrala::feat_dataops
