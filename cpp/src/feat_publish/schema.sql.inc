// publish.SCHEMA (astrala/publish.py), verbatim; then the auth limiter table it shares (astrala/auth, IF NOT EXISTS).
R"SQL(
CREATE TABLE IF NOT EXISTS agent_versions (
         agent_id TEXT NOT NULL, version INTEGER NOT NULL, snapshot TEXT NOT NULL, note TEXT,
         created REAL NOT NULL, created_by TEXT, PRIMARY KEY (agent_id, version));
CREATE TABLE IF NOT EXISTS agent_publish (
         agent_id TEXT PRIMARY KEY, slug TEXT UNIQUE, live_version INTEGER, enabled INTEGER NOT NULL DEFAULT 1,
         branding TEXT NOT NULL DEFAULT '{}', host_tools TEXT NOT NULL DEFAULT '[]', updated REAL);
CREATE TABLE IF NOT EXISTS web_keys (
         id TEXT PRIMARY KEY, agent_id TEXT NOT NULL, name TEXT, kind TEXT NOT NULL DEFAULT 'api', prefix TEXT,
         key_hash TEXT NOT NULL UNIQUE, allowed_origins TEXT NOT NULL DEFAULT '[]',
         rate_per_min INTEGER NOT NULL DEFAULT 60, quota_per_day INTEGER NOT NULL DEFAULT 0,
         quota_tokens_day INTEGER NOT NULL DEFAULT 0, expires REAL, enabled INTEGER NOT NULL DEFAULT 1,
         created REAL, created_by TEXT, last_used REAL, rotated_from TEXT);
CREATE INDEX IF NOT EXISTS web_keys_agent ON web_keys(agent_id);
CREATE TABLE IF NOT EXISTS web_key_usage (
         key_id TEXT NOT NULL, day TEXT NOT NULL, requests INTEGER NOT NULL DEFAULT 0, PRIMARY KEY (key_id, day));
CREATE TABLE IF NOT EXISTS feedback (
         id INTEGER PRIMARY KEY AUTOINCREMENT, ts REAL NOT NULL, agent_id TEXT, session_id TEXT NOT NULL,
         message_id TEXT NOT NULL, channel TEXT, end_user TEXT, rating TEXT NOT NULL, comment TEXT,
         UNIQUE (session_id, message_id));
CREATE INDEX IF NOT EXISTS feedback_agent ON feedback(agent_id, ts);
CREATE TABLE IF NOT EXISTS agent_icons (agent_id TEXT PRIMARY KEY, ref TEXT NOT NULL, updated REAL);
CREATE TABLE IF NOT EXISTS rate_events (
      bucket TEXT NOT NULL,
      ts DOUBLE PRECISION NOT NULL
    );
CREATE INDEX IF NOT EXISTS rate_events_bucket_ts ON rate_events(bucket, ts);
CREATE INDEX IF NOT EXISTS rate_events_ts ON rate_events(ts);
)SQL"
