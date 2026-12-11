// astrala/videogen.py SCHEMA, verbatim.
R"SQL(
CREATE TABLE IF NOT EXISTS videogen_videos (
    id TEXT PRIMARY KEY, user_id TEXT NOT NULL, file_id TEXT NOT NULL, poster_id TEXT, created REAL NOT NULL,
    prompt TEXT, negative TEXT, model TEXT, kind TEXT, width INTEGER, height INTEGER, frames INTEGER, fps INTEGER,
    steps INTEGER, cfg REAL, flow_shift REAL, seed INTEGER, seconds REAL, bytes INTEGER, peak_rss INTEGER,
    audio INTEGER DEFAULT 0, audio_id TEXT);
CREATE INDEX IF NOT EXISTS videogen_videos_user ON videogen_videos(user_id, created);
CREATE TABLE IF NOT EXISTS videogen_usage (user_id TEXT NOT NULL, created REAL NOT NULL);
CREATE INDEX IF NOT EXISTS videogen_usage_user ON videogen_usage(user_id, created);
)SQL"
