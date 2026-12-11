// Generated from astrala/features/actions.py SCHEMA (vault.SCHEMA + actions.SCHEMA + triggers.SCHEMA + act_handoffs), verbatim.
inline constexpr std::string_view kSchema = R"astrala_sql(
CREATE TABLE IF NOT EXISTS act_secrets (
    id TEXT PRIMARY KEY,
    scope TEXT NOT NULL,              -- user | deployment
    owner TEXT NOT NULL,              -- account id ('*' for deployment secrets)
    name TEXT NOT NULL,
    blob BLOB NOT NULL,               -- nonce(12) || AES-GCM ciphertext
    last4 TEXT,
    created REAL, updated REAL, used REAL, short INTEGER DEFAULT 0,   -- short: too short to be masked in results
    UNIQUE(scope, owner, name)
);
CREATE TABLE IF NOT EXISTS act_audit (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    ts REAL, user_id TEXT, kind TEXT, target TEXT, detail TEXT
);
CREATE INDEX IF NOT EXISTS act_audit_user ON act_audit(user_id, ts);

CREATE TABLE IF NOT EXISTS act_connections (
    id TEXT PRIMARY KEY, user_id TEXT NOT NULL, scope TEXT NOT NULL DEFAULT 'user', name TEXT NOT NULL,
    base_url TEXT NOT NULL, auth TEXT, headers TEXT, allow_local INTEGER DEFAULT 0, timeout REAL DEFAULT 20,
    max_bytes INTEGER DEFAULT 1048576, created REAL, updated REAL
);
CREATE INDEX IF NOT EXISTS act_connections_user ON act_connections(user_id);
CREATE TABLE IF NOT EXISTS act_actions (
    id TEXT PRIMARY KEY, user_id TEXT NOT NULL, agent_id TEXT NOT NULL, connection_id TEXT NOT NULL,
    name TEXT NOT NULL, description TEXT, method TEXT NOT NULL, path TEXT NOT NULL, params TEXT,
    extract TEXT, max_chars INTEGER DEFAULT 4000, needs_approval INTEGER DEFAULT 1, enabled INTEGER DEFAULT 1,
    created REAL, updated REAL, UNIQUE(agent_id, name)
);
CREATE INDEX IF NOT EXISTS act_actions_agent ON act_actions(agent_id);

CREATE TABLE IF NOT EXISTS act_triggers (
    id TEXT PRIMARY KEY, user_id TEXT NOT NULL, agent_id TEXT NOT NULL, name TEXT NOT NULL, kind TEXT NOT NULL,
    enabled INTEGER DEFAULT 1, prompt TEXT NOT NULL, schedule TEXT, folder TEXT, token_hash TEXT, hmac_blob BLOB,
    preapproved TEXT, state TEXT, next_run REAL, last_run REAL, created REAL, updated REAL, paused_reason TEXT
);
CREATE INDEX IF NOT EXISTS act_triggers_user ON act_triggers(user_id);
CREATE TABLE IF NOT EXISTS act_runs (
    id TEXT PRIMARY KEY, trigger_id TEXT NOT NULL, user_id TEXT NOT NULL, agent_id TEXT NOT NULL, session_id TEXT,
    status TEXT NOT NULL, source TEXT, started REAL, finished REAL, output TEXT, error TEXT
);
CREATE INDEX IF NOT EXISTS act_runs_trigger ON act_runs(trigger_id, started);

CREATE TABLE IF NOT EXISTS act_handoffs (
    agent_id TEXT NOT NULL, target_id TEXT NOT NULL, user_id TEXT NOT NULL, PRIMARY KEY(agent_id, target_id)
);
)astrala_sql";
