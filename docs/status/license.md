# Licence verification (Python side) — status

> Historical handoff of the Python app (round 5). The Python code it describes was removed on 2026-12-10; the C++
> state of this area is in `cpp/docs/status/` and the README.

Format: "Licence format (version 1)" (ECDSA P-256 / SHA-256, low-S DER, canonical JSON, `ASTRALA-LICENSE-1.<P>.<S>`),
implemented in `astrala/license.py`, aligned with the C++ library/generator (`cpp/src/license`, `licensing/`), the
reference `licensing/reference_verify.py` and `docs/LICENSING.md`.

## Alignment with the C++ side (follow-up, done)
- Low-S required (`0 < r < n`, `0 < s <= n/2`, DER must re-encode identically); `tools/dev_license.py` normalises
  `s = min(s, n - s)`. The high-S twin of a valid licence is refused (`test_low_s_required_and_dev_tool_normalises`).
- Strict base64url: alphabet only, non-empty, no padding, decode -> re-encode -> compare.
- Canonical JSON = `json.dumps(sort_keys=True, separators=(",",":"), ensure_ascii=False)`; escapes checked against
  the reference (`\u0001` lowercase, DEL and non-ASCII raw; `\u0073`, `\/` and uppercase `\U0001`-style escapes refused).
- Field rules as the reference: id lowercase UUID v4; `expires`/`updates_until`/`machine` present (null allowed);
  `email` (<=254) / `company` (<=200) / `note` (<=500) absent or null; name 1-200, product 1-64, <=64 features of 1-64,
  seats 1-1,000,000, times 0-253402300799; lengths in code points; `expires > not_before`; surrounding spaces/tabs/CR/LF
  ignored and the 8 KB limit applied after trimming. Removed: my former 10-minute `not_before` grace (the reference has
  none) and a bracket-count pre-check (it could refuse valid licences with brackets in their text).
- Fixed check order (decides the code): size/envelope/base64/JSON/canonical/depth/schema -> `unknown_key` ->
  `bad_signature` -> `retired_key` (new code: issued after the key's `retired_after`) -> `wrong_product` -> `revoked` ->
  `not_yet_valid` -> `expired` -> `wrong_machine`. The machine UUID must have the hardware-UUID shape (no trimming).
- `updates_ended` is a status: `License.status == "updates_ended"`, `updates_covered = False`, state `licensed`.
- Keys file entries as `astrala-license export-public`: `{"key_id", "public_key_pem", "retired_after"}` (null or -1 = active).
- Revocation lists: 1 MiB / 10,000 entries, `reason` (0-200) and `at` required; `retired_key` applies. Replay
  protection: the accepted list's `issued` and ids are kept in the kv store (`license.revocations`); an older list is
  refused on POST and ignored when dropped in (`revocation_error: "older_list_ignored"`); a list with the same `issued`
  can only add ids; deleting `astrala.revoked` does not un-revoke.
- Trial: 5 accounts during the built-in trial in server mode (`TRIAL_SEATS`, same as C++ `kDefaultTrialSeats`); more
  gives `over_seats` (nothing blocked; account creation refused). Rollback floor = max(high-water mark, first run), as C++.
- Cross-tests in `tests/unit/test_license.py` (skipped, naming the build command, if `licensing/build/astrala-license`
  is missing; it was present and they ran): two licences (non-ASCII; machine-bound with updates_until) and a revocation
  list issued by the real binary (encrypted key file in a `mkdtemp` folder under $TMPDIR, removed afterwards; no
  keychain) verify in Python with the exported key file, incl. wrong machine, updates_ended, revoked. A corpus of 245
  texts (182 random mutations of the two generator licences, 40 of a Python licence, 23 re-signed canonical/schema/
  envelope edge cases incl. high-S, whitespace, uppercase escape, depth 4/5) gets identical codes from
  `astrala/license.py` and `licensing/reference_verify.py`: 0 disagreements. The Python-signed vector embedded in
  `cpp/tests/license/license_test.cpp` (key A from `signer.hpp`) verifies in both.
- Reference vs this implementation: I found no case where I believe the reference is wrong and nothing was resolved
  differently (probed e.g. a 5000-deep `[` payload: both answer `malformed`).

## Files
New: `astrala/license.py`, `astrala/features/license.py`, `astrala/license_keys.json` (empty key list, `required: false`),
`static/js/settings/license.js`, `static/css/license.css`, `tools/dev_license.py`, `tests/unit/test_license.py`,
`tests/integration/test_license_server.py`, `tests/security/test_license.py`, `tests/ui/test_ui_license.py`, this file.
Changed (pre-approved single edits): `astrala/features/__init__.py` (`"license"` added to MODULES), `static/js/settings.js`
(`'license'` added to EXT_FILES).

## What works, and how it was tested (all run, all passing)
- Current totals after the C++ alignment: unit 30, integration 4, security 8, UI 3 (45 passed in one run).
- `tests/unit/test_license.py`: 30 passed (the original 20 plus low-S, check order, retired key, updates_ended,
  reference field limits, revocation limits, trial seats / rollback floor, and the three cross-tests). Covers every error code; strict envelope (prefix, two dots, base64url alphabet,
  canonical base64, padding); canonical-form rejections, each with a *valid* signature over the non-canonical bytes
  (whitespace, key order, escaped non-ASCII, escaped ASCII, `\/`, floats, exponents, `-0`, duplicate keys, NaN, BOM,
  invalid UTF-8, lone surrogate, top-level array, depth 5); field types and ranges; DER tricks (raw r||s, trailing byte,
  non-minimal integer, r = 0, signature without the prefix); 3000 random mutations of a licence, none accepted; expiry,
  not-before (no grace), machine binding, revocation, `updates_covered`; every `evaluate` state incl. clock
  rollback (> 48 h back uses the high-water mark and flags it) and seats; build-file loader (test override ignored when
  bundled; a bad key or file is never trusted); `ioreg` with fixed argv, no shell, timeout, cached; the developer tool
  (refuses a key directory inside the repository; keygen/issue round trip); the in-process wrappers (agent run/compact,
  model stream, the four generators' submit, account create / re-enable) with a stub service.
- `tests/integration/test_license_server.py`: 4 passed (now also: deleting the revocation file or dropping in an
  older list does not un-revoke; during the trial a 6th account is refused with "The trial allows 5 accounts") (real harness servers, throwaway key through
  `ASTRALA_LICENSE_KEYS_FILE` with `required: true`, fake model servers).
  1. Trial running: chat works, 14 days left, admin banner; install from text (stored 0600); six bad licences
     (unknown key, expired, wrong machine, bad signature, malformed, too large) each 400 with its code and the good one
     stays; non-JSON 400, oversize body 413; a revocation list turns the licence invalid, an older list is refused;
     remove → trial; machine code route.
  2. Trial expired → 402 on 25 work surfaces (see list below) and 200 on 13 allow-listed reads/writes; install valid
     licence → chat and /v1 work; expired licence dropped in as `astrala.lic` → `expired`, 402 again, file re-moded
     to 0600; licence for another Mac → `invalid/wrong_machine`; licence bound to this Mac → works.
  3. Source build (`required: false`, trial days 0): unaffected; installing says the build has no keys.
  4. Server mode: roles on all four routes (user/builder: public view only, POST/DELETE/machine 403; anonymous 401);
     5-seat licence with 5 accounts → creating a 6th refused (402); disabling one frees a seat; re-enabling refused;
     2-seat licence → `over_seats`, existing accounts still chat, creation refused; licence expiring → user's 402
     body has only the public fields (no customer name), admin's has the reason; reading chats still works; removing
     the licence returns to the trial.
- `tests/security/test_license.py`: 8 passed. Unknown key and algorithm confusion (another key claiming the embedded
  key_id, P-384, `alg: none` with empty signatures, HMAC keyed with the public key, the right key with SHA-384/512/1,
  revocation list passed off as a licence, signature transplanted between licences); key file accepts P-256 SPKI only
  (Ed25519, RSA, P-384, a private key all refused); env overrides (keys file, trial days, machine UUID) ignored with
  `ASTRALA_BUNDLED=1` (subprocess); the licence modules never read the settings store and use only three kv keys (first run, high-water mark, accepted revocations); the
  gate allow-list (37 bypass shapes refused, 15 allowed); raw-socket requests against a blocked server (`//api`,
  `/api/./`, `/api/../`, `/api/license/../chat`, trailing slashes, HEAD, OPTIONS, `/V1`, `/v1/`, `/ollama`,
  `/api/pub`, `/a/x`, `/embed/x`, backslash, `%2e%2e`) all 402 (the last two 400/402/404); settings routes
  (`/api/settings`, `/api/appx/prefs`, `/api/me`) with key/required/trial fields change nothing; POSTing a key file or a
  PEM as a licence is refused; `<img onerror>` / `<script>` in customer name, company, note and features shown as text,
  no element created, `window.__pwned` undefined (Chrome).
- `tests/ui/test_ui_license.py`: 3 passed (Chrome): the section at 1280 light and 390 dark — trial status and chip,
  admin banner from `watch()`, 64-char machine code with copy button, bad licence → plain-language error, paste a
  licence → details, a second bad one keeps the first, Remove with confirmation → trial, no horizontal overflow, no
  console errors other than the two expected 400 responses; a source build says "Licensing is not enforced in this build."
- `tests/security/test_route_policy.py`: only `test_security_doc_table_is_current` fails (route table needs regenerating).
- `tests/unit` as a whole: 3 failures in files not owned here (`test_auth_routes::test_polling_with_an_idle_header…`,
  `test_config::test_example_file…` — both pass when run alone; `test_videogen::test_ltx25_recipe` depends on a file in
  ~/.cache/huggingface).

## Routes (POLICY in astrala/features/license.py)
| Route | Minimum role |
|---|---|
| `GET /api/license` | user (non-admins get `required, state, licensed, edition, blocked, message, admin` only) |
| `POST /api/license` | admin (licence or signed revocation list; verified before storing) |
| `DELETE /api/license` | admin |
| `GET /api/license/machine` | admin (SHA-256 machine code, never the hardware UUID) |

## Enforcement choke points (when `required` and the state is trial_expired / expired / invalid)
| Choke point | Where | How | Test |
|---|---|---|---|
| Every HTTP request after authentication | `astrala/features/license.py:336` `LicenseGate`, appended innermost at `:464` (runs after `server.py:305` `guard`) | 402 unless `gate_allows()` (`:327`): explicit allow-list; websockets closed | integration 2, 4; security raw + pure |
| Chat / compact HTTP (`server.py:1016`, `:1022`, both via `_prepare_run` `server.py:916`) | gate | 402 | integration 2 |
| `/v1/*` incl. `/v1/mcp`, `/v1/messages`, `/v1/embeddings`, `/v1/images/generations` (`server.py:1599` `_v1_principal`) and `/ollama/*` | gate | 402 | integration 2, security |
| Published agents `/api/pub/*`, `/a/*`, `/embed/*` (`astrala/publish.py`) | gate | 402 | integration 2, security |
| Generator jobs `/api/{imagegen,videogen,threed,audiogen}/jobs` | gate | 402 | integration 2 |
| `Agent.run` `astrala/agent.py:646`, `Agent.compact` `:1294` — covers triggers `features/actions.py:480`, runs/schedules `features/runs.py:675`, published agents `publish.py:1187`, MCP agents `mcp_server.py:313`, studio tests `features/studiotest.py:537,685`, devtools `features/devtools.py:309` | `_wrap_agent` `:371` (instance, in `startup`) | emits `{"type":"error","license_required":true}` and returns | unit (stub); live trigger/schedule firing not tested |
| `ModelManager.stream` `astrala/providers/manager.py:832` — covers /v1, /ollama, MCP `mcp_server.py:268`, flows `flows.py:1213` | `_wrap_manager` `:391` | yields one error event | unit (stub) |
| `ImageGen.submit` `astrala/imagegen.py:935`, `VideoGen.submit` `videogen.py:728`, `ThreeD.submit` `threed.py:450`, `AudioGen.submit` `audiogen.py:574` | `_wrap_generators` `:410` (class level) | raises HTTP 402 | unit |
| Account creation `astrala/auth/users.py:166` (admin route, invitations `users.py:409`, OIDC provisioning `auth/oidc.py:702`) and re-enabling `users.py:194` | `_wrap_users` `:433` → `check_new_seat` `:296` | AuthError `license_seats`, 402, beyond `seats` (or while blocked, except when no admin exists) | integration 4 (admin route create and PUT re-enable); invitation and OIDC paths not tested live |

Allow-list while blocked: any method on `/login`, `/auth/*`, `/api/license`, `/api/license/machine`, `/api/me[/…]`,
`/api/settings`, `/api/data/clear`, `/api/appx/*` (app lock), `/api/dataops/*` (backups, export, restore),
`/api/appupdate[/…]`, `/api/admin/users[/…]`, `/api/admin/invitations[/…]`; GET/HEAD on `/`, `/lock`, `/sw.js`,
`/healthz`, `/readyz`, `/favicon.ico`, `/robots.txt`, `/static/*`, `/icons/<name>`, `/canvas/frame`,
`/canvas/katex.css`, and `/api/*` except `/api/pub/*`. Paths with `//`, `.`/`..` segments, `\` or `%` are refused.

## Behaviour notes
- `over_seats`: nothing blocked; creating / re-enabling accounts refused. Seats = enabled accounts with an email
  (server mode); local mode counts 1. During the built-in trial the limit is 5 (same as C++).
- `updates_covered = false`: admin banner only. Trial: admin banner with days left. Clock rollback: admin banner.
- An installed licence that later fails (revoked, other Mac, key removed) makes the state `invalid`/`expired`
  even if the trial would still be running.
- `required: true` with no loadable key fails closed (nothing can be installed; blocked after the trial).
- `svc.license.has(feature)` exists (true for everything when licensing is not required); nothing is gated by feature.
- Tests-only env (all ignored when `ASTRALA_BUNDLED=1`): `ASTRALA_LICENSE_KEYS_FILE`, `ASTRALA_LICENSE_TRIAL_DAYS`,
  `ASTRALA_LICENSE_MACHINE_UUID`.
- `cryptography` 51.0.1 in `.venv`; ECDSA P-256 verification works.

## Not done / not verified
- GET/HEAD on `/api/*` stays open while blocked so the UI works; a new GET route added later is therefore not blocked by
  default (all other methods and paths are).
- `ModelManager.embed` (in-process embedding/indexing) is not gated; `/v1/embeddings` over HTTP is.
- In-process wrappers tested with stubs only; a scheduled run or trigger firing while blocked was not run end to end.
- The admin banner outside Settings needs a one-line hook in `static/js/app.js` (not mine; tested by calling `watch()`).
- Menu bar app: nothing changed.
- `docs/LICENSING.md` not touched.

## Requests for the lead
1. `tools/build_macapp.py`: flags `--license-keys <file>` (one or more SPKI PEMs, or the generator's key list) and
   `--license-required/--no-license-required`; write `astrala/license_keys.json` into the bundle as
   `{"required": <bool>, "released": <build time, unix seconds>, "keys": [{"key_id": <first 16 hex of SHA-256(SPKI DER)>, "public_key_pem": …}]}`;
   check each key loads with `astrala.license.load_key(pem, key_id)`; refuse a key file whose `_comment` contains
   "THROWAWAY" (written by `tools/dev_license.py`); make sure the JSON ships as package data and that the bundle runs
   with `ASTRALA_BUNDLED=1`.
2. `static/js/app.js`, next to the appupdate line 534:
   `import('./settings/license.js').then((m) => m.watch && m.watch()).catch(() => {});`
3. Regenerate the route table: `tools/route_table.py --write`.
4. Interop with C++ is done (see "Alignment"). Build tool: the keys file can be the JSON from
   `astrala-license export-public` plus `"required"` and `"released"` (= `ASTRALA_RELEASE_TIME`).
5. Menu bar app: optionally show `GET /api/license` → `message`, and open Settings → Licence on a 402.

## For docs/STATUS.md and the README
- Licensing: signed licences (ECDSA P-256) checked offline; 14-day trial; Settings → Licence to install, remove and
  copy the machine code. Enforced only in builds that embed the vendor's keys with `required: true`; a source
  checkout runs without a licence.
- Unlicensed (trial over, expired, invalid): the UI, settings, export and sign-in stay available; chat, agents,
  generation, /v1, MCP, published agents and triggers answer 402.
