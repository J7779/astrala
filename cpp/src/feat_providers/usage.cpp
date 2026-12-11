// Ports astrala/usage.py (SCHEMA, ensure, _first_bucket, add, _ledger, tokens_used, images_used, prune).
#include "astrala/feat_providers/usage.hpp"

#include <algorithm>
#include <cmath>
#include <string>

#include "astrala/base/clock.hpp"
#include "astrala/db/database.hpp"
#include "internal.hpp"
#include "schema.sql.inc"

namespace astrala::feat_providers {
namespace {


std::int64_t floor_div(double x, std::int64_t d) { return static_cast<std::int64_t>(std::floor(x / static_cast<double>(d))); }

std::int64_t first_bucket(double now, double window) { return floor_div(now - window, kUsageBucket) + 1; }

Result<std::int64_t> ledger(db::Database& db, std::string_view user, std::string_view column, double now, double window) {
    if (auto st = usage_ensure(db); !st) return std::unexpected(st.error());
    const std::string sql = column == "tokens"
                                ? "SELECT COALESCE(SUM(tokens), 0) AS n FROM usage_ledger WHERE user_id=? AND bucket>=?"
                                : "SELECT COALESCE(SUM(images), 0) AS n FROM usage_ledger WHERE user_id=? AND bucket>=?";
    auto row = db.one(sql, {db::Value(std::string(user)), db::Value(static_cast<long long>(first_bucket(now, window)))});
    if (!row) return std::unexpected(row.error());
    return *row ? (*row)->int_or("n", 0) : 0;
}

}   // namespace

std::string_view usage_schema_sql() noexcept { return kUsageSchema; }

Status usage_ensure(db::Database& db) {
    auto row = db.one("SELECT 1 AS x FROM sqlite_master WHERE type='trigger' AND name='usage_ledger_replies'");
    if (!row) return std::unexpected(row.error());
    if (!*row) return db.script(kUsageSchema);
    return {};
}

Status usage_add(db::Database& db, std::string_view user_id, std::int64_t tokens, std::int64_t images, std::optional<double> ts) {
    tokens = std::max<std::int64_t>(0, tokens);
    images = std::max<std::int64_t>(0, images);
    if (tokens == 0 && images == 0) return {};
    if (auto st = usage_ensure(db); !st) return st;
    const std::int64_t bucket = floor_div(ts.value_or(now_unix()), kUsageBucket);
    auto r = db.execute("INSERT INTO usage_ledger (user_id, bucket, tokens, images) VALUES (?,?,?,?) "
                        "ON CONFLICT(user_id, bucket) DO UPDATE SET tokens = tokens + excluded.tokens, images = images + excluded.images",
                        {db::Value(std::string(user_id)), db::Value(static_cast<long long>(bucket)), db::Value(static_cast<long long>(tokens)),
                         db::Value(static_cast<long long>(images))});
    if (!r) return std::unexpected(r.error());
    return {};
}

Result<std::int64_t> usage_tokens_used(db::Database& db, std::string_view user_id, std::optional<double> now_in, double window) {
    const double now = now_in.value_or(now_unix());
    auto row = db.one("SELECT COALESCE(SUM(COALESCE(prompt_tokens,0)+COALESCE(output_tokens,0)),0) AS n FROM replies "
                      "WHERE user_id=? AND ts>?",
                      {db::Value(std::string(user_id)), db::Value(now - window)});
    if (!row) return std::unexpected(row.error());
    const std::int64_t rows = *row ? (*row)->int_or("n", 0) : 0;
    auto led = ledger(db, user_id, "tokens", now, window);
    if (!led) return std::unexpected(led.error());
    return std::max(rows, *led);
}

Result<std::int64_t> usage_images_used(db::Database& db, std::string_view user_id, std::optional<double> now_in, double window) {
    const double now = now_in.value_or(now_unix());
    std::int64_t existing = 0;
    if (auto row = db.one("SELECT COUNT(*) AS n FROM imagegen_images WHERE user_id=? AND created>?",
                          {db::Value(std::string(user_id)), db::Value(now - window)});
        row && *row)
        existing = (*row)->int_or("n", 0);   // a failure: the image feature is not installed
    auto led = ledger(db, user_id, "images", now, window);
    if (!led) return std::unexpected(led.error());
    return std::max(existing, *led);
}

Result<std::int64_t> usage_prune(db::Database& db, std::optional<double> now_in) {
    if (auto st = usage_ensure(db); !st) return std::unexpected(st.error());
    const double now = now_in.value_or(now_unix());
    auto r = db.execute("DELETE FROM usage_ledger WHERE bucket<?",
                        {db::Value(static_cast<long long>(floor_div(now - static_cast<double>(kUsageKeepDays) * 86400.0, kUsageBucket)))});
    if (!r) return std::unexpected(r.error());
    return r->rowcount;
}

}   // namespace astrala::feat_providers
