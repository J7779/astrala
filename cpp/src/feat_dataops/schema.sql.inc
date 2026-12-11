// astrala/features/dataops.py SCHEMA = usage.SCHEMA (the usage ledger and its trigger, re-created after a restore),
// with BUCKET and _BUCKET_SQL expanded exactly as Python's f-string produces it. Verbatim; no schema change.
R"SQL(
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
)SQL"
