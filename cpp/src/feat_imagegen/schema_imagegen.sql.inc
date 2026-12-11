// astrala/imagegen.py SCHEMA, verbatim.
R"SQL(
CREATE TABLE IF NOT EXISTS imagegen_images (
    id TEXT PRIMARY KEY, user_id TEXT NOT NULL, file_id TEXT NOT NULL, created REAL NOT NULL,
    prompt TEXT, negative TEXT, model TEXT, kind TEXT, width INTEGER, height INTEGER, steps INTEGER, cfg REAL,
    seed INTEGER, seconds REAL, bytes INTEGER, source_id TEXT);
CREATE INDEX IF NOT EXISTS imagegen_images_user ON imagegen_images(user_id, created);
)SQL"
