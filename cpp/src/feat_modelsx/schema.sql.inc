// astrala/bench.py SCHEMA + astrala/features/modelsx.py SCHEMA, verbatim (SCHEMA = benchmod.SCHEMA + """...""").
constexpr std::string_view kModelsxSchema = R"SQL(
CREATE TABLE IF NOT EXISTS mx_bench (
    id INTEGER PRIMARY KEY AUTOINCREMENT, ts REAL NOT NULL, user_id TEXT, model TEXT NOT NULL, quant TEXT,
    load_s REAL, ttft_short REAL, pp_short REAL, tg_short REAL, ttft_long REAL, pp_long REAL, tg_long REAL,
    prompt_tokens_long INTEGER, peak_bytes INTEGER, ok INTEGER NOT NULL DEFAULT 1, error TEXT);
CREATE INDEX IF NOT EXISTS mx_bench_model ON mx_bench(model, ts);

CREATE TABLE IF NOT EXISTS mx_loads (
    id INTEGER PRIMARY KEY AUTOINCREMENT, ts REAL NOT NULL, model TEXT NOT NULL, provider TEXT, context INTEGER,
    loaded_at REAL, est_raw INTEGER, measured INTEGER);
CREATE INDEX IF NOT EXISTS mx_loads_model ON mx_loads(model, ts);
CREATE TABLE IF NOT EXISTS mx_events (
    id INTEGER PRIMARY KEY AUTOINCREMENT, ts REAL NOT NULL, kind TEXT NOT NULL, model TEXT, detail TEXT);
CREATE INDEX IF NOT EXISTS mx_events_ts ON mx_events(ts);
CREATE TABLE IF NOT EXISTS mx_arena (
    id TEXT PRIMARY KEY, user_id TEXT NOT NULL, ts REAL NOT NULL, prompt TEXT, model_left TEXT, model_right TEXT,
    answer_left TEXT, answer_right TEXT, vote TEXT, voted_ts REAL);
CREATE INDEX IF NOT EXISTS mx_arena_user ON mx_arena(user_id, ts);
CREATE TABLE IF NOT EXISTS mx_notes (
    user_id TEXT NOT NULL, model TEXT NOT NULL, favorite INTEGER DEFAULT 0, tags TEXT, note TEXT, alias TEXT,
    updated REAL, PRIMARY KEY (user_id, model));
)SQL";
