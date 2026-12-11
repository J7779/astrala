# lanserve — "Agents on your network" (round 5)

> Historical handoff of the Python app (round 5). The Python code it describes was removed on 2026-12-10; the C++
> state of this area is in `cpp/docs/status/` and the README.

Local mode only. A setting starts a **second listener** (default port 8790, own interface choice) that serves the
published-agent surface and nothing else, so phones and other computers on the LAN can use hosted pages, the
widget and the web-key API without opening the whole app (`--host 0.0.0.0 --token …`).

## Files

- `astrala/lanserve.py` (new): the gate (`LanGate`, deny-by-default ASGI wrapper), `HostPolicy`, LAN address /
  `.local` name discovery, `LanServer` (second uvicorn server in the app's event loop), `install_hooks`.
- `astrala/features/lanserve.py` (new): `GET/PUT /api/lanserve`, start at boot, stop on shutdown, env for headless use.
- `static/js/settings/lanserve.js` (placeholder replaced), `static/css/lanserve.css` (new).
- Tests: `tests/unit/test_lanserve.py`, `tests/unit/test_lanserve_app.py`, `tests/integration/test_lanserve.py`,
  `tests/ui/test_ui_lanserve.py`.

## How it works

1. **Gate first.** The LAN uvicorn server's app is `LanGate(app)`; it runs before every middleware of the app.
   - Only ASGI `http` scopes pass. `websocket` is closed (1008); `lifespan` and unknown types are dropped (the
     listener runs with `lifespan="off"`, so the app's startup never runs twice).
   - Method + path must be on the allow-list below (exact regexes, case-sensitive, no `.`/`..` segments, no `//`).
     The raw request target (`raw_path`) must equal the decoded path, so `%2e%2e`, `%2f`, any percent-encoding and
     absolute-URI request lines (`GET http://x/a/slug`) are 404. `root_path` must be empty. Methods are
     compared as sent (`get` is not `GET`).
   - Host header: exactly one, `name[:port]` with the listener's port, name in the allowed set (see below),
     otherwise 403. IPv6 literals refused (the listener is IPv4).
   - Removed headers: `cookie`, `x-api-key`, `forwarded`, `x-real-ip`, `x-forwarded-*`; `Authorization` kept only
     as `Bearer wk_/ws_/wb_…`; `X-Astrala-Key` only `wk_/ws_…`. `/v1/chat/completions` (non-OPTIONS) needs a
     `wk_`/`ws_` token, else 401 at the gate.
   - Request bodies capped at 512 KB (`security.BodyLimitMiddleware`) before the app reads them.
   - Sets `scope["astrala.listener"] = "lan"` and `scope["astrala.lan_host_ok"] = True`. Only the gate sets these
     (ASGI scope, not a header; a header of that name changes nothing — tested).
2. **Never the owner.** `install_hooks` (run by the feature's `install`, local mode only) wraps
   `security.host_allowed` (a LAN request uses the gate's Host verdict; every other request: unchanged) and the
   app's `auth.authenticate` (a LAN request → `None`, i.e. nobody). Only "public" routes work; any `me()` → 401.
   See "Requests for the lead": this belongs in `server.py`'s guard.
3. **Allowed host names.** Interface "all" (binds 0.0.0.0): the machine's current LAN IPv4 addresses (re-read
   every 30 s), `127.0.0.1`, `localhost`, `<LocalHostName>.local`, extra names. One address: that address,
   `.local` name, extra names. Names are DNS names or IPv4 literals (validated); `*` impossible → DNS rebinding stays blocked.
4. **CORS / limits.** Unchanged publish code: key allowed origins, preflight rules, per-key rate/quota, per-visitor
   limits, failed-key blocking (client address = socket peer; forwarded headers are stripped).
5. **Lifecycle.** `PUT /api/lanserve` starts/stops/restarts without restarting Astrala. The socket is bound by us
   first (clear 409 messages for busy port / missing address / privileged port), then `uvicorn.Server._serve(sockets=[…])`
   runs as a task (`serve()` would take over the process's signal handlers). Saved in `kv["lanserve"]`; started at
   boot when enabled; stopped in the feature's `shutdown`. A failed start saves `enabled: false` and shows the error.
6. **Headless.** `ASTRALA_AGENTS_LAN=1` (port 8790) or `=<port>`, optional `ASTRALA_AGENTS_LAN_HOST=<IPv4>`.
   Wins over the saved setting, not written to it; the settings page shows it read-only and `PUT` answers 409.
7. **Not available** (section hidden / explained, `PUT` 409): server mode (routes not even registered → 404), or
   when Astrala was started with `--token` or a non-loopback `--host` (the app is already exposed).

## Allow-list on the LAN listener (everything else: 404)

| Methods | Path |
|---|---|
| GET, HEAD | `^/a/<slug>$` (slug = `[a-z0-9](?:[a-z0-9]\|-(?=[a-z0-9])){1,46}[a-z0-9]`) — hosted page |
| GET, HEAD | `^/embed/<slug>$` — widget frame (`?key=<id>`) |
| GET, HEAD | `^/icons/[a-f0-9]{32}(?:-64)?\.(?:png\|svg)$` |
| GET, HEAD | `^/healthz$` |
| GET, HEAD | `^/favicon\.ico$` |
| POST, OPTIONS | `^/api/pub/(?:session\|chat\|feedback)$` |
| GET, HEAD, OPTIONS | `^/api/pub/agent$` |
| GET, HEAD, OPTIONS | `^/api/pub/conversations/c_[A-Za-z0-9_-]{24,48}$` |
| POST, OPTIONS | `^/v1/chat/completions$` (web key / web session token required at the gate) |
| GET, HEAD | exact files: `/static/css/tokens.css`, `/static/css/publish.css`, `/static/js/pub-chat.js`, `/static/js/md.js`, `/static/js/core.js`, `/static/widget.js`, `/static/brand/favicon.svg`, `/static/vendor/fonts/{roboto-flex,space-grotesk,jetbrains-mono,material-symbols-rounded}.woff2` |

`core.js` is there because `md.js` imports it; it is the app's generic helper module (no data, no secrets).
`/v1/models` is deliberately **not** served (the brief requires it); the OpenAI SDK's chat calls do not need it.

## Tests (all run, all pass)

- `tests/unit/test_lanserve.py` — 109 tests: every allowed route passes and is marked; 50+ denied paths × 6 methods
  are 404 (incl. `//`, `/a/../api/status`, `/a/%2e%2e/...`, mixed case, trailing dots/slashes, NUL, `/v1/models`,
  `/static/js/app.js`); wrong methods 404; raw-path / absolute-URI / root_path tricks 404; websocket closed,
  lifespan and other scope types dropped; 20 Host header cases; missing / duplicate Host; host-name sets;
  header sanitising (cookies, `ak_` keys, forwarded); `/v1` needs a web key; body cap 413; scope marker not
  settable by header; hooks (idempotent, LAN = nobody); real listener start / busy-port error / stop closes the
  port / immediate restart.
- `tests/unit/test_lanserve_app.py` — 3 tests on the real app in-process: feature loaded; `server.auth.authenticate`
  returns the owner on loopback but nobody for a LAN request; `host_allowed` hook; gate in front of the real app.
- `tests/integration/test_lanserve.py` — 7 tests (harness server, local mode, fake provider): status before
  enabling; validation (port range, own port, foreign/invalid interface, bad/too many host names, cross-site PUT 403);
  busy port → 409 + error shown; listener on 127.0.0.1 and on this machine's **real LAN address** (and "all"):
  hosted page + bootstrap → session token → reply, web-key native chat, OpenAI chat, CORS per key, 12 app paths 404
  (`/`, `/api/status`, `/api/chats`, `/v1/models`, `/static/js/app.js`, …), keyless `/v1` and `/api/pub/chat` 401
  (loopback owner gets 200 without a key), foreign Host 403, 413 body cap, extra host name works; main listener
  unaffected; disabling closes the port; restart → starts at boot; stops with Astrala; `ASTRALA_AGENTS_LAN` headless start.
- `tests/ui/test_ui_lanserve.py` — 2 tests (1280 px, 390 px): warning, agent listed, switch on → address + links +
  copy buttons, hosted page opens through the listener, switch off → port closed, no console errors.
- `tests/unit` once at the end: 1163 passed, 3 failed in `test_deploy_artifacts.py` (Dockerfile/compose/docs — not
  this package). `tests/security/test_route_policy.py::test_security_doc_table_is_current` fails until the lead regenerates the table.

## Not done / known issues

- Per-agent "available on the network" switch: not built (every published agent with a page key is reachable).
- `--agents-lan [PORT]` CLI flag: needs `server.py` (requested); the env variable works today.
- HTTP only (no TLS on the LAN listener); IPv4 only.
- The owner-shortcut and Host hooks are runtime wrappers installed by the feature (no shared file edited); they
  should become explicit code in `server.py` (requested below).
- Uses `uvicorn.Server._serve` (private) to avoid stealing signal handlers; checked against uvicorn 0.56.
- The `.local` name is `scutil --get LocalHostName` on macOS, else the short host name; whether it resolves depends on mDNS on the client.

## Routes

| Route | Minimum role | Notes |
|---|---|---|
| `GET /api/lanserve` | admin (`POLICY ^/api/lanserve(/\|$)`) | local mode only (owner is admin); not registered in server mode |
| `PUT /api/lanserve` | admin | `{enabled, port, interface, extra_hosts}`; opens a listener: host-level |

No new dependencies.
