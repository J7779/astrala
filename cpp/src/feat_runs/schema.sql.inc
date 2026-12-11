// Copied verbatim from astrala/runs.py SCHEMA and astrala/insights.py SCHEMA (no schema change).
inline constexpr std::string_view kRunsSchema = R"SQL(
CREATE TABLE IF NOT EXISTS runs_runs (
    id TEXT PRIMARY KEY, user_id TEXT NOT NULL, kind TEXT NOT NULL DEFAULT 'run', title TEXT,
    session_id TEXT, model TEXT, agent_id TEXT, mode TEXT, status TEXT NOT NULL,
    created REAL NOT NULL, started REAL, finished REAL,
    prompt_tokens INTEGER DEFAULT 0, output_tokens INTEGER DEFAULT 0,
    summary TEXT, result TEXT, error TEXT, spec TEXT NOT NULL, pending TEXT,
    batch_id TEXT, batch_index INTEGER, schedule_id TEXT, retry_of TEXT, last_seq INTEGER DEFAULT 0,
    seen INTEGER DEFAULT 0);
CREATE INDEX IF NOT EXISTS runs_runs_user ON runs_runs(user_id, created);
CREATE INDEX IF NOT EXISTS runs_runs_status ON runs_runs(status);
CREATE INDEX IF NOT EXISTS runs_runs_batch ON runs_runs(batch_id, batch_index);
CREATE INDEX IF NOT EXISTS runs_runs_sched ON runs_runs(schedule_id, created);
CREATE TABLE IF NOT EXISTS runs_events (
    run_id TEXT NOT NULL, seq INTEGER NOT NULL, ts REAL NOT NULL, data TEXT NOT NULL, PRIMARY KEY (run_id, seq));
CREATE TABLE IF NOT EXISTS runs_batches (
    id TEXT PRIMARY KEY, user_id TEXT NOT NULL, title TEXT, created REAL NOT NULL, total INTEGER NOT NULL,
    columns TEXT, inputs TEXT);
CREATE TABLE IF NOT EXISTS runs_schedules (
    id TEXT PRIMARY KEY, user_id TEXT NOT NULL, name TEXT NOT NULL, prompt TEXT NOT NULL,
    model TEXT, agent_id TEXT, cwd TEXT, mode TEXT NOT NULL DEFAULT 'ask', schedule TEXT NOT NULL, tz TEXT NOT NULL,
    preapproved TEXT NOT NULL DEFAULT '[]', enabled INTEGER NOT NULL DEFAULT 1, created REAL NOT NULL,
    next_run REAL, last_run REAL, last_run_id TEXT, last_status TEXT, missed INTEGER NOT NULL DEFAULT 0,
    session_mode TEXT NOT NULL DEFAULT 'new');
CREATE INDEX IF NOT EXISTS runs_schedules_user ON runs_schedules(user_id);
)SQL";
inline constexpr std::string_view kInsightsSchema = R"SQL(
CREATE TABLE IF NOT EXISTS insight_model_events (
  id INTEGER PRIMARY KEY AUTOINCREMENT, ts REAL NOT NULL, action TEXT NOT NULL, model TEXT, seconds REAL,
  reason TEXT, freed_bytes INTEGER, context INTEGER
);
CREATE INDEX IF NOT EXISTS insight_model_events_ts ON insight_model_events(ts);
CREATE TABLE IF NOT EXISTS insight_memory (
  ts REAL NOT NULL, used_gb REAL, total_gb REAL, swap_gb REAL, models_gb REAL
);
CREATE INDEX IF NOT EXISTS insight_memory_ts ON insight_memory(ts);
CREATE TABLE IF NOT EXISTS insight_alerts (
  id TEXT PRIMARY KEY, user_id TEXT NOT NULL, kind TEXT NOT NULL, model TEXT, threshold REAL NOT NULL,
  window_hours REAL NOT NULL DEFAULT 24, enabled INTEGER NOT NULL DEFAULT 1, created REAL NOT NULL
);
CREATE INDEX IF NOT EXISTS insight_alerts_user ON insight_alerts(user_id);
CREATE TABLE IF NOT EXISTS insight_alert_state (
  alert_id TEXT PRIMARY KEY, ts REAL NOT NULL, firing INTEGER NOT NULL, value REAL, message TEXT
);
CREATE INDEX IF NOT EXISTS insight_replies_model_ts ON replies(model, ts);
CREATE INDEX IF NOT EXISTS insight_tool_events_user_ts ON tool_events(user_id, ts);
CREATE INDEX IF NOT EXISTS insight_tool_events_ts_session ON tool_events(session_id, ts);
)SQL";
