# WP-23 appmgmt: final report

The library is `astrala_feat_appmgmt` in `cpp/src/feat_appmgmt/`, with tests in `cpp/tests/feat_appmgmt/`. It is one feature set (`astrala_features_appmgmt()`) holding three features:

| Feature | Order | Routes |
|---|---|---|
| `engines` | 107 | 12 |
| `appx` | 119 | 14 |
| `license` | 127 | 4 |

That makes 30 routes. POLICY and SCHEMA are copied verbatim from the Python files.

It ports these Python files:
- `astrala/engines.py`
- `astrala/features/engines.py`
- `astrala/features/appx.py`
- `astrala/features/license.py`

## What is implemented

### `archive.hpp/.cpp`: `safe_extract`, `TarReader`, `gunzip_source`, `member_name_problem`, `link_problem`

- **Readers:**
  - A strict ustar/pax/GNU-longname tar reader of my own, on top of zlib.
  - Zip goes through `docs::ZipReader`.
- **Two passes:** every member is checked before anything is written.
- **Writes:** use `openat`/`mkdirat`/`symlinkat` with `O_NOFOLLOW`.
- **After writing:** every symlink must still resolve inside the folder. If one does not, everything written is removed.
- **Refused:**
  - devices and FIFOs
  - sparse entries
  - base-256 sizes
  - bad checksums
  - a global pax header that sets the path, link path or size
  - `..` components and absolute paths
  - backslashes
  - links that point outside the folder
  - hard links to a member that does not exist
- **Python texts kept:** "path goes up: …", "special file: …", and the other Python error texts.

### `versions.hpp/.cpp`

- A PEP 440 parser with ordering (packaging's `_cmpkey`).
- A subset of specifiers: `~= == != <= >= < > ===` and `.*`.
- `parse_pypi` and `parse_github`.

### `engines.hpp/.cpp`, `engines_routes.cpp`

- **Data:** the registry of 32 components and `KINDS`.
- **Policy:**
  - container detection
  - server mode only with `[updates] allow`
  - `fake_index`
  - `check_engine_url`
- **Outbound requests:**
  - Redirects are followed by hand, at most 6 hops, and every hop is checked against the allow-list.
  - Only https on port 443, or the loopback fake index.
  - Size caps: `JSON_MAX` 12 MiB and `ASSET_MAX` 400 MiB.
  - GitHub rate-limit text as in Python.
- **Runtime installs:**
  - `download` streams to disk and computes the SHA-256 at the same time.
  - The runtime job:
    1. Checks the digest before anything is unpacked.
    2. Extracts safely.
    3. Checks that `llama-server` is a real file, not a symlink.
    4. Runs chmod 755, then `--version`.
    5. Moves the folder into place.
  - `setup_llama`:
    - The pinned asset name and digest come from constants.
    - Test pin seam: `ASTRALA_ENGINES_LLAMA_PIN` works only together with the fake index.
- **Lists and runtimes:**
  - `check` / `check_all`, with a 600 s cache and 4 `jthread` workers.
  - `list`, `runtimes`, `select_runtime`, `selected_llama_command`, `llama_binary` (the order of `presets.llama_binary`).
- **Jobs and records:**
  - The job runs on the background service.
  - Progress events reach `GET /api/engines/job/events` through `runs().start`.
  - History and audit rows.
  - `boot`.
- **Status key:**
  - `llama_runtime` is set at install and after every select or install.
  - Its value is the label from `llama_binary()`, matching `server.py`.
- **Access:**
  - Non-maintainers see the reduced key set.
  - The maintainer tools answer 404 `MAINTAINER_OFF`.

### `appx.hpp/.cpp`

- **Preferences:**
  - `clean_prefs` with exact error texts.
  - `load_prefs` / `save_prefs` (table `appx_prefs`).
- **Colour:**
  - `tonal_palette`: colorsys ported, with Python float rounding.
  - `contrast` and `palette_checks`.
- **App lock:**
  - `AppLock`: one passphrase counter shared by unlocking and changing the lock.
  - Back-off after the 5th failure: `min(300, 2^(n-4))` seconds.
  - Idle lock on the monotonic clock.
  - Gate: 423 JSON, or 303 to `/lock`.
- **Pages:**
  - The `/lock` page with its own CSP and the full set of security headers.
  - `sw_source`: the version is a hash of the shell files.
  - `/api/appx/badges` always answers `{"badges":{}}` (see the lead requests).
- **Launcher:**
  - Writes a plist into `AppxOptions.launch_agents_dir`. That is `ASTRALA_LAUNCHAGENTS_DIR`, or `~/Library/LaunchAgents` in production only.
  - launchctl runs through an injected function and is switched off by `ASTRALA_NO_LAUNCHCTL`.
  - The tests never touch `~/Library` or launchctl.

### `license_feature.hpp/.cpp`

- **Verification:** only through `astrala_license` (`evaluate`, `parse_and_verify`, `parse_and_verify_revocations`, `machine_fingerprint`).
- **Machine id:** from `proc::hardware_uuid()`.
- **Key config:** `build_key_config` reads `astrala/license_keys.json`, or the `ASTRALA_LICENSE_KEYS_FILE` test override.
  - A bundled build ignores the override.
  - A bundled build refuses throwaway development keys (`_comment` containing `THROWAWAY`) and stays required.
- **Storage, as Python:**
  - `data/astrala.lic` and `data/astrala.revoked`, mode 0600.
  - kv keys `license.first_run`, `license.high_water`, and `license.revocations` (`{"issued","ids":sorted}`).
  - Revocations are protected against replay: an older list cannot undo a newer one.
- **Trial:**
  - 14 days.
  - Server mode allows 5 seats.
  - `check_new_seat` answers 402 `license_seats`.
- **The 402 gate:**
  - Allow-list ported by hand from `_BAD_PATH`, `_OPEN_ANY` and `_OPEN_READ`.
  - A websocket upgrade is always refused.
  - The body is `{detail, error, license}`, with `X-Astrala-License`, `no-store` and `nosniff`.
  - It shares the single request-gate slot with the app lock: lock first, then licence (Python's middleware order).
- **Other refusal points:**
  - An `agent().add_before_run` hook refuses runs with 402 while the licence blocks.
  - `updates_ended` is a status, not a refusal.

### `register.cpp`

- The feature table.
- `provide<>` for `Engines`, `AppLock` and `LicenseService`.
- The combined gate.
- The licence startup step.

## Tests

`cpp/tests/feat_appmgmt/`: 30 tests in total.
- `archive_test` (6), including a fixed-seed mutation loop: seed `0x5EED2023`, 3000 iterations, 410 extracted, 2590 refused, no crash.
- `versions_test` (3).
- `license_test` (6). These use the in-memory signer keys from `tests/license/signer.hpp`; no keychain is involved. `TestClock` covers trial, expiry, the clock set backwards, revocation replay and seats.
- `appx_test` (8).
- `engines_test` (7). These use a fake release server on 127.0.0.1:18650–18699 and cover:
  - a good install
  - wrong digest
  - truncated file
  - redirect to another host
  - hostile archive (nothing escapes; no `.tmp-` folder is left behind)
  - runtime selection
  - setup-llama with a test pin
  - history and audit rows
  - admin only; updates off in server mode

| Configuration | Result |
|---|---|
| `cpp/build-wp23` (debug) | 30 tests, 0 failed checks, 0 warnings |
| `cpp/build-wp23-asan` (ASan+UBSan) | 30 tests, 0 failed checks; the mutation loop is clean |
| `cpp/build-wp23-rel` (Release) | 30 tests, 0 failed checks |
| `cpp/build-wp23-tsan` (one ThreadSanitizer run) | 30 tests, 0 failed checks, no TSan reports |

## Python HTTP tests

The server binary was built with `-DASTRALA_ONLY="base;http;db;crypto;proc;netclient;textlib;tls;app;server;docs;license;media;ws;feat_auth;feat_appmgmt"`.

The harness asks the OS for a free port, which would fall outside this package's range. A small pytest plugin outside the repo therefore maps every loopback bind to port 0 onto 127.0.0.1:18650–18699: `/private/tmp/claude-501/s/597798690409/scratchpad/wp23plug/wp23_ports.py`. The command was:

```
PYTHONPATH=<scratchpad>/wp23plug ASTRALA_SERVER_BIN=$PWD/cpp/build-wp23/src/server/astrala-server \
  .venv/bin/python -m pytest <file> -q -p no:cacheprovider -p wp23_ports
```

| File | Result | Failures |
|---|---|---|
| `tests/integration/test_engines_server.py` | 6 passed, 3 failed | Expected, deliberate: `test_check_and_install_upgrade_downgrade` and `test_broken_version_rolls_back` (pip installs; see below), `test_restart` (409, no re-exec hook) |
| `tests/integration/test_appx_server.py` | 4 passed, 2 failed | `test_lock_refuses_api_calls` expects `/api/chats` and `/api/settings` = 200 after unlocking; those routes are not in this build. `test_launch_at_login…` asserts `ProgramArguments[1]` ends with `server.py`; it needs `cpp/docs/patches/wp23-tests.patch` |
| `tests/ui/test_ui_engines.py` | 0 passed, 5 failed | The shell loads resources that answer 404 in this partial build (other packages' routes; not checked one by one); the ddgs version picker does not appear because pip components are not updatable here |
| `tests/ui/test_ui_appx.py` | 0 passed, 8 failed | Same 404 console errors from routes outside this build |

The UI tests need the full server before they can be judged.

The four Python files are unchanged. No process or listening port is left running in 18650–18699.

## Deliberate differences

1. **Python packages (pip components) are never changed from C++.**
   - Changing them needs a running Python (pip, rollback, self-test), which the C++ rules forbid.
   - They are listed with `updatable:false, bundled:true`. preview/install answer 400 with Python's bundled-app text.
   - Installed versions are read from the helper environment's `*.dist-info/METADATA` without running Python. The environment is found in this order:
     1. `ASTRALA_ENGINES_PYTHON`
     2. `ASTRALA_HELPER_PYTHON`
     3. `.venv`
     4. `../python`
   - The Python version is read from `pyvenv.cfg`.
   - Only the llama.cpp runtime can be installed.
2. **`POST /api/engines/restart`** now calls `Services::request_restart()` (see "Changes since the first report"). Without a handler (TestApp, `--routes`) it answers 409 "This launch mode cannot restart itself; restart Astrala by hand.", Python's text.
3. **`GET /api/engines/job/events`** goes through the core's run stream, which sends its own leading `start` event before the job events.
4. **Licence times:** the library evaluates whole seconds, while Python uses floats. Floats are still stored the Python way. Decisions can differ by less than 1 s at an exact boundary.
5. **LaunchAgent plist:**
   - ProgramArguments are `[astrala-server, --port N]`; Python's are `[python, server.py, --port N]`. There is no `--host`, as in Python.
   - `PYTHONUNBUFFERED` is not set.
6. **Archives:**
   - Trailing bytes after the tar end marker are not read, as with `tarfile`.
   - Added refusals that Python's tarfile would allow: backslash in a name, `GNU.sparse`, base-256 sizes, a global pax path.
7. **Job log lines** are cut at 500 bytes; Python cuts at 500 characters.

## Requests for the lead

1. *(Done by the core; see the changes section.)* **Core bug:** `DbAudit::write` (`cpp/src/app/services.cpp`) passes `":name"` column names to `Database::insert`, which refuses them ("invalid SQL identifier"). Every `svc.audit().write` fails. This package writes its `audit_log` rows directly, as `rules.audit` does.
2. *(Done; see the changes section.)* **A seat check before creating or re-enabling an account.** Auth needs an interface to call so the 5-seat limit is enforced. `LicenseService::check_new_seat(admins)` exists and is provided through `provide<appmgmt::LicenseService>`.
3. *(Done; see the changes section.)* **Run start checks.** The licence gate refuses agent runs through `add_before_run`. Model loads and generator starts (`ModelManager`, `RunRegistry`) need the same check.
4. *(Done; see the changes section.)* **A NavBadges provider contract.** Until there is one, `/api/appx/badges` answers `{"badges":{}}`.
5. *(Done; see the changes section.)* **RequestGate should return a full Reply.** The 303 to `/lock` is currently a JsonReply with a null body.
6. *(Done; see the changes section.)* **Re-exec hook** for `/api/engines/restart`.
7. **Decision on pip components.** Should they stay bundled-only in the C++ build (current behaviour), or go through a helper-protocol operation?
8. *(Done; see the changes section.)* **Apply `cpp/docs/patches/wp23-tests.patch`** to `tests/integration/test_appx_server.py`. It accepts the C++ server's plist arguments.

## Files

- `cpp/src/feat_appmgmt/`:
  - `CMakeLists.txt`
  - `archive.{hpp,cpp}`
  - `versions.{hpp,cpp}`
  - `engines.{hpp,cpp}`
  - `engines_routes.cpp`
  - `appx.{hpp,cpp}`
  - `license_feature.{hpp,cpp}`
  - `features.hpp`
  - `register.cpp`
- `cpp/tests/feat_appmgmt/`:
  - `main.cpp`
  - `helpers.{hpp,cpp}`
  - `archive_test.cpp`
  - `versions_test.cpp`
  - `license_test.cpp`
  - `appx_test.cpp`
  - `engines_test.cpp`
- `cpp/docs/patches/wp23-tests.patch`
- `cpp/docs/status/appmgmt.md`

## Changes since the first report (2026-12-09)

The core's new hooks are wired in. The builds were redone from scratch with `-j2`. The server build is `cpp/build-wp23`, with `ASTRALA_ONLY` = core + `platform;docs;license;media;ws;feat_auth;feat_authx;feat_appmgmt`.

1. **Seat limit.**
   - `register.cpp` registers `Services::add_before_seat`. The hook counts the enabled administrators (`count_admins` SQL), calls `check_new_seat`, and refuses with 402 and the licence text. Afterwards it invalidates the licence cache.
   - Checked over HTTP against the real binary, with a throwaway key from `tools/dev_license.py` (keys in the scratchpad, outside the repo) and a licence of 6 seats:
     - The trial's 6th account is refused with "The trial allows 5 accounts and 5 are in use. …".
     - With 6/6 seats in use, the 7th account is refused with "Your licence allows 6 accounts and 6 are in use. Disable an account or get a licence with more seats." on three paths: admin create, invitation accept and registration. No row is left.
     - Disabling one account frees a seat: the invitation then succeeds.
     - Re-enabling a disabled account is refused when full, and the account stays disabled.
   - The same script against the Python server gives the same statuses and bodies on every step.
   - **Not run end to end:** the first single-sign-on sign-in. It goes through the same `Users::create`, but no fake identity provider was set up in this run.
   - Unit test `license_before_seat_hook`.
2. **App lock.**
   - A locked app's `GET /` now gets a real 303 `RawReply` from `Services::set_response_gate` (`AppLock::page_gate`).
   - API calls keep the 423 JSON reply in the request gate, which runs before the licence gate, so the lock still comes first as in Python.
   - Compared with the Python server for 12 requests while locked, covering `/`, `/lock`, `/api/*`, `/v1/models`, `/ollama/*`, the unlock route and the open routes. Status, Location, Cache-Control, X-Astrala-Locked and JSON bodies are equal. Remaining differences:
     - The core adds `X-Content-Type-Options: nosniff` to the 303 (core decision: standard headers on every response).
     - The gzip length of `/lock` differs by 1 byte because the nonce is random. The page itself equals Python's byte for byte; new test `appx_lock_page_matches_python`, fixture `cpp/tests/feat_appmgmt/fixtures/lock_page_NONCE.html`.
     - `/api/pub/agent` gives 401 in Python and 404 here: the publish route is not in this build. Neither is locked.
3. **Restart.**
   - `POST /api/engines/restart` calls `request_restart()`. It answers `{"restarting": true, "boot": <id>}` and writes an audit row, as Python does. A refusal answers 409 with the handler's text and an audit row with `ok=0`.
   - Run end to end with the real binary in server mode (`[updates] allow = true`, port in 18650–18699), three restarts in a row. Each time:
     - the reply arrived;
     - a request whose body was still being sent when the stop began was answered;
     - the server came back with a new boot id and the same pid;
     - `ps` showed the same arguments (and so the same port);
     - the admin's session still worked (`/api/me` 200).
   - `lsof -p` showed 21 descriptors before and 17 after three restarts.
   - In `tests/integration/test_engines_server.py::test_restart`, the restart part now passes. Only its last line fails: `ddgs` installed == "1.0.0", which depends on the pip install (deliberate difference 1).
4. **Nav badges.**
   - `/api/appx/badges` merges `Services::nav_badges(principal)` with Python's filter: nav pages only, positive non-boolean integers, at most 999.
   - The Python tree has no `nav_badges` provider at all: no update badge and no licence badge. So this package registers none, and the C++ answer equals Python's (`{"badges":{}}`).
   - Difference: the core merges providers with later-wins, while Python sums the same page across providers. It only matters if two providers name the same page.
   - Test `appx_badges_merge_providers`.
5. **Before-start hook.**
   - `add_before_start` refuses any kind (run, generate, load, …) with 402 "Astrala is not licensed: …" while the licence blocks. These are Python's `LicenseRequired` and `_refusal()` text.
   - Python never refuses because a feature is not included (`LicenseService.has` exists but no caller uses it), so neither does C++.
   - Test `license_before_start_refuses_when_blocked` uses the fake kind "fake".
6. **Audit rows.**
   - In this package, only the engines routes write audit rows, as in Python. `features/license.py`, `features/appx.py` and `engines.py` write none: licence install/remove and lock changes are not audited in Python. Update-check settings belong to WP-25.
   - Rows are still inserted directly, as `rules.audit` does. Argument truncation now counts characters (`summarize_args`).
   - Compared against the Python server (same requests: runtime refused, runtime selected, unknown install, bundled preview). The `audit_log` rows (user_id, tool, source, arguments, decision, how, ok, and the null columns) and the `engine_history` rows are identical.
7. **Re-runs** after the plist change and these changes. All configurations: 34 tests, 0 failed checks, zero warnings, no audit-write failures.

   | Configuration | Result |
   |---|---|
   | `build-wp23` (debug) | 34 / 0 |
   | `build-wp23-asan` (ASan+UBSan) | 34 / 0 |
   | `build-wp23-rel` (Release) | 34 / 0 |
   | `build-wp23-tsan` (one run) | 34 / 0, no reports |

   The mutation loop is unchanged: 3000 iterations, 410 extracted, 2590 refused.

**Python HTTP tests again:**

| File | Result | Failures |
|---|---|---|
| `test_engines_server.py` | 6 passed, 3 failed | Two pip-install tests, and `test_restart`'s final pip assertion |
| `test_appx_server.py` | 5 passed, 1 failed | `test_lock_refuses_api_calls` needs `/api/chats` and `/api/settings`, which are not in this build. The plist test passes; the lead applied `wp23-tests.patch` |

**Still open for the lead:**
- The pip-component decision (request 7).
- Python's per-page badge sums, if two providers ever share a page.
- The licence view cache is invalidated before the account row is written, not after. The seat check itself always reads fresh state, but `GET /api/license` can show the old seat count for up to 3 s.

**Scripts used, outside the repo:** `/private/tmp/claude-501/s/597798690409/scratchpad/wp23plug/wp23_e2e.py` (modes: seats, restart, lock, audit) and `wp23_ports.py`.
