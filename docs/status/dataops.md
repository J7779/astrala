# dataops: backup / restore, secret redaction, data controls

> Historical handoff of the Python app (round 5). The Python code it describes was removed on 2026-12-10; the C++
> state of this area is in `cpp/docs/status/` and the README.

## Files
- `astrala/dataops.py` (new): the archive logic, with no web code: create, list, rotate, validate, stage, preview, apply, encryption, per-user export and delete.
- `astrala/redact.py` (new): `redact(text)`, `redact_obj(obj)`, `RedactingFilter`, `logging_config(base)`, `install(logger)`.
- `astrala/features/dataops.py` (new): the routes, a single-job lock with progress, and the scheduler (`maintenance` hook).
- `static/js/settings/dataops.js`: the Settings section `dataops`, labelled "Backup & restore". `static/css/dataops.css` (new).
- Tests: `tests/unit/test_dataops.py`, `tests/unit/test_redact.py`, `tests/integration/test_dataops.py`, `tests/ui/test_ui_dataops.py`.

## What exists
1. **Full backup** (admin; the local owner counts as admin). One ZIP holds:
   - `manifest.json`: format, app version, schema version, created at, options, and every file with its size and SHA-256.
   - `db/astrala.db`: a snapshot made with the SQLite backup API from a separate read-only connection, so the WAL is included. Login sessions, OIDC states and rate events are always removed. The snapshot is switched to journal_mode=DELETE and VACUUMed, so removed values do not linger in free pages.
   - `config/config.json` and `config/models.ini`.
   - `files/<dir>/…`: every data sub-folder except `backups/`, `runtime/` and `logs/`. New folders added by other features are included automatically. Symlinks and special files are never followed.
   - Options: knowledge files (`kb/`), uploads, generated images (`media/`) and LoRA adapters can each be left out.
   - Secrets are left out unless "include secrets" is set. Left out means: password hashes and TOTP secrets are set to NULL; API-key and web-key hashes become `redacted:<id>` and the keys are disabled; unused invitations are dropped; secret-named kv rows such as `publish_secret` (the signing key) are dropped; config values under secret-named keys (hf_token, provider api_key, MCP headers, …) are blanked.
   - Secrets without a password need `confirm_plaintext_secrets: true`. The UI asks for this in a second, danger-styled dialog.
   - Encryption (`.zip.enc`): scrypt (n=2^15, r=8, p=1) derives the key, and AES-256-GCM seals the file in 1 MiB chunks using the STREAM construction (counter + last-chunk flag in the nonce, header as AAD). It uses `cryptography` 51.0.1, which is already installed. No new dependency.
   - Archives are written as 0600 files in `data/backups/` (a sidecar `<name>.json` holds the metadata). They can be listed (with size), downloaded and deleted. Progress is reported through `/api/dataops/job`.
2. **Scheduled backups**: off, daily or weekly, keeping the last N (1–60). Parts are chosen per schedule. Scheduled backups are never encrypted and never contain secrets. The schedule runs from the daily `maintenance` hook, with a tolerance so a "daily" run is not skipped by jitter. The last success or error is stored in kv `dataops.schedule_state`, and the UI shows a failure in a red banner. `ASTRALA_DATAOPS_INTERVAL` (seconds) shortens the interval, for tests only.
3. **Restore**: upload an archive (raw body), or pick a stored backup.
   - **Inspect** step: decrypts if needed, then validates the whole archive before anything is written. It refuses: a missing or malformed manifest; members not listed in the manifest, or listed ones that are missing; size mismatches; a newer format, schema or major app version; absolute paths and drive letters; `..`, `.`, empty path components and backslashes; unexpected top-level names; `files/` entries for backups, runtime, logs, the database, config or `*.toml` files, or hidden names; symlinks, devices, FIFOs and sockets; encrypted ZIP members; unknown compression; members or totals above the limits; too many members; a compression ratio above 200 for members over 1 MiB.
   - Extraction writes with `O_EXCL|O_NOFOLLOW` and checks every SHA-256 during the write. A failed stage leaves nothing behind.
   - The **preview** lists row counts per table (now vs. backup), each folder (replaced or kept), whether the schema will be migrated, and a note about secrets.
   - **Apply** (requires `confirm: "RESTORE"`):
     1. A safety backup of the current state is made first. It includes secrets, is unencrypted and has mode 0600, and the UI confirmation says so.
     2. The live database is overwritten in place through the backup API (open connections stay valid).
     3. Migrations run, and so do the auth, publish, rules and all loaded feature schemas.
     4. All `auth_sessions` rows are deleted, so in server mode everyone is signed out.
     5. If the archive has no secrets, the current instance's password hashes, TOTP, key hashes and signing secret are kept for accounts and keys with the same id, and config secrets are merged back by path.
     6. config.json and models.ini are replaced. Folders in the backup replace the current ones; folders the backup lacks are kept. The store and presets are reloaded, and the response carries `restart_required: true`, shown in a banner.
   - Restore works on a fresh data folder.
4. **Per-user export / delete my data** (any signed-in user, own data only):
   - **Export**: a ZIP with `account.json` (no secret columns), `chats/<id>.json` + `.md`, one JSON file per other table with a `user_id`/`owner_id` column (replies, tool events, approvals, prompts, compare runs, rules, agents, api_keys without hashes, memories if that table exists, …), `uploads.json` (files the chats reference) and a README. Secrets are redacted by default (`?redact=0` turns this off).
   - **Delete my data** (requires `confirm: "DELETE"`): deletes the account's agents (through `studio.delete` and the agent-deleted hooks, so published keys and icons go too), sessions and history, and the rows of every other table with `user_id`. The account itself, identities, API keys, kv and the audit log are kept.
5. **Redaction**: masks PEM private keys, URL passwords, Authorization / Bearer / Basic values, cookie values, Astrala `wk_`/`ak_` keys, OpenAI and Anthropic `sk-` keys, GitHub, GitLab, Hugging Face, AWS, Google API and OAuth tokens, Slack, Stripe, JWTs, Azure keys, secret-named query parameters, and `name=value` pairs where the name sounds secret (a bare number is left alone). It is used in per-user exports.

## Tests (all run, all pass)
- `tests/unit/test_redact.py`: 42 passed. 27 positive cases, 11 negative cases, idempotence, `redact_obj`, the logging filter (message and traceback), `logging_config`.
- `tests/unit/test_dataops.py`: 33 passed. It covers:
  - backup contents and manifest; the snapshot has no sessions and no secrets, even in raw bytes
  - leaving out the large parts; secrets needing the second confirmation
  - encryption round trip, wrong or empty password, tamper and truncation detection
  - restore into a fresh folder: current secrets kept, sessions ended, folders replaced or kept
  - an older-schema backup is migrated
  - every attack case: 13 bad names, 4 link/device types, zip-bomb ratio, oversized member, total and count, manifest problems, hash mismatch and cleanup
  - backup-name checks, rotation, per-user export isolation and redaction, delete-my-data
- `tests/integration/test_dataops.py`: 5 passed.
  - Local: back up → new empty data folder → upload, inspect and apply → the chat and agent are back, `/api/status` is OK, and they are still there after a restart.
  - Encrypted backup over the API (wrong password refused) and the plaintext-secrets confirmation.
  - Scheduled rotation with `ASTRALA_PURGE_INTERVAL=1` and `ASTRALA_DATAOPS_INTERVAL=1`, keep 2.
  - Server mode: user and builder get 403 on all 9 admin routes, anonymous gets 401; the export holds only user A's data, with redaction; delete-my-data removes only A's rows.
  - Server mode: restore signs out every session, and the admin can sign in again with the kept password.
- `tests/ui/test_ui_dataops.py`: 2 passed (1280 light, 390 dark). The section loads, a backup with progress appears in the list, the schedule is saved, the restore preview opens and is cancelled, the export button exists, there is no horizontal overflow and no console errors.
- `tests/unit` overall: everything else passes. `test_deploy_artifacts.py` (3 failures) belongs to the Dockerfile/compose edits another worker is making.

## Not done / known issues
- **No automatic restart.** The data is restored live and the store and presets reload, but in-memory state (MCP manager, studio caches, the model manager) needs a server restart. The UI says so.
- **Upload size cap.** Uploading an archive is limited by the server's `max_body_mb` (25 MB by default). Larger archives can be restored by copying them into `data/backups/` and picking them from the list.
- **Empty folders** are not archived, so restoring keeps an existing folder when the backup had no files in it.
- **`astrala.toml` is never backed up or restored** (it is deployment config, and a restore must not change mode or auth). The OIDC client secrets are in files or env outside the data folder and are not included.
- **Uploads after delete.** Uploads are content-addressed and may be shared between accounts, so delete-my-data leaves the files for retention to remove.

## Routes (all with explicit POLICY entries)
| Method | Path | Role |
| --- | --- | --- |
| GET | /api/dataops/backups | admin |
| POST | /api/dataops/backups | admin |
| GET | /api/dataops/job | admin |
| GET | /api/dataops/backups/{name} | admin |
| DELETE | /api/dataops/backups/{name} | admin |
| PUT | /api/dataops/schedule | admin |
| POST | /api/dataops/restore/upload | admin |
| POST | /api/dataops/restore/inspect | admin |
| POST | /api/dataops/restore/apply | admin |
| POST | /api/dataops/restore/cancel | admin |
| GET | /api/dataops/me/export | user |
| POST | /api/dataops/me/delete | user |

## New dependencies
None. `cryptography` 51.0.1 is already installed and is used for scrypt and AES-GCM.
