// Python matched: astrala/publish.py (Publisher: publish state, versions, keys, verification, signed tokens, limits
// and quotas, conversations, feedback, overview), astrala/auth/ratelimit.py (retry_after / reserve / hit on the
// shared rate_events table), astrala/db.py (get_session; put_session(touch=False) as used by Publisher.finalize).
#include <algorithm>
#include <cmath>
#include <ctime>
#include <format>
#include <map>

#include "astrala/base/encoding.hpp"
#include "astrala/base/ids.hpp"
#include "astrala/base/text.hpp"
#include "astrala/crypto/bytes.hpp"
#include "astrala/crypto/hash.hpp"
#include "internal.hpp"

namespace astrala::feat_publish {

using namespace detail;

namespace {

constexpr double kPruneEvery = 300;
constexpr double kLongestWindow = 86400;
constexpr std::int64_t kTopRate = 6000, kTopQuota = 10'000'000, kTopTokens = 2'000'000'000;

Json parse_or(const Json& text, Json fallback) {
    if (!text.is_string()) return fallback;
    auto j = Json::parse(text.str());
    return j ? std::move(*j) : fallback;
}

Json parse_row(Json r) {
    Json branding = parse_or(r["branding"].truthy() ? r["branding"] : Json("null"), Json());
    if (!branding.truthy()) branding = Json::object();
    Json b = branding_default();
    if (branding.is_object())
        for (const auto& [k, v] : branding.members()) b.set(k, v);
    r.set("branding", std::move(b));
    Json tools = parse_or(r["host_tools"].truthy() ? r["host_tools"] : Json("null"), Json());
    Json clean = Json::array();
    for (const Json& t : tools.items())
        if (t.is_string()) clean.push_back(t);
    r.set("host_tools", std::move(clean));
    r.set("enabled", r["enabled"].truthy());
    return r;
}

Json parse_key(Json r) {
    Json origins = parse_or(r["allowed_origins"].truthy() ? r["allowed_origins"] : Json("[]"), Json::array());
    Json clean = Json::array();
    for (const Json& o : origins.items())
        if (o.is_string()) clean.push_back(o);
    r.set("allowed_origins", std::move(clean));
    r.set("enabled", r["enabled"].truthy());
    return r;
}

bool is_number_not_bool(const Json& v) { return v.is_number() && !v.is_bool(); }

double round_to(double x, int digits) {
    const std::string s = std::format("{:.{}f}", x, digits);
    return std::stod(s);
}

std::string local_day(double ts) {
    const std::time_t t = static_cast<std::time_t>(std::floor(ts));
    std::tm tm{};
#if ASTRALA_WINDOWS
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    return std::format("{:04}-{:02}-{:02}", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
}

double local_midnight(const std::string& day) {
    std::tm tm{};
    tm.tm_year = std::stoi(day.substr(0, 4)) - 1900;
    tm.tm_mon = std::stoi(day.substr(5, 2)) - 1;
    tm.tm_mday = std::stoi(day.substr(8, 2));
    tm.tm_isdst = -1;
    return static_cast<double>(std::mktime(&tm));
}

std::string b64(std::string_view raw) { return encoding::base64url_encode(raw, false); }

// KEY_RE: wk_<12 hex>_<40..64 urlsafe>.
std::optional<std::string> key_id_of(std::string_view token) {
    if (!token.starts_with("wk_") || token.size() < 3 + 12 + 1 + 40) return std::nullopt;
    const std::string_view id = token.substr(3, 12);
    if (!key_id_ok(id) || token[15] != '_') return std::nullopt;
    const std::string_view secret = token.substr(16);
    if (secret.size() < 40 || secret.size() > 64 ||
        !std::ranges::all_of(secret, [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-'; }))
        return std::nullopt;
    return std::string(id);
}

}   // namespace

PublishStore::PublishStore(db::Database& db, ClockFn clock) : db_(db), clock_(std::move(clock)) {}

// ------------------------------------------------------------------------------------------------ publish state

PubResult<std::optional<Json>> PublishStore::row(std::string_view agent_id) {
    auto r = one(db_, "SELECT * FROM agent_publish WHERE agent_id=?", {db::Value(agent_id)});
    if (!r) return std::unexpected(r.error());
    if (!*r) return std::optional<Json>();
    return std::optional<Json>(parse_row(std::move(**r)));
}

PubResult<std::optional<Json>> PublishStore::by_slug(std::string_view slug) {
    if (!slug_ok(slug)) return std::optional<Json>();
    auto r = one(db_, "SELECT * FROM agent_publish WHERE slug=?", {db::Value(slug)});
    if (!r) return std::unexpected(r.error());
    if (!*r) return std::optional<Json>();
    return std::optional<Json>(parse_row(std::move(**r)));
}

PubResult<Json> PublishStore::ensure_row(std::string_view agent_id) {
    if (auto e = exec(db_, "INSERT OR IGNORE INTO agent_publish (agent_id, updated) VALUES (?, ?)", {db::Value(agent_id), now()}); !e)
        return std::unexpected(e.error());
    auto r = row(agent_id);
    if (!r) return std::unexpected(r.error());
    if (!*r) return std::unexpected(pub_error(500, "Internal Server Error", "error"));
    return std::move(**r);
}

PubResult<std::string> PublishStore::free_slug(std::string_view wanted, std::string_view agent_id) {
    std::string base;
    if (slug_ok(wanted) && !slug_reserved(wanted)) {
        base = std::string(wanted);
    } else if (!wanted.empty()) {
        base = std::string(text::trim_chars(std::string(wanted) + "-agent", "-"));
    } else {
        base = "agent";
    }
    if (!slug_ok(base) || slug_reserved(base)) base = "agent";
    std::string slug = base;
    for (int guard = 0; guard < 1000; ++guard) {
        auto taken = one(db_, "SELECT 1 AS x FROM agent_publish WHERE slug=? AND agent_id<>?", {db::Value(slug), db::Value(agent_id)});
        if (!taken) return std::unexpected(taken.error());
        if (!*taken) return slug;
        slug = std::format("{}-{}", base.substr(0, 40), ids::token_hex(2));
    }
    return std::unexpected(pub_error(500, "Internal Server Error", "error"));
}

PubResult<Json> PublishStore::versions(std::string_view agent_id) {
    const std::array<db::Value, 1> p{db::Value(agent_id)};
    return all(db_, "SELECT version, note, created, created_by FROM agent_versions WHERE agent_id=? ORDER BY version DESC", p);
}

PubResult<std::optional<Json>> PublishStore::snapshot(std::string_view agent_id, const Json& version) {
    if (version.is_null() || !version.is_number()) return std::optional<Json>();
    auto r = one(db_, "SELECT snapshot FROM agent_versions WHERE agent_id=? AND version=?",
                 {db::Value(agent_id), db::Value(static_cast<long long>(version.int_or(0)))});
    if (!r) return std::unexpected(r.error());
    if (!*r) return std::optional<Json>();
    auto j = Json::parse((**r)["snapshot"].str());
    if (!j) return std::optional<Json>();
    return std::optional<Json>(std::move(*j));
}

PubResult<std::optional<std::pair<Json, Json>>> PublishStore::live(std::string_view agent_id) {
    auto r = row(agent_id);
    if (!r) return std::unexpected(r.error());
    if (!*r || !(**r)["enabled"].truthy() || (**r)["live_version"].is_null()) return std::optional<std::pair<Json, Json>>();
    auto snap = snapshot(agent_id, (**r)["live_version"]);
    if (!snap) return std::unexpected(snap.error());
    if (!*snap || !(**snap).truthy()) return std::optional<std::pair<Json, Json>>();
    return std::optional<std::pair<Json, Json>>(std::pair<Json, Json>(std::move(**r), std::move(**snap)));
}

PubResult<Json> PublishStore::publish(const Json& agent, std::string_view note, std::optional<std::string> by) {
    const std::string agent_id = agent["id"].str();
    auto row0 = ensure_row(agent_id);
    if (!row0) return row0;
    auto last = one(db_, "SELECT COALESCE(MAX(version), 0) AS n FROM agent_versions WHERE agent_id=?", {db::Value(agent_id)});
    if (!last) return std::unexpected(last.error());
    const std::int64_t version = (*last ? (**last)["n"].int_or(0) : 0) + 1;
    const db::Value by_v = by ? db::Value(*by) : db::Value();
    if (auto e = exec(db_, "INSERT INTO agent_versions (agent_id, version, snapshot, note, created, created_by) VALUES (?,?,?,?,?,?)",
                      {db::Value(agent_id), db::Value(static_cast<long long>(version)), db::Value(dumps(snapshot_of(agent))),
                       db::Value(std::string(cp_prefix(note, 300))), now(), by_v});
        !e)
        return std::unexpected(e.error());
    std::string slug;
    if ((*row0)["slug"].truthy()) {
        slug = (*row0)["slug"].str();
    } else {
        auto fs = free_slug(slugify(agent["name"].truthy() ? py_str(agent["name"]) : std::string()), agent_id);
        if (!fs) return std::unexpected(fs.error());
        slug = *fs;
    }
    if (auto e = exec(db_, "UPDATE agent_publish SET live_version=?, slug=?, updated=? WHERE agent_id=?",
                      {db::Value(static_cast<long long>(version)), db::Value(slug), now(), db::Value(agent_id)});
        !e)
        return std::unexpected(e.error());
    if (auto e = exec(db_, "DELETE FROM agent_versions WHERE agent_id=? AND version<=? AND version<>?",
                      {db::Value(agent_id), db::Value(static_cast<long long>(version - kMaxVersions)),
                       db::Value(static_cast<long long>(version))});
        !e)
        return std::unexpected(e.error());
    auto r = row(agent_id);
    if (!r) return std::unexpected(r.error());
    return r->value_or(Json());
}

PubResult<Json> PublishStore::rollback(std::string_view agent_id, const Json& version) {
    std::optional<std::int64_t> v;
    if (version.is_int() || version.is_bool()) v = version.int_or(0);
    else if (version.is_number()) v = static_cast<std::int64_t>(std::trunc(version.double_or(0)));
    else if (version.is_string()) {
        auto p = text::parse_int<std::int64_t>(text::trim(version.str()));
        if (p) v = *p;
    }
    if (!v) return std::unexpected(pub_error(400, "version must be a number."));
    auto snap = snapshot(agent_id, Json(static_cast<long long>(*v)));
    if (!snap) return std::unexpected(snap.error());
    if (!*snap) return std::unexpected(pub_error(404, "No such version."));
    if (auto e = exec(db_, "UPDATE agent_publish SET live_version=?, updated=? WHERE agent_id=?",
                      {db::Value(static_cast<long long>(*v)), now(), db::Value(agent_id)});
        !e)
        return std::unexpected(e.error());
    auto r = row(agent_id);
    if (!r) return std::unexpected(r.error());
    return r->value_or(Json());
}

std::int64_t PublishStore::owner_gone(std::string_view user_id, bool deleted) {
    const std::array<db::Value, 1> p{db::Value(user_id)};
    auto ids = all(db_, "SELECT id FROM agents WHERE owner_id=?", p);
    if (!ids) return 0;   // no agents table (a database that never had the Agent Studio)
    std::int64_t n = 0;
    for (const Json& a : ids->items()) {
        const std::string id = a["id"].str();
        if (auto c = exec(db_, "UPDATE agent_publish SET live_version=NULL, updated=? WHERE agent_id=? AND live_version IS NOT NULL",
                          {now(), db::Value(id)}))
            n += std::max<std::int64_t>(*c, 0);
        if (deleted) (void)exec(db_, "UPDATE web_keys SET enabled=0 WHERE agent_id=?", {db::Value(id)});
    }
    return n;
}

PubResult<Json> PublishStore::unpublish(std::string_view agent_id) {
    if (auto r = ensure_row(agent_id); !r) return r;
    if (auto e = exec(db_, "UPDATE agent_publish SET live_version=NULL, updated=? WHERE agent_id=?", {now(), db::Value(agent_id)}); !e)
        return std::unexpected(e.error());
    auto r = row(agent_id);
    if (!r) return std::unexpected(r.error());
    return r->value_or(Json());
}

PubResult<Json> PublishStore::set_settings(std::string_view agent_id, const Json& body) {
    auto row0 = ensure_row(agent_id);
    if (!row0) return row0;
    std::vector<std::string> sets;
    std::vector<db::Value> args;
    if (const Json* s = body.find("slug"); s != nullptr && !s->is_null()) {
        auto slug = check_slug(*s);
        if (!slug) return std::unexpected(slug.error());
        auto taken = one(db_, "SELECT 1 AS x FROM agent_publish WHERE slug=? AND agent_id<>?", {db::Value(*slug), db::Value(agent_id)});
        if (!taken) return std::unexpected(taken.error());
        if (*taken) return std::unexpected(pub_error(409, "That address is already taken."));
        sets.emplace_back("slug=?");
        args.emplace_back(*slug);
    }
    if (const Json* e = body.find("enabled"); e != nullptr && !e->is_null()) {
        sets.emplace_back("enabled=?");
        args.emplace_back(e->truthy() ? 1 : 0);
    }
    if (const Json* b = body.find("branding"); b != nullptr && !b->is_null()) {
        auto clean = clean_branding(*b, (*row0)["branding"]);
        if (!clean) return std::unexpected(clean.error());
        sets.emplace_back("branding=?");
        args.emplace_back(dumps(*clean));
    }
    if (!sets.empty()) {
        args.emplace_back(now());
        args.emplace_back(agent_id);
        const std::string sql = std::format("UPDATE agent_publish SET {}, updated=? WHERE agent_id=?", text::join(sets, ", "));
        if (auto e = exec(db_, sql, args); !e) return std::unexpected(e.error());
    }
    auto r = row(agent_id);
    if (!r) return std::unexpected(r.error());
    return r->value_or(Json());
}

PubResult<Json> PublishStore::set_host_tools(std::string_view agent_id, const Json& tools) {
    auto clean = clean_host_tools(tools);
    if (!clean) return std::unexpected(clean.error());
    if (auto r = ensure_row(agent_id); !r) return r;
    if (auto e = exec(db_, "UPDATE agent_publish SET host_tools=?, updated=? WHERE agent_id=?",
                      {db::Value(python_json_dumps(*clean)), now(), db::Value(agent_id)});
        !e)
        return std::unexpected(e.error());
    auto r = row(agent_id);
    if (!r) return std::unexpected(r.error());
    return r->value_or(Json());
}

PubResult<bool> PublishStore::is_dirty(const Json& agent, const std::optional<Json>& r) {
    if (!r || (*r)["live_version"].is_null()) return false;
    auto live_snap = snapshot(agent["id"].str(), (*r)["live_version"]);
    if (!live_snap) return std::unexpected(live_snap.error());
    return !*live_snap || fingerprint(agent) != fingerprint(**live_snap);
}

// ------------------------------------------------------------------------------------------------ keys

PubResult<std::optional<Json>> PublishStore::key_row(std::string_view key_id) {
    if (!key_id_ok(key_id)) return std::optional<Json>();
    auto r = one(db_, "SELECT * FROM web_keys WHERE id=?", {db::Value(key_id)});
    if (!r) return std::unexpected(r.error());
    if (!*r) return std::optional<Json>();
    return std::optional<Json>(parse_key(std::move(**r)));
}

PubResult<Json> PublishStore::public_key(const Json& r) {
    Json out = Json::object();
    for (std::string_view k : {"id", "agent_id", "name", "kind", "prefix", "allowed_origins", "rate_per_min", "quota_per_day",
                               "quota_tokens_day", "expires", "enabled", "created", "created_by", "last_used", "rotated_from"})
        out.set(k, r[k]);
    const double t = now();
    out.set("expired", r["expires"].truthy() && r["expires"].double_or(0) <= t);
    out.set("requests_today", requests_today(r["id"].str(), t));
    return out;
}

PubResult<Json> PublishStore::keys(std::string_view agent_id) {
    const std::array<db::Value, 1> p{db::Value(agent_id)};
    auto rows = all(db_, "SELECT * FROM web_keys WHERE agent_id=? ORDER BY created", p);
    if (!rows) return rows;
    Json out = Json::array();
    for (const Json& r : rows->items()) {
        auto k = public_key(parse_key(r));
        if (!k) return k;
        out.push_back(std::move(*k));
    }
    return out;
}

PubResult<Json> PublishStore::key_fields(const Json& body, bool has_old) {
    Json out = Json::object();
    if (body.contains("name") || !has_old) {
        const std::string name(cp_prefix(py_strip(py_str_or_empty(body["name"])), 80));
        out.set("name", name.empty() ? std::string("Key") : name);
    }
    if (body.contains("allowed_origins") || !has_old) {
        auto origins = clean_origins(body["allowed_origins"]);
        if (!origins) return std::unexpected(origins.error());
        out.set("allowed_origins", python_json_dumps(*origins));
    }
    for (const auto& [col, dflt, top] : {std::tuple<std::string_view, std::int64_t, std::int64_t>{"rate_per_min", kDefaultRatePerMin, kTopRate},
                                         {"quota_per_day", kDefaultQuotaPerDay, kTopQuota},
                                         {"quota_tokens_day", kDefaultQuotaTokensDay, kTopTokens}}) {
        if (!body.contains(col) && has_old) continue;
        const Json* v = body.find(col);
        const std::int64_t low = col == "rate_per_min" ? 1 : 0;
        if (v == nullptr || v->is_null()) {
            out.set(col, dflt);
            continue;
        }
        if (v->is_bool() || !v->is_int() || v->int_or(0) < low || v->int_or(0) > top)
            return std::unexpected(pub_error(400, std::format("{} must be a whole number between {} and {}.", col, low, top)));
        out.set(col, *v);
    }
    if (body.contains("expires") || body.contains("expires_in_days")) {
        Json exp = body["expires"];
        if (const Json* days = body.find("expires_in_days"); days != nullptr && !days->is_null()) {
            if (!is_number_not_bool(*days) || !(days->double_or(0) > 0 && days->double_or(0) <= 3650))
                return std::unexpected(pub_error(400, "expires_in_days must be between 0 and 3650."));
            exp = Json(now() + days->double_or(0) * 86400);
        }
        if (!exp.is_null() && (!is_number_not_bool(exp) || exp.double_or(0) <= 0))
            return std::unexpected(pub_error(400, "expires must be a Unix time in seconds, or null for no expiry."));
        out.set("expires", exp.is_null() ? Json() : Json(exp.double_or(0)));
    }
    if (const Json* e = body.find("enabled")) out.set("enabled", e->truthy() ? 1 : 0);
    return out;
}

PubResult<std::pair<Json, std::optional<std::string>>> PublishStore::create_key(std::string_view agent_id, const Json& body,
                                                                                 std::optional<std::string> by) {
    if (!body.is_object()) return std::unexpected(pub_error(400, "Send a JSON object."));
    const Json kind_v = body["kind"].truthy() ? body["kind"] : Json("api");
    const std::string kind = kind_v.is_string() ? kind_v.str() : std::string();
    if (kind != "api" && kind != "page" && kind != "widget") return std::unexpected(pub_error(400, "kind must be api, page or widget."));
    auto n = one(db_, "SELECT COUNT(*) AS n FROM web_keys WHERE agent_id=?", {db::Value(agent_id)});
    if (!n) return std::unexpected(n.error());
    if (*n && (**n)["n"].int_or(0) >= kMaxKeysPerAgent)
        return std::unexpected(pub_error(409, std::format("An agent can have up to {} keys.", kMaxKeysPerAgent)));
    auto fields = key_fields(body, false);
    if (!fields) return std::unexpected(fields.error());
    std::string kid, token;
    for (int guard = 0; guard < 100; ++guard) {
        kid = ids::token_hex(6);
        token = std::format("wk_{}_{}", kid, ids::token_urlsafe(32));
        auto taken = one(db_, "SELECT 1 AS x FROM web_keys WHERE id=?", {db::Value(kid)});
        if (!taken) return std::unexpected(taken.error());
        if (!*taken) break;
    }
    db::NamedParams row{{":id", db::Value(kid)}, {":agent_id", db::Value(agent_id)}, {":kind", db::Value(kind)},
                        {":prefix", db::Value(kind == "api" ? token.substr(0, 20) : "wk_" + kid)}, {":key_hash", db::Value(hash_key(token))},
                        {":enabled", db::Value(1)}, {":created", db::Value(now())}, {":created_by", by ? db::Value(*by) : db::Value()}};
    for (const auto& [k, v] : fields->members()) {
        const std::string name = ":" + k;
        auto it = std::ranges::find_if(row, [&name](const auto& p) { return p.first == name; });
        if (it != row.end()) it->second = value_of(v);
        else row.emplace_back(name, value_of(v));
    }
    std::vector<std::string> cols, marks;
    for (const auto& [k, _] : row) {
        cols.emplace_back(k.substr(1));
        marks.emplace_back(k);
    }
    const std::string sql = std::format("INSERT INTO web_keys ({}) VALUES ({})", text::join(cols, ", "), text::join(marks, ", "));
    if (auto e = db_.execute(sql, row); !e) return std::unexpected(db_error(e.error()));
    auto k = key_row(kid);
    if (!k) return std::unexpected(k.error());
    auto pk = public_key(k->value_or(Json()));
    if (!pk) return std::unexpected(pk.error());
    std::optional<std::string> secret;
    if (kind == "api") secret = token;
    crypto::secure_wipe(token);
    return std::pair<Json, std::optional<std::string>>(std::move(*pk), std::move(secret));
}

PubResult<Json> PublishStore::own_key(std::string_view agent_id, std::string_view key_id) {
    auto r = key_row(key_id);
    if (!r) return std::unexpected(r.error());
    if (!*r || (**r)["agent_id"].str() != agent_id) return std::unexpected(pub_error(404, "No such key."));
    return std::move(**r);
}

PubResult<Json> PublishStore::update_key(std::string_view agent_id, std::string_view key_id, const Json& body) {
    if (!body.is_object()) return std::unexpected(pub_error(400, "Send a JSON object."));
    auto old = own_key(agent_id, key_id);
    if (!old) return old;
    auto fields = key_fields(body, true);
    if (!fields) return fields;
    if (fields->size() > 0) {
        std::vector<std::string> sets;
        std::vector<db::Value> args;
        for (const auto& [k, v] : fields->members()) {
            sets.push_back(k + "=?");
            args.push_back(value_of(v));
        }
        args.emplace_back(key_id);
        if (auto e = exec(db_, std::format("UPDATE web_keys SET {} WHERE id=?", text::join(sets, ", ")), args); !e)
            return std::unexpected(e.error());
    }
    auto k = key_row(key_id);
    if (!k) return std::unexpected(k.error());
    return public_key(k->value_or(Json()));
}

PubResult<std::pair<Json, std::optional<std::string>>> PublishStore::rotate_key(std::string_view agent_id, std::string_view key_id) {
    auto old = own_key(agent_id, key_id);
    if (!old) return std::unexpected(old.error());
    std::string token = std::format("wk_{}_{}", key_id, ids::token_urlsafe(32));
    const std::string kind = (*old)["kind"].str();
    const std::string prefix = kind == "api" ? token.substr(0, 20) : std::format("wk_{}", key_id);
    if (auto e = exec(db_, "UPDATE web_keys SET key_hash=?, prefix=?, rotated_from=? WHERE id=?",
                      {db::Value(hash_key(token)), db::Value(prefix), value_of((*old)["prefix"]), db::Value(key_id)});
        !e)
        return std::unexpected(e.error());
    auto k = key_row(key_id);
    if (!k) return std::unexpected(k.error());
    auto pk = public_key(k->value_or(Json()));
    if (!pk) return std::unexpected(pk.error());
    std::optional<std::string> secret;
    if (kind == "api") secret = token;
    crypto::secure_wipe(token);
    return std::pair<Json, std::optional<std::string>>(std::move(*pk), std::move(secret));
}

PubStatus PublishStore::delete_key(std::string_view agent_id, std::string_view key_id) {
    auto old = own_key(agent_id, key_id);
    if (!old) return std::unexpected(old.error());
    if (auto e = exec(db_, "DELETE FROM web_keys WHERE id=?", {db::Value(key_id)}); !e) return std::unexpected(e.error());
    if (auto e = exec(db_, "DELETE FROM web_key_usage WHERE key_id=?", {db::Value(key_id)}); !e) return std::unexpected(e.error());
    return {};
}

PubResult<std::optional<Json>> PublishStore::first_key(std::string_view agent_id, std::string_view kind) {
    const double t = now();
    const std::array<db::Value, 2> p{db::Value(agent_id), db::Value(kind)};
    auto rows = all(db_, "SELECT * FROM web_keys WHERE agent_id=? AND kind=? AND enabled=1 ORDER BY created", p);
    if (!rows) return std::unexpected(rows.error());
    for (const Json& r : rows->items())
        if (!r["expires"].truthy() || r["expires"].double_or(0) > t) return std::optional<Json>(parse_key(r));
    return std::optional<Json>();
}

// ------------------------------------------------------------------------------------------------ verification

PubResult<Json> PublishStore::usable(const std::optional<Json>& key) {
    if (!key) return std::unexpected(pub_error(401, "Invalid web key."));
    if (!(*key)["enabled"].truthy()) return std::unexpected(pub_error(401, "This web key is disabled."));
    if ((*key)["expires"].truthy() && (*key)["expires"].double_or(0) <= now()) return std::unexpected(pub_error(401, "This web key has expired."));
    auto r = row((*key)["agent_id"].str());
    if (!r) return std::unexpected(r.error());
    if (!*r || !(**r)["enabled"].truthy() || (**r)["live_version"].is_null())
        return std::unexpected(pub_error(404, "This agent is not published.", "not_published"));
    return std::move(**r);
}

PubResult<Access> PublishStore::verify_key(std::string_view token) {
    const auto id = key_id_of(token);
    std::optional<Json> r;
    if (id) {
        auto k = key_row(*id);
        if (!k) return std::unexpected(k.error());
        r = std::move(*k);
    }
    const std::string supplied = hash_key(token);
    const std::string expected = r ? (*r)["key_hash"].str() : hash_key("no such key");
    if (!crypto::constant_time_equal(supplied, expected) || !r) return std::unexpected(pub_error(401, "Invalid web key."));
    if ((*r)["kind"].str() != "api") return std::unexpected(pub_error(401, "Invalid web key."));   // page/widget keys: sessions only
    auto pub = usable(r);
    if (!pub) return std::unexpected(pub.error());
    return Access{std::move(*r), std::move(*pub), "key", std::nullopt, {}};
}

PubResult<std::string> PublishStore::secret() {
    std::lock_guard lock(mu_);
    if (!secret_.empty()) return secret_;
    auto stored = db::kv_get(db_, "publish_secret");
    if (!stored) return std::unexpected(db_error(stored.error()));
    if (!(stored->is_string() && stored->str().size() >= 64)) {
        if (auto st = db::kv_set(db_, "publish_secret", Json(ids::token_hex(32))); !st) return std::unexpected(db_error(st.error()));
        stored = db::kv_get(db_, "publish_secret");   // another worker may have written first
        if (!stored) return std::unexpected(db_error(stored.error()));
    }
    auto raw = encoding::hex_decode(stored->str());
    if (!raw || raw->empty()) return std::unexpected(pub_error(500, "Internal Server Error", "error"));
    secret_ = std::move(*raw);
    return secret_;
}

PubResult<std::string> PublishStore::mac(std::string_view purpose, std::string_view body, const Json& key) {
    auto s = secret();
    if (!s) return std::unexpected(s.error());
    const std::string msg = std::format("{}.{}.{}.{}", purpose, body, key["id"].str(), key["key_hash"].str());
    const auto d = crypto::hmac_sha256(crypto::as_bytes(*s), crypto::as_bytes(msg));
    return b64(std::string_view(reinterpret_cast<const char*>(d.data()), d.size()));   // byte view of the digest
}

PubResult<std::pair<std::string, std::int64_t>> PublishStore::sign(std::string_view purpose, const Json& key, double ttl,
                                                                    std::optional<std::string_view> end_user) {
    const auto expires = static_cast<std::int64_t>(now() + std::min(ttl, kMaxTokenTtl));
    Json payload = Json::object({{"k", key["id"]}, {"e", expires}});
    if (end_user) payload.set("u", std::string(*end_user));
    const std::string body = b64(python_json_dumps(payload, {.separators = std::pair<std::string_view, std::string_view>{",", ":"}}));
    auto m = mac(purpose, body, key);
    if (!m) return std::unexpected(m.error());
    return std::pair<std::string, std::int64_t>(std::format("{}_{}.{}", purpose, body, *m), expires);
}

PubResult<std::pair<Json, Json>> PublishStore::unsign(std::string_view token, std::string_view purpose) {
    const auto bad = [] { return std::unexpected(pub_error(401, "This session has expired. Reload the page.", "session_expired")); };
    if (!token.starts_with(std::string(purpose) + "_") || token.size() > kMaxSignedTokenBytes) return bad();
    const std::string_view rest = token.substr(purpose.size() + 1);
    const auto dot = rest.find('.');
    const std::string_view body = rest.substr(0, dot), m = dot == std::string_view::npos ? std::string_view() : rest.substr(dot + 1);
    std::optional<Json> key;
    Json payload;
    if (auto raw = encoding::base64url_decode(body, encoding::Padding::optional); raw) {
        if (auto p = Json::parse(*raw); p && p->is_object()) {
            payload = std::move(*p);
            const Json& k = payload["k"];
            auto kr = key_row(k.truthy() ? py_str(k) : std::string());
            if (!kr) return std::unexpected(kr.error());
            key = std::move(*kr);
        }
    }
    if (!key) {
        (void)crypto::constant_time_equal(m, std::string(43, 'x'));
        return bad();
    }
    auto expected = mac(purpose, body, *key);
    if (!expected) return std::unexpected(expected.error());
    if (!crypto::constant_time_equal(m, *expected)) return bad();
    if (!payload["e"].is_int() || payload["e"].is_bool() || static_cast<double>(payload["e"].int_or(0)) <= now()) return bad();
    return std::pair<Json, Json>(std::move(*key), std::move(payload));
}

PubResult<Access> PublishStore::verify_session(std::string_view token) {
    auto kp = unsign(token, "ws");
    if (!kp) return std::unexpected(kp.error());
    const Json& u = kp->second["u"];
    if (!u.is_string() || !end_user_ok(u.str()))
        return std::unexpected(pub_error(401, "This session has expired. Reload the page.", "session_expired"));
    auto pub = usable(kp->first);
    if (!pub) return std::unexpected(pub.error());
    return Access{std::move(kp->first), std::move(*pub), "session", u.str(), {}};
}

PubResult<Access> PublishStore::authenticate(std::optional<std::string_view> token) {
    if (!token || token->empty()) return std::unexpected(pub_error(401, "Send your web key: Authorization: Bearer wk_…"));
    if (token->starts_with("ws_")) return verify_session(*token);
    return verify_key(*token);
}

// ------------------------------------------------------------------------------------------------ limits and quotas

double PublishStore::retry_after(std::string_view bucket, std::int64_t limit, double window) {
    const double t = now();
    const std::array<db::Value, 3> p{db::Value(bucket), db::Value(t - window), db::Value(static_cast<long long>(std::max<std::int64_t>(limit, 1)))};
    auto rows = all(db_, "SELECT ts FROM rate_events WHERE bucket=? AND ts>? ORDER BY ts DESC LIMIT ?", p);
    if (!rows) return 0.0;
    if (limit <= 0) return window;
    if (std::cmp_less(rows->size(), limit)) return 0.0;
    return std::max(rows->items().back()["ts"].double_or(0) + window - t, 0.001);
}

std::pair<bool, double> PublishStore::hit(std::string_view bucket, std::int64_t limit, double window) {
    const double t = now();
    bool recorded = false;
    if (limit > 0) {
        (void)exec(db_, "DELETE FROM rate_events WHERE bucket=? AND ts<=?", {db::Value(bucket), db::Value(t - window)});
        auto c = exec(db_, "INSERT INTO rate_events (bucket, ts) SELECT ?, ? WHERE (SELECT COUNT(*) FROM rate_events WHERE bucket=? AND ts>?) < ?",
                      {db::Value(bucket), db::Value(t), db::Value(bucket), db::Value(t - window), db::Value(static_cast<long long>(limit))});
        recorded = c && *c == 1;
        bool prune = false;
        {
            std::lock_guard lock(mu_);
            if (t - last_prune_ > kPruneEvery) {
                last_prune_ = t;
                prune = true;
            }
        }
        if (prune) (void)exec(db_, "DELETE FROM rate_events WHERE ts<?", {db::Value(t - kLongestWindow)});
    }
    if (recorded) return {true, 0.0};
    return {false, std::max(retry_after(bucket, limit, window), 0.001)};
}

double PublishStore::fail_blocked(std::string_view ip) { return retry_after(std::format("wkfail:{}", ip), kFailLimit, kFailWindow); }
void PublishStore::record_failure(std::string_view ip) { (void)hit(std::format("wkfail:{}", ip), kFailLimit, kFailWindow); }

PubStatus PublishStore::check_rate(const Access& access, std::string_view ip) {
    const std::int64_t rate = access.key["rate_per_min"].int_or(kDefaultRatePerMin);
    if (access.via == "session") {
        auto [ok, wait] = hit(std::format("wks:{}:{}", access.key_id(), ip), std::min(kSessionIpPerMin, rate), 60);
        if (!ok)
            return std::unexpected(pub_error(429, "Too many requests. Please slow down.", {},
                                             {{"Retry-After", std::to_string(static_cast<std::int64_t>(wait) + 1)}}));
    }
    auto [ok, wait] = hit(std::format("wk:{}", access.key_id()), rate, 60);
    if (!ok)
        return std::unexpected(pub_error(429, "Rate limit reached for this key.", {},
                                         {{"Retry-After", std::to_string(static_cast<std::int64_t>(wait) + 1)}}));
    return {};
}

std::int64_t PublishStore::requests_today(std::string_view key_id, std::optional<double> t) {
    const double when = t && *t != 0 ? *t : now();
    auto r = one(db_, "SELECT requests FROM web_key_usage WHERE key_id=? AND day=?", {db::Value(key_id), db::Value(utc_day(when))});
    return r && *r ? (**r)["requests"].int_or(0) : 0;
}

std::int64_t PublishStore::tokens_today(std::string_view key_id, std::optional<double> t) {
    const double when = t && *t != 0 ? *t : now();
    auto r = one(db_, "SELECT COALESCE(SUM(COALESCE(prompt_tokens,0)+COALESCE(output_tokens,0)),0) AS n FROM replies WHERE channel=? AND ts>=?",
                 {db::Value(key_id), db::Value(when - std::fmod(when, 86400.0))});
    return r && *r ? (**r)["n"].int_or(0) : 0;
}

PubStatus PublishStore::charge(const Access& access) {
    const Json& key = access.key;
    const double t = now();
    const std::vector<std::pair<std::string, std::string>> retry{{"Retry-After", std::to_string(seconds_to_utc_midnight(t))}};
    const std::string kid = key["id"].str();
    if (key["quota_tokens_day"].truthy() && tokens_today(kid, t) >= key["quota_tokens_day"].int_or(0))
        return std::unexpected(pub_error(429, "This key's daily token quota is used up.", "quota_exceeded", retry));
    const std::string day = utc_day(t);
    if (auto e = exec(db_, "INSERT OR IGNORE INTO web_key_usage (key_id, day, requests) VALUES (?, ?, 0)", {db::Value(kid), db::Value(day)}); !e)
        return std::unexpected(e.error());
    if (key["quota_per_day"].truthy()) {
        auto n = exec(db_, "UPDATE web_key_usage SET requests=requests+1 WHERE key_id=? AND day=? AND requests<?",
                      {db::Value(kid), db::Value(day), db::Value(static_cast<long long>(key["quota_per_day"].int_or(0)))});
        if (!n) return std::unexpected(n.error());
        if (*n == 0) return std::unexpected(pub_error(429, "This key's daily request quota is used up.", "quota_exceeded", retry));
    } else if (auto e = exec(db_, "UPDATE web_key_usage SET requests=requests+1 WHERE key_id=? AND day=?", {db::Value(kid), db::Value(day)}); !e) {
        return std::unexpected(e.error());
    }
    return {};
}

void PublishStore::touch(std::string_view key_id) {
    const double t = now();
    (void)exec(db_, "UPDATE web_keys SET last_used=? WHERE id=? AND (last_used IS NULL OR last_used<?)", {db::Value(t), db::Value(key_id), db::Value(t - 60)});
}

Json PublishStore::purge(double cutoff) {
    auto a = exec(db_, "DELETE FROM feedback WHERE ts < ?", {db::Value(cutoff)});
    auto b = exec(db_, "DELETE FROM web_key_usage WHERE day < ?", {db::Value(utc_day(cutoff))});
    return Json::object({{"feedback", a ? *a : 0}, {"web_key_usage", b ? *b : 0}});
}

void PublishStore::maybe_purge() {
    const double t = now();
    {
        std::lock_guard lock(mu_);
        if (t - last_purge_ <= 86400) return;
        last_purge_ = t;
    }
    (void)purge(t - kRetentionDays * 86400);
}

// ------------------------------------------------------------------------------------------------ conversations

std::string PublishStore::new_conversation_id() { return "c_" + ids::token_urlsafe(24); }

PubResult<std::optional<Json>> PublishStore::get_session(std::string_view id) {
    auto r = one(db_, "SELECT transcript, user_id FROM sessions WHERE id=?", {db::Value(id)});
    if (!r) return std::unexpected(r.error());
    if (!*r) return std::optional<Json>();
    auto chat = Json::parse((**r)["transcript"].str());
    if (!chat || !chat->is_object()) return std::optional<Json>();
    chat->set("user_id", (**r)["user_id"]);
    return std::optional<Json>(std::move(*chat));
}

PubResult<Json> PublishStore::conversation(const Access& access, const Json& cid) {
    const auto missing = [] { return std::unexpected(pub_error(404, "No such conversation.")); };
    if (!cid.is_string() || !conversation_id_ok(cid.str())) return missing();
    auto chat = get_session(cid.str());
    if (!chat) return std::unexpected(chat.error());
    if (!*chat) return missing();
    const Json& ch = (**chat)["channel"];
    if (!ch.is_object() || !(**chat)["agent_id"].is_string() || (**chat)["agent_id"].str() != access.agent_id()) return missing();
    if (!ch["key_id"].is_string() || ch["key_id"].str() != access.key_id()) return missing();
    const Json& eu = ch["end_user"];
    const std::optional<std::string> stored = eu.truthy() ? std::optional<std::string>(py_str(eu)) : std::nullopt;
    const std::optional<std::string> mine = access.end_user && !access.end_user->empty() ? access.end_user : std::nullopt;
    if (stored != mine) return missing();
    return std::move(**chat);
}

PubResult<std::optional<std::string>> PublishStore::finalize(std::string_view cid, const std::optional<Json>& topic_state) {
    auto got = get_session(cid);
    if (!got) return std::unexpected(got.error());
    if (!*got) return std::optional<std::string>();
    Json chat = std::move(**got);
    const double t = now();
    std::optional<std::string> last;
    bool after_user = false;
    if (Json* msgs = chat.find_mutable("messages"); msgs != nullptr && msgs->mutable_items() != nullptr) {
        for (Json& m : *msgs->mutable_items()) {
            if (!m.is_object()) continue;
            const std::string role = m["role"].is_string() ? m["role"].str() : std::string();
            if (role == "user") {
                after_user = true;
                last.reset();
                if (!m.contains("ts")) m.set("ts", t);
            } else if (role == "assistant") {
                if (!m["id"].truthy()) {
                    m.set("id", "m_" + ids::token_hex(8));
                    m.set("ts", t);
                }
                if (after_user) last = py_str(m["id"]);
            }
        }
    }
    if (topic_state) chat.set("topic_state", *topic_state);
    if (auto e = exec(db_, "UPDATE sessions SET transcript=? WHERE id=?", {db::Value(dumps(chat)), db::Value(cid)}); !e)
        return std::unexpected(e.error());
    return last;
}

Json PublishStore::public_transcript(const Json& chat, bool show_thinking, bool show_sources) {
    Json out = Json::array();
    for (const Json& m : chat["messages"].items()) {
        const std::string role = m["role"].is_string() ? m["role"].str() : std::string();
        if (role == "user" && m["content"].is_string()) {
            out.push_back(Json::object({{"role", "user"}, {"content", m["content"]}, {"ts", m["ts"]}}));
        } else if (role == "assistant" && m["content"].truthy() && !py_strip(py_str(m["content"])).empty()) {
            Json item = Json::object({{"role", "assistant"}, {"id", m["id"]}, {"content", m["content"]}, {"ts", m["ts"]}});
            if (show_sources && m["sources"].truthy()) item.set("sources", public_sources(m["sources"]));
            if (show_thinking && m["reasoning_content"].truthy()) item.set("thinking", m["reasoning_content"]);
            out.push_back(std::move(item));
        }
    }
    return out;
}

PubResult<Json> PublishStore::add_feedback(const Access& access, const Json& body) {
    auto chat = conversation(access, body["conversation_id"]);
    if (!chat) return chat;
    const Json& mid = body["message_id"];
    const Json& rating = body["rating"];
    if (!(rating.is_string() && (rating.str() == "up" || rating.str() == "down")))
        return std::unexpected(pub_error(400, "rating must be \"up\" or \"down\"."));
    const bool found = mid.is_string() && std::ranges::any_of((*chat)["messages"].items(), [&mid](const Json& m) {
                           return m["role"].is_string() && m["role"].str() == "assistant" && m["id"].is_string() && m["id"].str() == mid.str();
                       });
    if (!found) return std::unexpected(pub_error(404, "No such message."));
    const Json& comment = body["comment"];
    if (!comment.is_null() && !comment.is_string()) return std::unexpected(pub_error(400, "comment must be text."));
    const std::string c(cp_prefix(py_strip(comment.is_string() ? comment.str() : std::string()), 1000));
    if (auto e = exec(db_, "INSERT INTO feedback (ts, agent_id, session_id, message_id, channel, end_user, rating, comment) VALUES (?,?,?,?,?,?,?,?) "
                           "ON CONFLICT(session_id, message_id) DO UPDATE SET ts=excluded.ts, rating=excluded.rating, comment=excluded.comment",
                      {now(), db::Value(access.agent_id()), value_of((*chat)["id"]), db::Value(mid.str()), db::Value(access.key_id()),
                       access.end_user ? db::Value(*access.end_user) : db::Value(), db::Value(rating.str()),
                       c.empty() ? db::Value() : db::Value(c)});
        !e)
        return std::unexpected(e.error());
    return Json::object({{"ok", true}, {"conversation_id", (*chat)["id"]}, {"message_id", mid}, {"rating", rating}});
}

bool PublishStore::busy_add(std::string_view cid) {
    std::lock_guard lock(mu_);
    return busy_.emplace(cid).second;
}
void PublishStore::busy_remove(std::string_view cid) {
    std::lock_guard lock(mu_);
    if (auto it = busy_.find(cid); it != busy_.end()) busy_.erase(it);
}
bool PublishStore::is_busy(std::string_view cid) {
    std::lock_guard lock(mu_);
    return busy_.contains(cid);
}

// ------------------------------------------------------------------------------------------------ icons, deletion, overview

std::optional<std::string> PublishStore::icon_ref(std::string_view agent_id) {
    auto r = one(db_, "SELECT ref FROM agent_icons WHERE agent_id=?", {db::Value(agent_id)});
    if (!r || !*r) return std::nullopt;
    return (**r)["ref"].str();
}

void PublishStore::set_icon_ref(std::string_view agent_id, std::optional<std::string_view> ref) {
    if (!ref) {
        (void)exec(db_, "DELETE FROM agent_icons WHERE agent_id=?", {db::Value(agent_id)});
    } else {
        (void)exec(db_, "INSERT INTO agent_icons (agent_id, ref, updated) VALUES (?,?,?) ON CONFLICT(agent_id) DO UPDATE SET "
                        "ref=excluded.ref, updated=excluded.updated",
                   {db::Value(agent_id), db::Value(*ref), now()});
    }
}

PubResult<Json> PublishStore::clear_sessions(std::string_view agent_id, std::optional<std::string_view> channel,
                                             std::optional<std::string_view> end_user) {
    std::string w = "agent_id=? AND channel IS NOT NULL";
    std::vector<db::Value> a{db::Value(agent_id)};
    if (channel) {
        w += " AND channel=?";
        a.emplace_back(*channel);
    }
    if (end_user) {
        w += " AND end_user=?";
        a.emplace_back(*end_user);
    }
    Json counts = Json::object();
    for (std::string_view table : {"sessions", "replies", "tool_events", "approvals", "feedback"}) {
        auto n = exec(db_, std::format("DELETE FROM {} WHERE {}", table, w), a);
        if (!n) return std::unexpected(n.error());
        counts.set(table, *n);
    }
    return counts;
}

PubResult<std::optional<Json>> PublishStore::session_detail(std::string_view agent_id, std::string_view sid) {
    auto chat = get_session(sid);
    if (!chat) return std::unexpected(chat.error());
    if (!*chat || !(**chat)["agent_id"].is_string() || (**chat)["agent_id"].str() != agent_id || !(**chat)["channel"].is_object())
        return std::optional<Json>();
    (void)(*chat)->erase("topic_state");
    const std::array<db::Value, 2> p{db::Value(sid), db::Value(agent_id)};
    auto replies = all(db_, "SELECT ts, model, step, subagent, prompt_tokens, cached_tokens, output_tokens, tps, ttft, elapsed, finish_reason, "
                            "tool_calls, error FROM replies WHERE session_id=? AND agent_id=? ORDER BY ts", p);
    if (!replies) return std::unexpected(replies.error());
    const std::array<db::Value, 1> q{db::Value(sid)};
    auto fb = all(db_, "SELECT message_id, rating, comment, ts FROM feedback WHERE session_id=? ORDER BY ts", q);
    if (!fb) return std::unexpected(fb.error());
    return std::optional<Json>(Json::object({{"session", std::move(**chat)}, {"replies", std::move(*replies)}, {"feedback", std::move(*fb)}}));
}

PubResult<Json> PublishStore::overview(std::string_view agent_id, double days_in, std::optional<std::string_view> channel,
                                       std::optional<std::string_view> end_user, bool has_knowledge) {
    const double t_now = now();
    const double days = std::max(1.0, std::min(days_in != 0 && !std::isnan(days_in) ? days_in : kRetentionDays, 366.0));
    const double start = t_now - days * 86400;
    std::map<std::string, Json> series;
    for (double t = start; t <= t_now + 86400; t += 86400) {
        const std::string d = local_day(std::min(t, t_now));
        if (!series.contains(d))
            series.emplace(d, Json::object({{"date", d}, {"t", local_midnight(d)}, {"sessions", 0}, {"messages", 0}, {"replies", 0},
                                            {"tokens", 0}, {"errors", 0}, {"up", 0}, {"down", 0}}));
    }
    const auto bump = [&series, t_now](const Json& ts, std::string_view field, std::int64_t by) {
        const double when = ts.truthy() ? ts.double_or(t_now) : t_now;
        auto it = series.find(local_day(when));
        if (it != series.end()) it->second.set(field, it->second[field].int_or(0) + by);
    };
    std::string w = "agent_id=? AND channel IS NOT NULL";
    std::vector<db::Value> a{db::Value(agent_id)};
    if (channel) {
        w += " AND channel=?";
        a.emplace_back(*channel);
    }
    if (end_user) {
        w += " AND end_user=?";
        a.emplace_back(*end_user);
    }
    std::vector<db::Value> a2 = a;
    a2.emplace_back(start);
    auto rows = all(db_, std::format("SELECT id, created, updated, end_user, transcript FROM sessions WHERE {} AND updated>=? "
                                     "ORDER BY updated DESC LIMIT 5000", w), a2);
    if (!rows) return rows;
    std::int64_t n_messages = 0, n_turns = 0;
    std::map<std::string, std::int64_t> per_user;
    std::vector<std::pair<std::string, std::int64_t>> topics;
    Json unanswered = Json::array();
    for (const Json& r : rows->items()) {
        Json msgs = Json::array();
        if (auto tr = Json::parse(r["transcript"].str()); tr && tr->is_object()) msgs = (*tr)["messages"];
        if (r["end_user"].truthy()) per_user[py_str(r["end_user"])] += 1;
        bump(r["created"], "sessions", 1);
        struct Turn {
            std::string q;
            Json ts;
            std::int64_t answers = 0;
            bool sources = false;
            Json topic;
            std::optional<std::string> error;
        };
        std::vector<Turn> turns;
        for (const Json& m : msgs.items()) {
            const std::string role = m["role"].is_string() ? m["role"].str() : std::string();
            if (role == "user") {
                turns.push_back(Turn{m["content"].is_string() ? m["content"].str() : std::string(), m["ts"], 0, false, Json(), std::nullopt});
                ++n_messages;
            } else if (!turns.empty() && role == "assistant") {
                Turn& cur = turns.back();
                if (m["content"].truthy() && !py_strip(py_str(m["content"])).empty()) {
                    ++cur.answers;
                    ++n_messages;
                }
                cur.sources = cur.sources || m["sources"].truthy();
                if (!cur.topic.truthy()) cur.topic = m["topic"];
            } else if (!turns.empty() && role == "notice" && m["error"].truthy()) {
                turns.back().error = std::string(cp_prefix(m["content"].truthy() ? py_str(m["content"]) : std::string(), 300));
            }
        }
        n_turns += static_cast<std::int64_t>(turns.size());
        for (const Turn& cur : turns) {
            const Json ts = cur.ts.truthy() ? cur.ts : r["updated"];
            bump(ts, "messages", 1 + cur.answers);
            if (cur.topic.truthy()) {
                const std::string name = py_str(cur.topic);
                auto it = std::ranges::find_if(topics, [&name](const auto& p) { return p.first == name; });
                if (it == topics.end()) topics.emplace_back(name, 1);
                else ++it->second;
            }
            const char* reason = cur.error ? "error" : (has_knowledge && !cur.sources && !cur.topic.truthy() ? "no_sources" : nullptr);
            if (reason != nullptr && !py_strip(cur.q).empty())
                unanswered.push_back(Json::object({{"session_id", r["id"]}, {"ts", ts}, {"question", std::string(cp_prefix(cur.q, 500))},
                                                   {"reason", reason}}));
        }
    }
    if (auto* items = unanswered.mutable_items())
        std::ranges::stable_sort(*items, [](const Json& x, const Json& y) { return x["ts"].double_or(0) > y["ts"].double_or(0); });
    auto replies = all(db_, std::format("SELECT ts, session_id, prompt_tokens, output_tokens, error FROM replies WHERE {} AND ts>=? ORDER BY ts", w), a2);
    if (!replies) return replies;
    Json errors = Json::array();
    std::int64_t p_tokens = 0, o_tokens = 0;
    for (const Json& r : replies->items()) {
        const std::int64_t p = r["prompt_tokens"].int_or(0), o = r["output_tokens"].int_or(0);
        p_tokens += p;
        o_tokens += o;
        bump(r["ts"], "replies", 1);
        bump(r["ts"], "tokens", p + o);
        if (r["error"].truthy()) {
            errors.push_back(Json::object({{"ts", r["ts"]}, {"session_id", r["session_id"]}, {"error", std::string(cp_prefix(py_str(r["error"]), 300))}}));
            bump(r["ts"], "errors", 1);
        }
    }
    auto fb = all(db_, std::format("SELECT ts, session_id, message_id, rating, comment, channel, end_user FROM feedback WHERE {} AND ts>=? ORDER BY ts DESC", w), a2);
    if (!fb) return fb;
    std::int64_t up = 0, down = 0;
    Json comments = Json::array();
    for (const Json& f : fb->items()) {
        const std::string rating = f["rating"].is_string() ? f["rating"].str() : std::string();
        if (rating == "up") ++up;
        if (rating == "down") ++down;
        if (rating == "up" || rating == "down") bump(f["ts"], rating, 1);
        if (f["comment"].truthy() && comments.size() < 20) comments.push_back(f);
    }
    auto all_keys = keys(agent_id);
    if (!all_keys) return all_keys;
    Json key_list = Json::array();
    for (const Json& k : all_keys->items()) {
        Json o = Json::object();
        for (std::string_view f : {"id", "name", "kind", "prefix", "enabled", "expired", "requests_today", "last_used"}) o.set(f, k[f]);
        key_list.push_back(std::move(o));
    }
    std::stable_sort(topics.begin(), topics.end(), [](const auto& x, const auto& y) { return x.second > y.second; });
    Json topic_list = Json::array();
    for (const auto& [name, count] : topics) topic_list.push_back(Json::object({{"name", name}, {"count", count}}));
    Json recent = Json::array();
    const auto& errs = errors.items();
    const std::size_t from = errs.size() > 20 ? errs.size() - 20 : 0;
    for (std::size_t i = errs.size(); i > from; --i) recent.push_back(errs[i - 1]);
    Json unanswered50 = Json::array();
    for (const Json& u : unanswered.items())
        if (unanswered50.size() < 50) unanswered50.push_back(u);
    Json series_list = Json::array();
    for (auto& [_, s] : series) series_list.push_back(s);
    std::int64_t returning = 0;
    for (const auto& [_, n] : per_user)
        if (n > 1) ++returning;
    const auto n_rows = static_cast<std::int64_t>(rows->size());
    return Json::object({
        {"agent_id", std::string(agent_id)}, {"days", days}, {"start", start}, {"end", t_now},
        {"channel", channel ? Json(std::string(*channel)) : Json()}, {"end_user", end_user ? Json(std::string(*end_user)) : Json()},
        {"sessions", n_rows}, {"messages", n_messages}, {"turns", n_turns},
        {"end_users", Json::object({{"unique", static_cast<std::int64_t>(per_user.size())}, {"returning", returning}})},
        {"avg_turns", n_rows ? Json(round_to(static_cast<double>(n_turns) / static_cast<double>(n_rows), 2)) : Json(0)},
        {"replies", static_cast<std::int64_t>(replies->size())},
        {"errors", Json::object({{"count", static_cast<std::int64_t>(errors.size())}, {"recent", std::move(recent)}})},
        {"tokens", Json::object({{"prompt", p_tokens}, {"output", o_tokens}, {"total", p_tokens + o_tokens}})},
        {"topics", std::move(topic_list)}, {"unanswered", std::move(unanswered50)},
        {"satisfaction", Json::object({{"up", up}, {"down", down},
                                       {"rate", up + down ? Json(round_to(static_cast<double>(up) / static_cast<double>(up + down), 3)) : Json()},
                                       {"comments", std::move(comments)}})},
        {"keys", std::move(key_list)}, {"series", std::move(series_list)}, {"retention_days", static_cast<std::int64_t>(kRetentionDays)},
    });
}

}   // namespace astrala::feat_publish
