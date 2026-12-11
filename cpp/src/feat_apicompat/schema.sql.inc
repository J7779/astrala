// apicompat.SCHEMA verbatim (astrala/features/apicompat.py).
R"SQL(
CREATE TABLE IF NOT EXISTS api_requests (
  id INTEGER PRIMARY KEY,
  ts DOUBLE PRECISION NOT NULL,
  user_id TEXT,
  key_id TEXT,
  surface TEXT NOT NULL,
  method TEXT NOT NULL,
  path TEXT NOT NULL,
  model TEXT,
  status INTEGER NOT NULL,
  prompt_tokens INTEGER,
  output_tokens INTEGER,
  duration_ms INTEGER,
  stream INTEGER NOT NULL DEFAULT 0,
  error TEXT,
  user_agent TEXT
);
CREATE INDEX IF NOT EXISTS api_requests_ts ON api_requests(ts);
CREATE INDEX IF NOT EXISTS api_requests_user_ts ON api_requests(user_id, ts);
CREATE INDEX IF NOT EXISTS api_requests_key_ts ON api_requests(key_id, ts);
)SQL"
