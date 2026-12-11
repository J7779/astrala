# db — SQLite access and schema migrations (`astrala_db`)

Status: implemented and tested. Namespace `astrala::db`. Links the system `libsqlite3` (macOS SDK, 3.54.0); the Json
bridge (`json.hpp`) is compiled when the `base` library is configured (`-DASTRALA_ONLY="base;db"`).

Python reference matched: `astrala/db.py` (class `DB`: open PRAGMAs, `execute`, `executemany`, `script`, `query`,
`one`, `insert`, `kv_get`, `kv_set`, `_migrate`/`MIGRATIONS`/`user_version`, `purge`, `clear`, `HISTORY_TABLES`),
`astrala/features/__init__.py` (feature `SCHEMA` run by `db.script` at every start), `astrala/auth/schema.py`
(`ensure_schema`: STATEMENTS + `ADDED_COLUMNS`), `astrala/dataops.py` (backup API copy, restore into the open
connection, 0600 files), `astrala/knowledge.py` (float32 embedding BLOBs, BM25 in Python), CPython `sqlite3` cursor
semantics, `tests/unit/test_retention.py`, `tests/unit/test_migration.py`.

## API summary for application builders

Headers in `cpp/include/astrala/db/`:

- `value.hpp` — `Value` (NULL / int64 / double / text bytes / `Blob`; from `bool` stores 0/1; no implicit unsigned
  64-bit), `Params` (positional), `NamedParams` (`{":name", v}`), `Row` (`row["col"]`, `get_int/get_double/get_text/get_blob`
  → `Result` with `"not_found"` / `"type"`, lenient `int_or/double_or/text_or/truthy/is_null`, `set`), `utf8_valid`.
  Row lookup = `dict(sqlite3.Row)`: case-sensitive, duplicate names → last column.
- `database.hpp` — `Database::open(path, OpenOptions)`; the svc.db operations with the same semantics as Python:
  - `execute(sql, params)` → `ExecResult{rowcount, lastrowid}` (rowcount only for INSERT/UPDATE/DELETE/REPLACE, else -1;
    lastrowid = connection's `last_insert_rowid`), exactly one statement, parameter count must match.
  - `executemany(sql, rows)` (one transaction, savepoint if nested), `script(sql)` (several statements, no parameters;
    stops at the first error like `executescript`; does NOT do executescript's implicit COMMIT of an open transaction —
    inside a `Transaction` the statements join it. The Python app never calls `db.script` inside a transaction (only
    `db.py`'s executemany/_migrate open one, and they never call script), so nothing relies on that COMMIT;
    `SchemaRegistry::apply` relies on joining to make each step atomic), `query(sql, params)` → `vector<Row>`, `one(sql, params)` →
    `optional<Row>` (no rows = nullopt, not an error), `insert(table, NamedParams)` → lastrowid (names validated and
    quoted), `kv_get_text` / `kv_set_text` (raw JSON text; JSON-level `kv_get`/`kv_set` in `json.hpp`).
  - lower level: `cursor(sql, params)` / `prepare(sql)` → `Cursor` (`bind`, `bind_all`, `next()` → `optional<Row>`,
    `step()`, `reset()`), `transaction(Kind)` → `Transaction` (BEGIN [IMMEDIATE|EXCLUSIVE] or SAVEPOINT when nested;
    rollback on scope exit unless `commit()`), `hold()` (= Python `with db._lock`), `user_version()` /
    `set_user_version(n)` (0..INT32_MAX), `table_exists`,
    `columns`, `add_column_if_missing(table, column, decl)`, `checkpoint()` (wal_checkpoint TRUNCATE), `close`.
  - `Statement` (RAII `sqlite3_stmt`) is public for completeness; application code uses `Cursor`.
- `identifier.hpp` — `identifier_valid` (`[A-Za-z_][A-Za-z0-9_]{0,63}`, not `sqlite_*`), `quote_identifier`,
  `column_decl_valid` (`TYPE [NOT NULL] [DEFAULT literal]`, the forms the Python ALTER steps use). There is no API that
  formats a value into SQL.
- `schema.hpp` — `SchemaRegistry::register_schema(owner, version, sql)` (0 = idempotent script run at every start;
  1, 2, 3 … = numbered steps recorded in `PRAGMA user_version`), `register_columns(owner, {table, column, decl})`,
  `apply(db)` → `ApplyReport{migrated, user_version, scripts_run, columns_added}`; `core_registry()` /
  `apply_core_schema(db)` (= `DB.__init__`: SCHEMA + MIGRATIONS 1..3, returns `DB.migrated`); `core_schema_sql()`,
  `core_migrations()`, `history_tables()`; `schema_fingerprint(db)`, `fingerprint_table_block`, `fingerprint_digest`.
- `history.hpp` — `purge(db, PurgeOptions{days, now, agent_days})` → `PurgeResult{counts, cutoff}` and
  `clear(db, agent, user)` → `Counts` (same rows and count keys as `DB.purge` / `DB.clear`).
- `backup.hpp` — `backup_to(db, dest)` (online backup API incl. WAL content, new file 0600, journal_mode=DELETE as
  dataops does), `restore_from(db, source)` (into the open connection, as `dataops.apply`), `vacuum_into(db, dest)`
  (0600, never replaces), `integrity_check`, `quick_check`, `verify_file(path)`.
- `vectors.hpp` — `floats_to_blob` / `floats_to_value` / `floats_from_blob(bytes, expected_dims)` (numpy float32
  little-endian layout of `kb_chunks.emb`; size checked, at most 65536 dims), `sqlite_features()` (runtime probe).
- `json.hpp` (needs base) — `to_json(Row|rows|Value, BlobPolicy)` (invalid UTF-8 → U+FFFD; BLOB → error/null/omit),
  `to_value(Json scalar)`, `to_params(Json array)`, `json_text(Json)`, `kv_get(db, key, fallback)` (missing or invalid
  JSON → fallback, like Python), `kv_set(db, key, Json)`, `repair_utf8`.

Errors (`Error::code`): `busy` (503), `constraint` (409, Python IntegrityError), `duplicate_column` (ALTER TABLE ADD
COLUMN of an existing column — a distinct code so callers never match message text; the registry's numbered steps and
`add_column_if_missing` use it), `corrupt`, `io`, `readonly`, `full`,
`limit`, `invalid` (misuse: binding count, several statements, bad identifier, closed database), `db` (other SQLite
errors, Python OperationalError), plus `not_found` / `type` from `Row`. Messages are SQLite's; no file paths.

### How application packages create their tables

Register in the order Python applies them: `core_registry()` first (DB.__init__), then auth (`register_schema("auth", 0,
STATEMENTS)` + `register_columns("auth", ADDED_COLUMNS)`), then each feature's `SCHEMA` as `register_schema(<module>, 0,
SCHEMA)` in the `MODULES` order of `astrala/features/__init__.py`, plus the `add_column_if_missing` steps of vault /
triggers / videogen. The combined result must equal `cpp/tests/db/fixtures/python_schema.fingerprint` (the conformance
target): compare `schema_fingerprint(db)` with that file in the application's tests. `user_version` is ONE counter for
the whole file: a new numbered step must get the same number in both apps while both exist.

### Thread model

One connection per `Database`, guarded by one recursive mutex (Python: one connection + `RLock`). Every call holds the
mutex for its duration; a `Cursor` and a `Transaction` hold it for their whole lifetime, so other threads wait — keep
them short and never hold one across a network wait or while waiting for another thread that uses the same Database
(deadlock). One connection gives read-your-writes across requests and serialises a streaming run's writes with request
reads statement by statement, as in Python. Other processes (the Python app during the transition) share the file
through WAL and the 5 s busy timeout. Opened with `SQLITE_OPEN_FULLMUTEX` as well (the library is `THREADSAFE=2`).

## Connection settings (Database::open)

Exactly as `astrala/db.py`: `journal_mode=WAL` (not for read-only / memory), `synchronous=NORMAL`, `busy_timeout=5000`,
`cache_size=-16000`, `temp_store=MEMORY`, `mmap_size=134217728`, `foreign_keys=ON`. Added (no effect on the file
format): `SQLITE_DBCONFIG_DEFENSIVE=1`, `trusted_schema=OFF` (config and PRAGMA), extension loading off (also compiled
out of Apple's library), `recursive_triggers=OFF` (Apple's library is built with `DEFAULT_RECURSIVE_TRIGGERS`; Python's
connection reports 0), `auto_vacuum=NONE` before anything is written (what a Python-created file has; no effect on an
existing file). New files are created 0600 with `O_EXCL|O_NOFOLLOW` (parent folders created like Python's `mkdir(parents=True)`);
an existing file's mode is never changed; `-wal`/`-shm` inherit the mode. `read_only` opens with `SQLITE_OPEN_READONLY`;
a WAL file whose `-shm` does not exist cannot be opened that way, so it falls back to read-write without CREATE plus
`PRAGMA query_only=ON`. The schema is read at open, so a foreign or corrupt file fails in `open()` with `corrupt`.

## System SQLite (checked at test time, `sqlite_features` test)

3.54.0; FTS5 yes (temporary fts5 table created), JSON functions yes, math functions yes, defensive config accepted,
`OMIT_LOAD_EXTENSION` (no extension loading at all), `THREADSAFE=2`, `OMIT_AUTORESET` (statements are always reset
explicitly), `DEFAULT_RECURSIVE_TRIGGERS`, `DEFAULT_AUTOVACUUM`, `MAX_VARIABLE_NUMBER=500000`, `MAX_LENGTH=2147483645`.
The project's `.venv` Python uses SQLite 3.50.4; files written by either open in the other (interop test).

Knowledge (`astrala/knowledge.py`) needs from this layer only the float32 BLOB helpers: ranking is a hand-written BM25
in Python and no FTS5 table exists in the schema. FTS5 is available if the port wants it later.

## Limits and constants

`kBusyTimeoutMs` 5000; `kStatementCacheSize` 128 (Python's default `cached_statements`; LRU by SQL text, a statement in
use by an open cursor is not shared); `kMaxSqlBytes` 1 MiB per statement; `kMaxScriptBytes` 8 MiB per script;
`kMaxValueBytes` 1 000 000 000 per bound TEXT/BLOB; `kMaxIdentifierBytes` 64; `kMaxColumnDeclBytes` 128;
`kMaxEmbeddingDims` 65536; `kRetentionDays` 28; `kPurgeIdChunk` 500; purge per-agent overrides at most 10000;
`kBackupPagesPerStep` 256; `kBackupBusyRetries` 200 (10 ms apart); `kIntegrityMaxErrors` 100.

## Tests

`cpp/tests/db/`: 65 tests in `test_db` with base (61 without the Json bridge) + `db_interop` (ctest). All pass, zero
warnings, in `cpp/build-db` (RelWithDebInfo), `cpp/build-db-asan` (ASan+UBSan) and `cpp/build-db-rel` (Release),
configured with `-DASTRALA_ONLY="base;db"`; also built and passed with `-DASTRALA_ONLY="db"`. The whole `test_db` ran
once under `-fsanitize=thread` (`-DCMAKE_CXX_FLAGS=-fsanitize=thread`, `TSAN_OPTIONS=halt_on_error=1`): no reports.

- every operation (execute rowcount/lastrowid incl. SELECT/DDL/REPLACE/comment-prefixed DML, one statement only,
  binding count, named parameters, query/one/cursor/reset, `one` on `UPDATE … RETURNING`, insert incl. keyword column
  names and constraint errors, kv, script stop-at-error, executemany rollback, transactions + savepoints + move,
  statement cache bound and reuse, schema change after caching, add_column_if_missing, closed / moved-from database,
  foreign keys, PRAGMA values, defensive mode, 0600 mode, read-only, user_version get/set and range, `duplicate_column`
  code, script() inside a transaction joins it and rolls back with it).
- type round trips: int64 min/max, -0.0, 1e308, NaN (stored as NULL by SQLite), +inf (REAL), empty BLOB stays BLOB,
  3 MiB BLOB, embedded NULs in text, invalid UTF-8 in text read back as bytes (and repaired in JSON), integer overflow in
  SQL (`sum` error / `+` promotes to REAL).
- SQL injection: 14 payloads (quotes, comments, `;`, ATTACH, NUL, invalid UTF-8, parameter markers, 100 000 quotes)
  through positional, named, cursor bind by index/name, kv, insert values, executemany; through the identifier
  validator (insert table/column, add_column table/column/decl, registry columns), script parameters; schema, row count
  and attached databases checked after each.
- migrations: fresh → [1,2,3] then []; 2.x file (SCHEMA only) upgraded with rows owned by `owner`; "duplicate column"
  tolerated; newer user_version left alone; failing step rolled back alone; registry order rules; trigger bodies and
  comments in a numbered step; the Python usage trigger runs under `trusted_schema=OFF`.
- conformance: `fixtures/python_schema.sql` loaded → fingerprint equals `fixtures/python_schema.fingerprint`; core
  tables created by C++ have exactly the Python columns and their indexes exist in the Python file; core registry on the
  Python schema applies nothing.
- interop (`tests/db/interop.sh`, scratch `.test-data/cpp-db/<build>/interop`, `ASTRALA_DATA` always set there):
  C++ creates → Python `DB()` migrates nothing → `import server` → fingerprint identical to a Python-created file →
  C++ re-apply migrates nothing; Python creates and writes (session, kv JSON, numpy float32 embedding) → C++ migrates
  nothing, schema unchanged, reads the rows → C++ writes (kv, reply, embedding) → Python reads them, Python's
  `usage_ledger` trigger fired on the C++ insert, integrity ok, `import server` again works.
- busy/locked: second connection gets `busy` after its timeout while a writer holds BEGIN IMMEDIATE; WAL reader not
  blocked; waiting writer succeeds when released in time; 8 threads × 200 ops on one Database (read-your-writes,
  cursors, transactions); 2 threads with own connections × 100 IMMEDIATE transactions.
- crash safety: `db_tool crash-in-transaction` child SIGKILLed with 5000 uncommitted rows → reopen shows only the
  committed row, integrity ok, writable.
- hostile files: corpus of 15 (empty, text, random, header only, truncated page, half file, page size 0 / 3, huge page
  count, bad schema format, WAL version bits, future read version, zeroed page 1, zip, JSON) opened read-only and
  read-write, plus a directory, a path below a file, an unreadable file, a foreign file (→ `corrupt`); deterministic
  mutation loop (splitmix64, seed 0xA57A1A) of **3000 iterations** over a valid database's bytes (flip / set / insert /
  delete / truncate, biased to page 1), each opened, every table and row read, quick_check, fingerprint, a write:
  never a crash in any build (ASan+UBSan included); 511 mutants stay fully usable. No crash inside SQLite was seen.
- backup: WAL content included, 0600, never overwrites, VACUUM INTO with a hostile file name (bound), restore into an
  open connection (stays valid; refused inside a transaction), integrity_check detects a damaged page.

The Python schema is a moving target while other workers edit the Python tree: during this work
`videogen_videos.audio_id` appeared (astrala/features/videogen.py) and the fixture was regenerated. `db_interop` fails
with "fresh Python database differs from the fixture" when that happens again: regenerate, review the diff, commit.
Fixtures regenerate with `.venv/bin/python -I cpp/tests/db/tools/gen_fixtures.py --db-tool <build>/src/db/db_tool`
(creates `.test-data/cpp-db/pyfolder` with `ASTRALA_DATA` set; also rewrites the table list below).

## Not implemented (belongs to application packages, not this layer)

- `DB` session methods (`put_session`, `get_session`, `list_sessions`, `count_sessions`, `session_facets`,
  `update_meta`, `delete_session`, `clean_org`), `import_agent_files`, `import_legacy_chats` — they are conversation /
  agent logic on top of this API.
- The uploads-folder sweep of `DB.purge` (file deletion): `purge()` returns the cutoff for the caller.
- dataops' secret stripping / merging, zip handling and encryption (dataops package).

## Differences from Python (intentional)

- New database files are 0600 (Python leaves them to the umask: 0644 in the scratch test; the owner's real
  `data/astrala.db` is 0600 already).
- `kv_set` writes compact JSON (`{"a":1}`); Python's `json.dumps` writes `{"a": 1}`. Both decode the other.
- Numbered steps re-read `user_version` inside their BEGIN IMMEDIATE (Python reads it once before the loop); feature
  scripts run inside a transaction each (Python: autocommit per statement). Same end state.
- `executemany` nested in an open transaction uses a savepoint (Python raises).
- `script()` does not COMMIT an open transaction first (executescript does); unused by the app, see API summary.
- Invalid UTF-8 in a TEXT column is returned as bytes (Python raises on read); `to_json` replaces it with U+FFFD.

## Files

`cpp/include/astrala/db/{value,database,identifier,schema,history,backup,vectors,json}.hpp`,
`cpp/src/db/{CMakeLists.txt,value,database,identifier,schema,history,backup,vectors,json}.cpp`,
`cpp/tests/db/{main,value_test,database_test,injection_test,schema_test,history_test,backup_test,concurrency_test,corrupt_test,json_test,db_tool}.cpp`,
`cpp/tests/db/{test_util.hpp,interop.sh,tools/gen_fixtures.py}`,
`cpp/tests/db/fixtures/{python_schema.sql,python_schema.json,python_schema.fingerprint,tables.md}`.

## Requests for the lead

None blocking. Note for application builders: register feature schemas in the Python order (above) and hold the
result to `python_schema.fingerprint`; regenerate the fixture whenever the Python schema changes.

## Tables (generated from a fresh Python data folder by tools/gen_fixtures.py; owner = file that creates the table)

<!-- tables:begin -->
| table | created by | columns added by | columns | indexes |
|---|---|---|---|---|
| `act_actions` | astrala/actions.py | - | 15 | 3 |
| `act_audit` | astrala/vault.py | - | 6 | 1 |
| `act_connections` | astrala/actions.py | - | 12 | 2 |
| `act_handoffs` | astrala/features/actions.py | - | 3 | 1 |
| `act_runs` | astrala/triggers.py | - | 11 | 2 |
| `act_secrets` | astrala/vault.py | astrala/vault.py | 10 | 2 |
| `act_triggers` | astrala/triggers.py | astrala/triggers.py | 18 | 2 |
| `agent_icons` | astrala/publish.py | - | 3 | 1 |
| `agent_publish` | astrala/publish.py | - | 7 | 2 |
| `agent_versions` | astrala/publish.py | - | 6 | 1 |
| `agents` | astrala/db.py | - | 6 | 2 |
| `api_keys` | astrala/auth/schema.py | astrala/auth/schema.py | 15 | 3 |
| `api_requests` | astrala/features/apicompat.py | - | 15 | 3 |
| `approvals` | astrala/db.py | astrala/db.py | 11 | 1 |
| `appx_prefs` | astrala/features/appx.py | - | 3 | 1 |
| `audiogen_items` | astrala/audiogen.py | - | 20 | 2 |
| `audiogen_voices` | astrala/audiogen.py | - | 12 | 2 |
| `audioin_clips` | astrala/audioin.py | - | 11 | 2 |
| `audioin_ledger` | astrala/audioin.py | - | 3 | 1 |
| `audit_log` | astrala/rules.py | - | 14 | 1 |
| `auth_sessions` | astrala/auth/schema.py | - | 8 | 3 |
| `checkpoints` | astrala/db.py | astrala/db.py | 10 | 1 |
| `compare_runs` | astrala/features/chatx.py | - | 11 | 2 |
| `devtools_review` | astrala/devtools.py | - | 6 | 1 |
| `devtools_roots` | astrala/devtools.py | - | 4 | 1 |
| `downloads` | astrala/db.py | astrala/db.py | 8 | 0 |
| `engine_history` | astrala/features/engines.py | - | 8 | 1 |
| `feedback` | astrala/publish.py | - | 9 | 2 |
| `flow_state` | astrala/flows.py | - | 5 | 2 |
| `identities` | astrala/auth/schema.py | - | 5 | 2 |
| `imagegen_images` | astrala/imagegen.py | - | 16 | 2 |
| `insight_alert_state` | astrala/insights.py | - | 5 | 1 |
| `insight_alerts` | astrala/insights.py | - | 8 | 2 |
| `insight_memory` | astrala/insights.py | - | 5 | 1 |
| `insight_model_events` | astrala/insights.py | - | 8 | 1 |
| `invitations` | astrala/auth/schema.py | - | 8 | 2 |
| `kb_chunks` | astrala/db.py | - | 8 | 2 |
| `kb_sources` | astrala/db.py | - | 10 | 2 |
| `kbx_chunks` | astrala/knowledgex.py | - | 11 | 2 |
| `kbx_docs` | astrala/knowledgex.py | - | 8 | 1 |
| `kbx_edits` | astrala/knowledgex.py | - | 6 | 1 |
| `kbx_pages` | astrala/knowledgex.py | - | 9 | 1 |
| `kbx_sources` | astrala/knowledgex.py | - | 7 | 1 |
| `kbx_temp` | astrala/knowledgex.py | - | 5 | 2 |
| `kbx_testsets` | astrala/knowledgex.py | - | 5 | 1 |
| `kv` | astrala/db.py | - | 3 | 1 |
| `mcpx_audit` | astrala/mcp_server.py | - | 9 | 1 |
| `mcpx_files` | astrala/features/mcpx.py | - | 7 | 2 |
| `mcpx_pins` | astrala/mcpx.py | - | 8 | 1 |
| `mcpx_serve` | astrala/mcp_server.py | - | 4 | 1 |
| `mx_arena` | astrala/features/modelsx.py | - | 10 | 2 |
| `mx_bench` | astrala/bench.py | - | 16 | 1 |
| `mx_events` | astrala/features/modelsx.py | - | 5 | 1 |
| `mx_loads` | astrala/features/modelsx.py | - | 8 | 1 |
| `mx_notes` | astrala/features/modelsx.py | - | 7 | 1 |
| `oidc_states` | astrala/auth/schema.py | - | 6 | 2 |
| `permission_rules` | astrala/rules.py | - | 6 | 1 |
| `prompts` | astrala/features/chatx.py | - | 8 | 2 |
| `rate_events` | astrala/auth/schema.py | - | 2 | 2 |
| `replies` | astrala/db.py | astrala/db.py | 26 | 5 |
| `runs_batches` | astrala/runs.py | - | 7 | 1 |
| `runs_events` | astrala/runs.py | - | 4 | 1 |
| `runs_runs` | astrala/runs.py | - | 25 | 5 |
| `runs_schedules` | astrala/runs.py | - | 19 | 2 |
| `selftools_audit` | astrala/selftools.py | - | 10 | 1 |
| `selftools_prefs` | astrala/selftools.py | - | 5 | 1 |
| `sessions` | astrala/db.py | astrala/db.py | 20 | 6 |
| `st_env` | astrala/features/studiotest.py | - | 5 | 1 |
| `st_env_history` | astrala/features/studiotest.py | - | 8 | 0 |
| `st_env_vars` | astrala/features/studiotest.py | - | 4 | 1 |
| `st_guardrail_events` | astrala/features/studiotest.py | - | 13 | 1 |
| `st_guardrails` | astrala/features/studiotest.py | - | 4 | 1 |
| `st_runs` | astrala/features/studiotest.py | - | 15 | 2 |
| `st_suites` | astrala/features/studiotest.py | - | 7 | 2 |
| `threed_ledger` | astrala/threed.py | - | 2 | 1 |
| `threed_models` | astrala/threed.py | - | 23 | 2 |
| `tool_events` | astrala/db.py | astrala/db.py | 13 | 4 |
| `usage_ledger` | astrala/usage.py | - | 4 | 1 |
| `users` | astrala/auth/schema.py | - | 15 | 4 |
| `videogen_usage` | astrala/videogen.py | - | 2 | 1 |
| `videogen_videos` | astrala/videogen.py | astrala/features/videogen.py | 22 | 2 |
| `web_key_usage` | astrala/publish.py | - | 3 | 1 |
| `web_keys` | astrala/publish.py | - | 16 | 3 |
| `ws_commands` | astrala/workspace.py | - | 8 | 2 |
| `ws_memory` | astrala/workspace.py | - | 7 | 1 |
| `ws_project_chats` | astrala/workspace.py | - | 4 | 2 |
| `ws_projects` | astrala/workspace.py | - | 14 | 2 |
| `ws_skills` | astrala/workspace.py | - | 10 | 2 |
| trigger `usage_ledger_replies` on `replies` | astrala/usage.py | | | |
<!-- tables:end -->
