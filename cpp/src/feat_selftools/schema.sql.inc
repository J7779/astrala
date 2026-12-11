// astrala/selftools.py SCHEMA, verbatim.
{R"(
CREATE TABLE IF NOT EXISTS selftools_audit (
    id INTEGER PRIMARY KEY AUTOINCREMENT, ts REAL NOT NULL, user_id TEXT NOT NULL, via TEXT, agent_id TEXT,
    session_id TEXT, tool TEXT, target TEXT, outcome TEXT, summary TEXT
);
CREATE INDEX IF NOT EXISTS selftools_audit_user ON selftools_audit(user_id, ts);
CREATE TABLE IF NOT EXISTS selftools_prefs (
    user_id TEXT PRIMARY KEY, app TEXT, mcp TEXT, mcp_destructive INTEGER NOT NULL DEFAULT 0, updated REAL
);
)", {}, {}, {}},
