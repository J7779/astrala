// The downloads table, verbatim from astrala/db.py SCHEMA (the core applies it too; IF NOT EXISTS keeps this harmless).
constexpr std::string_view kDownloadsSchema = R"SQL(CREATE TABLE IF NOT EXISTS downloads (
  id INTEGER PRIMARY KEY AUTOINCREMENT, ts REAL NOT NULL, repo TEXT, files INTEGER, bytes INTEGER,
  seconds REAL, status TEXT
);)SQL";
