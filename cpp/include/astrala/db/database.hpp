// SQLite access of the Astrala core (astrala::db). Port of the `svc.db` object of astrala/db.py (class DB).
//
// Thread model (same as Python): ONE connection per Database, guarded by one recursive mutex (Python: RLock).
// Every call takes the mutex for its duration; a Cursor and a Transaction hold it for their whole lifetime, so
// other threads wait while one is open (keep them short; never hold one across a network wait). Because there is
// one connection, a write is visible to the next read from any thread (read-your-writes), and a streaming run that
// writes while requests read is serialised statement by statement exactly as in Python. Other processes (the
// Python app during the transition, a backup tool) share the file through WAL and the 5 s busy timeout.
//
// All SQL is parameterised: no function here formats a value into SQL text. Dynamic identifiers go through
// identifier.hpp. execute()/query()/one()/cursor() accept exactly ONE statement (Python's sqlite3 refuses more);
// script() runs several but takes no parameters.
//
// Errors (Error::code): "busy" (locked by another connection after the timeout; status 503), "constraint"
// (UNIQUE/NOT NULL/CHECK/FOREIGN KEY; Python IntegrityError; 409), "corrupt" (not a database / malformed), "io",
// "readonly", "full", "invalid" (misuse: wrong number of parameters, more than one statement, empty SQL, bad
// identifier), "limit" (a value or SQL text above the limits below), "db" (any other SQLite error, e.g. a syntax
// error or "no such table"; Python OperationalError), "duplicate_column" (ALTER TABLE ... ADD COLUMN of a column
// that exists; Python sees an OperationalError whose text DB._migrate matches). Messages are SQLite's (no file paths).
#pragma once

#include <sqlite3.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/result.hpp"
#include "astrala/db/value.hpp"

namespace astrala::db {

inline constexpr int kBusyTimeoutMs = 5000;                    // Python: PRAGMA busy_timeout=5000
inline constexpr std::size_t kStatementCacheSize = 128;        // Python sqlite3 default cached_statements=128
inline constexpr std::size_t kMaxSqlBytes = 1024 * 1024;       // one statement's SQL text
inline constexpr std::size_t kMaxScriptBytes = 8 * 1024 * 1024; // script() text
inline constexpr std::size_t kMaxValueBytes = 1'000'000'000;   // one bound TEXT/BLOB (Python's SQLite MAX_LENGTH)

// What execute() reports, as Python's cursor does.
struct ExecResult {
    std::int64_t rowcount = -1;    // rows changed by an INSERT/UPDATE/DELETE/REPLACE statement; -1 for anything else
    std::int64_t lastrowid = 0;    // sqlite3_last_insert_rowid() of the connection after the statement
};

struct OpenOptions {
    bool read_only = false;        // writes refused: SQLITE_OPEN_READONLY, or for a WAL file without its -shm (which a
                                   // read-only connection cannot create) read-write without CREATE + PRAGMA query_only=ON.
                                   // No PRAGMA that writes (journal_mode, auto_vacuum) is issued.
    bool create = true;            // create the file (and its parent folders, as Python does) if missing
    bool app_pragmas = true;       // the PRAGMAs of astrala/db.py (WAL, synchronous=NORMAL, cache, mmap, foreign keys)
    int busy_timeout_ms = kBusyTimeoutMs;
    std::size_t statement_cache = kStatementCacheSize;
};

// Prepared statement: a move-only owner of one sqlite3_stmt. Not thread-safe on its own: Database only uses it under
// its mutex, and application code reaches it only through a Cursor (which holds that mutex).
class Statement {
public:
    Statement() = default;
    // Compiles exactly one statement. Errors: "invalid" for empty SQL or a second statement after the first.
    [[nodiscard]] static Result<Statement> prepare(sqlite3* db, std::string_view sql, bool persistent);

    [[nodiscard]] bool valid() const noexcept { return stmt_ != nullptr; }
    [[nodiscard]] int param_count() const noexcept;
    [[nodiscard]] bool readonly() const noexcept;
    [[nodiscard]] bool is_dml() const noexcept { return dml_; }   // Python's rule: starts with INSERT/UPDATE/DELETE/REPLACE

    // Binds one value at a 1-based index / by name (with its ':', '@' or '$'). Errors: "invalid", "limit".
    [[nodiscard]] Status bind(int index, const Value& value);
    [[nodiscard]] Status bind(std::string_view name, const Value& value);
    // Binds all parameters; the count must equal the statement's parameter count (Python: "Incorrect number of
    // bindings supplied"). Named: every name must exist and every parameter must be given.
    [[nodiscard]] Status bind_all(std::span<const Value> params);
    [[nodiscard]] Status bind_all(const NamedParams& params);

    // Advances: true = a row is available, false = done.
    [[nodiscard]] Result<bool> step();
    [[nodiscard]] int column_count() const noexcept;
    [[nodiscard]] std::string column_name(int index) const;
    [[nodiscard]] Value column(int index) const;                  // current row; NULL when out of range
    [[nodiscard]] Row row();                                       // current row with the column names
    // Ready for a new execution: sqlite3_reset + clear bindings.
    void reset() noexcept;

private:
    struct Finalize {
        void operator()(sqlite3_stmt* s) const noexcept { sqlite3_finalize(s); }
    };
    std::unique_ptr<sqlite3_stmt, Finalize> stmt_;
    std::shared_ptr<const std::vector<std::string>> names_;
    bool dml_ = false;
    friend class Database;
};

class Database;
namespace detail { struct Connection; }

// A statement being executed, holding the database mutex until destroyed. Rows are produced one by one.
// Must not outlive its Database.
class Cursor {
public:
    Cursor(Cursor&&) noexcept;
    Cursor& operator=(Cursor&&) noexcept;
    Cursor(const Cursor&) = delete;
    Cursor& operator=(const Cursor&) = delete;
    ~Cursor();

    [[nodiscard]] Status bind(int index, const Value& value);
    [[nodiscard]] Status bind(std::string_view name, const Value& value);
    [[nodiscard]] Status bind_all(std::span<const Value> params);
    [[nodiscard]] Status bind_all(const NamedParams& params);
    // The next row, or nullopt when the statement is done.
    [[nodiscard]] Result<std::optional<Row>> next();
    // Steps without building a Row (true = row available; read it with statement()).
    [[nodiscard]] Result<bool> step();
    // The current row's columns (valid after step() returned true).
    [[nodiscard]] Statement& statement() noexcept { return stmt_; }
    // Ready to run again with new bindings.
    void reset() noexcept;

private:
    friend class Database;
    Cursor(detail::Connection& c, std::unique_lock<std::recursive_mutex> lock, std::string sql, Statement stmt) noexcept;
    detail::Connection* conn_ = nullptr;   // non-owning
    std::unique_lock<std::recursive_mutex> lock_;
    std::string sql_;
    Statement stmt_;
};

// A transaction (or, when one is already open on the connection, a SAVEPOINT). Holds the database mutex until
// destroyed; rolls back on destruction unless commit() succeeded. Must not outlive its Database.
class Transaction {
public:
    enum class Kind { deferred, immediate, exclusive };
    Transaction(Transaction&&) noexcept;
    Transaction& operator=(Transaction&&) = delete;
    Transaction(const Transaction&) = delete;
    Transaction& operator=(const Transaction&) = delete;
    ~Transaction();

    [[nodiscard]] Status commit();
    [[nodiscard]] Status rollback();
    [[nodiscard]] bool active() const noexcept { return active_; }
    [[nodiscard]] bool is_savepoint() const noexcept { return savepoint_ != 0; }

private:
    friend class Database;
    Transaction(detail::Connection& c, std::unique_lock<std::recursive_mutex> lock, std::uint64_t savepoint) noexcept;
    detail::Connection* conn_ = nullptr;   // non-owning
    std::unique_lock<std::recursive_mutex> lock_;
    std::uint64_t savepoint_ = 0;          // 0 = outermost BEGIN
    bool active_ = false;
};

class Database {
public:
    Database(Database&&) noexcept;
    Database& operator=(Database&&) noexcept;
    Database(const Database&) = delete;
    Database& operator=(const Database&) = delete;
    ~Database();

    // Opens (and with options.create, creates with mode 0600) the file and applies the connection settings:
    // defensive mode, trusted_schema=OFF, extension loading off, recursive_triggers=OFF, busy timeout, and with
    // app_pragmas the PRAGMAs of astrala/db.py. Reads the schema once so that a corrupt or foreign file fails here
    // ("corrupt") instead of at the first query. ":memory:" opens a private in-memory database.
    [[nodiscard]] static Result<Database> open(const std::filesystem::path& path, const OpenOptions& options = {});

    // ---- the svc.db operations (astrala/db.py)
    // One statement; rows it returns are discarded. Python: DB.execute(sql, args) -> cursor (rowcount, lastrowid).
    [[nodiscard]] Result<ExecResult> execute(std::string_view sql, std::span<const Value> params = {});
    [[nodiscard]] Result<ExecResult> execute(std::string_view sql, const NamedParams& params);
    [[nodiscard]] Result<ExecResult> execute(std::string_view sql, std::initializer_list<Value> params);
    // The same statement once per parameter set, all in one transaction (a savepoint when one is open).
    [[nodiscard]] Result<std::int64_t> executemany(std::string_view sql, std::span<const Params> rows);
    // Several statements without parameters (feature modules' CREATE ... IF NOT EXISTS). Python: DB.script
    // (executescript). Stops at the first error; statements before it stay. Unlike executescript it does NOT
    // COMMIT an open transaction first: inside a Transaction the statements become part of it (the Python app never
    // calls script() inside a transaction, and SchemaRegistry::apply relies on this to make each step atomic).
    [[nodiscard]] Status script(std::string_view sql);
    // All rows. Python: DB.query -> list[dict].
    [[nodiscard]] Result<std::vector<Row>> query(std::string_view sql, std::span<const Value> params = {});
    [[nodiscard]] Result<std::vector<Row>> query(std::string_view sql, std::initializer_list<Value> params);
    [[nodiscard]] Result<std::vector<Row>> query(std::string_view sql, const NamedParams& params);
    // The first row or nullopt (no rows is not an error). Python: DB.one. A writing statement runs to completion.
    [[nodiscard]] Result<std::optional<Row>> one(std::string_view sql, std::span<const Value> params = {});
    [[nodiscard]] Result<std::optional<Row>> one(std::string_view sql, std::initializer_list<Value> params);
    // INSERT INTO table (columns...) VALUES (?...); returns lastrowid. Table and column names are validated
    // identifiers (identifier.hpp) and quoted; an empty row is "invalid" (Python: SQL syntax error).
    [[nodiscard]] Result<std::int64_t> insert(std::string_view table, const NamedParams& row);
    // kv table (created by migration 1). The raw JSON text of a key, or nullopt. Decoding: json.hpp kv_get().
    [[nodiscard]] Result<std::optional<std::string>> kv_get_text(std::string_view key);
    // Stores raw JSON text under a key with updated = now (upsert, as Python's kv_set).
    [[nodiscard]] Status kv_set_text(std::string_view key, std::string_view json_text);

    // ---- lower level
    // A bound cursor over one statement (holds the mutex until destroyed).
    [[nodiscard]] Result<Cursor> cursor(std::string_view sql, std::span<const Value> params = {});
    [[nodiscard]] Result<Cursor> cursor(std::string_view sql, const NamedParams& params);
    [[nodiscard]] Result<Cursor> cursor(std::string_view sql, std::initializer_list<Value> params);
    // An unbound cursor (bind with Cursor::bind*).
    [[nodiscard]] Result<Cursor> prepare(std::string_view sql);
    // BEGIN [IMMEDIATE|EXCLUSIVE], or a SAVEPOINT when a transaction is already open on this connection.
    [[nodiscard]] Result<Transaction> transaction(Transaction::Kind kind = Transaction::Kind::immediate);
    // Holds the mutex across several calls (Python: `with db._lock:`).
    [[nodiscard]] std::unique_lock<std::recursive_mutex> hold();

    // PRAGMA user_version (the migration counter of astrala/db.py).
    [[nodiscard]] Result<std::int64_t> user_version();
    // Sets PRAGMA user_version; 0..INT32_MAX ("invalid" otherwise). Usually only SchemaRegistry::apply calls this.
    [[nodiscard]] Status set_user_version(std::int64_t version);
    [[nodiscard]] Result<bool> table_exists(std::string_view table);
    // Column names of a table in order (pragma_table_info with a bound name); empty if no such table.
    [[nodiscard]] Result<std::vector<std::string>> columns(std::string_view table);
    // ALTER TABLE ... ADD COLUMN when the column is missing (auth/schema.py ADDED_COLUMNS, vault, triggers,
    // videogen do this). Table/column are validated identifiers; `decl` must pass column_decl_valid().
    // Returns true when the column was added.
    [[nodiscard]] Result<bool> add_column_if_missing(std::string_view table, std::string_view column, std::string_view decl);
    // PRAGMA wal_checkpoint(TRUNCATE).
    [[nodiscard]] Status checkpoint();

    [[nodiscard]] bool in_transaction() noexcept;
    [[nodiscard]] const std::filesystem::path& path() const noexcept;
    [[nodiscard]] bool read_only() const noexcept;
    // Finalizes cached statements and closes the connection (idempotent; also done by the destructor).
    void close() noexcept;
    [[nodiscard]] bool is_open() const noexcept;
    // The raw handle for the backup API and tests (use under hold()).
    [[nodiscard]] sqlite3* handle() noexcept;
    // Statements currently held by the cache (for tests).
    [[nodiscard]] std::size_t cached_statements() noexcept;

private:
    Database() = default;
    [[nodiscard]] static Result<Database> open_impl(const std::filesystem::path& path, const OpenOptions& options, bool query_only);
    std::unique_ptr<detail::Connection> conn_;
};

// Seconds since the epoch as a double (Python time.time()).
[[nodiscard]] double unix_now() noexcept;

// Maps an SQLite result code (+ message) to an Error as described at the top of this file.
[[nodiscard]] Error sqlite_error(int code, std::string_view message);

}   // namespace astrala::db
