// astrala/threed.py SCHEMA, verbatim.
R"SQL(

CREATE TABLE IF NOT EXISTS threed_models (
    id TEXT PRIMARY KEY, user_id TEXT NOT NULL, created REAL NOT NULL, kind TEXT, prompt TEXT, model TEXT,
    source_image_id TEXT, input_file TEXT, preview_file TEXT, quality TEXT, steps INTEGER, guidance REAL, octree INTEGER,
    seed INTEGER, max_faces INTEGER, vertices INTEGER, faces INTEGER, bbox TEXT, seconds REAL, peak_rss REAL,
    bytes INTEGER, formats TEXT, note TEXT);
CREATE INDEX IF NOT EXISTS threed_models_user ON threed_models(user_id, created);
CREATE TABLE IF NOT EXISTS threed_ledger (user_id TEXT NOT NULL, ts REAL NOT NULL);
CREATE INDEX IF NOT EXISTS threed_ledger_user ON threed_ledger(user_id, ts);
)SQL"
