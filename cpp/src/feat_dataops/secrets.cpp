// Secret handling of backups: port of astrala/dataops.py _scrub, _child_ctx, merge_config_secrets, _kv_secret,
// _strip_db_secrets, merge_db_secrets, _switch_off.
#include <algorithm>
#include <format>
#include <map>
#include <set>
#include <string>

#include "astrala/db/database.hpp"
#include "astrala/feat_dataops/redact.hpp"
#include "dataops.hpp"

namespace astrala::feat_dataops {

namespace {

constexpr std::string_view kTransient[] = {"auth_sessions", "oidc_states", "rate_events"};

std::string_view child_ctx(std::string_view key, const Json& value) noexcept {
    if (key == "env" && value.is_object()) return "env";
    return (key == "args" || key == "command") ? "cmd" : "";
}

bool kv_secret(std::string_view key) {
    const std::size_t dot = key.rfind('.');
    const std::string_view last = dot == std::string_view::npos ? key : key.substr(dot + 1);
    return is_secret_key(last) || key.find("secret") != std::string_view::npos;
}

Result<std::set<std::string>> table_names(db::Database& con) {
    auto rows = con.query("SELECT name FROM sqlite_master WHERE type='table'");
    if (!rows) return std::unexpected(rows.error());
    std::set<std::string> out;
    for (const auto& r : *rows) out.insert(std::string(r.text_or("name", "")));
    return out;
}

std::optional<Json> parse_kv(const db::Value& v) {
    const std::string* s = v.as_text();
    if (s == nullptr || s->size() > kMaxKvBytes) return std::nullopt;
    auto j = Json::parse(*s);
    if (!j) return std::nullopt;
    return std::move(*j);
}

Result<db::Database> open_ro(const stdfs::path& p) {
    return db::Database::open(p, db::OpenOptions{.read_only = true, .create = false, .app_pragmas = false});
}

}   // namespace

std::pair<Json, std::int64_t> scrub(const Json& v, std::string_view ctx) {
    if (v.is_object()) {
        Json out = Json::object();
        std::int64_t n = 0;
        if (ctx == "env") {
            for (const auto& [k, x] : v.members()) {
                out.set(k, x.is_string() ? Json("") : x);
                if (x.is_string() && !x.str().empty()) ++n;
            }
            return {std::move(out), n};
        }
        for (const auto& [k, x] : v.members()) {
            if (is_secret_key(k) && (x.is_string() || x.is_object()) && x.truthy()) {
                out.set(k, x.is_string() ? Json("") : Json::object());
                ++n;
            } else {
                auto [y, m] = scrub(x, child_ctx(k, x));
                out.set(k, std::move(y));
                n += m;
            }
        }
        return {std::move(out), n};
    }
    if (v.is_array()) {
        Json out = Json::array();
        std::int64_t n = 0;
        const bool all_str = std::ranges::all_of(v.items(), [](const Json& a) { return a.is_string(); });
        if (ctx == "cmd" && all_str) {
            bool blank = false;
            for (const Json& a : v.items()) {
                const std::string& s = a.str();
                if (blank && !s.starts_with('-')) {
                    out.push_back(Json(kMask));
                    ++n;
                    blank = false;
                    continue;
                }
                std::string_view stripped = s;
                while (stripped.starts_with('-')) stripped.remove_prefix(1);
                blank = s.starts_with('-') && is_secret_key(stripped);
                std::string b = redact(s);
                if (b != s) ++n;
                out.push_back(Json(std::move(b)));
            }
            return {std::move(out), n};
        }
        for (const Json& x : v.items()) {
            auto [y, m] = scrub(x, ctx);
            out.push_back(std::move(y));
            n += m;
        }
        return {std::move(out), n};
    }
    if (v.is_string()) {
        std::string t = ctx == "cmd" ? redact(v.str()) : redact_urls(v.str());
        const bool changed = t != v.str();
        return {Json(std::move(t)), changed ? 1 : 0};
    }
    return {v, 0};
}

namespace {

std::optional<std::string> key_of(const Json& x) {
    if (!x.is_object()) return std::nullopt;
    const Json& id = x["id"];
    const Json& k = id.truthy() ? id : x["name"];
    if (!k.truthy()) return std::nullopt;
    return k.canonical();
}

Json walk(Json r, const Json& c, std::string_view ctx) {
    if (!(r == c) && r.kind() == c.kind() && (c.is_object() || c.is_array() || c.is_string()) && scrub(c, ctx).first == r) {
        return c;
    }
    if (r.is_object() && c.is_object()) {
        for (auto& [k, v] : *r.mutable_members()) {
            const Json* ck = c.find(k);
            if (ck == nullptr) continue;
            if (ctx == "env") {
                if (v.is_string() && v.str().empty() && ck->truthy()) v = *ck;
            } else if (is_secret_key(k) && !v.truthy() && ck->truthy()) {
                v = *ck;
            } else {
                const std::string_view cc = child_ctx(k, v);
                v = walk(std::move(v), *ck, cc);
            }
        }
    } else if (r.is_array() && c.is_array()) {
        std::map<std::string, const Json*> index;
        for (const Json& x : c.items()) {
            if (auto key = key_of(x)) index[*key] = &x;
        }
        for (Json& x : *r.mutable_items()) {
            if (auto key = key_of(x)) {
                if (auto it = index.find(*key); it != index.end()) x = walk(std::move(x), *it->second, ctx);
            }
        }
    }
    return r;
}

}   // namespace

Json merge_config_secrets(Json restored, const Json& current) { return walk(std::move(restored), current, ""); }

Result<std::int64_t> strip_db_secrets(db::Database& con, bool include_secrets) {
    auto tables = table_names(con);
    if (!tables) return std::unexpected(tables.error());
    std::int64_t n = 0;
    for (const std::string_view t : kTransient) {
        if (tables->contains(std::string(t))) {
            if (auto r = con.execute(std::string("DELETE FROM ") + std::string(t)); !r) return std::unexpected(r.error());
        }
    }
    if (include_secrets) return 0;
    auto add = [&](std::string_view sql) -> Status {
        auto r = con.execute(sql);
        if (!r) return std::unexpected(r.error());
        n += std::max<std::int64_t>(r->rowcount, 0);
        return {};
    };
    if (tables->contains("users")) {
        if (auto s = add("UPDATE users SET password_hash=NULL, totp_secret=NULL WHERE password_hash IS NOT NULL OR totp_secret IS NOT NULL"); !s) return std::unexpected(s.error());
    }
    if (tables->contains("api_keys")) {
        if (auto s = add("UPDATE api_keys SET key_hash='redacted:'||id, disabled=1 WHERE key_hash NOT LIKE 'redacted:%'"); !s) return std::unexpected(s.error());
    }
    if (tables->contains("web_keys")) {
        if (auto s = add("UPDATE web_keys SET key_hash='redacted:'||id, enabled=0 WHERE key_hash NOT LIKE 'redacted:%'"); !s) return std::unexpected(s.error());
    }
    if (tables->contains("invitations")) {
        if (auto s = add("DELETE FROM invitations WHERE used_at IS NULL"); !s) return std::unexpected(s.error());
    }
    if (tables->contains("kv")) {
        auto rows = con.query("SELECT k, v FROM kv");
        if (!rows) return std::unexpected(rows.error());
        for (const auto& row : *rows) {
            const std::string k(row.text_or("k", ""));
            if (kv_secret(k)) {
                auto r = con.execute("DELETE FROM kv WHERE k=?", {db::Value(k)});
                if (!r) return std::unexpected(r.error());
                n += std::max<std::int64_t>(r->rowcount, 0);
                continue;
            }
            auto val = parse_kv(row["v"]);
            if (!val) continue;
            if (k == kLockKey) {
                if (val->is_object() && ((*val)["hash"].truthy() || (*val)["enabled"].truthy())) {
                    val->set("hash", Json(""));
                    val->set("enabled", Json(false));
                    auto r = con.execute("UPDATE kv SET v=? WHERE k=?", {db::Value(py::dumps_utf8(*val)), db::Value(k)});
                    if (!r) return std::unexpected(r.error());
                    ++n;
                }
                continue;
            }
            auto [clean, m] = scrub(*val);
            if (m != 0) {
                auto r = con.execute("UPDATE kv SET v=? WHERE k=?", {db::Value(py::dumps_utf8(clean)), db::Value(k)});
                if (!r) return std::unexpected(r.error());
                n += m;
            }
        }
    }
    return n;
}

Result<std::int64_t> merge_db_secrets(db::Database& restored, const stdfs::path& current_db) {
    std::error_code ec;
    if (!stdfs::exists(current_db, ec)) return 0;
    auto cur = open_ro(current_db);
    if (!cur) return std::unexpected(cur.error());
    auto rt = table_names(restored);
    auto ct = table_names(*cur);
    if (!rt) return std::unexpected(rt.error());
    if (!ct) return std::unexpected(ct.error());
    std::int64_t n = 0;
    auto count = [&](Result<db::ExecResult> r) -> Status {
        if (!r) return std::unexpected(r.error());
        n += std::max<std::int64_t>(r->rowcount, 0);
        return {};
    };
    if (rt->contains("users") && ct->contains("users")) {
        auto rows = cur->query("SELECT id, password_hash, totp_secret FROM users");
        if (!rows) return std::unexpected(rows.error());
        for (const auto& r : *rows) {
            if (auto s = count(restored.execute(
                    "UPDATE users SET password_hash=COALESCE(password_hash, ?), totp_secret=COALESCE(totp_secret, ?) "
                    "WHERE id=? AND (password_hash IS NULL OR totp_secret IS NULL)",
                    {r["password_hash"], r["totp_secret"], r["id"]})); !s) return std::unexpected(s.error());
        }
    }
    for (const auto& [t, flag] : {std::pair<std::string_view, std::string_view>{"api_keys", "disabled"}, {"web_keys", "enabled"}}) {
        if (!(rt->contains(std::string(t)) && ct->contains(std::string(t)))) continue;
        auto rows = cur->query(std::format("SELECT id, key_hash, {} FROM {} WHERE key_hash NOT LIKE 'redacted:%'", flag, t));
        if (!rows) return std::unexpected(rows.error());
        for (const auto& r : *rows) {
            if (auto s = count(restored.execute(std::format("UPDATE {} SET key_hash=?, {}=? WHERE id=? AND key_hash='redacted:'||id", t, flag),
                                                {r.at(1), r.at(2), r.at(0)})); !s) return std::unexpected(s.error());
        }
    }
    if (rt->contains("kv") && ct->contains("kv")) {
        auto rows = cur->query("SELECT k, v, updated FROM kv");
        if (!rows) return std::unexpected(rows.error());
        for (const auto& r : *rows) {
            const std::string k(r.text_or("k", ""));
            if (kv_secret(k)) {
                if (auto s = count(restored.execute("INSERT OR IGNORE INTO kv (k, v, updated) VALUES (?,?,?)", {r["k"], r["v"], r["updated"]})); !s) return std::unexpected(s.error());
                continue;
            }
            if (k == kLockKey) {
                if (auto s = count(restored.execute("INSERT OR REPLACE INTO kv (k, v, updated) VALUES (?,?,?)", {r["k"], r["v"], r["updated"]})); !s) return std::unexpected(s.error());
                continue;
            }
            auto mine_row = restored.one("SELECT v FROM kv WHERE k=?", {db::Value(k)});
            if (!mine_row) return std::unexpected(mine_row.error());
            if (!*mine_row) continue;
            const db::Value& theirs_v = (**mine_row)["v"];
            const db::Value& mine_v = r["v"];
            if (theirs_v.as_text() != nullptr && mine_v.as_text() != nullptr && *theirs_v.as_text() == *mine_v.as_text()) continue;
            auto mine = parse_kv(mine_v);
            auto theirs = parse_kv(theirs_v);
            if (!mine || !theirs) continue;
            const std::string before = py::dumps_sorted(*theirs);
            Json merged = merge_config_secrets(std::move(*theirs), *mine);
            if (py::dumps_sorted(merged) != before) {
                auto u = restored.execute("UPDATE kv SET v=? WHERE k=?", {db::Value(py::dumps_utf8(merged)), db::Value(k)});
                if (!u) return std::unexpected(u.error());
                ++n;
            }
        }
    }
    return n;
}

Result<std::int64_t> switch_off(db::Database& con, const std::optional<stdfs::path>& current_db, bool only_masked) {
    auto tables = table_names(con);
    if (!tables) return std::unexpected(tables.error());
    if (!tables->contains("kv")) return 0;
    std::map<std::string, std::set<std::string>> mine;
    std::error_code ec;
    if (current_db && stdfs::exists(*current_db, ec)) {
        auto cur = open_ro(*current_db);
        if (!cur) return std::unexpected(cur.error());
        auto ct = table_names(*cur);
        if (ct && ct->contains("kv")) {
            for (const std::string_view k : {kHooksKey, kStdioKey}) {
                auto row = cur->one("SELECT v FROM kv WHERE k=?", {db::Value(k)});
                std::set<std::string> s;
                if (row && *row) {
                    if (auto items = parse_kv((**row)["v"]); items && items->is_array()) {
                        for (const Json& x : items->items()) {
                            if (x.is_object()) s.insert(py::dumps_sorted(x));
                        }
                    }
                }
                mine[std::string(k)] = std::move(s);
            }
        }
    }
    std::int64_t n = 0;
    for (const std::string_view k : {kHooksKey, kStdioKey}) {
        auto row = con.one("SELECT v FROM kv WHERE k=?", {db::Value(k)});
        if (!row) return std::unexpected(row.error());
        if (!*row) continue;
        auto items = parse_kv((**row)["v"]);
        if (!items || !items->is_array()) continue;
        bool changed = false;
        for (Json& x : *items->mutable_items()) {
            if (!x.is_object()) continue;
            if (const Json* e = x.find("enabled"); e != nullptr && e->is_bool() && !e->bool_or(true)) continue;
            const std::string text = py::dumps_sorted(x);
            const auto& have = mine[std::string(k)];
            if (only_masked ? text.contains(kMask) : !have.contains(text)) {
                x.set("enabled", Json(false));
                changed = true;
                ++n;
            }
        }
        if (changed) {
            auto u = con.execute("UPDATE kv SET v=? WHERE k=?", {db::Value(py::dumps_utf8(*items)), db::Value(k)});
            if (!u) return std::unexpected(u.error());
        }
    }
    return n;
}

}   // namespace astrala::feat_dataops
