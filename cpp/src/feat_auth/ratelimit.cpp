// Port of astrala/auth/ratelimit.py (RateLimiter) and astrala/auth/sessions.py (Sessions).
#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

#include "astrala/crypto/bytes.hpp"
#include "astrala/feat_auth/auth.hpp"
#include "internal.hpp"

namespace astrala::feat_auth {

// ================================================================================================ RateLimiter
RateLimiter::RateLimiter(db::Database& db, ClockFn clock) : db_(db), clock_(std::move(clock)) {}

Result<std::int64_t> RateLimiter::count(std::string_view bucket, double window_s) {
    auto row = db_.one("SELECT COUNT(*) AS n FROM rate_events WHERE bucket=? AND ts>?",
                       {db::Value(bucket), db::Value(clock_() - window_s)});
    if (!row) return std::unexpected(row.error());
    return *row ? (*row)->int_or("n", 0) : 0;
}

Result<double> RateLimiter::retry_after(std::string_view bucket, std::int64_t limit, double window_s) {
    const double now = clock_();
    auto rows = db_.query("SELECT ts FROM rate_events WHERE bucket=? AND ts>? ORDER BY ts DESC LIMIT ?",
                          {db::Value(bucket), db::Value(now - window_s), db::Value(static_cast<long long>(std::max<std::int64_t>(limit, 1)))});
    if (!rows) return std::unexpected(rows.error());
    if (limit <= 0) return window_s;
    if (std::cmp_less(rows->size(), limit)) return 0.0;
    return std::max(rows->back().double_or("ts", now) + window_s - now, 0.001);
}

Result<std::optional<std::int64_t>> RateLimiter::reserve(std::string_view bucket, std::int64_t limit, double window_s) {
    const double now = clock_();
    bool prune_due = false;
    {
        std::lock_guard lock(mutex_);
        longest_window_ = std::max(longest_window_, window_s);
    }
    if (limit <= 0) return std::optional<std::int64_t>{};
    if (auto r = db_.execute("DELETE FROM rate_events WHERE bucket=? AND ts<=?", {db::Value(bucket), db::Value(now - window_s)}); !r) {
        return std::unexpected(r.error());
    }
    // The test and the insert are ONE statement: two callers cannot both take the last free slot.
    std::optional<std::int64_t> handle;
    {
        auto hold = db_.hold();   // keeps lastrowid ours: no other statement runs on the connection in between
        auto cur = db_.execute("INSERT INTO rate_events (bucket, ts) SELECT ?, ? "
                               "WHERE (SELECT COUNT(*) FROM rate_events WHERE bucket=? AND ts>?) < ?",
                               {db::Value(bucket), db::Value(now), db::Value(bucket), db::Value(now - window_s),
                                db::Value(static_cast<long long>(limit))});
        if (!cur) return std::unexpected(cur.error());
        if (cur->rowcount != 1) return std::optional<std::int64_t>{};
        handle = cur->lastrowid;
    }
    {
        std::lock_guard lock(mutex_);
        prune_due = now - last_prune_ > kRatePruneEveryS;
    }
    if (prune_due) (void)prune();
    return handle;
}

void RateLimiter::release(std::optional<std::int64_t> handle) noexcept {
    if (handle) (void)db_.execute("DELETE FROM rate_events WHERE rowid=?", {db::Value(static_cast<long long>(*handle))});
}

std::pair<bool, double> RateLimiter::hit(std::string_view bucket, std::int64_t limit, double window_s) {
    auto slot = reserve(bucket, limit, window_s);
    if (slot && *slot) return {true, 0.0};
    if (!slot) return {false, 1.0};   // database trouble: refuse
    auto wait = retry_after(bucket, limit, window_s);
    return {false, std::max(wait ? *wait : 1.0, 0.001)};
}

std::pair<bool, double> RateLimiter::check(std::string_view bucket, std::int64_t limit, double window_s) {
    auto wait = retry_after(bucket, limit, window_s);
    if (!wait) return {false, 1.0};
    return {*wait <= 0, *wait};
}

Status RateLimiter::reset(std::string_view bucket) {
    auto r = db_.execute("DELETE FROM rate_events WHERE bucket=?", {db::Value(bucket)});
    if (!r) return std::unexpected(r.error());
    return {};
}

Result<std::int64_t> RateLimiter::prune(std::optional<double> older_than_s) {
    const double now = clock_();
    double age = 0;
    {
        std::lock_guard lock(mutex_);
        last_prune_ = now;
        age = older_than_s ? *older_than_s : longest_window_;
    }
    auto r = db_.execute("DELETE FROM rate_events WHERE ts<=?", {db::Value(now - age)});
    if (!r) return std::unexpected(r.error());
    return r->rowcount;
}

// ================================================================================================ Sessions
namespace {
SessionRow session_from(const db::Row& r) {
    SessionRow s;
    s.id_hash = std::string(r.text_or("id_hash", ""));
    s.user_id = std::string(r.text_or("user_id", ""));
    s.csrf = std::string(r.text_or("csrf", ""));
    s.ip = std::string(r.text_or("ip", ""));
    s.user_agent = std::string(r.text_or("user_agent", ""));
    s.created = r.double_or("created", 0);
    s.last_seen = r.double_or("last_seen", 0);
    s.expires = r.double_or("expires", 0);
    return s;
}
}   // namespace

Sessions::Sessions(db::Database& db, const app::AuthConfig& auth, ClockFn clock, std::size_t max_per_user)
    : db_(db), auth_(auth), clock_(std::move(clock)), max_per_user_(max_per_user) {}

double Sessions::idle_s() const noexcept { return auth_.session_idle_minutes * 60.0; }
double Sessions::absolute_s() const noexcept { return auth_.session_absolute_hours * 3600.0; }

Result<NewSession> Sessions::create(std::string_view user_id, std::string_view ip, std::string_view user_agent) {
    const double now = clock_();
    auto raw = crypto::token_urlsafe(32);
    if (!raw) return std::unexpected(raw.error());
    auto csrf = crypto::token_urlsafe(32);
    if (!csrf) return std::unexpected(csrf.error());
    auto ins = db_.insert("auth_sessions", {
        {"id_hash", db::Value(hash_token(*raw))}, {"user_id", db::Value(user_id)}, {"csrf", db::Value(*csrf)},
        {"created", db::Value(now)}, {"last_seen", db::Value(now)}, {"expires", db::Value(now + absolute_s())},
        {"ip", db::Value(detail::utf8_prefix(ip, 64))}, {"user_agent", db::Value(detail::utf8_prefix(user_agent, 300))},
    });
    if (!ins) return std::unexpected(ins.error());
    // Bound the number of live sessions per account: drop the stalest beyond the cap.
    auto rows = db_.query("SELECT id_hash FROM auth_sessions WHERE user_id=? ORDER BY last_seen DESC, created DESC",
                          {db::Value(user_id)});
    if (!rows) return std::unexpected(rows.error());
    for (std::size_t i = max_per_user_; i < rows->size(); ++i) (void)revoke_hash((*rows)[i].text_or("id_hash", ""));
    return NewSession{std::move(*raw), std::move(*csrf)};
}

Result<std::optional<SessionRow>> Sessions::get(std::optional<std::string_view> raw, bool touch) {
    if (!raw || raw->empty() || detail::utf8_len(*raw) > kMaxSessionTokenChars) return std::optional<SessionRow>{};
    const std::string id_hash = hash_token(*raw);
    auto row = db_.one("SELECT * FROM auth_sessions WHERE id_hash=?", {db::Value(id_hash)});
    if (!row) return std::unexpected(row.error());
    if (!*row) return std::optional<SessionRow>{};
    SessionRow s = session_from(**row);
    const double now = clock_();
    if (now >= s.expires || now - s.last_seen > idle_s()) {
        (void)revoke_hash(id_hash);
        return std::optional<SessionRow>{};
    }
    // Activity is recorded at most once a minute (or a quarter of a very short idle timeout).
    if (touch && now - s.last_seen >= std::min(kTouchIntervalS, idle_s() / 4)) {
        auto up = db_.execute("UPDATE auth_sessions SET last_seen=? WHERE id_hash=?", {db::Value(now), db::Value(id_hash)});
        if (!up) return std::unexpected(up.error());
        s.last_seen = now;
    }
    return std::optional<SessionRow>{std::move(s)};
}

Result<std::optional<SessionRow>> Sessions::by_hash(std::string_view id_hash) {
    auto row = db_.one("SELECT * FROM auth_sessions WHERE id_hash=?", {db::Value(id_hash)});
    if (!row) return std::unexpected(row.error());
    if (!*row) return std::optional<SessionRow>{};
    return std::optional<SessionRow>{session_from(**row)};
}

bool Sessions::revoke(std::optional<std::string_view> raw) {
    if (!raw || raw->empty()) return false;
    return revoke_hash(hash_token(*raw));
}

bool Sessions::revoke_hash(std::string_view id_hash) {
    auto r = db_.execute("DELETE FROM auth_sessions WHERE id_hash=?", {db::Value(id_hash)});
    return r && r->rowcount > 0;
}

Result<std::int64_t> Sessions::revoke_all(std::string_view user_id, std::optional<std::string_view> except_hash) {
    auto r = (except_hash && !except_hash->empty())
                 ? db_.execute("DELETE FROM auth_sessions WHERE user_id=? AND id_hash<>?", {db::Value(user_id), db::Value(*except_hash)})
                 : db_.execute("DELETE FROM auth_sessions WHERE user_id=?", {db::Value(user_id)});
    if (!r) return std::unexpected(r.error());
    return r->rowcount;
}

Result<Json> Sessions::list(std::string_view user_id) {
    const double now = clock_();
    auto rows = db_.query("SELECT id_hash, created, last_seen, expires, ip, user_agent FROM auth_sessions "
                          "WHERE user_id=? AND expires>? AND last_seen>=? ORDER BY last_seen DESC",
                          {db::Value(user_id), db::Value(now), db::Value(now - idle_s())});
    if (!rows) return std::unexpected(rows.error());
    Json out = Json::array();
    for (const db::Row& r : *rows) {
        out.push_back(Json::object({{"id", Json(std::string(r.text_or("id_hash", "")).substr(0, 16))},
                                    {"created", detail::value_json(r["created"])},
                                    {"last_seen", detail::value_json(r["last_seen"])},
                                    {"expires", detail::value_json(r["expires"])},
                                    {"ip", detail::value_json(r["ip"])},
                                    {"user_agent", detail::value_json(r["user_agent"])}}));
    }
    return out;
}

Result<std::int64_t> Sessions::purge_expired() {
    const double now = clock_();
    auto r = db_.execute("DELETE FROM auth_sessions WHERE expires<=? OR last_seen<?", {db::Value(now), db::Value(now - idle_s())});
    if (!r) return std::unexpected(r.error());
    return r->rowcount;
}

}   // namespace astrala::feat_auth
