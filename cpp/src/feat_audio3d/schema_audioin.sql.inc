// astrala/audioin.py SCHEMA, verbatim.
R"SQL(

CREATE TABLE IF NOT EXISTS audioin_clips (
  id TEXT PRIMARY KEY, user_id TEXT NOT NULL, name TEXT, fmt TEXT, seconds REAL, bytes INTEGER,
  transcript TEXT, stt_model TEXT, stt_error TEXT, created REAL NOT NULL, used REAL
);
CREATE INDEX IF NOT EXISTS audioin_clips_user ON audioin_clips(user_id, created);
CREATE TABLE IF NOT EXISTS audioin_ledger (fid TEXT PRIMARY KEY, owner TEXT NOT NULL, created REAL NOT NULL);
)SQL"
