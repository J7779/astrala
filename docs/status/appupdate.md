# Package `appupdate` — one update check for Astrala itself

> Historical handoff of the Python app (round 5). The Python code it describes was removed on 2026-12-10; the C++
> state of this area is in `cpp/docs/status/` and the README.

## What exists
- `astrala/appupdate.py` — version comparison (semantic versioning), configuration (build file → astrala.toml →
  environment; never the settings store), Ed25519 verification with `cryptography` (already pinned), strict feed
  parsing, the outbound fetch (netguard.safe_fetch, https/443 only, no redirects, 256 KB, 10 s; loopback test seam
  from the environment only, never when `ASTRALA_BUNDLED=1`), and `Updater` (state in the `kv` table: last result,
  skipped version, postponement, auto switch, last automatic check).
- `astrala/update_feed.json` — the build-time feed address, public key, download hosts. Empty in the source tree.
- `astrala/features/appupdate.py` — routes, the automatic check (at most once a day; first try 120 s after start,
  `ASTRALA_UPDATE_AUTO_DELAY` overrides for tests).
- `static/js/settings/appupdate.js`, `static/css/appupdate.css` — Settings → Updates (section id `appupdate`) and
  `watch()` for the dot on the Settings button.
- `tools/sign_update_feed.py` — the owner's tool: keygen (private key 0600, never in the repo), pubkey, sign, verify.
- `docs/UPDATES.md` — how to publish an update, the feed format.
- Version source of truth: `astrala/__init__.py` `__version__` (3.0.0). Also read by `server.py` (status, banner),
  `dataops.py` (backups) and `tools/build_macapp.py` (default for `--version`). `static/whatsnew.json` has its own
  `"version"` (the what's-new sheet; not used for updates).

## Routes
| route | minimum role |
|---|---|
| `GET /api/appupdate` | user (admins get notes, download, prompt; others versions + time only) |
| `POST /api/appupdate/check` | admin |
| `POST /api/appupdate/skip` `{version}` (409 for a critical update) | admin |
| `POST /api/appupdate/remind` (1 day) | admin |
| `POST /api/appupdate/settings` `{auto: bool}` — the only accepted key | admin |

## How it was tested
- `tests/unit/test_appupdate.py` — 38 passed: version order incl. pre-releases, 13 malformed versions; RFC 8032 §7.1
  test vectors 1–3 (key derivation, signature bytes, verify, tampered message refused); good feed (pretty-printed,
  reordered keys still verify); signature rejections (tampered, other key, missing, malformed, 63 bytes, no key,
  bad key); size cap, invalid JSON, NaN, duplicate keys, non-object; wrong types for every field; http / credentials /
  port / `javascript:` download URLs; foreign and look-alike download hosts; allow-listed host; sha256/size; not
  configured → no fetch; skip / newer version re-offered / remind; critical cannot be skipped; equal and older not
  offered; missing platform and minimum macOS; errors keep the last result; non-admin view; daily limit and auto off;
  config sources; User-Agent; loopback seam rules; non-https refused; signing tool (repo refusal, 0600, no overwrite,
  sign/verify round trip, refuses feeds the app would refuse).
- `tests/integration/test_appupdate_server.py` — 8 passed (harness servers, `tests/appupdate_fake_feed.py` on
  loopback): automatic check runs once and sends only `Astrala/<version> (<platform>)` (no cookie/authorization);
  manual check, skip, newer version re-offered, remind; critical (409 on skip) and a tampered feed (plain error, last
  result kept); settings accept only `auto`; **daily limit survives a restart**; component-update routes 404 by
  default; unconfigured build fetches nothing; server mode: user/builder read without prompt and get 403 on every
  action, anonymous refused, admin checks.
- `tests/security/test_appupdate.py` — 16 passed: config code never touches the settings store and no setting is
  named like a feed; PUT /api/settings and /api/appupdate/settings with feed keys change nothing and the fake feed
  receives no request; loopback redirects (foreign, private) refused without requesting the target; size cap;
  loopback seam refused for build/toml sources and when bundled; public path pinned to the checked IP; 3 kinds of
  redirect refused (target never contacted); private / link-local / loopback / `localhost` refused; unsigned and
  foreign-host feeds offer nothing.
- `tests/ui/test_ui_appupdate.py` — 5 passed (Chrome): section at 1280 light and 390 dark (offer, Download link
  `target=_blank rel=noopener`, "drag Astrala to Applications", SHA-256 + copy button, Skip, Remind, disclosure text,
  no sideways overflow at 390); `<img onerror>` + `<script>` planted in the notes are shown as text, no element is
  created, `window.__pwned` stays undefined; dot appears, Skip removes it; critical: "Important update", no Skip,
  Remind removes the dot; unconfigured build: message, no button, no dot. No console errors. Screenshots in
  `tests/artifacts/ui/appupdate-*.png`.

## Not done / not verified
- **No automatic download or install.** It would need a Developer ID signed, notarized app and an updater such as
  Sparkle (EdDSA appcast, bundle swap, relaunch) or an equivalent helper that checks the new bundle's code signature.
- Not run against a real https host (only the netguard path with a mock transport and the loopback seam).
- The dot needs one line in `static/js/app.js` (request below); the UI test calls `watch()` itself.
- "Updates" is not yet the first Settings section: `settings.js` inserts extension sections in load order before
  "About" (request below). The section declares `first: true`.
- The Material Symbols subset has no `system_update` icon; the section uses `sync`.
- `[updates] feed_url` etc. in astrala.toml work but config.py warns "Unknown setting" (request below).

## Requests for the lead
1. `static/js/app.js`: at startup (next to the `runs.js` watch line):
   `import('./settings/appupdate.js').then((m) => m.watch && m.watch()).catch(() => {});`
   and in the `#/settings/<section>` map change `updates: 'engines'` to `updates: 'appupdate'`.
2. `static/js/settings.js` `loadExt`: honour `section.first` — e.g. `SECTIONS.splice(s.first ? 0 : SECTIONS.length - 1, 0, [...])`.
3. `macapp/Sources/App.swift:404`: `checkUpdates()` → `openWeb("/#/settings/updates")` (with request 1) or
   `"/#/settings/appupdate"`.
4. `tools/build_macapp.py`: options `--update-url`, `--update-key`, `--update-download-host` that write
   `astrala/update_feed.json` **in the bundle copy** (never in the source tree); refuse a release build without
   them, or warn loudly. Also add `sign_update_feed.py` to the skipped tools (it holds no secret, but the app
   does not need it).
5. `astrala/config.py` `UpdatesConfig`: accept `feed_url`, `feed_public_key`, `feed_download_hosts` (strings / list)
   so astrala.toml does not warn; appupdate reads them from the file today.
