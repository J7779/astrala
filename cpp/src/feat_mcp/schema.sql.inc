// The mcpx SCHEMA, verbatim from astrala/mcpx.py (SCHEMA), astrala/mcp_server.py (SCHEMA) and
// astrala/features/mcpx.py (mcpx_files), concatenated in that order as features/mcpx.py does.
constexpr std::string_view kSchemaSql = R"SQL(
CREATE TABLE IF NOT EXISTS mcpx_pins (
    server TEXT NOT NULL, tool TEXT NOT NULL,
    hash TEXT NOT NULL,              -- approved definition
    pending_hash TEXT,               -- a different definition the server now offers (withheld until approved)
    pending_desc TEXT,
    first_seen REAL, approved REAL, changed REAL,
    PRIMARY KEY (server, tool)
);

CREATE TABLE IF NOT EXISTS mcpx_serve (
    user_id TEXT PRIMARY KEY, enabled INTEGER NOT NULL DEFAULT 0, tools TEXT, updated REAL
);
CREATE TABLE IF NOT EXISTS mcpx_audit (
    id INTEGER PRIMARY KEY AUTOINCREMENT, ts REAL, user_id TEXT, key_id TEXT, method TEXT, tool TEXT,
    ok INTEGER, ms INTEGER, detail TEXT
);
CREATE INDEX IF NOT EXISTS mcpx_audit_user ON mcpx_audit(user_id, ts);

CREATE TABLE IF NOT EXISTS mcpx_files (
    id TEXT PRIMARY KEY, user_id TEXT NOT NULL, name TEXT, mime TEXT, size INTEGER, ts REAL, source TEXT
);
CREATE INDEX IF NOT EXISTS mcpx_files_user ON mcpx_files(user_id, ts);
)SQL";
