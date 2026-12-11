// Schema registry, the core schema of astrala/db.py (SCHEMA, MIGRATIONS, DB._migrate) and the schema fingerprint.
// Python references: astrala/db.py, astrala/features/__init__.py (SCHEMA run via db.script at every start),
// astrala/auth/schema.py (ensure_schema: STATEMENTS + ADDED_COLUMNS).
#include "astrala/db/schema.hpp"

#include <algorithm>
#include <array>
#include <format>

#include "astrala/db/database.hpp"
#include "astrala/db/identifier.hpp"

namespace astrala::db {

namespace {

// astrala/db.py SCHEMA (verbatim).
constexpr std::string_view kCoreSchema = R"SQL(
CREATE TABLE IF NOT EXISTS sessions (
  id TEXT PRIMARY KEY, title TEXT, agent_id TEXT NOT NULL DEFAULT 'default', agent_name TEXT,
  model TEXT, provider TEXT, created REAL NOT NULL, updated REAL NOT NULL,
  message_count INTEGER NOT NULL DEFAULT 0, transcript TEXT NOT NULL DEFAULT '{}', text TEXT NOT NULL DEFAULT ''
);
CREATE INDEX IF NOT EXISTS sessions_updated ON sessions(updated);
CREATE INDEX IF NOT EXISTS sessions_agent ON sessions(agent_id);

CREATE TABLE IF NOT EXISTS replies (
  id INTEGER PRIMARY KEY AUTOINCREMENT, session_id TEXT, ts REAL NOT NULL, agent_id TEXT, agent_name TEXT,
  model TEXT, provider TEXT, subagent TEXT, step INTEGER,
  prompt_tokens INTEGER, cached_tokens INTEGER, output_tokens INTEGER,
  tps REAL, prompt_tps REAL, ttft REAL, elapsed REAL,
  context_size INTEGER, context_used INTEGER, memory_gb REAL,
  finish_reason TEXT, tool_calls INTEGER DEFAULT 0, error TEXT
);
CREATE INDEX IF NOT EXISTS replies_ts ON replies(ts);
CREATE INDEX IF NOT EXISTS replies_session ON replies(session_id);

CREATE TABLE IF NOT EXISTS tool_events (
  id INTEGER PRIMARY KEY AUTOINCREMENT, session_id TEXT, ts REAL NOT NULL, agent_id TEXT, model TEXT,
  name TEXT, source TEXT, ok INTEGER, duration REAL, subagent TEXT
);
CREATE INDEX IF NOT EXISTS tool_events_ts ON tool_events(ts);

CREATE TABLE IF NOT EXISTS approvals (
  id INTEGER PRIMARY KEY AUTOINCREMENT, session_id TEXT, ts REAL NOT NULL, agent_id TEXT, model TEXT,
  tool TEXT, decision TEXT, mode TEXT
);
CREATE INDEX IF NOT EXISTS approvals_ts ON approvals(ts);

CREATE TABLE IF NOT EXISTS downloads (
  id INTEGER PRIMARY KEY AUTOINCREMENT, ts REAL NOT NULL, repo TEXT, files INTEGER, bytes INTEGER,
  seconds REAL, status TEXT
);

CREATE TABLE IF NOT EXISTS checkpoints (
  id INTEGER PRIMARY KEY AUTOINCREMENT, session_id TEXT, ts REAL NOT NULL, path TEXT NOT NULL,
  existed INTEGER NOT NULL, before BLOB, after_hash TEXT, tool TEXT, undone INTEGER NOT NULL DEFAULT 0
);
CREATE INDEX IF NOT EXISTS checkpoints_session ON checkpoints(session_id);

CREATE TABLE IF NOT EXISTS kb_sources (
  id TEXT PRIMARY KEY, kb_id TEXT NOT NULL, kind TEXT NOT NULL, ref TEXT, title TEXT,
  status TEXT, chunks INTEGER DEFAULT 0, bytes INTEGER DEFAULT 0, error TEXT, updated REAL
);
CREATE INDEX IF NOT EXISTS kb_sources_kb ON kb_sources(kb_id);
CREATE TABLE IF NOT EXISTS kb_chunks (
  id INTEGER PRIMARY KEY AUTOINCREMENT, kb_id TEXT NOT NULL, source_id TEXT NOT NULL, title TEXT, locator TEXT,
  ord INTEGER, text TEXT NOT NULL, emb BLOB
);
CREATE INDEX IF NOT EXISTS kb_chunks_kb ON kb_chunks(kb_id);
CREATE INDEX IF NOT EXISTS kb_chunks_source ON kb_chunks(source_id);
)SQL";

// astrala/db.py MIGRATIONS (verbatim, one statement per element).
constexpr std::array<std::string_view, 23> kMigration1{
    "ALTER TABLE sessions ADD COLUMN user_id TEXT NOT NULL DEFAULT 'owner'",
    "ALTER TABLE sessions ADD COLUMN channel TEXT",
    "ALTER TABLE sessions ADD COLUMN end_user TEXT",
    "ALTER TABLE sessions ADD COLUMN origin TEXT",
    "ALTER TABLE replies ADD COLUMN user_id TEXT NOT NULL DEFAULT 'owner'",
    "ALTER TABLE replies ADD COLUMN channel TEXT",
    "ALTER TABLE replies ADD COLUMN end_user TEXT",
    "ALTER TABLE tool_events ADD COLUMN user_id TEXT NOT NULL DEFAULT 'owner'",
    "ALTER TABLE tool_events ADD COLUMN channel TEXT",
    "ALTER TABLE tool_events ADD COLUMN end_user TEXT",
    "ALTER TABLE approvals ADD COLUMN user_id TEXT NOT NULL DEFAULT 'owner'",
    "ALTER TABLE approvals ADD COLUMN channel TEXT",
    "ALTER TABLE approvals ADD COLUMN end_user TEXT",
    "ALTER TABLE checkpoints ADD COLUMN user_id TEXT NOT NULL DEFAULT 'owner'",
    "ALTER TABLE downloads ADD COLUMN user_id TEXT NOT NULL DEFAULT 'owner'",
    "CREATE INDEX IF NOT EXISTS sessions_user ON sessions(user_id, updated)",
    "CREATE INDEX IF NOT EXISTS sessions_channel ON sessions(agent_id, channel, updated)",
    "CREATE INDEX IF NOT EXISTS replies_user ON replies(user_id, ts)",
    "CREATE INDEX IF NOT EXISTS replies_agent ON replies(agent_id, ts)",
    "CREATE INDEX IF NOT EXISTS tool_events_session ON tool_events(session_id)",
    "CREATE TABLE IF NOT EXISTS agents (id TEXT PRIMARY KEY, owner_id TEXT NOT NULL DEFAULT 'owner', "
    "visibility TEXT NOT NULL DEFAULT 'private', data TEXT NOT NULL, created REAL, updated REAL)",
    "CREATE INDEX IF NOT EXISTS agents_owner ON agents(owner_id)",
    "CREATE TABLE IF NOT EXISTS kv (k TEXT PRIMARY KEY, v TEXT NOT NULL, updated REAL)",
};
constexpr std::array<std::string_view, 6> kMigration2{
    "ALTER TABLE sessions ADD COLUMN pinned INTEGER NOT NULL DEFAULT 0",
    "ALTER TABLE sessions ADD COLUMN archived INTEGER NOT NULL DEFAULT 0",
    "ALTER TABLE sessions ADD COLUMN folder TEXT",
    "ALTER TABLE sessions ADD COLUMN tags TEXT NOT NULL DEFAULT '[]'",
    "ALTER TABLE sessions ADD COLUMN keep INTEGER NOT NULL DEFAULT 0",
    "CREATE INDEX IF NOT EXISTS sessions_sidebar ON sessions(user_id, archived, pinned, updated)",
};
constexpr std::array<std::string_view, 1> kMigration3{
    "ALTER TABLE replies ADD COLUMN queue_wait REAL",
};
constexpr std::array<std::span<const std::string_view>, 3> kMigrations{
    std::span<const std::string_view>(kMigration1), std::span<const std::string_view>(kMigration2),
    std::span<const std::string_view>(kMigration3)};
static_assert(kMigrations.size() == kCoreSchemaVersion);

constexpr std::array<std::string_view, 3> kHistoryTables{"replies", "tool_events", "approvals"};

std::string join_statements(std::span<const std::string_view> statements) {
    std::string out;
    for (auto s : statements) {
        out += s;
        out += ";\n";
    }
    return out;
}

// Splits SQL text into complete statements with SQLite's own sqlite3_complete() (quotes, comments and trigger
// bodies are handled by SQLite). Whitespace-only remainders are dropped.
std::vector<std::string> split_statements(std::string_view sql) {
    std::vector<std::string> out;
    std::string current;
    for (char c : sql) {
        current += c;
        if (c == ';' && sqlite3_complete(current.c_str()) != 0) {
            out.push_back(std::move(current));
            current.clear();
        }
    }
    const bool blank = std::all_of(current.begin(), current.end(), [](char c) { return c == ' ' || c == '\n' || c == '\t' || c == '\r'; });
    if (!blank) out.push_back(std::move(current));
    return out;
}

// Runs every statement of `sql` (no parameters), each to completion. With tolerate_duplicate_column, a
// "duplicate column" error skips that statement (DB._migrate does the same).
Status run_statements(Database& db, std::string_view sql, bool tolerate_duplicate_column) {
    if (!tolerate_duplicate_column) return db.script(sql);
    for (const auto& one : split_statements(sql)) {
        auto r = db.execute(one);
        if (!r) {
            if (r.error().code == "duplicate_column") continue;
            if (r.error().code == "invalid" && r.error().message == "empty SQL statement") continue;   // a comment
            return std::unexpected(r.error());
        }
    }
    return {};
}

}   // namespace

std::string_view core_schema_sql() noexcept { return kCoreSchema; }
std::span<const std::span<const std::string_view>> core_migrations() noexcept { return kMigrations; }
std::span<const std::string_view> history_tables() noexcept { return kHistoryTables; }

Status SchemaRegistry::register_schema(std::string owner, std::int64_t version, std::string sql) {
    if (owner.empty()) return fail("invalid", "schema owner missing", 500);
    if (version < 0) return fail("invalid", "schema version must be >= 0", 500);
    if (sql.size() > kMaxScriptBytes) return fail("limit", "schema script too long", 500);
    if (version > 0) {
        if (version != last_version_ + 1)
            return fail("invalid", std::format("schema step {} of {} out of order (next is {})", version, owner, last_version_ + 1), 500);
        last_version_ = version;
    }
    steps_.push_back(Step{std::move(owner), version, std::move(sql), {}});
    return {};
}

Status SchemaRegistry::register_columns(std::string owner, std::vector<ColumnAddition> columns) {
    if (owner.empty()) return fail("invalid", "schema owner missing", 500);
    for (const auto& c : columns) {
        if (!identifier_valid(c.table) || !identifier_valid(c.column) || !column_decl_valid(c.decl))
            return fail("invalid", std::format("invalid column addition {}.{}", c.table, c.column), 500);
    }
    steps_.push_back(Step{std::move(owner), -1, {}, std::move(columns)});
    return {};
}

Result<ApplyReport> SchemaRegistry::apply(Database& db) const {
    auto lock = db.hold();
    ApplyReport report;
    for (const auto& step : steps_) {
        auto tx = db.transaction(Transaction::Kind::immediate);
        if (!tx) return std::unexpected(tx.error());
        if (step.version == 0) {
            if (auto st = run_statements(db, step.sql, false); !st) return std::unexpected(st.error());
            ++report.scripts_run;
        } else if (step.version > 0) {
            // Read inside the write transaction: another process may have applied the step meanwhile.
            auto v = db.user_version();
            if (!v) return std::unexpected(v.error());
            if (*v >= step.version) continue;   // tx rolls back (nothing done)
            if (auto st = run_statements(db, step.sql, true); !st) return std::unexpected(st.error());
            if (auto st = db.set_user_version(step.version); !st) return std::unexpected(st.error());
            report.migrated.push_back(step.version);
        } else {
            for (const auto& c : step.columns) {
                auto added = db.add_column_if_missing(c.table, c.column, c.decl);
                if (!added) return std::unexpected(added.error());
                if (*added) report.columns_added.push_back(std::format("{}.{}", c.table, c.column));
            }
        }
        if (auto st = tx->commit(); !st) return std::unexpected(st.error());
    }
    auto v = db.user_version();
    if (!v) return std::unexpected(v.error());
    report.user_version = *v;
    return report;
}

SchemaRegistry core_registry() {
    SchemaRegistry r;
    (void)r.register_schema("db", 0, std::string(kCoreSchema));
    for (std::size_t i = 0; i < kMigrations.size(); ++i) {
        (void)r.register_schema("db", static_cast<std::int64_t>(i + 1), join_statements(kMigrations[i]));
    }
    return r;
}

Result<ApplyReport> apply_core_schema(Database& db) { return core_registry().apply(db); }

// ------------------------------------------------------------------------------------------------ fingerprint

namespace {
std::string normalise_sql(std::string_view sql) {
    std::string out;
    bool space = false;
    for (char c : sql) {
        if (c == ' ' || c == '\n' || c == '\t' || c == '\r') {
            space = !out.empty();
            continue;
        }
        if (space) out += ' ';
        space = false;
        out += c;
    }
    return out;
}

std::string show(const Value& v) {
    switch (v.type()) {
        case Type::null: return "NULL";
        case Type::integer: return std::format("{}", *v.as_int());
        case Type::real: return std::format("{}", *v.as_double());
        case Type::text: return *v.as_text();
        case Type::blob: return std::format("<blob {}>", v.as_blob()->bytes.size());
    }
    return "?";
}
}   // namespace

Result<std::string> schema_fingerprint(Database& db) {
    auto lock = db.hold();
    auto tables = db.query("SELECT name FROM sqlite_schema WHERE type='table' AND name NOT LIKE 'sqlite\\_%' ESCAPE '\\' ORDER BY name");
    if (!tables) return std::unexpected(tables.error());
    std::string out;
    for (const auto& t : *tables) {
        const std::string name(t.text_or("name", ""));
        out += std::format("table {}\n", name);
        auto cols = db.query("SELECT cid, name, type, \"notnull\", dflt_value, pk, hidden FROM pragma_table_xinfo(?) ORDER BY cid",
                             {Value(name)});
        if (!cols) return std::unexpected(cols.error());
        for (const auto& c : *cols) {
            out += std::format("  column {} {} type={} notnull={} default={} pk={} hidden={}\n", c.int_or("cid", -1),
                               c.text_or("name", ""), c.text_or("type", ""), c.int_or("notnull", 0), show(c["dflt_value"]),
                               c.int_or("pk", 0), c.int_or("hidden", 0));
        }
        auto idx = db.query("SELECT name, \"unique\", origin, partial FROM pragma_index_list(?) ORDER BY name", {Value(name)});
        if (!idx) return std::unexpected(idx.error());
        for (const auto& i : *idx) {
            const std::string iname(i.text_or("name", ""));
            auto keys = db.query("SELECT name, \"desc\", coll FROM pragma_index_xinfo(?) WHERE key=1 ORDER BY seqno", {Value(iname)});
            if (!keys) return std::unexpected(keys.error());
            std::string k;
            for (const auto& key : *keys) {
                if (!k.empty()) k += ',';
                k += std::format("{}{}:{}", key.is_null("name") ? std::string_view("<expr>") : key.text_or("name", ""),
                                 key.int_or("desc", 0) != 0 ? " DESC" : "", key.text_or("coll", ""));
            }
            // Auto-indexes are named after their table position (sqlite_autoindex_<table>_N): stable for equal DDL.
            std::string where;
            if (i.int_or("partial", 0) != 0) {
                auto sql = db.one("SELECT sql FROM sqlite_schema WHERE type='index' AND name=?", {Value(iname)});
                if (!sql) return std::unexpected(sql.error());
                if (*sql) where = normalise_sql((*sql)->text_or("sql", ""));
            }
            out += std::format("  index {} unique={} origin={} partial={} keys={}{}{}\n", iname, i.int_or("unique", 0),
                               i.text_or("origin", ""), i.int_or("partial", 0), k, where.empty() ? "" : " sql=", where);
        }
        auto trig = db.query("SELECT name, sql FROM sqlite_schema WHERE type='trigger' AND tbl_name=? ORDER BY name", {Value(name)});
        if (!trig) return std::unexpected(trig.error());
        for (const auto& tr : *trig) {
            out += std::format("  trigger {} sql={}\n", tr.text_or("name", ""), normalise_sql(tr.text_or("sql", "")));
        }
    }
    auto views = db.query("SELECT name, sql FROM sqlite_schema WHERE type='view' ORDER BY name");
    if (!views) return std::unexpected(views.error());
    for (const auto& v : *views) out += std::format("view {} sql={}\n", v.text_or("name", ""), normalise_sql(v.text_or("sql", "")));
    return out;
}

std::string fingerprint_table_block(std::string_view fp, std::string_view table) {
    const std::string head = std::format("table {}\n", table);
    std::size_t pos = 0;
    if (!fp.starts_with(head)) {
        const auto at = fp.find("\n" + head);
        if (at == std::string_view::npos) return {};
        pos = at + 1;
    }
    std::size_t end = fp.find("\ntable ", pos);
    const std::size_t view = fp.find("\nview ", pos);
    end = std::min(end, view);
    return std::string(fp.substr(pos, end == std::string_view::npos ? std::string_view::npos : end + 1 - pos));
}

std::string fingerprint_digest(std::string_view fp) {
    std::uint64_t h = 0xcbf29ce484222325ull;
    for (char c : fp) {
        h ^= static_cast<unsigned char>(c);
        h *= 0x100000001b3ull;
    }
    return std::format("{:016x}", h);
}

}   // namespace astrala::db
