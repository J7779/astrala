// Copied verbatim from astrala/knowledgex.py SCHEMA (do not edit; no schema changes in the port).
R"SQL(
CREATE TABLE IF NOT EXISTS kbx_chunks (
  chunk_id INTEGER PRIMARY KEY, kb_id TEXT NOT NULL, source_id TEXT NOT NULL, doc TEXT, url TEXT,
  pos_start INTEGER, pos_end INTEGER, page INTEGER, heading TEXT, disabled INTEGER DEFAULT 0, edited INTEGER DEFAULT 0
);
CREATE INDEX IF NOT EXISTS kbx_chunks_kb ON kbx_chunks(kb_id);
CREATE INDEX IF NOT EXISTS kbx_chunks_src ON kbx_chunks(source_id);
CREATE TABLE IF NOT EXISTS kbx_docs (
  source_id TEXT NOT NULL, doc TEXT NOT NULL, kb_id TEXT, type TEXT, date REAL, tags TEXT, url TEXT, sig TEXT,
  PRIMARY KEY (source_id, doc)
);
CREATE TABLE IF NOT EXISTS kbx_sources (
  source_id TEXT PRIMARY KEY, kb_id TEXT NOT NULL, tags TEXT, options TEXT, watch INTEGER DEFAULT 0, state TEXT, updated REAL
);
CREATE TABLE IF NOT EXISTS kbx_edits (
  source_id TEXT NOT NULL, doc TEXT NOT NULL, ord INTEGER NOT NULL, orig TEXT, text TEXT, disabled INTEGER DEFAULT 0,
  PRIMARY KEY (source_id, doc, ord)
);
CREATE TABLE IF NOT EXISTS kbx_pages (
  source_id TEXT NOT NULL, url TEXT NOT NULL, etag TEXT, modified TEXT, hash TEXT, title TEXT, body TEXT, links TEXT, fetched REAL,
  PRIMARY KEY (source_id, url)
);
CREATE TABLE IF NOT EXISTS kbx_testsets (kb_id TEXT PRIMARY KEY, user_id TEXT, items TEXT, runs TEXT, updated REAL);
CREATE TABLE IF NOT EXISTS kbx_temp (kb_id TEXT PRIMARY KEY, chat_id TEXT NOT NULL, user_id TEXT, name TEXT, created REAL);
CREATE INDEX IF NOT EXISTS kbx_temp_chat ON kbx_temp(chat_id);
)SQL"
