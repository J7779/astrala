# appx — app shell, navigation, PWA, themes, languages, onboarding, app lock, macOS launcher

> Historical handoff of the Python app (round 5). The Python code it describes was removed on 2026-12-10; the C++
> state of this area is in `cpp/docs/status/` and the README.

## What exists
1. **Navigation that scales** (`static/js/app.js`, `static/css/appx.css`, `static/index.html`)
   - Rail items are ordered by the account's preferences (`nav_order`, `nav_pinned`; pinned first). What does not fit
     (measured: rail height on desktop, width at ≤700 px) goes into a **More** sheet (`#rail-more`, `.nav-sheet`).
     The sheet lists overflow destinations with badges and `g` shortcuts, has **Customize** (pin / move up / move down /
     reset, keyboard operable, focus trapped, Esc closes) and an **Install** entry when the browser offers one.
   - Phone width: the same rail is the bottom bar (computed capacity, rest under More). The 390 px horizontal overflow
     is gone (measured ≤ 0 px on chat, agents, models, sessions, projects, analytics).
   - **Create / Workbench / Runs** appear only when `GET /api/appx/nav` says the file exists for this account
     (Workbench: admins only in server mode) **and** `import()` of the module succeeds and exports `mount`.
     Role hiding done by core.js (models/agents/admin) is respected. Admin stays hidden in local mode as before.
   - `g` then a letter: c chat, a agents, m models, p projects, e create, r runs, y analytics, s sessions, o compare,
     w workbench, i api, d admin. Shown in tooltips, the More sheet and the shortcut sheet.
   - Badges: `setBadge(page, n)` / `emit('nav-badge', {page, count})` from pages, and `GET /api/appx/badges`, which sums
     `nav_badges(svc, principal) -> {page: count}` from any loaded feature module that defines it (none does yet; polled
     every 60 s). The More button shows the sum of its hidden destinations' badges.
   - Command palette: `app.js` registers "Go to <page>" for every reachable page, Customize navigation, theme presets,
     tour, what's new, language, install, lock now — through `addPaletteSource`, **which palette.js does not have yet**
     (lead request 1). Until then the palette is unchanged.
2. **PWA**: `static/manifest.webmanifest` (id, scope, maskable icon, shortcuts; uses the existing PNGs in `static/brand/`,
   192/512/maskable-512 — verified by size in a test; no new PNGs were generated). `static/sw.js` served at **`/sw.js`**
   (scope `/`, version = app version + hash of the shell files, `Cache-Control: no-cache`): navigations network-only with
   `static/offline.html` as fallback; only `/static/{js,css,brand,locales,vendor/fonts}` + manifest cached, network-first;
   never `/`, `/api/`, `/v1/`, or anything with a query. Old `astrala-shell-*` caches deleted on activate. Registered only in
   secure contexts (https, or http on 127.0.0.1/localhost) — verified on `http://127.0.0.1`. `?nosw` skips it.
   Install prompt: `beforeinstallprompt` captured; offered in the More sheet, Settings and the palette.
3. **Themes** (token layer only, `appx.css`): presets Standard, Midnight (always dark), Aurora (light+dark), Solar (always
   light), High contrast (light+dark). Custom accent: `GET /api/appx/palette?hex=` builds light+dark roles with
   `tonal_palette()`; every text pair ≥ 4.5:1 (`palette_checks`, `contrast`). Density comfortable/compact, text size 85–130 %,
   reduce-motion switch (also hides the splash). Splash variants on the star theme: Guiding star (existing), Constellation,
   Starfield warp, Shooting star — same 1.5 s timeline, skipped by click/key via boot.js, hidden with reduced motion.
   All per account (`appx_prefs` table) and cached in localStorage for `static/js/appx-boot.js` (pre-paint).
4. **Languages**: `static/js/i18n.js` (`t(key, vars, fallback)`, English fallback, lazy `static/locales/<code>.json`,
   `fmtNumber/fmtDate/fmtRelative` via Intl, `<html lang dir>`, `data-i18n*` attributes, `onLanguage`). 119 shell keys in
   en, es, fr, de, pt, ja, zh-CN, ar (RTL). Applied to rail labels, rail tooltips, More sheet, my settings section, tour,
   what's new, shortcut sheet. Picker in Settings → App & appearance extras ("Follow the browser" default).
   Settings section titles need lead request 2. Adoption for pages: see the header comment of `i18n.js`.
5. **Onboarding** (`static/js/tour.js`): six-step tour (welcome, model picker, context meter, permission modes, Agents,
   Settings), skippable, Esc/←/→/Tab, focus kept, stored per account (`tour_done`), auto-shown once on first run (never
   under automation: `navigator.webdriver`), `?tour` forces it. "What's new" from `static/whatsnew.json`, once per version
   after the tour. Searchable shortcut sheet replaces the old one (`openShortcuts` in app.js now opens it; includes g-keys
   and slash commands).
6. **App lock (local mode)**: passphrase hashed with `astrala.auth.passwords.hash_password` (scrypt), kept in kv
   `appx.lock`. A pure ASGI middleware added from the feature module (`LockGate`, outermost) answers **423** to every
   `/api/` call except `/api/appx/lock*` and redirects `/` to `/lock` while locked; no change to server.py was needed.
   Locks on start (option) and after N idle minutes; idle counts from user activity the page reports
   (`POST /api/appx/lock/activity`, throttled), not from polling. Five free failures, then exponential back-off (≤ 5 min,
   429 + Retry-After). Changing or disabling needs the current passphrase. Off in server mode (sign-in covers it).
   `/v1` and `/ollama` are **not** locked (external tools); stated in the settings hint as "API calls" of the app.
   **macOS launcher**: `deploy/macos/make_app.sh [OUT] [PORT]` builds `Astrala.app` (zsh launcher: start server if
   `/healthz` does not answer, wait, `open` the browser; `.icns` from `icon.svg` via magick/qlmanage + sips + iconutil).
   "Open at login" switch (local mode on macOS, admin): writes `~/Library/LaunchAgents/com.astrala.server.plist`
   (plistlib, argv only) and `launchctl bootstrap`s it on the user's click; off = bootout + delete.
   `ASTRALA_LAUNCHAGENTS_DIR` / `ASTRALA_NO_LAUNCHCTL` redirect it in tests.

## Tests (all run, all passing)
- `tests/unit/test_appx.py` — 25: contrast reference values; palette AA for 13 named + 300 random colours; presets in
  appx.css meet AA on 7 role pairs; prefs validation + per-user storage; lock state machine (setup, lock, 423, `/`→`/lock`,
  activity does not unlock, wrong/right passphrase, idle, back-off 429, disable) and on-start/server-mode; sw source;
  manifest validity (PNG sizes read from the files); LaunchAgent plist; every locale has every key with same placeholders;
  i18n fallback/pickLanguage/isRtl executed in node.
- `tests/unit/test_appx_launcher.py` — 1: builds the bundle into `.test-data/appx-launcher-unit`, checks Info.plist,
  `icns` magic, exec bit, `zsh -n`, refuses a bad port; not executed.
- `tests/integration/test_appx_server.py` — 6: `/sw.js` + manifest + offline page headers/CSP; shell CSP unchanged and
  assets served; lock refuses `/api/chats|settings|status|appx/prefs` (GET and POST) with 423 on a real server, lock page
  has a nonce CSP; launch-at-login in a scratch dir; server mode: prefs per user (A≠B), invalid value 400, anon 401,
  missing CSRF 403; roles: lock config admin-only and 400 in server mode, launcher 403/400, workbench hidden for users.
- `tests/ui/test_ui_appx.py` — 9 (Chrome): rail + More at 1280×800, 1280×560, 390×844 (no clipped items, no horizontal
  overflow on six pages, More sheet keyboard open, g m); pin persists across reload at 390; presets + custom accent +
  density persist; language ar (RTL, translated rail) and fr (Intl number); tour keyboard + dismissal stored + searchable
  shortcut sheet; three splash variants skip on key, reduced motion; service worker controls the page on
  http://127.0.0.1, caches only static shell files, offline page shown after the server stops. Every test fails on a
  console error or a `securitypolicyviolation` event.
- Also run: `tests/ui/test_ui_smoke.py` + `tests/ui/test_ui_projects.py` (10 passed), `tests/unit/test_security_headers.py`
  (passes). Full `tests/unit`: 3 failures in files I do not own (test_deploy_artifacts Dockerfile COPY tools/,
  test_insights ×2). `tests/security`: route-policy failures for my new public routes (expected, lead), and
  test_findings knowledge-URL tests failing with `'NoneType' object has no attribute 'script'` (knowledgex, not mine).

## Not done / not verified
- Palette entries and translated Settings section titles wait for lead requests 1–2.
- No new PNG sizes generated for the web (existing brand PNGs reused); the launcher's `.icns` is generated.
- The launcher bundle was built and inspected, never run (it would start a server on the default port).
- Launch at login was never loaded into the real launchd (tests use a scratch folder with launchctl disabled).
- Install prompt UI only appears when Chrome fires `beforeinstallprompt`; not exercised in tests.
- Pre-paint script is a nonce'd **module** (`appx-boot.js`) because the template generator only nonces boot.js and
  modules; modules run after parsing, so a non-default preset can flash briefly on a slow first paint (lead request 3).
- Badges have no producer yet (contract `nav_badges(svc, principal)` documented above).

## Routes (minimum role in server mode)
| Route | Role |
|---|---|
| GET `/sw.js` | public (no user data) |
| GET `/lock` | public (lock page; redirects to `/` when not locked) |
| GET/PUT `/api/appx/prefs` | user (own row only) |
| GET `/api/appx/nav`, `/api/appx/badges`, `/api/appx/palette` | user |
| GET `/api/appx/lock`; POST `/api/appx/lock/{unlock,lock,activity}` | user (local mode only does anything) |
| PUT `/api/appx/lock` | admin (400 in server mode) |
| GET/POST `/api/appx/launcher` | admin (400 unless local mode on macOS) |

## Files
New: `astrala/features/appx.py`, `static/css/appx.css`, `static/js/i18n.js`, `static/js/tour.js`, `static/js/appx-boot.js`,
`static/js/applock.js`, `static/sw.js`, `static/offline.html`, `static/whatsnew.json`, `static/locales/{en,es,fr,de,pt,ja,zh-CN,ar}.json`,
`deploy/macos/make_app.sh`, the four test files, this file. Changed: `static/index.html`, `static/js/app.js`, `static/css/app.css`
(splash variants), `static/manifest.webmanifest`, `static/js/settings/appx.js`, `astrala/templates/app.html` (regenerated).
Not in the brief's name list but needed: `appx-boot.js`, `applock.js`, `offline.html`, `whatsnew.json`.
No new dependencies.
