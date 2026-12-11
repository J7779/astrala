# WP-20 dataops (feat_dataops): status

Backup and restore of (encrypted) archives, per-user export and delete, secret redaction. A port of
astrala/dataops.py, astrala/features/dataops.py and astrala/redact.py.

## Build and test
`cmake -S cpp -B cpp/build-wp20 -DASTRALA_ONLY="base;http;db;crypto;proc;netclient;textlib;tls;docs;app;server;feat_auth;feat_dataops"`
then `cmake --build cpp/build-wp20 -j3 --target test_feat_dataops astrala-server` and
`cpp/build-wp20/src/feat_dataops/test_feat_dataops`. (`feat_auth` is needed only for the Python server-mode tests.)

| Configuration | Result |
|---|---|
| debug (`cpp/build-wp20`) | 20 tests, 0 failed, 0 warnings (-Werror) |
| ASan + UBSan (`-DASTRALA_SANITIZE=ON`, `cpp/build-wp20-asan`) | 20 tests, 0 failed, no sanitizer reports |
| Release (`cpp/build-wp20-rel`) | 20 tests, 0 failed |
| ThreadSanitizer (`-DASTRALA_SANITIZE_THREAD=ON`, `cpp/build-wp20-tsan`) | 20 tests, 0 failed, no TSan warnings (covers the backup job thread, busy flag and job polling over HTTP) |

## Files
- `cpp/include/astrala/feat_dataops/redact.hpp`: `redact`, `redact_urls`, `is_secret_key`, `redact_obj`, `class Redactor`
  (provided with `svc.provide<Redactor>` in `install`).
- `cpp/src/feat_dataops/`:
  - `redact.cpp`: redaction.
  - `pyutil.cpp`: Python-compatible helpers (repr/str/int, NFKC/casefold `_fold` through CoreFoundation, CP437, strftime).
  - `zipscan.cpp`: a central-directory scan written like CPython's, so the errors carry Python's messages.
  - `secrets.cpp`: scrub, merge, strip and switch-off of secrets.
  - `backup.cpp`: create, list, rotate, name checks, validate_zip, extract, stage.
  - `restore.cpp`: preview, restore plan, apply.
  - `userdata.cpp`: export_user and delete_user_data.
  - `routes.cpp`, `routes.hpp`: 12 routes, the scheduler, maintenance.
  - `register.cpp`: feature `dataops`, order 106, POLICY verbatim, `schema.sql.inc` = usage.SCHEMA verbatim.
  - `dataops.hpp`: internal header.
- `cpp/tests/feat_dataops/`:
  - `redact_test.cpp` (7 tests), `archive_test.cpp` (11), `routes_test.cpp` (2).
  - Python fixture writers: `make_redact_fixtures.py`, `make_archive_fixtures.py`.
  - `crosscheck.py`: Python restores the C++ archives.
  - Fixtures in `fixtures/` (redact_cases.jsonl, 4,028 cases; archive/, 2.1 MB).

## Routes served
All 12 routes:
- `GET/POST /api/dataops/backups`
- `GET /api/dataops/job`
- `GET/DELETE /api/dataops/backups/{name}`
- `PUT /api/dataops/schedule`
- `POST /api/dataops/restore/{upload,inspect,apply,cancel}`
- `GET /api/dataops/me/export`
- `POST /api/dataops/me/delete`

Status codes, error texts, the RESTORE and DELETE confirmations, the secrets second confirmation, and 409 while busy all follow Python. In server mode:
- the admin routes answer 403 for non-admins;
- an anonymous caller gets 401 (from the pipeline);
- `/me/*` is open to any signed-in user.

## Verified against Python
- **Python archives restore with C++:**
  - `py_plain.zip`, `py_enc.zip.enc` and `py_big.zip.enc` (a 2-chunk encrypted file), written by `astrala/dataops.py` with `ASTRALA_DATA` set to scratch, stage and apply.
  - Rows, files, nested media, config and models.ini all come back.
  - The current instance's secrets win in a no-secrets backup.
  - Login sessions are cleared. No staging folder is left behind.
- **C++ archives restore with Python** (`crosscheck.py`, 25/25 ok): `cpp_plain.zip` and `cpp_enc.zip.enc` pass Python's `validate_zip`, `stage`, `preview` and `apply`. Python's wrong-password refusal is checked too. `cpp_export_u1.zip` passes `zipfile.testzip`.
- **Attack cases** (`expected.json`, 70 cases written by Python): every case gives the same outcome and the byte-identical message, and leaves no `.restore-*` folder. The cases cover:
  - traversal, absolute and drive paths, backslashes, NUL, names over 1024 characters;
  - never-restored names, including case, trailing dot, zero-width and full-width variants;
  - symlink, char, block, FIFO and socket members; a zip bomb;
  - case and Unicode-form duplicates, exact duplicates, file-versus-folder clashes;
  - format, schema, format_version and app_version checks; unlisted and missing members; size and hash mismatches; malformed manifests;
  - no database, junk files, encrypted members, bzip2 compression;
  - encrypted files: truncation at the header, a chunk, mid-chunk and the last byte; appended bytes; reordered chunks; one flipped byte in each of magic, n, r, p, salt, nonce prefix, chunk 0, tag 0, chunk 1 and the last tag; a wrong password; an empty password.
  - One exception, badjson.zip: the text inside "The manifest is not valid JSON (...)" is our JSON parser's, not Python's.
- **Per-user export:**
  - Tested with two accounts. Every row in every JSON file belongs to the caller, and no credential columns appear.
  - For u1, the file set and every JSON file equal Python's export of the same database (README.md is not compared: it carries the date). The counts are identical.
  - `redact=0` keeps the raw text.
- **Per-user delete:** removes only that user's rows (scope 'deployment' is spared, KEEP_ON_DELETE tables are kept) and the user's media folder. The account itself stays.
- **Redaction:**
  - Every pattern of astrala/redact.py is ported. 4,028 Python cases match byte for byte.
  - A property test plants secrets in random text: 3,000 iterations, no secret survives.
  - Linear time: 256 KiB adversarial inputs.
  - `noexcept`: on any internal failure the whole text becomes the mask.
- **Hostile input:**
  - Every truncation of a small archive goes through the scanner.
  - A fixed-seed loop makes 3,000 mutations (2,864 refused) through the scanner, validate_zip and stage. There were no crashes under ASan/UBSan, and nothing was left behind.
- **Restore plan:** a destination that holds a protected path (by device and inode) is refused before anything changes. A destination that is a symlink is only unlinked, as in Python.
- The Python sources are unchanged. No `tests/` change was needed, so there is no patch file.

## Python HTTP tests against the binary
Private harness copy: `.test-data/cpp-wp20/pyharness`. In that copy `free_port` is limited to 18600–18649, SCRATCH is in `.test-data/cpp-wp20`, and the UI test also lists each 404 URL.

`cd .test-data/cpp-wp20/pyharness && ASTRALA_SERVER_BIN=$PWD/cpp/build-wp20/src/server/astrala-server ./.venv/bin/python -m pytest tests/integration/test_dataops.py tests/ui/test_ui_dataops.py -q -p no:cacheprovider`

- **Build with feat_auth** (`cpp/build-wp20`): integration 3 passed, 2 failed. Both failures are `PUT /api/chats` 404 (chats package not in the build).
  - Passed: encrypted backup with secrets confirmation, scheduled rotation (`ASTRALA_DATAOPS_INTERVAL=1`), server-mode restore ends every session.
- **Build with feat_auth and the in-progress feat_chats** (`cpp/build-wp20-chats`): 4 passed, 1 failed.
  - The server-mode roles, export and delete test now passes.
  - The local backup, wipe and restore test fails only at `POST /api/agents` 404 (agents package).
- **UI** (`test_ui_dataops.py`): 2 passed, at 1280 light and 390 dark. This required ignoring console 404s in my private copy.
  - All 404s belong to other packages: /api/appx/*, /api/agents, /api/chatlist/facets, /api/codeenv/*, /api/media/status, /api/models, /api/retention, /api/runs/updates, /api/subagents, /api/tools.
  - Unmodified, the test fails on these console 404s until those packages land.
- No listening ports are left in 18600–18649.

## Deviations
1. *(Superseded 2026-12-09: the core no longer routes encoded separators and answers 404, see below.)* **`..%2Fconfig.json`**: the http library (`cpp/src/http/parser.cpp:306`) refuses encoded "/" with 400 "Encoded path separator." before routing. Python answers 404.
   - Nothing is served either way.
   - `tests/integration/test_dataops.py:62` will fail on this once agents lands.
   - Lead decision: the http layer, or the test.
2. **Restore check stricter than Python**: the staged database must pass `db::verify_file` before anything changes. Otherwise: "Refused: the backup's database is damaged (...). Nothing was changed."
3. **Damaged member during extract**: reports "Checksum mismatch ..." (Python would raise a zlib error).
4. **JSON parse detail** inside "The manifest is not valid JSON (...)" differs.
5. *(Fixed 2026-12-09: streamed, see below.)* **Upload body is read into memory** (`ctx.bytes`, capped at the archive limit). Python streams it to disk.
6. *(Fixed 2026-12-09: every feature schema, see below.)* **After a restore, only the core schema and usage.SCHEMA are re-applied**, plus a delete of auth_sessions. Other features' schemas wait for the restart, which `restart_required` signals.
7. **Admin email matching** uses `_fold` (NFKC + casefold), slightly stricter than casefold.
8. **Info-ZIP unicode-path extra field** (0x7075) is not decoded; Python ignores it too for UTF-8-flagged names.

## Not implemented / not verified
- *(Verified 2026-12-09, see below.)* **NOT VERIFIED: the audit entry of per-user delete** (`act_audit` row when act_secrets are removed). The code passes `svc.audit()`, but no test covers it; the fixture database has no act_secrets rows.
- *(Done 2026-12-09, see below.)* **NOT IMPLEMENTED: the Settings reload after a restore.** The SettingsStore has no reload. The restore writes config.json, and the running process picks it up at restart (`restart_required: true`, as Python reports).
- **Agent removal in `/me/delete`** goes through `studio().remove`. That answers 503 until the agents package lands; errors are ignored, as in Python.

## Requests to the lead
1. Wire `find<Redactor>()` into the base log so log lines are redacted (base's own redact() is separate today).
2. Add a core hook to re-apply every feature's schema after a restore. Today: core plus usage schema only.
3. Add `SettingsStore::reload()` so a restore takes effect without a restart.
4. Add a streaming upload body (`ctx.body_to_file(path, limit)`) for `restore/upload`.
5. Decide deviation 1 (encoded "/" 400 versus 404).

## Changes since the first report (2026-12-09)

### Build and test counts
Full rebuild of every build folder with `-j2`. Zero warnings with -Werror in every configuration.

| Configuration | Build folder and libraries | Result |
|---|---|---|
| debug | `cpp/build-wp20` (feat_auth, feat_dataops) | 26 tests, 0 failed |
| debug | `cpp/build-wp20-media` (adds feat_chats, feat_providers, feat_helpers, feat_localmodels, feat_audio3d, platform, media, ws, license) | 27 tests, 0 failed |
| ASan + UBSan | `cpp/build-wp20-asan` | 26 tests, 0 failed, no sanitizer reports (includes the streaming route and every hostile archive over HTTP) |
| Release | `cpp/build-wp20-rel` | 26 tests, 0 failed |
| ThreadSanitizer | `cpp/build-wp20-tsan` | 26 tests, 0 failed, no TSan warnings |

### 1. Restore: every schema, sessions, settings reload
The order follows Python's `_restore` and `_after_db`:
1. The core migration (`db::apply_core_schema`, Python's `DB(paths.DB_PATH).migrated`) now runs on the **staged copy, before the live database is touched**. If the database cannot be upgraded, the restore is refused with 400 "Refused: the backup's database could not be upgraded (<reason>). Nothing was changed."
   - The live database, config and folders are left in place, and no restart is flagged.
   - Python would migrate after the swap and answer 500 with the data already replaced. This is a deliberate difference.
2. Swap. Then `SchemaMaintenance::reapply_all()` re-runs every installed feature's schema, the same path as start-up.
   - A failing schema is logged and the restore continues, because Python ignores a module whose SCHEMA fails.
   - Then `DELETE FROM auth_sessions`.
3. config.json, models.ini and folders.
4. `SettingsStore::reload()` (Python's `svc.store.__init__()`); errors are logged and ignored, as in Python.
5. `restart_required: true`, as in Python.

NOT IMPLEMENTED: `svc.presets.load()`. The presets are `feat_localmodels::Presets`; dataops does not link that package, so the presets are re-read at the restart. This needs a generic "after restore" hook (lead request below).

Tests:
- `restore_of_an_older_database_is_usable_at_once`. The backup is from a schema-0 database without `sessions.channel` / `origin` and without the usage ledger.
  - After apply, the server is on schema 3, `channel` is back, and the ledger trigger was re-created by the feature schema.
  - Sessions are present and login sessions are gone.
  - `GET /api/settings` answers the restored `theme` without a restart.
  - Export and the backup list work at once.
- `restore_refuses_a_database_that_cannot_be_upgraded`. Here `sessions` is a view, so the migration fails with "views may not be indexed".
  - The answer is the 400 above.
  - The marker row, the `sessions` table, the current settings and `restart.required = false` are unchanged.

### 2. Streaming upload
- `POST /api/dataops/restore/upload` is registered with `RouteOptions{.streaming_body = true}` and reads `ctx.body_to_file()`.
- The core spools the body to a 0600 file in `<data>/runtime/uploads-tmp/`, under the data folder, with the caller's cap applied while reading. The handler reads 16 bytes for the magic check and renames the file into backups/ (copy if on another volume). The core removes the temp file on every other path.
- Python's own cap (`Limits.max_total_bytes`, 128 GiB) is still checked, but the request cap is always reached first:
  - local mode: 512 MiB;
  - server mode: `max_body_mb`, or 1 MiB without a credential header.

Tests (`streaming_test.cpp`):
- success: file stored 0600, bytes identical, temp folder empty;
- not an archive: 400 with Python's text, nothing stored, temp folder empty;
- a client that sends 4 MiB of a declared 64 MiB and disconnects: while the body arrives there is one regular 0600 file in the temp folder, and it is gone after the disconnect;
- server mode, administrator without any credential header: 2 MiB gets 413 (the anonymous cap, decided before the credential), and so does a chunked body counted while read; temp folder empty. A small archive gets 200.

**Memory through the real binary** (`http_probe.py`, local mode, `ps -o rss=` every 50 ms): a 300 MiB upload with Content-Length.
- Before: 10,944 KiB. Peak during the upload: 11,424 KiB. After: 11,424 KiB.
- Growth: 480 KiB (first run: 512 KiB).
- The upload took 0.2 s over loopback, so only 12 samples were taken. The 200 reply reported all 300 MiB stored, and no temp file was left.

### 3. Hostile archives through the streaming path
- `hostile_archives_through_the_streaming_route` sends every one of the 72 cases of `fixtures/archive/expected.json` over HTTP: upload, then inspect.
  - Each gets the same outcome and Python's exact message. The one exception is badjson.zip, whose JSON parser detail differs.
  - Files that are not an archive at all (junk, flipped magic) are refused at upload with Python's 400.
  - No `.restore-*` folder is left and the temp folder is empty.
- The fixture set (regenerated with Python, scratch `ASTRALA_DATA`) covers path traversal, absolute and drive paths, symlink and device members, case and Unicode duplicates, the zip bomb, truncation, wrong manifest digests, and the encrypted-file cases. Two cases are new:
  - `gigabomb.zip`: a member that expands to 3 GiB of zeros. Python and C++ both refuse it with "Refused: files/kb/huge.bin is compressed suspiciously well (zip bomb?)." before extracting anything.
  - `aliased.zip`: two central-directory names for one stored member, the zip form of a hard link (zip has no hard-link entry type). Python's validate_zip accepts it and stage then crashes (BadZipFile "Overlapped entries", a 500). C++ refuses it at validation with "Not a valid backup archive (File name in directory "files/kb/b.txt" and header differ.)". This is a deliberate difference.
- The streaming route test runs under ASan + UBSan with no reports.

### 4. Audit rows compared with Python
- Python's dataops writes no `audit_log` row for backups, exports or restores. Its only audit write is `Vault.delete_owner`'s `act_audit` row when "delete my data" removes vault secrets.
- `fixtures/archive/py_delete_audit.json` records Python's row. It comes from running `delete_user_data` on the fixture database with vault secrets of u1, u2 and the deployment: `{"user_id": "u2", "kind": "secret.delete_all", "target": "user:u2", "detail": "2 secrets"}`, count 2.
- `delete_my_data_audit_row_matches_python` sends `POST /api/dataops/me/delete` as u2 through TestApp. The audit write fails the test if it fails.
  - It finds exactly that row, with the same user_id, kind, target and detail.
  - u1's and the deployment's secrets stay.
  - `audit_log` gains no row from the export or the delete.
- `restore_of_an_older_database_is_usable_at_once` asserts that `audit_log` gains no row from a restore, as in Python.
- Retention changes and redaction settings are not dataops routes, and Python has no redaction setting, so there is nothing for this package to compare.

### 5. Redactor on every log line and audit detail (real binary)
`http_probe.py` runs server mode with `log_format` "text" and then "json". It sends failing requests with secret-shaped values: an OpenAI key in the query (404), a GitHub token as anonymous (401), a Slack token in the path (404), and an AWS key plus JSON secrets from a non-admin (403).
- No secret appears in `server.log` or anywhere in the database files, the audit tables included, in either format.
- The 404 access lines are present and show `[REDACTED]`, as uvicorn-style text and as JSON lines.
- Finding for the lead (core): requests refused by the guard (401, 403) produce **no access-log line at all** in either format. uvicorn logs every response, the guard's included.

### 6. "Delete my data" with the chats and audio packages
- `media_delete_test.cpp` (built only when feat_chats and feat_audio3d are in the build; run in `cpp/build-wp20-media`): `POST /api/dataops/me/delete` as u2 removes u2's
  - audiogen_items, audiogen_voices, audioin_clips and threed_models rows;
  - `media/u2/` files (generated audio, clips, 3-D files: 3 files);
  - `audiogen/voices/u2/` (1 file);
  - conversation (`GET /api/chats/c-mine` 404 afterwards).
- `GET /api/audiogen/voices` returns no voices afterwards.
- `audioin_ledger` (no user_id column) is left alone, as Python leaves it.
- u1's rows, files and conversation are unchanged across the delete.
- The audio package's own sweep removed u1's test rows that had no real media files *before* the delete; the test compares u1 across the delete only.
- **Account deletion:** Python's `Users.delete` removes auth_sessions, api_keys, identities, invitations and the user row, then runs the `on_account_off` listeners. Only publish and actions register there.
  - It does **not** remove audio items, voices, clips or media files.
  - The C++ side matches: dataops registers no `on_account_deleted` listener, and neither does feat_audio3d (checked by code reading: only feat_publish, feat_runs and feat_actions register).
  - So account deletion leaves these files in both servers. If the owner wants them removed with the account, that is a policy change for the lead.

### Python HTTP tests (refreshed private harness copy, `cpp/build-wp20-media` binary)
- `tests/integration/test_dataops.py`: 4 passed, 1 failed. `test_backup_wipe_restore_local` fails only at `POST /api/agents` (agents package).
- `tests/ui/test_ui_dataops.py`, unmodified: 2 failed, only on browser console 404s from routes of packages not in the build. With those 404s filtered (first report), both passed.
- No listening ports were left in 18600–18649.

### Requests to the lead (updated)
Done by the core: 1, 2, 3, 4 and 5 of the first list.
1. Add a generic "after restore" hook (or `Services`-level presets) so `svc.presets.load()` runs after a restore without dataops linking feat_localmodels.
2. Access-log lines for requests refused by the guard (401, 403), as uvicorn writes them.
3. Decide whether account deletion should also remove the account's media and voices (Python does not).

### After-restore listeners and access lines for 401 / 403 (2026-12-09, later)
- **`Services::run_after_restore()`** (core item 26) is called by the restore route right after `SettingsStore::reload()`. This is Python's position for `svc.presets.load()`, so the presets gap above is closed once the local-models package registers a listener.
  - When listeners fail or throw, the route logs "dataops: N after-restore listener(s) failed; the restore itself succeeded" (warning) and the restore still answers 200.
- **Test** `after_restore_listeners_run_once_and_never_fail_the_restore` registers three fake listeners: one counting, one throwing, one returning an error.
  - None run after a restore refused before the swap (database that cannot be upgraded, 400) or after a missing confirmation.
  - After one successful restore each runs exactly once. The restore answers 200 with `restart.required` set, and the log shows "2 after-restore listener(s) failed".
- **Access lines for every response:** `http_probe.py` now asserts the guard's 401 (anonymous, `?token=<GitHub token>`) and 403 (non-admin, `?password=<AWS key>` plus JSON secrets) lines.
  - Both are logged exactly once and show `[REDACTED]` in text and JSON format.
  - None of the four planted secrets appears in those lines, anywhere in `server.log`, or in the database files.
  - The probe result was "all ok 0". The 300 MiB upload this run: 11,024 KiB before, 11,552 KiB peak (+528 KiB).
  - The core finding "no access line for guard refusals" is resolved.
- **Counts after the full rebuild:**
  - `cpp/build-wp20`: 27 tests, 0 failed, 0 warnings.
  - `cpp/build-wp20-asan`: 27 tests, 0 failed, no sanitizer reports.
  - Release and ThreadSanitizer were not rebuilt for this small change. Their last counts (26 / 0) are from before the new test.
