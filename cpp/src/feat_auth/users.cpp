// Port of astrala/auth/users.py (Users) with the password parts of astrala/auth/passwords.py (through
// astrala::crypto) and claim_owner for server.py _create_admin.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <format>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/crypto/bytes.hpp"
#include "astrala/crypto/password.hpp"
#include "astrala/feat_auth/auth.hpp"
#include "internal.hpp"

namespace astrala::feat_auth {

namespace {

constexpr std::array<std::string_view, 3> kRoles{"user", "builder", "admin"};
constexpr std::array<std::string_view, 6> kApiSurfaces{"openai", "anthropic", "ollama", "responses", "runs", "mcp"};

AuthError not_found_user() { return AuthError{"not_found", "No such user.", 404, 0}; }
AuthError email_taken() { return AuthError{"email_taken", "An account with that email address already exists.", 409, 0}; }

template <class T>
std::unexpected<AuthError> internal(const Result<T>& r) { return std::unexpected(internal_error(r.error())); }

std::string like_pattern(std::string_view q) {
    std::string out = "%";
    for (char c : q) {
        if (c == '\\' || c == '%' || c == '_') out.push_back('\\');
        out.push_back(c);
    }
    out.push_back('%');
    return out;
}

Json invitation_info(const db::Row& r) {
    return Json::object({{"id", detail::value_json(r["token_hash"])}, {"email", detail::value_json(r["email"])},
                         {"role", detail::value_json(r["role"])}, {"created_by", detail::value_json(r["created_by"])},
                         {"created", detail::value_json(r["created"])}, {"expires", detail::value_json(r["expires"])},
                         {"used_at", detail::value_json(r["used_at"])},
                         {"kind", Json(r.truthy("user_id") ? "reset" : "invite")}, {"user_id", detail::value_json(r["user_id"])}});
}

// users._key_info: the stored JSON list columns decoded leniently (not a list -> null).
Json json_list(const db::Value& v) {
    const std::string* text = v.as_text();
    if (text == nullptr || text->empty()) return Json(nullptr);
    auto parsed = Json::parse(*text);
    if (!parsed || !parsed->is_array()) return Json(nullptr);
    return *parsed;
}

Json key_info(const db::Row& r) {
    auto or_zero = [&](std::string_view col) {
        const db::Value& v = r[col];
        return v.truthy() ? detail::value_json(v) : Json(0);
    };
    return Json::object({{"id", detail::value_json(r["id"])}, {"name", detail::value_json(r["name"])},
                         {"prefix", detail::value_json(r["prefix"])}, {"created", detail::value_json(r["created"])},
                         {"last_used", detail::value_json(r["last_used"])}, {"expires", detail::value_json(r["expires"])},
                         {"disabled", Json(r.truthy("disabled"))}, {"user_id", detail::value_json(r["user_id"])},
                         {"rpm", detail::value_json(r["rpm"])}, {"tokens_day", detail::value_json(r["tokens_day"])},
                         {"models", json_list(r["models"])}, {"surfaces", json_list(r["surfaces"])},
                         {"requests", or_zero("requests")}, {"tokens", or_zero("tokens")}});
}

// Python `v in (None, "", 0)` (False == 0 and 0.0 == 0 in Python).
bool py_empty_limit(const Json& v) {
    return v.is_null() || (v.is_string() && v.str().empty()) || (v.is_bool() && !v.bool_or(true)) ||
           (v.is_number() && !v.is_bool() && v.double_or(1) == 0.0);
}

// users._key_limits: validated per-key limits -> column values (order: rpm, tokens_day, models, surfaces).
AuthResult<db::NamedParams> key_limits(const Json& limits) {
    db::NamedParams out;
    for (auto [name, top] : {std::pair<std::string_view, long long>{"rpm", 100000}, {"tokens_day", 1000000000000LL}}) {
        const Json* v = limits.find(name);
        if (v == nullptr) continue;
        if (py_empty_limit(*v)) {
            out.emplace_back(std::string(name), db::Value());
        } else if (v->is_bool() || !v->is_int() || v->int_or(0) <= 0 || v->int_or(0) > top) {
            return std::unexpected(AuthError{"invalid_value", std::format("{} must be a whole number between 1 and {}, or empty.", name, top), 400, 0});
        } else {
            out.emplace_back(std::string(name), db::Value(static_cast<long long>(v->int_or(0))));
        }
    }
    if (const Json* m = limits.find("models")) {
        Json v = *m;
        if (v.is_string()) {
            Json parts = Json::array();
            std::string_view s = v.str();
            while (true) {
                const auto comma = s.find(',');
                parts.push_back(Json(py_strip(s.substr(0, comma))));
                if (comma == std::string_view::npos) break;
                s = s.substr(comma + 1);
            }
            v = std::move(parts);
        }
        const bool only_blank = v.is_array() && v.size() == 1 && v[std::size_t{0}].is_string() && v[std::size_t{0}].str().empty();
        if (v.is_null() || (v.is_array() && v.size() == 0) || only_blank) {
            out.emplace_back("models", db::Value());
        } else {
            bool ok = v.is_array() && v.size() <= 20;
            if (ok) {
                for (const Json& x : v.items()) {
                    if (x.is_string() && x.str().empty()) continue;
                    if (!x.is_string()) { ok = false; break; }
                    const std::size_t n = detail::utf8_len(py_strip(x.str()));
                    if (n == 0 || n > 200) { ok = false; break; }
                }
            }
            if (!ok) return std::unexpected(AuthError{"invalid_value", "models must be a list of up to 20 model patterns (e.g. ollama::*).", 400, 0});
            Json kept = Json::array();
            for (const Json& x : v.items()) {
                std::string t = py_strip(x.str());
                if (!t.empty()) kept.push_back(Json(std::move(t)));
            }
            out.emplace_back("models", db::Value(python_json_dumps(kept)));
        }
    }
    if (const Json* s = limits.find("surfaces")) {
        if (s->is_null() || (s->is_array() && s->size() == 0)) {
            out.emplace_back("surfaces", db::Value());
        } else {
            bool ok = s->is_array() && s->size() > 0;
            std::set<std::string> uniq;
            if (ok) {
                for (const Json& x : s->items()) {
                    if (!x.is_string() || std::ranges::find(kApiSurfaces, std::string_view(x.str())) == kApiSurfaces.end()) { ok = false; break; }
                    uniq.insert(x.str());
                }
            }
            if (!ok) {
                return std::unexpected(AuthError{"invalid_value", "surfaces must be a list of: openai, anthropic, ollama, responses, runs, mcp.", 400, 0});
            }
            Json sorted = Json::array();
            for (const std::string& x : uniq) sorted.push_back(Json(x));
            out.emplace_back("surfaces", db::Value(python_json_dumps(sorted)));
        }
    }
    return out;
}

}   // namespace

Users::Users(db::Database& db, const app::Config& cfg, ClockFn clock, crypto::ScryptParams params)
    : db_(db), cfg_(cfg), clock_(std::move(clock)), params_(params) {}

void Users::add_account_off(AccountOff fn) {
    std::lock_guard lock(callbacks_mutex_);
    callbacks_.push_back(std::move(fn));
}

void Users::account_off(std::string_view user_id, bool deleted) noexcept {
    std::vector<AccountOff> fns;
    {
        std::lock_guard lock(callbacks_mutex_);
        fns = callbacks_;
    }
    for (const AccountOff& fn : fns) {
        try {
            fn(user_id, deleted);
        } catch (...) {   // never let a follow-up stop the account change itself (Python logs and goes on)
        }
    }
}

// ------------------------------------------------------------------------------------------------ reading
Result<std::optional<db::Row>> Users::row(std::string_view user_id) {
    if (user_id.empty()) return std::optional<db::Row>{};
    return db_.one("SELECT * FROM users WHERE id=?", {db::Value(user_id)});
}

Result<std::optional<db::Row>> Users::row_by_email(const Json& email) {
    auto value = normalize_email(email);
    if (!value) return std::optional<db::Row>{};
    return db_.one("SELECT * FROM users WHERE email=?", {db::Value(*value)});
}

Result<Json> Users::public_json(const db::Row& row, const std::vector<std::string>* providers) {
    std::vector<std::string> found;
    if (providers == nullptr) {
        auto rows = db_.query("SELECT DISTINCT provider FROM identities WHERE user_id=?", {row["id"]});
        if (!rows) return std::unexpected(rows.error());
        for (const db::Row& r : *rows) found.emplace_back(r.text_or("provider", ""));
        providers = &found;
    }
    std::vector<std::string> sorted_providers(*providers);
    std::ranges::sort(sorted_providers);
    Json plist = Json::array();
    for (const std::string& p : sorted_providers) plist.push_back(Json(p));
    const double locked = row.truthy("locked_until") ? row.double_or("locked_until", 0) : 0.0;
    const std::string_view name = row.truthy("name") ? row.text_or("name", "") : std::string_view();
    return Json::object({{"id", detail::value_json(row["id"])}, {"email", detail::value_json(row["email"])},
                         {"name", Json(name)}, {"role", detail::value_json(row["role"])},
                         {"disabled", Json(row.truthy("disabled"))}, {"created", detail::value_json(row["created"])},
                         {"last_login", detail::value_json(row["last_login"])},
                         {"locked_until", locked > clock_() ? detail::value_json(row["locked_until"]) : Json(nullptr)},
                         {"quota_tokens_day", detail::value_json(row["quota_tokens_day"])},
                         {"quota_requests_min", detail::value_json(row["quota_requests_min"])},
                         {"has_password", Json(row.truthy("password_hash"))}, {"totp_enabled", Json(row.truthy("totp_secret"))},
                         {"email_verified", Json(row.truthy("email_verified"))}, {"providers", std::move(plist)}});
}

Result<Json> Users::get(std::string_view user_id) {
    auto r = row(user_id);
    if (!r) return std::unexpected(r.error());
    if (!*r) return Json(nullptr);
    return public_json(**r);
}

Result<Json> Users::by_email(const Json& email) {
    auto r = row_by_email(email);
    if (!r) return std::unexpected(r.error());
    if (!*r) return Json(nullptr);
    return public_json(**r);
}

Result<Json> Users::list(std::string_view q_in, std::int64_t limit, std::int64_t offset) {
    limit = std::clamp<std::int64_t>(limit, 1, 200);
    offset = std::max<std::int64_t>(0, offset);
    std::string where = "WHERE email IS NOT NULL";
    db::Params args;
    const std::string q = detail::utf8_prefix(py_lower(py_strip(q_in)), 100);
    if (!q.empty()) {
        where += R"( AND (LOWER(email) LIKE ? ESCAPE '\' OR LOWER(name) LIKE ? ESCAPE '\'))";
        args.emplace_back(like_pattern(q));
        args.emplace_back(like_pattern(q));
    }
    auto total = db_.one(std::format("SELECT COUNT(*) AS n FROM users {}", where), args);
    if (!total) return std::unexpected(total.error());
    db::Params page = args;
    page.emplace_back(static_cast<long long>(limit));
    page.emplace_back(static_cast<long long>(offset));
    auto rows = db_.query(std::format("SELECT * FROM users {} ORDER BY created DESC, id LIMIT ? OFFSET ?", where), page);
    if (!rows) return std::unexpected(rows.error());
    std::vector<std::pair<std::string, std::vector<std::string>>> providers;
    if (!rows->empty()) {
        std::string marks;
        db::Params ids;
        for (const db::Row& r : *rows) {
            marks += marks.empty() ? "?" : ",?";
            ids.push_back(r["id"]);
            providers.emplace_back(std::string(r.text_or("id", "")), std::vector<std::string>{});
        }
        auto prov = db_.query(std::format("SELECT DISTINCT user_id, provider FROM identities WHERE user_id IN ({})", marks), ids);
        if (!prov) return std::unexpected(prov.error());
        for (const db::Row& p : *prov) {
            for (auto& [id, list] : providers) {
                if (id == p.text_or("user_id", "")) list.emplace_back(p.text_or("provider", ""));
            }
        }
    }
    Json users = Json::array();
    for (std::size_t i = 0; i < rows->size(); ++i) {
        auto pub = public_json((*rows)[i], &providers[i].second);
        if (!pub) return std::unexpected(pub.error());
        users.push_back(std::move(*pub));
    }
    return Json::object({{"users", std::move(users)}, {"total", Json(static_cast<long long>((*total) ? (*total)->int_or("n", 0) : 0))},
                         {"limit", Json(static_cast<long long>(limit))}, {"offset", Json(static_cast<long long>(offset))}});
}

Result<std::int64_t> Users::count_admins(std::optional<std::string_view> exclude_id) {
    constexpr std::string_view sql = "SELECT COUNT(*) AS n FROM users WHERE role='admin' AND disabled=0 AND email IS NOT NULL";
    auto r = (exclude_id && !exclude_id->empty()) ? db_.one(std::string(sql) + " AND id<>?", {db::Value(*exclude_id)}) : db_.one(sql);
    if (!r) return std::unexpected(r.error());
    return *r ? (*r)->int_or("n", 0) : 0;
}

// ------------------------------------------------------------------------------------------------ policy
AuthStatus Users::check_domain(std::string_view email) const {
    const auto& allowed = cfg_.auth.allowed_email_domains;
    const std::string_view domain = email.substr(email.rfind('@') + 1);
    if (!allowed.empty() && std::ranges::find(allowed, py_lower(domain)) == allowed.end()) {
        return std::unexpected(AuthError{"domain_not_allowed", "That email address is not allowed to have an account here.", 403, 0});
    }
    return {};
}

AuthResult<std::string> Users::check_role(const Json& role) const {
    if (role.is_string() && std::ranges::find(kRoles, std::string_view(role.str())) != kRoles.end()) return role.str();
    return std::unexpected(AuthError{"invalid_role", "Role must be admin, builder or user.", 400, 0});
}

AuthStatus Users::check_policy(std::string_view password, std::string_view email, std::string_view name) const {
    const int min_len = cfg_.auth.password_min_length;
    auto problem = crypto::check_password_policy(password, static_cast<std::size_t>(std::max(min_len, 0)), email, name);
    if (problem) return std::unexpected(AuthError{"weak_password", *problem, 400, 0});
    return {};
}

AuthStatus Users::guard_last_admin(const db::Row& row, std::optional<std::string_view> new_role, bool losing) {
    const bool active_admin = row.text_or("role", "") == "admin" && !row.truthy("disabled") && !row.is_null("email");
    if (!active_admin) return {};
    losing = losing || (new_role && *new_role != "admin");
    if (!losing) return {};
    auto others = count_admins(row.text_or("id", ""));
    if (!others) return internal(others);
    if (*others == 0) {
        return std::unexpected(AuthError{"last_admin", "This is the only administrator. Make someone else an admin first.", 409, 0});
    }
    return {};
}

AuthResult<std::string> Users::hash(std::string_view password) const {
    auto h = crypto::hash_password(password, params_);
    if (!h) return std::unexpected(internal_error(h.error()));
    return std::move(*h);
}

bool Users::needs_rehash(std::string_view stored) const {
    auto parsed = crypto::parse_password_hash(stored);
    if (!parsed) return true;
    return parsed->params.n < params_.n || parsed->params.r < params_.r || parsed->params.p < params_.p ||
           parsed->salt.size() < crypto::kPasswordSaltBytes || parsed->key.size() < crypto::kPasswordKeyBytes;
}

std::string_view Users::dummy_hash() {
    std::call_once(dummy_once_, [this] {
        auto secret = crypto::token_urlsafe(24);
        auto h = crypto::hash_password(secret ? *secret : std::string("x"), params_);
        dummy_ = h ? *h : std::string();
    });
    return dummy_;
}

// ------------------------------------------------------------------------------------------------ writing
AuthResult<Json> Users::create(const Json& email_in, const CreateOptions& o) {
    if (seat_check_) {   // Python: check_new_seat runs before users.create does anything
        if (auto refused = seat_check_(Json::object({{"reason", "create"}, {"email", email_in}, {"role", o.role}}))) return std::unexpected(*refused);
    }
    auto email = normalize_email(email_in);
    if (!email) return std::unexpected(email.error());
    if (auto d = check_domain(*email); !d) return std::unexpected(d.error());
    auto role = check_role(o.role.truthy() ? o.role : Json(cfg_.auth.default_role));
    if (!role) return std::unexpected(role.error());
    if (o.email_verified) {
        for (const std::string& a : cfg_.auth.admin_emails) {
            if (py_lower(a) == *email) *role = "admin";
        }
    }
    const std::string name = clean_name(Json(o.name), email->substr(0, email->find('@')));
    if (o.password) {
        if (auto p = check_policy(*o.password, *email, name); !p) return std::unexpected(p.error());
    }
    auto exists = db_.one("SELECT id FROM users WHERE email=?", {db::Value(*email)});
    if (!exists) return internal(exists);
    if (*exists) return std::unexpected(email_taken());
    std::string uid = o.user_id;
    if (uid.empty()) {
        auto hex = crypto::token_hex(10);
        if (!hex) return internal(hex);
        uid = "u_" + *hex;
    }
    db::Value hashed;
    if (o.password) {
        auto h = hash(*o.password);
        if (!h) return std::unexpected(h.error());
        hashed = db::Value(std::move(*h));
    }
    auto ins = db_.insert("users", {{"id", db::Value(uid)}, {"email", db::Value(*email)}, {"name", db::Value(name)},
                                    {"role", db::Value(*role)}, {"password_hash", hashed}, {"created", db::Value(clock_())},
                                    {"email_verified", db::Value(o.email_verified ? 1 : 0)}, {"settings", db::Value("{}")}});
    if (!ins) {
        if (ins.error().code == "constraint") return std::unexpected(email_taken());   // UNIQUE race with a concurrent create
        return internal(ins);
    }
    auto out = get(uid);
    if (!out) return internal(out);
    return std::move(*out);
}

AuthResult<Json> Users::update(std::string_view user_id, const Json& changes) {
    auto r = row(user_id);
    if (!r) return internal(r);
    if (!*r) return std::unexpected(not_found_user());
    const db::Row& cur = **r;
    if (const Json* d = changes.find("disabled"); seat_check_ && d != nullptr && d->is_bool() && !d->bool_or(true) && cur.truthy("disabled")) {
        if (auto refused = seat_check_(Json::object({{"reason", "enable"}, {"email", cur.text_or("email", "")}, {"role", cur.text_or("role", "")}})))
            return std::unexpected(*refused);
    }
    db::NamedParams sets;
    if (const Json* name = changes.find("name")) {
        sets.emplace_back("name", db::Value(clean_name(*name, cur.truthy("name") ? cur.text_or("name", "") : "")));
    }
    if (const Json* role_in = changes.find("role")) {
        auto role = check_role(*role_in);
        if (!role) return std::unexpected(role.error());
        if (*role != cur.text_or("role", "")) {
            if (auto g = guard_last_admin(cur, *role, false); !g) return std::unexpected(g.error());
            sets.emplace_back("role", db::Value(*role));
        }
    }
    if (const Json* disabled = changes.find("disabled")) {
        if (!disabled->is_bool()) return std::unexpected(AuthError{"invalid_value", "disabled must be true or false.", 400, 0});
        if (disabled->bool_or(false) && !cur.truthy("disabled")) {
            if (auto g = guard_last_admin(cur, std::nullopt, true); !g) return std::unexpected(g.error());
        }
        sets.emplace_back("disabled", db::Value(disabled->bool_or(false) ? 1 : 0));
    }
    if (const Json* verified = changes.find("email_verified")) {
        if (!verified->is_bool()) return std::unexpected(AuthError{"invalid_value", "email_verified must be true or false.", 400, 0});
        sets.emplace_back("email_verified", db::Value(verified->bool_or(false) ? 1 : 0));
    }
    for (auto [key, cap] : {std::pair<std::string_view, std::int64_t>{"quota_tokens_day", std::int64_t{1} << 53},
                            {"quota_requests_min", std::int64_t{2147483647}}}) {
        const Json* v = changes.find(key);
        if (v == nullptr) continue;
        if (!v->is_null() && (v->is_bool() || !v->is_int() || v->int_or(-1) < 0 || v->int_or(-1) > cap)) {
            return std::unexpected(AuthError{"invalid_value", std::format("{} must be a whole number >= 0, or null for the default.", key), 400, 0});
        }
        sets.emplace_back(std::string(key), v->is_null() ? db::Value() : db::Value(static_cast<long long>(v->int_or(0))));
    }
    if (!sets.empty()) {
        std::string cols;
        db::Params values;
        for (const auto& [k, v] : sets) {
            cols += cols.empty() ? "" : ", ";
            cols += k + "=?";   // k is one of the fixed column names above
            values.push_back(v);
        }
        values.emplace_back(user_id);
        if (auto up = db_.execute(std::format("UPDATE users SET {} WHERE id=?", cols), values); !up) return internal(up);
        const bool now_disabled = std::ranges::any_of(sets, [](const auto& kv) { return kv.first == "disabled" && kv.second == db::Value(1); });
        if (now_disabled) {
            if (auto d = db_.execute("DELETE FROM auth_sessions WHERE user_id=?", {db::Value(user_id)}); !d) return internal(d);
            if (!cur.truthy("disabled")) account_off(user_id, false);
        }
    }
    auto out = get(user_id);
    if (!out) return internal(out);
    return std::move(*out);
}

AuthStatus Users::set_aside(std::string_view user_id) {
    auto r = row(user_id);
    if (!r) return internal(r);
    if (!*r || (*r)->is_null("email") || user_id == kOwnerId) return {};
    std::string tail = "+" + std::string(user_id);
    std::ranges::replace(tail, '_', '-');
    std::string lowered = py_lower((*r)->text_or("email", ""));
    std::string replaced;
    for (std::size_t i = 0; i < lowered.size();) {
        const auto b = static_cast<unsigned char>(lowered[i]);
        std::size_t len = 1;
        if (b >= 0xF0U) len = 4;
        else if (b >= 0xE0U) len = 3;
        else if (b >= 0xC0U) len = 2;
        const char c = lowered[i] == '@' ? '=' : lowered[i];
        const bool keep = len == 1 && ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '=' || c == '-');
        replaced.push_back(keep ? c : '-');
        i += len;
    }
    const std::size_t room = tail.size() < 64 ? 64 - tail.size() : 0;
    std::string local = replaced.substr(0, std::min(room, replaced.size()));
    const auto first = local.find_first_not_of(".-");
    local = first == std::string::npos ? std::string() : local.substr(first, local.find_last_not_of(".-") - first + 1);
    if (local.empty()) local = "x";
    auto up = db_.execute("UPDATE users SET email=?, disabled=1, email_verified=0, password_hash=NULL, totp_secret=NULL WHERE id=?",
                          {db::Value(std::format("{}{}@set-aside.invalid", local, tail)), db::Value(user_id)});
    if (!up) return internal(up);
    for (std::string_view table : {"auth_sessions", "api_keys", "identities", "invitations"}) {
        if (auto d = db_.execute(std::format("DELETE FROM {} WHERE user_id=?", table), {db::Value(user_id)}); !d) return internal(d);
    }
    account_off(user_id, false);
    return {};
}

AuthStatus Users::set_password(std::string_view user_id, std::string_view password, bool check) {
    auto r = row(user_id);
    if (!r) return internal(r);
    if (!*r) return std::unexpected(not_found_user());
    if (check) {
        const std::string_view name = (*r)->truthy("name") ? (*r)->text_or("name", "") : "";
        if (auto p = check_policy(password, (*r)->text_or("email", ""), name); !p) return std::unexpected(p.error());
    }
    auto h = hash(password);
    if (!h) return std::unexpected(h.error());
    auto up = db_.execute("UPDATE users SET password_hash=?, failed_logins=0, locked_until=NULL WHERE id=?",
                          {db::Value(*h), db::Value(user_id)});
    if (!up) return internal(up);
    return {};
}

bool Users::check_password(const std::optional<db::Row>& r, std::string_view password) {
    const std::string* stored = r ? (*r)["password_hash"].as_text() : nullptr;
    if (stored == nullptr) {
        // Unknown account or no password: the same scrypt work against a throw-away hash, then no.
        (void)crypto::verify_password(password, dummy_hash());
        return false;
    }
    const bool ok = crypto::verify_password(password, *stored);
    if (ok && needs_rehash(*stored)) {
        if (auto h = hash(password)) {
            (void)db_.execute("UPDATE users SET password_hash=? WHERE id=?", {db::Value(*h), (*r)["id"]});
        }
    }
    return ok;
}

Status Users::set_totp(std::string_view user_id, std::optional<std::string_view> secret) {
    auto up = db_.execute("UPDATE users SET totp_secret=? WHERE id=?",
                          {(secret && !secret->empty()) ? db::Value(*secret) : db::Value(), db::Value(user_id)});
    if (!up) return std::unexpected(up.error());
    return {};
}

AuthResult<std::pair<std::string, Json>> Users::reset_password(std::string_view user_id, std::optional<std::string_view> created_by,
                                                               double ttl_hours, bool clear_totp) {
    auto r = row(user_id);
    if (!r) return internal(r);
    if (!*r || (*r)->is_null("email")) return std::unexpected(not_found_user());
    if (auto up = db_.execute("UPDATE users SET password_hash=NULL, failed_logins=0, locked_until=NULL WHERE id=?", {db::Value(user_id)}); !up) {
        return internal(up);
    }
    if (clear_totp) {
        if (auto t = set_totp(user_id, std::nullopt); !t) return internal(t);
    }
    if (auto d = db_.execute("DELETE FROM auth_sessions WHERE user_id=?", {db::Value(user_id)}); !d) return internal(d);
    if (auto d = db_.execute("DELETE FROM invitations WHERE user_id=? AND used_at IS NULL", {db::Value(user_id)}); !d) return internal(d);
    return new_invitation((*r)->text_or("email", ""), (*r)->text_or("role", "user"), created_by, ttl_hours, user_id);
}

AuthStatus Users::remove(std::string_view user_id) {
    auto r = row(user_id);
    if (!r) return internal(r);
    if (!*r) return std::unexpected(not_found_user());
    if (user_id == kOwnerId) {
        return std::unexpected(AuthError{"owner_protected", "The original owner account cannot be deleted. Disable it instead.", 409, 0});
    }
    if (auto g = guard_last_admin(**r, std::nullopt, true); !g) return std::unexpected(g.error());
    for (std::string_view table : {"auth_sessions", "api_keys", "identities", "invitations", "users"}) {
        const std::string sql = table == "users" ? std::string("DELETE FROM users WHERE id=?")
                                                 : std::format("DELETE FROM {} WHERE user_id=?", table);
        if (auto d = db_.execute(sql, {db::Value(user_id)}); !d) return internal(d);
    }
    account_off(user_id, true);
    return {};
}

// ------------------------------------------------------------------------------------------------ login bookkeeping
double Users::lock_remaining(const std::optional<db::Row>& r) const {
    if (!r || !r->truthy("locked_until")) return 0.0;
    return std::max(r->double_or("locked_until", 0) - clock_(), 0.0);
}

Status Users::lock(std::string_view user_id, std::optional<double> seconds) {
    const double s = seconds ? *seconds : cfg_.auth.lockout_minutes * 60.0;
    auto up = db_.execute("UPDATE users SET locked_until=?, failed_logins=0 WHERE id=?", {db::Value(clock_() + s), db::Value(user_id)});
    if (!up) return std::unexpected(up.error());
    return {};
}

Status Users::unlock(std::string_view user_id) {
    auto up = db_.execute("UPDATE users SET locked_until=NULL, failed_logins=0 WHERE id=?", {db::Value(user_id)});
    if (!up) return std::unexpected(up.error());
    return {};
}

Status Users::record_login_success(std::string_view user_id) {
    auto up = db_.execute("UPDATE users SET failed_logins=0, locked_until=NULL, last_login=? WHERE id=?",
                          {db::Value(clock_()), db::Value(user_id)});
    if (!up) return std::unexpected(up.error());
    return {};
}

// ------------------------------------------------------------------------------------------------ invitations
AuthResult<std::pair<std::string, Json>> Users::new_invitation(std::optional<std::string_view> email, std::string_view role,
                                                               std::optional<std::string_view> created_by, double ttl_hours,
                                                               std::optional<std::string_view> user_id) {
    if (!std::isfinite(ttl_hours) || !(ttl_hours > 0 && ttl_hours <= 24 * 30)) {
        return std::unexpected(AuthError{"invalid_value", "ttl_hours must be between 0 and 720.", 400, 0});
    }
    auto raw = crypto::token_urlsafe(32);
    if (!raw) return internal(raw);
    const double now = clock_();
    const std::string token_hash = hash_token(*raw);
    auto v = [](std::optional<std::string_view> s) { return s ? db::Value(*s) : db::Value(); };
    auto ins = db_.insert("invitations", {{"token_hash", db::Value(token_hash)}, {"email", v(email)}, {"role", db::Value(role)},
                                          {"created_by", v(created_by)}, {"created", db::Value(now)},
                                          {"expires", db::Value(now + ttl_hours * 3600.0)}, {"used_at", db::Value()},
                                          {"user_id", v(user_id)}});
    if (!ins) return internal(ins);
    auto j = [](std::optional<std::string_view> s) { return s ? Json(*s) : Json(nullptr); };
    Json info = Json::object({{"id", Json(token_hash)}, {"email", j(email)}, {"role", Json(role)}, {"created_by", j(created_by)},
                              {"created", Json(now)}, {"expires", Json(now + ttl_hours * 3600.0)}, {"used_at", Json(nullptr)},
                              {"kind", Json((user_id && !user_id->empty()) ? "reset" : "invite")}, {"user_id", j(user_id)}});
    return std::pair<std::string, Json>{std::move(*raw), std::move(info)};
}

AuthResult<std::pair<std::string, Json>> Users::create_invitation(const Json& email_in, const Json& role_in,
                                                                  std::optional<std::string_view> created_by, const Json& ttl) {
    if (cfg_.auth.registration == "closed") {
        return std::unexpected(AuthError{"registration_closed", "Invitations are turned off (auth.registration = \"closed\").", 403, 0});
    }
    auto role = check_role(role_in.truthy() ? role_in : Json(cfg_.auth.default_role));
    if (!role) return std::unexpected(role.error());
    std::optional<std::string> email;
    if (email_in.truthy()) {
        auto e = normalize_email(email_in);
        if (!e) return std::unexpected(e.error());
        if (auto d = check_domain(*e); !d) return std::unexpected(d.error());
        auto exists = db_.one("SELECT id FROM users WHERE email=?", {db::Value(*e)});
        if (!exists) return internal(exists);
        if (*exists) return std::unexpected(email_taken());
        email = std::move(*e);
    }
    if (ttl.is_bool() || !ttl.is_number()) return std::unexpected(AuthError{"invalid_value", "ttl_hours must be between 0 and 720.", 400, 0});
    return new_invitation(email ? std::optional<std::string_view>(*email) : std::nullopt, *role, created_by, ttl.double_or(0), std::nullopt);
}

Result<Json> Users::get_invitation(std::optional<std::string_view> raw_token) {
    if (!raw_token || raw_token->empty() || detail::utf8_len(*raw_token) > 200) return Json(nullptr);
    auto r = db_.one("SELECT * FROM invitations WHERE token_hash=?", {db::Value(hash_token(*raw_token))});
    if (!r) return std::unexpected(r.error());
    if (!*r || !(*r)->is_null("used_at") || (*r)->double_or("expires", 0) <= clock_()) return Json(nullptr);
    if ((*r)->truthy("user_id")) {
        auto target = row((*r)->text_or("user_id", ""));
        if (!target) return std::unexpected(target.error());
        if (!*target || (*target)->truthy("disabled")) return Json(nullptr);
    } else if (cfg_.auth.registration == "closed") {
        return Json(nullptr);
    }
    return invitation_info(**r);
}

Result<bool> Users::consume(std::string_view token_hash) {
    const double now = clock_();
    auto up = db_.execute("UPDATE invitations SET used_at=? WHERE token_hash=? AND used_at IS NULL AND expires>?",
                          {db::Value(now), db::Value(token_hash), db::Value(now)});
    if (!up) return std::unexpected(up.error());
    return up->rowcount == 1;
}

AuthResult<Json> Users::accept_invitation(std::string_view raw_token, std::string_view name, std::string_view password,
                                          std::optional<std::string_view> email) {
    const AuthError invalid{"invalid_invitation", "This link is invalid or has expired.", 404, 0};
    auto info = get_invitation(raw_token);
    if (!info) return internal(info);
    if (info->is_null()) return std::unexpected(invalid);
    const std::string token_hash = (*info)["id"].str();
    if ((*info)["kind"].str() == "reset") {
        auto target = row((*info)["user_id"].str());
        if (!target) return internal(target);
        if (!*target) return std::unexpected(invalid);
        const std::string_view tname = (*target)->truthy("name") ? (*target)->text_or("name", "") : "";
        if (auto p = check_policy(password, (*target)->text_or("email", ""), tname); !p) return std::unexpected(p.error());
        auto used = consume(token_hash);
        if (!used) return internal(used);
        if (!*used) return std::unexpected(invalid);
        if (auto s = set_password((*target)->text_or("id", ""), password, false); !s) return std::unexpected(s.error());
        auto out = get((*target)->text_or("id", ""));
        if (!out) return internal(out);
        return std::move(*out);
    }
    const bool pinned = (*info)["email"].truthy();
    auto address = normalize_email(pinned ? (*info)["email"] : (email ? Json(*email) : Json(nullptr)));
    if (!address) return std::unexpected(address.error());
    if (auto d = check_domain(*address); !d) return std::unexpected(d.error());
    if (auto p = check_policy(password, *address, clean_name(Json(name))); !p) return std::unexpected(p.error());
    auto used = consume(token_hash);
    if (!used) return internal(used);
    if (!*used) return std::unexpected(invalid);
    auto created = create(Json(*address), CreateOptions{std::string(name), (*info)["role"], std::string(password), pinned, {}});
    if (!created) {
        (void)db_.execute("UPDATE invitations SET used_at=NULL WHERE token_hash=?", {db::Value(token_hash)});
        return std::unexpected(created.error());
    }
    return std::move(*created);
}

Result<Json> Users::list_invitations(bool include_used) {
    auto rows = include_used ? db_.query("SELECT * FROM invitations ORDER BY created DESC LIMIT 500")
                             : db_.query("SELECT * FROM invitations WHERE used_at IS NULL AND expires>? ORDER BY created DESC LIMIT 500",
                                         {db::Value(clock_())});
    if (!rows) return std::unexpected(rows.error());
    Json out = Json::array();
    for (const db::Row& r : *rows) out.push_back(invitation_info(r));
    return out;
}

Result<bool> Users::revoke_invitation(std::string_view invitation_id) {
    auto d = db_.execute("DELETE FROM invitations WHERE token_hash=?", {db::Value(invitation_id)});
    if (!d) return std::unexpected(d.error());
    return d->rowcount > 0;
}

Result<std::int64_t> Users::purge_invitations(double keep_days) {
    auto d = db_.execute("DELETE FROM invitations WHERE expires<?", {db::Value(clock_() - keep_days * 86400)});
    if (!d) return std::unexpected(d.error());
    return d->rowcount;
}

// ------------------------------------------------------------------------------------------------ API keys
AuthResult<std::pair<std::string, Json>> Users::create_api_key(std::string_view user_id, const Json& name, const Json& expires_days,
                                                               const Json& limits) {
    auto r = row(user_id);
    if (!r) return internal(r);
    if (!*r) return std::unexpected(not_found_user());
    if (!expires_days.is_null() &&
        (expires_days.is_bool() || !expires_days.is_number() || !(expires_days.double_or(0) > 0 && expires_days.double_or(0) <= 3650))) {
        return std::unexpected(AuthError{"invalid_value", "expires_days must be between 1 and 3650, or omitted.", 400, 0});
    }
    auto extra = key_limits(limits.is_object() ? limits : Json::object());
    if (!extra) return std::unexpected(extra.error());
    auto n = db_.one("SELECT COUNT(*) AS n FROM api_keys WHERE user_id=?", {db::Value(user_id)});
    if (!n) return internal(n);
    if (*n && std::cmp_greater_equal((*n)->int_or("n", 0), kMaxApiKeys)) {
        return std::unexpected(AuthError{"too_many_keys", std::format("You can have at most {} API keys. Revoke one first.", kMaxApiKeys), 409, 0});
    }
    auto token = crypto::token_urlsafe(32);
    auto id = crypto::token_hex(8);
    if (!token) return internal(token);
    if (!id) return internal(id);
    const std::string raw = std::string(kApiKeyPrefix) + *token;
    const double now = clock_();
    db::NamedParams row_values{{"id", db::Value("k_" + *id)}, {"user_id", db::Value(user_id)}, {"name", db::Value(clean_name(name, "API key"))},
                               {"prefix", db::Value(raw.substr(0, 9))}, {"key_hash", db::Value(hash_token(raw))}, {"created", db::Value(now)},
                               {"last_used", db::Value()},
                               {"expires", expires_days.truthy() ? db::Value(now + expires_days.double_or(0) * 86400.0) : db::Value()},
                               {"disabled", db::Value(0)}};
    for (auto& kv : *extra) row_values.push_back(std::move(kv));
    if (auto ins = db_.insert("api_keys", row_values); !ins) return internal(ins);
    auto stored = db_.one("SELECT * FROM api_keys WHERE id=?", {db::Value("k_" + *id)});
    if (!stored || !*stored) return std::unexpected(internal_error(Error{"db", "api key missing", 500}));
    return std::pair<std::string, Json>{raw, key_info(**stored)};
}

Result<Json> Users::get_api_key(std::string_view key_id) {
    auto r = db_.one("SELECT * FROM api_keys WHERE id=?", {db::Value(key_id)});
    if (!r) return std::unexpected(r.error());
    return *r ? key_info(**r) : Json(nullptr);
}

Result<Json> Users::list_api_keys(std::string_view user_id) {
    auto rows = db_.query("SELECT * FROM api_keys WHERE user_id=? ORDER BY created DESC", {db::Value(user_id)});
    if (!rows) return std::unexpected(rows.error());
    Json out = Json::array();
    for (const db::Row& r : *rows) out.push_back(key_info(r));
    return out;
}

AuthResult<Json> Users::update_api_key(std::string_view user_id, std::string_view key_id, const std::optional<Json>& name,
                                       const Json& limits) {
    auto r = db_.one("SELECT * FROM api_keys WHERE id=? AND user_id=?", {db::Value(key_id), db::Value(user_id)});
    if (!r) return internal(r);
    if (!*r) return std::unexpected(AuthError{"not_found", "No such API key.", 404, 0});
    auto changes = key_limits(limits.is_object() ? limits : Json::object());
    if (!changes) return std::unexpected(changes.error());
    if (name) {
        const std::string current((*r)->truthy("name") ? (*r)->text_or("name", "") : std::string_view("API key"));
        changes->emplace_back("name", db::Value(clean_name(*name, current)));
    }
    if (!changes->empty()) {
        std::string cols;
        db::Params values;
        for (const auto& [k, v] : *changes) {
            cols += cols.empty() ? "" : ", ";
            cols += k + "=?";   // k is one of the fixed column names of key_limits / "name"
            values.push_back(v);
        }
        values.emplace_back(key_id);
        values.emplace_back(user_id);
        if (auto up = db_.execute(std::format("UPDATE api_keys SET {} WHERE id=? AND user_id=?", cols), values); !up) return internal(up);
    }
    auto stored = db_.one("SELECT * FROM api_keys WHERE id=?", {db::Value(key_id)});
    if (!stored || !*stored) return std::unexpected(internal_error(Error{"db", "api key missing", 500}));
    return key_info(**stored);
}

Status Users::count_api_key_use(std::string_view key_id, std::int64_t tokens, bool count_request) {
    auto up = db_.execute(count_request ? "UPDATE api_keys SET requests=COALESCE(requests,0)+1, tokens=COALESCE(tokens,0)+? WHERE id=?"
                                        : "UPDATE api_keys SET tokens=COALESCE(tokens,0)+? WHERE id=?",
                          {db::Value(static_cast<long long>(std::max<std::int64_t>(tokens, 0))), db::Value(key_id)});
    if (!up) return std::unexpected(up.error());
    return {};
}

Result<bool> Users::revoke_api_key(std::string_view user_id, std::string_view key_id) {
    auto d = db_.execute("DELETE FROM api_keys WHERE id=? AND user_id=?", {db::Value(key_id), db::Value(user_id)});
    if (!d) return std::unexpected(d.error());
    return d->rowcount > 0;
}

Result<std::optional<std::pair<Json, db::Row>>> Users::find_api_key(std::string_view raw_key) {
    using Found = std::optional<std::pair<Json, db::Row>>;
    const std::size_t len = detail::utf8_len(raw_key);
    if (!raw_key.starts_with(kApiKeyPrefix) || len < 20 || len > 128) return Found{};
    auto r = db_.one("SELECT * FROM api_keys WHERE key_hash=?", {db::Value(hash_token(raw_key))});
    if (!r) return std::unexpected(r.error());
    if (!*r || (*r)->truthy("disabled")) return Found{};
    db::Row key = std::move(**r);
    const double now = clock_();
    if (!key.is_null("expires") && key.double_or("expires", 0) <= now) return Found{};
    auto user = row(key.text_or("user_id", ""));
    if (!user) return std::unexpected(user.error());
    if (!*user || (*user)->truthy("disabled")) return Found{};
    if (key.is_null("last_used") || now - key.double_or("last_used", 0) >= 60) {
        if (auto up = db_.execute("UPDATE api_keys SET last_used=? WHERE id=?", {db::Value(now), key["id"]}); !up) {
            return std::unexpected(up.error());
        }
        key.set("last_used", db::Value(now));
    }
    return Found{std::pair<Json, db::Row>{key_info(key), std::move(**user)}};
}

// ------------------------------------------------------------------------------------------------ settings
Result<Json> Users::get_settings(std::string_view user_id) {
    auto r = db_.one("SELECT settings FROM users WHERE id=?", {db::Value(user_id)});
    if (!r) return std::unexpected(r.error());
    if (!*r) return Json::object();
    const std::string_view text = (*r)->truthy("settings") ? (*r)->text_or("settings", "{}") : std::string_view("{}");
    auto parsed = Json::parse(text);
    if (!parsed || !parsed->is_object()) return Json::object();
    return std::move(*parsed);
}

AuthResult<Json> Users::put_settings(std::string_view user_id, const Json& settings_in, bool merge) {
    if (!settings_in.is_object()) return std::unexpected(AuthError{"invalid_value", "Settings must be a JSON object.", 400, 0});
    Json settings = settings_in;
    if (merge) {
        auto current = get_settings(user_id);
        if (!current) return internal(current);
        settings = std::move(*current);
        for (const auto& [key, value] : settings_in.members()) {
            if (value.is_null()) settings.erase(key);
            else settings.set(key, value);
        }
    }
    PythonDumpOptions opts;
    opts.ensure_ascii = false;
    opts.separators = std::pair<std::string_view, std::string_view>{",", ":"};
    const std::string blob = python_json_dumps(settings, opts);
    if (blob.size() > kMaxSettingsBytes) return std::unexpected(AuthError{"too_large", "Settings are too large.", 413, 0});
    auto up = db_.execute("UPDATE users SET settings=? WHERE id=?", {db::Value(blob), db::Value(user_id)});
    if (!up) return internal(up);
    if (up->rowcount == 0) return std::unexpected(not_found_user());
    return settings;
}

// ------------------------------------------------------------------------------------------------ bootstrap
AuthResult<Json> Users::claim_owner(const Json& email_in, std::string_view password, std::string_view name_in) {
    auto email = normalize_email(email_in);
    if (!email) return std::unexpected(email.error());
    auto owner = ensure_owner(db_, clock_());
    if (!owner) return internal(owner);
    const bool claimed = owner->truthy("email");
    if (claimed && py_lower(owner->text_or("email", "")) != *email) {
        return std::unexpected(AuthError{"owner_claimed", "The owner account already belongs to another email address.", 409, 0});
    }
    auto other = db_.one("SELECT id FROM users WHERE email=? AND id<>?", {db::Value(*email), db::Value(kOwnerId)});
    if (!other) return internal(other);
    if (*other) return std::unexpected(email_taken());
    const std::string fallback = claimed ? std::string(owner->text_or("name", "")) : email->substr(0, email->find('@'));
    const std::string name = clean_name(Json(name_in), fallback);
    if (auto p = check_policy(password, *email, name); !p) return std::unexpected(p.error());
    auto h = hash(password);
    if (!h) return std::unexpected(h.error());
    auto up = db_.execute("UPDATE users SET email=?, name=?, role='admin', disabled=0, password_hash=?, email_verified=1, "
                          "failed_logins=0, locked_until=NULL WHERE id=?",
                          {db::Value(*email), db::Value(name), db::Value(*h), db::Value(kOwnerId)});
    if (!up) return internal(up);
    if (auto d = db_.execute("DELETE FROM auth_sessions WHERE user_id=?", {db::Value(kOwnerId)}); !d) return internal(d);
    auto out = get(kOwnerId);
    if (!out) return internal(out);
    return std::move(*out);
}

}   // namespace astrala::feat_auth
