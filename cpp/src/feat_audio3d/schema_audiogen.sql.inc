// astrala/audiogen.py SCHEMA, verbatim.
R"SQL(

CREATE TABLE IF NOT EXISTS audiogen_items (
    id TEXT PRIMARY KEY, user_id TEXT NOT NULL, created REAL NOT NULL, kind TEXT NOT NULL, model TEXT, title TEXT,
    text TEXT, lyrics TEXT, voice_id TEXT, voice_name TEXT, params TEXT, file_id TEXT NOT NULL, has_m4a INTEGER,
    seconds REAL, sample_rate INTEGER, rms_db REAL, peak_db REAL, bytes INTEGER, gen_seconds REAL, peak_gb REAL);
CREATE INDEX IF NOT EXISTS audiogen_items_user ON audiogen_items(user_id, created);
CREATE TABLE IF NOT EXISTS audiogen_voices (
    id TEXT PRIMARY KEY, user_id TEXT NOT NULL, name TEXT NOT NULL, created REAL NOT NULL, seconds REAL,
    sample_rate INTEGER, rms_db REAL, ref_text TEXT, consent INTEGER NOT NULL, consent_at REAL NOT NULL,
    consent_text TEXT NOT NULL, source TEXT);
CREATE INDEX IF NOT EXISTS audiogen_voices_user ON audiogen_voices(user_id, created);
)SQL"
