// usage.SCHEMA (astrala/usage.py) verbatim, with _BUCKET_SQL and BUCKET expanded as Python's f-strings produce it.
#pragma once
#include <string_view>
namespace astrala::feat_providers {
inline constexpr std::string_view kUsageSchema = R"(
CREATE TABLE IF NOT EXISTS usage_ledger (
    user_id TEXT NOT NULL,
    bucket INTEGER NOT NULL,
    tokens INTEGER NOT NULL DEFAULT 0,
    images INTEGER NOT NULL DEFAULT 0,
    PRIMARY KEY (user_id, bucket)
);
CREATE TRIGGER IF NOT EXISTS usage_ledger_replies AFTER INSERT ON replies
BEGIN
    INSERT OR IGNORE INTO usage_ledger (user_id, bucket) VALUES (COALESCE(NEW.user_id, 'owner'), CAST(COALESCE(NEW.ts, CAST(strftime('%s','now') AS REAL)) / 3600 AS INTEGER));
    UPDATE usage_ledger
       SET tokens = tokens + MAX(0, COALESCE(NEW.prompt_tokens, 0)) + MAX(0, COALESCE(NEW.output_tokens, 0))
     WHERE user_id = COALESCE(NEW.user_id, 'owner') AND bucket = CAST(COALESCE(NEW.ts, CAST(strftime('%s','now') AS REAL)) / 3600 AS INTEGER);
END;
)";
}   // namespace astrala::feat_providers
