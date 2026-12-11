// SQLite connection, statements, cursors, transactions. Python reference: astrala/db.py (class DB: __init__ PRAGMAs,
// execute, executemany, script, query, one, insert, kv_get/kv_set, the RLock), CPython's sqlite3 cursor semantics
// (rowcount for DML only, lastrowid, one statement per execute, binding count check).
#include "astrala/db/database.hpp"

#if ASTRALA_WINDOWS
#include "private_file_windows.hpp"
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <chrono>
#include <cmath>
#include <format>
#include <limits>
#include <system_error>
#include <unordered_map>
#include <utility>

#include "astrala/db/identifier.hpp"

namespace astrala::db {

// ------------------------------------------------------------------------------------------------ errors

Error sqlite_error(int code, std::string_view message) {
    const int primary = code & 0xFF;
    std::string msg(message.empty() ? std::string_view(sqlite3_errstr(code)) : message);
    switch (primary) {
        case SQLITE_BUSY:
        case SQLITE_LOCKED: return Error{"busy", std::move(msg), 503};
        case SQLITE_CONSTRAINT: return Error{"constraint", std::move(msg), 409};
        case SQLITE_CORRUPT:
        case SQLITE_NOTADB: return Error{"corrupt", std::move(msg), 500};
        case SQLITE_IOERR:
        case SQLITE_CANTOPEN:
        case SQLITE_PERM: return Error{"io", std::move(msg), 500};
        case SQLITE_READONLY: return Error{"readonly", std::move(msg), 500};
        case SQLITE_FULL: return Error{"full", std::move(msg), 507};
        case SQLITE_TOOBIG: return Error{"limit", std::move(msg), 413};
        case SQLITE_RANGE:
        case SQLITE_MISUSE: return Error{"invalid", std::move(msg), 500};
        case SQLITE_ERROR:
            // ALTER TABLE ... ADD COLUMN of a column that exists: its own code so callers (migrations, "add if
            // missing") never match messages themselves.
            if (msg.starts_with("duplicate column name")) return Error{"duplicate_column", std::move(msg), 500};
            return Error{"db", std::move(msg), 500};
        default: return Error{"db", std::move(msg), 500};
    }
}

namespace {

std::unexpected<Error> db_fail(sqlite3* db, int rc) {
    // sqlite3_errmsg is only meaningful for the most recent call on this connection, which is the caller's.
    const char* m = db != nullptr ? sqlite3_errmsg(db) : nullptr;
    return std::unexpected(sqlite_error(rc, m != nullptr ? std::string_view(m) : std::string_view()));
}

// Skips whitespace and SQL comments (Python's sqlite3 lexer for is_dml does the same).
std::string_view skip_space_and_comments(std::string_view s) noexcept {
    for (;;) {
        std::size_t i = 0;
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r' || s[i] == '\f')) ++i;
        s.remove_prefix(i);
        if (s.starts_with("--")) {
            const auto nl = s.find('\n');
            s = nl == std::string_view::npos ? std::string_view() : s.substr(nl + 1);
        } else if (s.starts_with("/*")) {
            const auto end = s.find("*/", 2);
            s = end == std::string_view::npos ? std::string_view() : s.substr(end + 2);
        } else {
            return s;
        }
    }
}

bool starts_with_keyword(std::string_view s, std::string_view kw) noexcept {
    if (s.size() < kw.size()) return false;
    for (std::size_t i = 0; i < kw.size(); ++i) {
        char c = s[i];
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
        if (c != kw[i]) return false;
    }
    return true;
}

bool sql_is_dml(std::string_view sql) noexcept {
    const auto s = skip_space_and_comments(sql);
    return starts_with_keyword(s, "INSERT") || starts_with_keyword(s, "UPDATE") || starts_with_keyword(s, "DELETE") ||
           starts_with_keyword(s, "REPLACE");
}

}   // namespace

double unix_now() noexcept {
    const auto d = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration<double>(d).count();
}

// ------------------------------------------------------------------------------------------------ Statement

Result<Statement> Statement::prepare(sqlite3* db, std::string_view sql, bool persistent) {
    if (sql.size() > kMaxSqlBytes) return fail("limit", "SQL text too long", 413);
    if (skip_space_and_comments(sql).empty()) return fail("invalid", "empty SQL statement", 500);
    sqlite3_stmt* raw = nullptr;
    const char* tail = nullptr;
    const unsigned flags = persistent ? SQLITE_PREPARE_PERSISTENT : 0u;
    const int rc = sqlite3_prepare_v3(db, sql.data(), static_cast<int>(sql.size()), flags, &raw, &tail);
    Statement st;
    st.stmt_.reset(raw);
    if (rc != SQLITE_OK) return db_fail(db, rc);
    if (raw == nullptr) return fail("invalid", "empty SQL statement", 500);
    // Anything after the first statement other than whitespace / comments / ';' is a second statement.
    if (tail != nullptr) {
        // `tail` points into `sql` (documented C API contract); convert it to an offset without pointer arithmetic
        // on untrusted lengths.
        const auto used = static_cast<std::size_t>(tail - sql.data());
        std::string_view rest = used <= sql.size() ? sql.substr(used) : std::string_view();
        for (;;) {
            rest = skip_space_and_comments(rest);
            if (rest.starts_with(";")) {
                rest.remove_prefix(1);
                continue;
            }
            break;
        }
        if (!rest.empty()) return fail("invalid", "You can only execute one statement at a time.", 500);
    }
    st.dml_ = sql_is_dml(sql);
    const int n = sqlite3_column_count(raw);
    std::vector<std::string> names;
    names.reserve(static_cast<std::size_t>(n));
    for (int i = 0; i < n; ++i) {
        const char* name = sqlite3_column_name(raw, i);
        names.emplace_back(name != nullptr ? std::string_view(name) : std::string_view());
    }
    st.names_ = std::make_shared<const std::vector<std::string>>(std::move(names));
    return st;
}

int Statement::param_count() const noexcept { return stmt_ ? sqlite3_bind_parameter_count(stmt_.get()) : 0; }

bool Statement::readonly() const noexcept { return stmt_ && sqlite3_stmt_readonly(stmt_.get()) != 0; }

Status Statement::bind(int index, const Value& value) {
    if (!stmt_) return fail("invalid", "statement not prepared", 500);
    if (index < 1 || index > param_count()) return fail("invalid", std::format("no parameter number {}", index), 500);
    sqlite3_stmt* s = stmt_.get();
    int rc = SQLITE_OK;
    switch (value.type()) {
        case Type::null: rc = sqlite3_bind_null(s, index); break;
        case Type::integer: rc = sqlite3_bind_int64(s, index, *value.as_int()); break;
        case Type::real: rc = sqlite3_bind_double(s, index, *value.as_double()); break;
        case Type::text: {
            const std::string& t = *value.as_text();
            if (t.size() > kMaxValueBytes) return fail("limit", "text value too long", 413);
            rc = sqlite3_bind_text64(s, index, t.data(), static_cast<sqlite3_uint64>(t.size()), SQLITE_TRANSIENT, SQLITE_UTF8);
            break;
        }
        case Type::blob: {
            const auto& b = value.as_blob()->bytes;
            if (b.size() > kMaxValueBytes) return fail("limit", "blob value too long", 413);
            // An empty blob must stay a zero-length BLOB, not NULL: sqlite3_bind_zeroblob does that.
            rc = b.empty() ? sqlite3_bind_zeroblob(s, index, 0)
                           : sqlite3_bind_blob64(s, index, b.data(), static_cast<sqlite3_uint64>(b.size()), SQLITE_TRANSIENT);
            break;
        }
    }
    if (rc != SQLITE_OK) return db_fail(sqlite3_db_handle(s), rc);
    return {};
}

Status Statement::bind(std::string_view name, const Value& value) {
    if (!stmt_) return fail("invalid", "statement not prepared", 500);
    if (name.size() > kMaxSqlBytes) return fail("invalid", "parameter name too long", 500);
    const std::string z(name);
    const int index = sqlite3_bind_parameter_index(stmt_.get(), z.c_str());
    if (index <= 0) return fail("invalid", std::format("no parameter named {}", name), 500);
    return bind(index, value);
}

Status Statement::bind_all(std::span<const Value> params) {
    const int n = param_count();
    if (!std::cmp_equal(params.size(), n))
        return fail("invalid", std::format("Incorrect number of bindings supplied. The current statement uses {}, and there are {} supplied.",
                                           n, params.size()), 500);
    for (int i = 0; i < n; ++i) {
        if (auto st = bind(i + 1, params[static_cast<std::size_t>(i)]); !st) return st;
    }
    return {};
}

Status Statement::bind_all(const NamedParams& params) {
    const int n = param_count();
    std::vector<bool> seen(static_cast<std::size_t>(n), false);
    for (const auto& [name, value] : params) {
        if (auto st = bind(name, value); !st) return st;
        const int index = sqlite3_bind_parameter_index(stmt_.get(), name.c_str());
        seen[static_cast<std::size_t>(index - 1)] = true;
    }
    for (int i = 0; i < n; ++i) {
        if (!seen[static_cast<std::size_t>(i)]) {
            const char* pn = sqlite3_bind_parameter_name(stmt_.get(), i + 1);
            return fail("invalid", std::format("You did not supply a value for binding parameter {}.",
                                               pn != nullptr ? std::string_view(pn) : std::string_view("?")), 500);
        }
    }
    return {};
}

Result<bool> Statement::step() {
    if (!stmt_) return fail("invalid", "statement not prepared", 500);
    const int rc = sqlite3_step(stmt_.get());
    if (rc == SQLITE_ROW) return true;
    if (rc == SQLITE_DONE) return false;
    // With SQLITE_OMIT_AUTORESET (Apple's build) the statement must be reset before reuse; reset() does that, and
    // the error of the step is reported by sqlite3_errmsg of the connection.
    return db_fail(sqlite3_db_handle(stmt_.get()), rc);
}

int Statement::column_count() const noexcept { return stmt_ ? sqlite3_data_count(stmt_.get()) : 0; }

std::string Statement::column_name(int index) const {
    if (!names_ || index < 0 || std::cmp_greater_equal(index, names_->size())) return {};
    return (*names_)[static_cast<std::size_t>(index)];
}

Value Statement::column(int index) const {
    if (!stmt_ || index < 0 || index >= sqlite3_data_count(stmt_.get())) return Value();
    sqlite3_stmt* s = stmt_.get();
    switch (sqlite3_column_type(s, index)) {
        case SQLITE_INTEGER: return Value(static_cast<long long>(sqlite3_column_int64(s, index)));
        case SQLITE_FLOAT: return Value(sqlite3_column_double(s, index));
        case SQLITE_TEXT: {
            const unsigned char* p = sqlite3_column_text(s, index);
            const int n = sqlite3_column_bytes(s, index);
            if (p == nullptr || n <= 0) return Value(std::string());
            // Documented C API boundary: SQLite returns unsigned char text of n bytes.
            return Value(std::string(reinterpret_cast<const char*>(p), static_cast<std::size_t>(n)));
        }
        case SQLITE_BLOB: {
            const void* p = sqlite3_column_blob(s, index);
            const int n = sqlite3_column_bytes(s, index);
            if (p == nullptr || n <= 0) return Value(Blob{});
            const std::span<const std::uint8_t> bytes(static_cast<const std::uint8_t*>(p), static_cast<std::size_t>(n));
            return Value::blob(bytes);
        }
        default: return Value();
    }
}

Row Statement::row() {
    const int n = column_count();
    std::vector<Value> values;
    values.reserve(static_cast<std::size_t>(n < 0 ? 0 : n));
    for (int i = 0; i < n; ++i) values.push_back(column(i));
    return Row(names_, std::move(values));
}

void Statement::reset() noexcept {
    if (stmt_) {
        sqlite3_reset(stmt_.get());
        sqlite3_clear_bindings(stmt_.get());
    }
}

// ------------------------------------------------------------------------------------------------ Connection

namespace detail {

struct CloseDb {
    void operator()(sqlite3* db) const noexcept { sqlite3_close_v2(db); }
};

// The state behind one Database. Invariant: `db`, `cache`, `tick` and `savepoints` are only touched while `mutex` is
// held by the calling thread; statements in `cache` are reset and unbound.
struct Connection {
    std::recursive_mutex mutex;
    std::unique_ptr<sqlite3, CloseDb> db;
    std::filesystem::path path;
    bool read_only = false;
    std::size_t cache_limit = kStatementCacheSize;
    struct Entry {
        std::vector<Statement> free;
        std::uint64_t used = 0;
    };
    std::unordered_map<std::string, Entry> cache;
    std::size_t cached = 0;
    std::uint64_t tick = 0;
    std::uint64_t savepoints = 0;   // counter for unique savepoint names

    Result<Statement> take(std::string_view sql) {
        if (!db) return fail("invalid", "database is closed", 500);
        ++tick;
        if (auto it = cache.find(std::string(sql)); it != cache.end() && !it->second.free.empty()) {
            Statement s = std::move(it->second.free.back());
            it->second.free.pop_back();
            it->second.used = tick;
            --cached;
            return s;
        }
        return Statement::prepare(db.get(), sql, cache_limit > 0);
    }

    void give_back(std::string sql, Statement s) noexcept {
        if (!s.valid()) return;
        s.reset();
        if (cache_limit == 0 || !db) return;   // finalized by s's destructor
        try {
            if (cached >= cache_limit) evict_one();
            auto& e = cache[std::move(sql)];
            e.free.push_back(std::move(s));
            e.used = tick;
            ++cached;
        } catch (...) {
            // Out of memory while caching: the statement is simply finalized.
        }
    }

    void evict_one() noexcept {
        auto victim = cache.end();
        for (auto it = cache.begin(); it != cache.end(); ++it) {
            if (victim == cache.end() || it->second.used < victim->second.used) victim = it;
        }
        if (victim != cache.end()) {
            cached -= victim->second.free.size();
            cache.erase(victim);
        }
    }

    void clear_cache() noexcept {
        cache.clear();
        cached = 0;
    }

    // Runs a statement to completion (internal SQL without parameters: BEGIN/COMMIT/SAVEPOINT/PRAGMA).
    Status exec_simple(std::string_view sql) {
        auto st = Statement::prepare(db.get(), sql, false);
        if (!st) return std::unexpected(st.error());
        for (;;) {
            auto r = st->step();
            if (!r) return std::unexpected(r.error());
            if (!*r) break;
        }
        return {};
    }
};

}   // namespace detail

// ------------------------------------------------------------------------------------------------ Cursor

Cursor::Cursor(detail::Connection& c, std::unique_lock<std::recursive_mutex> lock, std::string sql, Statement stmt) noexcept
    : conn_(&c), lock_(std::move(lock)), sql_(std::move(sql)), stmt_(std::move(stmt)) {}

Cursor::Cursor(Cursor&& o) noexcept
    : conn_(std::exchange(o.conn_, nullptr)), lock_(std::move(o.lock_)), sql_(std::move(o.sql_)), stmt_(std::move(o.stmt_)) {}

Cursor& Cursor::operator=(Cursor&& o) noexcept {
    if (this != &o) {
        if (conn_ != nullptr) conn_->give_back(std::move(sql_), std::move(stmt_));
        conn_ = std::exchange(o.conn_, nullptr);
        lock_ = std::move(o.lock_);
        sql_ = std::move(o.sql_);
        stmt_ = std::move(o.stmt_);
    }
    return *this;
}

Cursor::~Cursor() {
    if (conn_ != nullptr) conn_->give_back(std::move(sql_), std::move(stmt_));
}

Status Cursor::bind(int index, const Value& value) { return stmt_.bind(index, value); }
Status Cursor::bind(std::string_view name, const Value& value) { return stmt_.bind(name, value); }
Status Cursor::bind_all(std::span<const Value> params) { return stmt_.bind_all(params); }
Status Cursor::bind_all(const NamedParams& params) { return stmt_.bind_all(params); }
Result<bool> Cursor::step() { return stmt_.step(); }
void Cursor::reset() noexcept { stmt_.reset(); }

Result<std::optional<Row>> Cursor::next() {
    auto r = stmt_.step();
    if (!r) return std::unexpected(r.error());
    if (!*r) return std::optional<Row>();
    return std::optional<Row>(stmt_.row());
}

// ------------------------------------------------------------------------------------------------ Transaction

Transaction::Transaction(detail::Connection& c, std::unique_lock<std::recursive_mutex> lock, std::uint64_t savepoint) noexcept
    : conn_(&c), lock_(std::move(lock)), savepoint_(savepoint), active_(true) {}

Transaction::Transaction(Transaction&& o) noexcept
    : conn_(std::exchange(o.conn_, nullptr)), lock_(std::move(o.lock_)), savepoint_(o.savepoint_),
      active_(std::exchange(o.active_, false)) {}

Transaction::~Transaction() {
    if (active_) (void)rollback();
}

Status Transaction::commit() {
    if (!active_ || conn_ == nullptr) return fail("invalid", "transaction is not active", 500);
    Status st = savepoint_ == 0 ? conn_->exec_simple("COMMIT") : conn_->exec_simple(std::format("RELEASE sp_astrala_{}", savepoint_));
    if (st) active_ = false;
    return st;
}

Status Transaction::rollback() {
    if (!active_ || conn_ == nullptr) return fail("invalid", "transaction is not active", 500);
    active_ = false;
    if (!conn_->db) return {};
    if (savepoint_ == 0) {
        // SQLite may already have rolled back on its own (e.g. after SQLITE_FULL); then there is nothing to undo.
        if (sqlite3_get_autocommit(conn_->db.get()) != 0) return {};
        return conn_->exec_simple("ROLLBACK");
    }
    if (sqlite3_get_autocommit(conn_->db.get()) != 0) return {};
    auto st = conn_->exec_simple(std::format("ROLLBACK TO sp_astrala_{}", savepoint_));
    auto rel = conn_->exec_simple(std::format("RELEASE sp_astrala_{}", savepoint_));
    if (!st) return st;
    return rel;
}

// ------------------------------------------------------------------------------------------------ Database

Database::Database(Database&&) noexcept = default;
Database& Database::operator=(Database&& o) noexcept {
    if (this != &o) {
        close();
        conn_ = std::move(o.conn_);
    }
    return *this;
}
Database::~Database() { close(); }

namespace {

// Creates the file with mode 0600 if it does not exist (O_EXCL: never re-mode or follow an existing file).
Status create_private_file(const std::filesystem::path& p) {
    std::error_code ec;
    if (std::filesystem::exists(p, ec)) return {};
    if (p.has_parent_path()) {
        std::filesystem::create_directories(p.parent_path(), ec);
        if (ec) return fail("io", "cannot create the database folder", 500);
    }
#if ASTRALA_WINDOWS
    // CREATE_NEW with the owner-only DACL; an existing name (even a reparse point) is left alone, as O_EXCL does.
    winpriv::Handle h(winpriv::open_private(p, winpriv::Open::kCreateNew));
    if (!h.valid()) {
        const DWORD e = ::GetLastError();
        if (e == ERROR_FILE_EXISTS || e == ERROR_ALREADY_EXISTS) return {};
        return fail("io", "cannot create the database file", 500);
    }
    return {};
#else
    const int fd = ::open(p.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        if (errno == EEXIST) return {};
        return fail("io", "cannot create the database file", 500);
    }
    ::fchmod(fd, 0600);   // whatever the umask
    ::close(fd);
    return {};
#endif
}

}   // namespace

Result<Database> Database::open(const std::filesystem::path& path, const OpenOptions& options) {
    auto d = open_impl(path, options, false);
    if (!d && options.read_only && d.error().code == "io" && path != ":memory:") {
        // A WAL file whose -shm/-wal do not exist cannot be opened with SQLITE_OPEN_READONLY (the connection may
        // not create them). Open it read-write without CREATE and refuse writes with PRAGMA query_only.
        std::error_code ec;
        if (std::filesystem::is_regular_file(path, ec)) return open_impl(path, options, true);
    }
    return d;
}

Result<Database> Database::open_impl(const std::filesystem::path& path, const OpenOptions& options, bool query_only) {
    const bool memory = path == ":memory:";
    if (!memory && !options.read_only && options.create) {
        if (auto st = create_private_file(path); !st) return std::unexpected(st.error());
    }
    int flags = SQLITE_OPEN_FULLMUTEX | SQLITE_OPEN_EXRESCODE | SQLITE_OPEN_PRIVATECACHE;
    if (options.read_only && !query_only) {
        flags |= SQLITE_OPEN_READONLY;
    } else if (options.read_only) {
        flags |= SQLITE_OPEN_READWRITE;
    } else {
        flags |= SQLITE_OPEN_READWRITE;
        if (options.create) flags |= SQLITE_OPEN_CREATE;
    }
    sqlite3* raw = nullptr;
#if ASTRALA_WINDOWS
    // SQLite takes UTF-8 file names; path.string() would be the ANSI code page on Windows.
    const auto u8 = path.u8string();
    const std::string name = memory ? std::string(":memory:") : std::string(u8.begin(), u8.end());
#else
    const std::string name = memory ? std::string(":memory:") : path.string();
#endif
    const int rc = sqlite3_open_v2(name.c_str(), &raw, flags, nullptr);
    auto conn = std::make_unique<detail::Connection>();
    conn->db.reset(raw);
    conn->path = path;
    conn->read_only = options.read_only;
    conn->cache_limit = options.statement_cache;
    if (rc != SQLITE_OK) {
        // The message must not carry the path: sqlite3_errstr is generic.
        return std::unexpected(sqlite_error(rc, sqlite3_errstr(rc)));
    }
    sqlite3* db = raw;
    sqlite3_extended_result_codes(db, 1);
    int out = 0;
    sqlite3_db_config(db, SQLITE_DBCONFIG_DEFENSIVE, 1, &out);
    sqlite3_db_config(db, SQLITE_DBCONFIG_TRUSTED_SCHEMA, 0, &out);
    sqlite3_db_config(db, SQLITE_DBCONFIG_ENABLE_LOAD_EXTENSION, 0, &out);   // also compiled out in Apple's build
    sqlite3_db_config(db, SQLITE_DBCONFIG_ENABLE_TRIGGER, 1, &out);
    sqlite3_db_config(db, SQLITE_DBCONFIG_ENABLE_VIEW, 1, &out);
    sqlite3_busy_timeout(db, options.busy_timeout_ms < 0 ? 0 : options.busy_timeout_ms);

    Database d;
    d.conn_ = std::move(conn);
    auto lock = d.hold();
    auto& c = *d.conn_;
    // Reading the schema touches the file: a foreign or corrupt file fails here with "corrupt".
    if (auto st = c.exec_simple("SELECT count(*) FROM sqlite_schema"); !st) return std::unexpected(st.error());
    if (!options.read_only) {
        // A NEW file gets the page layout Python's sqlite3 gives it (auto_vacuum NONE). It must come before
        // journal_mode=WAL, which writes the header; on a file that already has content it changes nothing.
        if (auto st = c.exec_simple("PRAGMA auto_vacuum=NONE"); !st) return std::unexpected(st.error());
    }
    std::vector<std::string_view> pragmas{"PRAGMA trusted_schema=OFF", "PRAGMA recursive_triggers=OFF"};
    if (query_only) pragmas.push_back("PRAGMA query_only=ON");
    if (options.app_pragmas) {
        if (!options.read_only && !memory) pragmas.push_back("PRAGMA journal_mode=WAL");
        pragmas.insert(pragmas.end(), {"PRAGMA synchronous=NORMAL", "PRAGMA cache_size=-16000", "PRAGMA temp_store=MEMORY",
                                       "PRAGMA mmap_size=134217728", "PRAGMA foreign_keys=ON"});
    }
    for (auto p : pragmas) {
        if (auto st = c.exec_simple(p); !st) return std::unexpected(st.error());
    }
    lock.unlock();
    return d;
}

std::unique_lock<std::recursive_mutex> Database::hold() {
    if (!conn_) return {};   // moved-from: nothing to lock; every operation then fails with "invalid"
    return std::unique_lock<std::recursive_mutex>(conn_->mutex);
}

bool Database::is_open() const noexcept { return conn_ && conn_->db; }

void Database::close() noexcept {
    if (!conn_) return;
    std::unique_lock<std::recursive_mutex> lock(conn_->mutex);
    conn_->clear_cache();
    conn_->db.reset();
}

sqlite3* Database::handle() noexcept { return conn_ ? conn_->db.get() : nullptr; }

const std::filesystem::path& Database::path() const noexcept {
    static const std::filesystem::path none;
    return conn_ ? conn_->path : none;
}

bool Database::read_only() const noexcept { return conn_ && conn_->read_only; }

std::size_t Database::cached_statements() noexcept {
    auto lock = hold();
    return conn_ ? conn_->cached : 0;
}

bool Database::in_transaction() noexcept {
    auto lock = hold();
    return conn_ && conn_->db && sqlite3_get_autocommit(conn_->db.get()) == 0;
}

Result<Cursor> Database::prepare(std::string_view sql) {
    if (!conn_) return fail("invalid", "database is closed", 500);
    auto lock = hold();
    auto st = conn_->take(sql);
    if (!st) return std::unexpected(st.error());
    return Cursor(*conn_, std::move(lock), std::string(sql), std::move(*st));
}

Result<Cursor> Database::cursor(std::string_view sql, std::span<const Value> params) {
    auto c = prepare(sql);
    if (!c) return c;
    if (auto st = c->bind_all(params); !st) return std::unexpected(st.error());
    return c;
}

Result<Cursor> Database::cursor(std::string_view sql, std::initializer_list<Value> params) {
    return cursor(sql, std::span<const Value>(params.begin(), params.size()));
}

Result<Cursor> Database::cursor(std::string_view sql, const NamedParams& params) {
    auto c = prepare(sql);
    if (!c) return c;
    if (auto st = c->bind_all(params); !st) return std::unexpected(st.error());
    return c;
}

namespace {
Result<ExecResult> run_to_end(Cursor& c, sqlite3* db) {
    for (;;) {
        auto r = c.step();
        if (!r) return std::unexpected(r.error());
        if (!*r) break;
    }
    ExecResult out;
    out.rowcount = c.statement().is_dml() ? sqlite3_changes64(db) : -1;
    out.lastrowid = sqlite3_last_insert_rowid(db);
    return out;
}
}   // namespace

Result<ExecResult> Database::execute(std::string_view sql, std::span<const Value> params) {
    auto c = cursor(sql, params);
    if (!c) return std::unexpected(c.error());
    return run_to_end(*c, conn_->db.get());
}

Result<ExecResult> Database::execute(std::string_view sql, const NamedParams& params) {
    auto c = cursor(sql, params);
    if (!c) return std::unexpected(c.error());
    return run_to_end(*c, conn_->db.get());
}

Result<ExecResult> Database::execute(std::string_view sql, std::initializer_list<Value> params) {
    return execute(sql, std::span<const Value>(params.begin(), params.size()));
}

Result<std::int64_t> Database::executemany(std::string_view sql, std::span<const Params> rows) {
    auto tx = transaction(Transaction::Kind::deferred);   // Python: BEGIN (deferred)
    if (!tx) return std::unexpected(tx.error());
    std::int64_t total = 0;
    {
        auto c = prepare(sql);
        if (!c) return std::unexpected(c.error());
        for (const auto& row : rows) {
            c->reset();
            if (auto st = c->bind_all(row); !st) return std::unexpected(st.error());
            auto r = run_to_end(*c, conn_->db.get());
            if (!r) return std::unexpected(r.error());
            if (r->rowcount > 0) total += r->rowcount;
        }
    }
    if (auto st = tx->commit(); !st) return std::unexpected(st.error());
    return total;
}

Status Database::script(std::string_view sql) {
    if (!conn_ || !conn_->db) return fail("invalid", "database is closed", 500);
    if (sql.size() > kMaxScriptBytes) return fail("limit", "SQL script too long", 413);
    auto lock = hold();
    sqlite3* db = conn_->db.get();
    std::string_view rest = sql;
    while (!skip_space_and_comments(rest).empty()) {
        sqlite3_stmt* raw = nullptr;
        const char* tail = nullptr;
        const int rc = sqlite3_prepare_v3(db, rest.data(), static_cast<int>(rest.size()), 0, &raw, &tail);
        Statement st;
        st.stmt_.reset(raw);
        if (rc != SQLITE_OK) return db_fail(db, rc);
        const auto used = tail != nullptr ? static_cast<std::size_t>(tail - rest.data()) : rest.size();
        rest = used <= rest.size() ? rest.substr(used) : std::string_view();
        if (raw == nullptr) continue;   // only a comment or ';'
        if (sqlite3_bind_parameter_count(raw) > 0) return fail("invalid", "script() takes no parameters", 500);
        for (;;) {
            auto r = st.step();
            if (!r) return std::unexpected(r.error());
            if (!*r) break;
        }
    }
    return {};
}

Result<std::vector<Row>> Database::query(std::string_view sql, std::span<const Value> params) {
    auto c = cursor(sql, params);
    if (!c) return std::unexpected(c.error());
    std::vector<Row> rows;
    for (;;) {
        auto r = c->next();
        if (!r) return std::unexpected(r.error());
        if (!*r) break;
        rows.push_back(std::move(**r));
    }
    return rows;
}

Result<std::vector<Row>> Database::query(std::string_view sql, std::initializer_list<Value> params) {
    return query(sql, std::span<const Value>(params.begin(), params.size()));
}

Result<std::vector<Row>> Database::query(std::string_view sql, const NamedParams& params) {
    auto c = cursor(sql, params);
    if (!c) return std::unexpected(c.error());
    std::vector<Row> rows;
    for (;;) {
        auto r = c->next();
        if (!r) return std::unexpected(r.error());
        if (!*r) break;
        rows.push_back(std::move(**r));
    }
    return rows;
}

Result<std::optional<Row>> Database::one(std::string_view sql, std::span<const Value> params) {
    auto c = cursor(sql, params);
    if (!c) return std::unexpected(c.error());
    auto first = c->next();
    if (!first) return std::unexpected(first.error());
    if (*first && !c->statement().readonly()) {
        // Python's one() fetches every row: a writing statement (… RETURNING) must run to completion.
        for (;;) {
            auto r = c->step();
            if (!r) return std::unexpected(r.error());
            if (!*r) break;
        }
    }
    return std::move(*first);
}

Result<std::optional<Row>> Database::one(std::string_view sql, std::initializer_list<Value> params) {
    return one(sql, std::span<const Value>(params.begin(), params.size()));
}

Result<std::int64_t> Database::insert(std::string_view table, const NamedParams& row) {
    if (row.empty()) return fail("invalid", "insert needs at least one column", 500);
    auto t = quote_identifier(table);
    if (!t) return std::unexpected(t.error());
    std::string cols;
    std::string marks;
    Params values;
    values.reserve(row.size());
    for (const auto& [name, value] : row) {
        auto q = quote_identifier(name);
        if (!q) return std::unexpected(q.error());
        if (!cols.empty()) {
            cols += ", ";
            marks += ", ";
        }
        cols += *q;
        marks += '?';
        values.push_back(value);
    }
    auto r = execute(std::format("INSERT INTO {} ({}) VALUES ({})", *t, cols, marks), values);
    if (!r) return std::unexpected(r.error());
    return r->lastrowid;
}

Result<std::optional<std::string>> Database::kv_get_text(std::string_view key) {
    auto r = one("SELECT v FROM kv WHERE k=?", {Value(key)});
    if (!r) return std::unexpected(r.error());
    if (!*r) return std::optional<std::string>();
    const Value& v = (**r)["v"];
    if (const auto* s = v.as_text()) return std::optional<std::string>(*s);
    return std::optional<std::string>();   // not text: Python's json.loads would fail -> default
}

Status Database::kv_set_text(std::string_view key, std::string_view json_text) {
    auto r = execute("INSERT INTO kv (k,v,updated) VALUES (?,?,?) ON CONFLICT(k) DO UPDATE SET v=excluded.v, updated=excluded.updated",
                     {Value(key), Value(json_text), Value(unix_now())});
    if (!r) return std::unexpected(r.error());
    return {};
}

Result<Transaction> Database::transaction(Transaction::Kind kind) {
    if (!conn_ || !conn_->db) return fail("invalid", "database is closed", 500);
    auto lock = hold();
    auto& c = *conn_;
    if (sqlite3_get_autocommit(c.db.get()) != 0) {
        const std::string_view sql = kind == Transaction::Kind::immediate ? "BEGIN IMMEDIATE"
                                     : kind == Transaction::Kind::exclusive ? "BEGIN EXCLUSIVE"
                                                                            : "BEGIN";
        if (auto st = c.exec_simple(sql); !st) return std::unexpected(st.error());
        return Transaction(c, std::move(lock), 0);
    }
    const std::uint64_t n = ++c.savepoints;
    if (auto st = c.exec_simple(std::format("SAVEPOINT sp_astrala_{}", n)); !st) return std::unexpected(st.error());
    return Transaction(c, std::move(lock), n);
}

Result<std::int64_t> Database::user_version() {
    auto r = one("PRAGMA user_version");
    if (!r) return std::unexpected(r.error());
    if (!*r) return std::int64_t{0};
    return (*r)->at(0).as_int().value_or(0);
}

Status Database::set_user_version(std::int64_t version) {
    if (version < 0 || version > std::numeric_limits<std::int32_t>::max()) return fail("invalid", "user_version out of range", 500);
    // PRAGMA takes no parameters; the value is a range-checked integer, formatted here, never text from input.
    auto r = execute(std::format("PRAGMA user_version={}", version));
    if (!r) return std::unexpected(r.error());
    return {};
}

Result<bool> Database::table_exists(std::string_view table) {
    auto r = one("SELECT 1 FROM sqlite_schema WHERE type='table' AND name=?", {Value(table)});
    if (!r) return std::unexpected(r.error());
    return r->has_value();
}

Result<std::vector<std::string>> Database::columns(std::string_view table) {
    auto rows = query("SELECT name FROM pragma_table_info(?) ORDER BY cid", {Value(table)});
    if (!rows) return std::unexpected(rows.error());
    std::vector<std::string> out;
    for (const auto& r : *rows) out.emplace_back(r.text_or("name", ""));
    return out;
}

Result<bool> Database::add_column_if_missing(std::string_view table, std::string_view column, std::string_view decl) {
    auto t = quote_identifier(table);
    if (!t) return std::unexpected(t.error());
    auto col = quote_identifier(column);
    if (!col) return std::unexpected(col.error());
    if (!column_decl_valid(decl)) return fail("invalid", "invalid column declaration", 500);
    if (!conn_) return fail("invalid", "database is closed", 500);
    auto lock = hold();
    auto cols = columns(table);
    if (!cols) return std::unexpected(cols.error());
    if (cols->empty()) return fail("not_found", "no such table", 500);
    for (const auto& c : *cols) {
        if (c == column) return false;
    }
    // Names unquoted, as the Python app writes them, so sqlite_schema keeps the same CREATE text (the names are
    // validated identifiers: a keyword fails with a syntax error, nothing else can get in).
    auto r = execute(std::format("ALTER TABLE {} ADD COLUMN {} {}", table, column, decl));
    if (!r) {
        if (r.error().code == "duplicate_column") return false;
        return std::unexpected(r.error());
    }
    return true;
}

Status Database::checkpoint() {
    auto r = query("PRAGMA wal_checkpoint(TRUNCATE)");
    if (!r) return std::unexpected(r.error());
    return {};
}

}   // namespace astrala::db
