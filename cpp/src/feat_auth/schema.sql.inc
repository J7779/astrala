// astrala/auth/schema.py STATEMENTS and ADDED_COLUMNS, copied verbatim (ARCHITECTURE §6: no schema change).
// Included by schema.cpp only.
inline const std::vector<std::string_view> kAuthStatements = {
    R"sql(CREATE TABLE IF NOT EXISTS users (
      id TEXT PRIMARY KEY,
      email TEXT UNIQUE COLLATE NOCASE,
      name TEXT NOT NULL DEFAULT '',
      role TEXT NOT NULL DEFAULT 'user',
      password_hash TEXT,
      totp_secret TEXT,
      disabled INTEGER NOT NULL DEFAULT 0,
      created DOUBLE PRECISION NOT NULL,
      last_login DOUBLE PRECISION,
      failed_logins INTEGER NOT NULL DEFAULT 0,
      locked_until DOUBLE PRECISION,
      quota_tokens_day BIGINT,
      quota_requests_min INTEGER,
      settings TEXT NOT NULL DEFAULT '{}',
      email_verified INTEGER NOT NULL DEFAULT 0
    ))sql",
    R"sql(CREATE INDEX IF NOT EXISTS users_role ON users(role))sql",
    R"sql(CREATE INDEX IF NOT EXISTS users_created ON users(created))sql",

    R"sql(CREATE TABLE IF NOT EXISTS identities (
      provider TEXT NOT NULL,
      subject TEXT NOT NULL,
      user_id TEXT NOT NULL,
      email TEXT,
      created DOUBLE PRECISION NOT NULL,
      PRIMARY KEY (provider, subject)
    ))sql",
    R"sql(CREATE INDEX IF NOT EXISTS identities_user ON identities(user_id))sql",

    R"sql(CREATE TABLE IF NOT EXISTS auth_sessions (
      id_hash TEXT PRIMARY KEY,
      user_id TEXT NOT NULL,
      csrf TEXT NOT NULL,
      created DOUBLE PRECISION NOT NULL,
      last_seen DOUBLE PRECISION NOT NULL,
      expires DOUBLE PRECISION NOT NULL,
      ip TEXT,
      user_agent TEXT
    ))sql",
    R"sql(CREATE INDEX IF NOT EXISTS auth_sessions_user ON auth_sessions(user_id))sql",
    R"sql(CREATE INDEX IF NOT EXISTS auth_sessions_expires ON auth_sessions(expires))sql",

    R"sql(CREATE TABLE IF NOT EXISTS invitations (
      token_hash TEXT PRIMARY KEY,
      email TEXT,
      role TEXT NOT NULL DEFAULT 'user',
      created_by TEXT,
      created DOUBLE PRECISION NOT NULL,
      expires DOUBLE PRECISION NOT NULL,
      used_at DOUBLE PRECISION,
      user_id TEXT
    ))sql",
    R"sql(CREATE INDEX IF NOT EXISTS invitations_expires ON invitations(expires))sql",

    R"sql(CREATE TABLE IF NOT EXISTS api_keys (
      id TEXT PRIMARY KEY,
      user_id TEXT NOT NULL,
      name TEXT NOT NULL DEFAULT '',
      prefix TEXT NOT NULL,
      key_hash TEXT NOT NULL UNIQUE,
      created DOUBLE PRECISION NOT NULL,
      last_used DOUBLE PRECISION,
      expires DOUBLE PRECISION,
      disabled INTEGER NOT NULL DEFAULT 0
    ))sql",
    R"sql(CREATE INDEX IF NOT EXISTS api_keys_user ON api_keys(user_id))sql",

    R"sql(CREATE TABLE IF NOT EXISTS rate_events (
      bucket TEXT NOT NULL,
      ts DOUBLE PRECISION NOT NULL
    ))sql",
    R"sql(CREATE INDEX IF NOT EXISTS rate_events_bucket_ts ON rate_events(bucket, ts))sql",
    R"sql(CREATE INDEX IF NOT EXISTS rate_events_ts ON rate_events(ts))sql",

    R"sql(CREATE TABLE IF NOT EXISTS oidc_states (
      state_hash TEXT PRIMARY KEY,
      provider TEXT NOT NULL,
      nonce TEXT NOT NULL,
      code_verifier TEXT NOT NULL,
      next_url TEXT NOT NULL DEFAULT '/',
      created DOUBLE PRECISION NOT NULL
    ))sql",
    R"sql(CREATE INDEX IF NOT EXISTS oidc_states_created ON oidc_states(created))sql",
};

// Columns added after the first release: (table, column, type). Added to an existing database at start.
inline const std::vector<astrala::feat_auth::AddedColumn> kAuthAddedColumns = {
    {"api_keys", "rpm", "INTEGER"},                          // requests per minute (NULL = no per-key limit)
    {"api_keys", "tokens_day", "BIGINT"},                    // prompt + output tokens per rolling 24 h
    {"api_keys", "models", "TEXT"},                          // JSON list of allowed model patterns (NULL = any)
    {"api_keys", "surfaces", "TEXT"},                        // JSON list: openai|anthropic|ollama|responses (NULL = all)
    {"api_keys", "requests", "BIGINT NOT NULL DEFAULT 0"},   // lifetime counters
    {"api_keys", "tokens", "BIGINT NOT NULL DEFAULT 0"},
};
