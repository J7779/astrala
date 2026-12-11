# Astrala C++ core — architecture

Read `.scratch/CPP_COMMON.md` first (rules, layout, build). This document is the design every work package builds
against. The specification of behaviour is the Python application (`server.py`, `astrala/`); `cpp/docs/PORT_MAP.md`
maps every Python module to its package; `cpp/docs/WORK_PACKAGES.md` lists the packages. Contracts (compiling
headers) are in `cpp/include/astrala/app/`; where this text and a header disagree, the header wins and the lead fixes
the text.

## 1. Process model

```
astrala-server (one process, C++)
 ├─ listener threads: 1 per bound socket (main port; optional LAN listener for published agents, lanserve)
 ├─ connection threads: 1 per accepted connection (bounded pool, §1.1); HTTP/1.1 keep-alive; a handler runs here
 ├─ run threads: 1 per streaming run (chat, compact, background run, studio test, publish chat) — §1.2
 ├─ background threads (owned by Services::background(), §1.3): maintenance (daily), model idle sweep,
 │   download workers, trigger/schedule tick, feature loops (insights monitor, knowledge watch, update check)
 ├─ provider children: llama-server per loaded GGUF model (with guardian), sd-cli per image/video job
 ├─ helper children: Python helpers (mlx_chat, mlx_speech, audiogen, threed, …) — §8
 └─ signal thread: SIGTERM/SIGINT/SIGHUP via sigwait → orderly shutdown (§1.4); parent-pid watch (Mac app)
```

No async framework, no event loop, no coroutines in the app layer: blocking code on dedicated threads, cancellation by
`std::stop_token`, waiting by `std::condition_variable_any` (which takes a stop token). Every wait has a timeout or a
stop token; every thread is a `std::jthread` owned by an object whose destructor stops and joins it.

### 1.1 Connections
- `http` accepts on the listener thread and hands the socket to a connection thread. Limits (named constants in
  `app/limits.hpp`, WP-01): `kMaxConnections = 512` (beyond it: accept and answer 503 `{"detail":"Server busy."}` then
  close), `kMaxConnectionsPerIp = 64` in server mode, header read timeout 30 s, idle keep-alive timeout 75 s, body read
  timeout 120 s between bytes. Request size limits come from the body-limit layer (§4.2) before the body is read.
- A handler runs on its connection thread and returns a `Response`. Long work that does not stream (a download start,
  an index build) is handed to a background job and the handler returns at once with a job id, exactly as the Python
  routes do (they all already return job ids; nothing in the Python app holds a plain request open for minutes except
  SSE streams and `/v1/*` non-streaming completions, which simply block their connection thread).

### 1.2 Streaming runs (SSE) without an async framework
The Python pattern (`server._stream`: a task fills a queue, the response drains it, a disconnect cancels the task) is
kept literally:
- `RunRegistry` (in `Services`, `events.hpp`) owns `Run` objects keyed by `request_id`, each with its owner account,
  a `std::jthread` executing the run body, and an `EventQueue` (bounded, 4096 events; when full, `text`/`reasoning`
  deltas are coalesced, other events block the producer up to 5 s, then the run is stopped with an error).
- The handler for `POST /api/chat` validates and binds the request on the connection thread (`_prepare_run`), creates
  the run, and returns an `SseResponse` whose body is produced by the connection thread popping the queue:
  first `data: {"type":"start","request_id":…}`, then one `data: <json>\n\n` per event (JSON dumped with
  `ensure_ascii=false`, compact separators **with spaces** — §10), until an event with `"type":"done"`.
- Headers: `Content-Type: text/event-stream; charset=utf-8`, `Cache-Control: no-cache`, `X-Accel-Buffering: no`, no
  `Content-Length`, `Transfer-Encoding: chunked`; never gzip-compressed.
- A write failure (browser gone) or the end of the response requests stop on the run (`std::stop_source`) and removes
  it from the registry, as Python's `finally: task.cancel()` does. A stopped run emits `{"type":"done","cancelled":true}`.
  An error escaping the run body becomes `{"type":"error","message":…}` + `{"type":"done"}`.
- `POST /api/stop` requests stop on a run the caller owns. `POST /api/permission` resolves a pending approval: the run
  thread is blocked in `ApprovalBroker::wait()` on a condition variable with its stop token.
- Published-agent chat (`/api/pub/chat`) and background-run event streams (`/api/runs/{id}/events`) use the same
  machinery; publish additionally writes `: ping\n\n` comments while idle, as `publish.py` does.

### 1.3 Background loops
`Background` (in `Services`) runs named periodic tasks on its own threads: `every(name, interval, fn)` and one-shot
`submit(name, fn)` jobs with a bounded worker pool (`kBackgroundWorkers = 8`). Registered by WP-01: the retention /
maintenance loop (`ASTRALA_PURGE_INTERVAL`, default 86,400 s): `db.purge(retention_plan)`, `auth.maintenance()`, then
every feature's `maintenance` hook, results kept in the status map (`STATE["purged"]`, `STATE["feature_maintenance"]`
in Python). Features register their own loops in `startup` (runs tick, triggers, insights monitor, knowledge folder
watch, update check, model idle sweep, download workers). A loop body never throws; failures are logged and stored.

### 1.4 Startup and shutdown
Startup order (mirrors `server.py` import + `lifespan`):
1. parse CLI and environment (§12); resolve paths (§3.1); load `astrala.toml` (§3.2); `--create-admin` / `--routes`
   exit here after their work.
2. open the database, apply the core schema and migrations, the auth schema, then every feature's schema in feature
   order (§6); open the settings store `config.json`.
3. build `Services`; install core routes, the auth routes, then each feature's `policy` + `install` in feature order;
   failures are recorded per feature (`/api/status.features.errors`) and the feature is skipped (Python behaviour).
4. selfcheck (data-folder permissions 0700/0600, `selfcheck.run`, refuse to start on fatal findings → exit 2).
   **Transport refusal** (`selfcheck.py` id `transport`, `selfcheck.fatal()`): server mode, a non-loopback `--host`,
   no `server.tls_cert`+`tls_key` and an empty `server.trusted_proxies` is a *critical* finding and the server does
   not start — unless `server.allow_insecure_http = true`, which removes `transport` from the fatal set (the finding
   is still reported). Same titles and texts as `selfcheck.py`. If built-in TLS is ever unavailable (§4.7.4 fallback),
   this refusal is the only protection and stays exactly as written. Owner: WP-01.
5. bind listeners (bind failure → exit 1 with the message). With built-in TLS the main listener is the TLS listener
   (§4.7); in server mode with `server.http_redirect_port` ≠ 0 and ≠ the main port, the redirect-only listener
   (§4.7.3) is started too — a failure to bind it prints `Could not open the HTTP redirect port N: …` and the
   server carries on (as `server.py:1931`). Then `startup` hooks of the core services in Python's
   order (model manager start, MCP start, providers detect, model list), then each feature's `startup`, then
   `--model` preload unless `--no-load`. `/healthz` answers 200 as soon as the listener is up (the harness polls it);
   `/readyz` answers 200 only after step 5 finished.
Shutdown (SIGTERM/SIGINT, or the parent-pid watch): stop accepting; request stop on every run; feature `shutdown`
hooks in reverse order; MCP clients closed; `ModelManager::shutdown()` (llama-server children killed through the
guardian, helpers sent `shutdown` then killed after 5 s); background threads stopped; open connections get up to
20 s (uvicorn's `timeout_graceful_shutdown`), then sockets are closed; DB closed (WAL checkpoint). Exit code 0.
A second signal during shutdown exits immediately (status 130) after killing children.

## 2. The `Services` object (the C++ `svc`)
`cpp/include/astrala/app/services.hpp`. One instance, created in `main`, passed by reference to every feature and
handler; it outlives every thread. It exposes:
- `config()` (`astrala.toml`, read-only after start), `paths()`, `db()` (`astrala::db::Database`, thread-safe),
  `settings()` (`config.json` store), `auth()`, `policy()`, `log()`, `audit()`, `clock()`, `background()`,
  `runs()` (RunRegistry), `helpers()` (HelperHost, plugged in by WP-25), `status()` (the status map `/api/status` reads).
- Core service **interfaces** implemented by packages and plugged in at startup: `models()` (ModelManager, WP-04),
  `agent()` (AgentLoop, WP-06), `tools()` (ToolRegistry, WP-06), `studio()` (agents store, WP-06),
  `knowledge()` / `embeddings()` (WP-08), `publisher()` (WP-09), `mcp()` (WP-11). Each accessor returns a reference
  to the interface; until the implementing package is linked, a null implementation that fails every call with
  `unavailable` (503) is installed, so packages build and test in any order.
- A typed registry for everything else a feature wants to offer to others (`provide<T>()` / `find<T>()`), replacing
  Python's "any server.py global by attribute". Example: WP-22 provides `SpeechService`, WP-10 finds it.
- The Python helpers on `svc` map as follows: `svc.me()` → `ctx.principal()` (§4.4); `svc.uid()` → `ctx.uid()`;
  `svc._my_chat(id)` → `ChatStore::mine(ctx, id)` (WP-07, provided through the registry); `svc._prepare_run(body)` →
  `AgentLoop::prepare(ctx, body)`; `svc._stream(...)` → `RunRegistry::start(...)` + `SseResponse`;
  `svc._read_body(request, limit_mb)` → `ctx.body(limit)`; `svc._download(...)` → `download_reply(content, media, filename)` (WP-01, a `RawReply`);
  `svc._v1_principal(request)` → `ApiKeys::principal(ctx)` (WP-10); `svc.sse(obj)` → `events::sse_frame(obj)`;
  `svc.root` → `paths().root`.

## 3. Configuration

### 3.1 Paths (`astrala/paths.py`)
`Paths` (in `services.hpp`): `root` (program resources: `static/`, `astrala/templates/`, `astrala/agent_templates/`,
`astrala/update_feed.json`, `astrala/license_keys.json`, `cpp/helpers/`), `data` (`ASTRALA_DATA` or
`ORRERY_DATA` or `<root>/data`), `workspace` (`ASTRALA_WORKSPACE` or `<root>/workspace`), `models`
(`ASTRALA_MODELS` or `<root>/models`), and the derived folders exactly as `paths.py` (`uploads agents runtime logs
lora kb icons backups`, `astrala.db`, legacy `orrery.db`, `models.ini`, `config.json`, `chats` legacy), `hf_hub`
(`HF_HUB_CACHE` or `$HF_HOME/hub` or `~/.cache/huggingface/hub`). `root` is `--root`, else `ASTRALA_ROOT`, else the
first ancestor of the executable's directory that contains `static/index.html` (a checkout: `cpp/build/astrala-server`
→ the repository root; the Mac app: `Contents/Resources/app`). `paths::env(name)` reads `ASTRALA_<name>` then
`ORRERY_<name>`, as Python does, for `DATA WORKSPACE MODELS AGENTS_LAN AGENTS_LAN_HOST DATAOPS_INTERVAL DOWNLOAD_DIR
NO_GUARDIAN PURGE_INTERVAL`.

### 3.2 `astrala.toml` (`astrala/config.py`)
`Config` (`config.hpp`) has the same sections, fields, defaults and validation messages as `config.py`
(`mode server database auth (+oidc[]) tools scheduler branding updates backends[]`), parsed with the `base` TOML
parser. Search order: `--config` → `ASTRALA_CONFIG` → `<root>/astrala.toml` → defaults. Environment overrides
(`config._ENV`): `ASTRALA_MODE ASTRALA_HOST ASTRALA_PORT ASTRALA_PUBLIC_URL ASTRALA_DATABASE_URL ASTRALA_TLS_CERT
ASTRALA_TLS_KEY`. `[server]` also has `http_redirect_port` (0..65535, default 0), `allow_insecure_http` (default
false); `[auth]` has `session_idle_minutes` (1..525600, default **30**), `session_absolute_hours` (1..8760, default
**12**), `session_active_while_running` (default **true**). Secrets are named by environment variable or file (`client_secret_env`, `client_secret_file`,
`api_key_env`), never stored. `database.url` other than empty / `sqlite:` is refused with a clear message (the C++
build supports SQLite only; Postgres was accepted by `config.py` — open decision for the lead). `Config::public_json()`
reproduces `CFG.public_dict()` (sent to the browser in the bootstrap), including `session_idle_minutes` (the
configured value in server mode, `0` in local mode) and `session_active_while_running`.

### 3.3 Settings store (`data/config.json`, `astrala/store.py`)
`SettingsStore` (`services.hpp`): load once, defaults merged as `store.py` does, unknown keys preserved and written
back in their original order, every write atomic (`base` atomic file, 0600). Thread-safe (one mutex); readers get a
copy (`Json`). Secrets (`hf_token`, provider `api_key`s) are never returned by any route (`store.public()` rules).
Per-account settings (`PERSONAL_SETTINGS` in `access.py`) live in `users.settings` (auth package) exactly as now.

## 4. Modes and the security layer

### 4.1 Local and server mode
`config().is_server()` is `mode == "server"`. Local mode: one implicit admin principal `owner`
(`LOCAL_OWNER`), loopback bind by default, legacy shared token when bound to a non-loopback address (`--token`, or
generated and printed); Host check against loopback names; no CSRF (no sessions). Server mode: accounts, sessions,
CSRF, roles, API keys, quotas; `--token` ignored; models load on demand (`--no-load` forced).

### 4.2 Request pipeline (order is part of the contract)
Mirrors `BodyLimitMiddleware` → `GZipMiddleware` → `guard` → (licence gate) → router → handler → headers:
1. **Body limit** (WP-01, before the body is read): local mode 512 MB; server mode 1 MB unless a credential *that
   checks out* is present (session cookie, `ak_` key, `wk_`/`ws_` web key; tokens over 700 bytes ignored; cookie
   header over 8,192 bytes ignored), then `server.max_body_mb`. Chunked bodies are counted. Over the limit → 413
   `{"error":"Request body too large.","detail":"Request body too large."}` with `Connection: close`
   (`security.BodyLimitMiddleware`, byte for byte).
2. **Static index redirect**: `/static/index.html` after normalisation → 307 to `/`.
3. **Host** (`security.host_allowed`; LAN listener: its own gate verdict) → 403 "Unexpected Host header."
3a. **HTTPS only behind a proxy** (`security.plain_http_via_proxy` + `security.https_redirect_target`; not on the LAN
   listener): server mode, `allow_insecure_http` false, the peer is in `server.trusted_proxies` and the *last*
   `X-Forwarded-Proto` value is `http` (case-insensitive) → the request is never served. `GET`/`HEAD`: 308 to
   `https_redirect_target` (https `public_url` origin, else the forwarded host when it passed step 3; path kept unless it
   starts with `//`, holds `\` or a byte outside 0x21..0x7e, then `/`; query kept only when all bytes are 0x21..0x7e)
   with `Cache-Control: no-store`; no target, or any other method → `_deny` 403 "HTTPS is required.". This runs
   **before any cookie is read or set** (before steps 5–8; the body limit in step 1 only *checks* a credential, it sets
   nothing — keep it that way). No header, or a peer that is not a trusted proxy, → normal handling
   (`tests/security/test_https_sessions.py`).
4. **Origin / fetch metadata**: unsafe cross-origin → 403 "Cross-origin request refused." except the keyed public
   surface (`/api/pub/ /v1/ /embed/ /a/`); `Sec-Fetch-Site: cross-site|same-site` or a foreign Origin on `/api/`,
   `/ollama/` → 403.
   **Forwarded headers** (`X-Forwarded-For`, `-Proto`, `-Host`) are interpreted in exactly one place: the C++ port of
   `astrala/security.py` (`peer_is_trusted_proxy`, `client_ip`, `request_scheme_host`, `plain_http_via_proxy`),
   and only when the TCP peer is in `server.trusted_proxies`. The `http` foundation library never interprets them
   (no client-address or scheme rewriting, not even for loopback peers — the uvicorn defect `server.py` now avoids
   with `proxy_headers=False`); `Context::client_ip()` and `Context::is_https()` come from the security port.
5. **Legacy token** (local mode with `--token`): `?token=` on a GET sets the cookie and redirects; otherwise Bearer /
   cookie / `x-api-key` must match (constant time) except on the keyed surface and `/healthz`, `/readyz` → 401
   `{"error":"Unauthorized. Open the link with ?token=… printed at startup."}`.
6. **Authenticate** → `Principal` or none (WP-02 `AuthService::authenticate`).
7. **Policy**: `required_role(method, path)` from the one table (§4.3). API keys (`via == api_key`) are refused outside
   `/v1/` and `/ollama/` except the `runs` surface rule (`_key_may_use_app`). Not public and no principal → HTML GET:
   303 to the login URL; else 401 "Sign in first.". Role too low → 403 "Your account is not allowed to do this.".
8. **CSRF** (`check_csrf`): cookie-authenticated unsafe requests need `X-CSRF-Token` bound to the session.
9. **Licence gate** (innermost, after authentication; WP-23 registers it through `Services::set_request_gate()`):
   while the licence is required and blocked, only `features/license.py gate_allows()` paths pass; others get 402
   with `{"detail","error","license"}` and `X-Astrala-License`.
10. **Router** → handler with a `Context` (§4.4).
11. **Response headers** (`security.apply_headers`): CSP with nonce for rendered pages, otherwise for `text/html`
   the fallback `STATIC_HTML_CSP`; `frame-ancestors` (`'none'`, or the widget key's origins set by the handler);
   `X-Content-Type-Options: nosniff`, `Referrer-Policy`, `Permissions-Policy`, HSTS on https; `Cache-Control`:
   `/static/vendor/` immutable 1 year, other `/static/` `no-cache` + ETag, `/api/ /v1/ /ollama /auth/` and `/`
   `no-store` unless set; no `Server` header.
12. **gzip** (WP-01) for responses ≥ 1,024 bytes when the client accepts gzip, except `text/event-stream` and
   already-encoded bodies (Starlette's GZipMiddleware behaviour), using zlib.
Denials from the pipeline use `_deny`: HTML error page for `GET` with `Accept: text/html` outside `/api/ /v1/
/ollama/`, otherwise `{"error": msg, "detail": msg}`.

### 4.3 The policy table (`policy.hpp`, `astrala/access.py`)
One ordered list of `(methods, path regex, minimum role)`, first match wins, unclassified = admin. The base list is
`access.POLICY` verbatim (WP-01); each feature appends its rules in feature order (§6) — existing rules always win and
a duplicate (same pattern and methods) is ignored, as `access.register` does. Patterns are matched with the `textlib`
regex (WP-03) — they are Python `re` patterns with `^…$`, `(/|$)`, `[^/]+`, `\.`, alternation; the WP-03 engine
must accept every pattern in the table. Role checks: `allowed(role, need)` with `public < user < builder < admin`.
`astrala-server --routes` prints every registered route with its method, path template, owning feature and the role
the table gives (input of `tools/route_table.py` and `tests/security/test_route_policy.py`, WP-26).

### 4.4 Per-request context (`context.hpp`)
Handlers receive `Context&`: the request (method, path, path parameters, query, headers, cookies, client address after
trusted-proxy handling, `is_https`, which listener), the `Principal` (`principal()`, never null inside a non-public
route; `uid()` = account id in server mode, empty = "everything" in local mode, exactly `svc.uid()`), JSON body access
with FastAPI-compatible errors (§9), the CSP nonce and response hints (`set_frame_ancestors`), and `services()`.
Python's `ME` context variable is replaced by passing `Context&` explicitly; code running on run threads or background
threads receives the `Principal` it acts for by value (never a reference to a request).

### 4.5 Sessions, API keys, web keys, rate limits, quotas
WP-02 ports `auth/*` (sessions in `auth_sessions` with idle/absolute expiry — defaults 30 minutes idle, 12 hours
absolute; `__Host-` cookie when Secure,
SameSite; personal API keys `ak_…` hashed; TOTP; scrypt passwords compatible with existing hashes; DB-backed rate
limiter with `reserve()/release()` as one SQL statement).
**Passive requests** (`AuthService._passive`, `Sessions.get(raw, touch=…)`): a request carrying `X-Astrala-Idle`
whose value is 1–12 ASCII digits and ≥ 60 (`PASSIVE_AFTER_S`) is answered normally but does not update the session's
`last_seen`; no header, an empty, over-long or non-numeric value counts as activity. The header can only shorten a
session, never lengthen it. `session_active_while_running` changes nothing server-side: it is published in
`public_json()` and read by `static/js/core.js` (which needs no port). `/login?notice=idle` shows
`LOGIN_NOTICES["idle"]` ("You were signed out because nothing happened for a while. Sign in to continue.");
unknown notice keys show nothing (`auth/routes.py` `LOGIN_NOTICES`, WP-02). Web keys (`wk_`/`ws_`) belong to WP-09 (`publish.py`).
Per-key limits on `/v1` (`V1_HOOKS`, `api_requests`) belong to WP-10. Chat quotas (`requests_min`, `tokens_day` from
`usage_ledger`) are checked in `AgentLoop::prepare` (WP-06) through `AuthService::quotas_for`.

### 4.6 Rendered pages: CSP nonce and the `app.html` shell
`/` renders `astrala/templates/app.html` (generated from `static/index.html` by `tools/make_shell_template.py`; the C++
server reads the template file unchanged) with `app_name`, `nonce` (fresh 128-bit random per response, base64url) and
`bootstrap` = `{"me": auth.describe(p), "config": cfg.public_json(), "settings": settings_for(p), "app": {"name",
"tagline", "version"}}`. The template engine (WP-03) implements exactly the subset the 7 templates use, with Jinja's
autoescape (`& < > " '` → `&amp; &lt; &gt; &#34; &#39;`) and `trim_blocks`/`lstrip_blocks`; `|tojson` is Jinja's
`htmlsafe_json_dumps`: `json.dumps(sort_keys=True)` with ASCII escapes, then `<`→`<`, `>`→`>`,
`&`→`&`, `'`→`'`; `|urlencode` is Jinja's (UTF-8, `quote` with safe `/`). Missing variable = error
(StrictUndefined). Version string: `__version__` from `astrala/__init__.py` — the C++ build defines it in one place
(`app/version.hpp`, WP-01) and the conformance package checks they agree.

> **As built (lead note, 2026-12-09).** TLS is its own library `astrala_tls` (`cpp/src/tls/`,
> `cpp/include/astrala/tls/`), not part of `app`. The identity is built in memory with
> `SecCertificateCreateWithData` + `SecKeyCreateWithData` + `SecIdentityCreate` (public, keychain-free); no PKCS#12
> encoder was needed and `SecPKCS12Import` is not linked. The redirect-only listener answers 503 above 200
> connections, as the Python module does. See `cpp/docs/status/tls.md`. The text library is `astrala_textlib`
> (`cpp/docs/status/textlib.md`): a pattern it refuses (back-references, general look-around) is reported to the
> caller as an error; the agent's grep tool tells the model the pattern is not supported and to rewrite it.

### 4.7 TLS (built-in HTTPS, the redirect port, and the fallback)
`server.tls_cert` / `server.tls_key` (PEM files; env `ASTRALA_TLS_CERT` / `ASTRALA_TLS_KEY`) make the server speak
HTTPS itself. Tests that must pass unchanged: `tests/integration/test_tls.py`, `tests/security/test_https_sessions.py`.
Owner: WP-01 (files `cpp/include/astrala/app/tls.hpp`, `cpp/src/app/tls_listener.mm`, `cpp/src/app/pem_identity.cpp`,
`cpp/src/app/tls_redirect.cpp`; tests in `cpp/tests/app/tls/`).

**Hard rule: nothing in any keychain is created, modified or read.** No `SecKeychain*`, no `SecItemAdd/CopyMatching/
Update/Delete`, no `kSecImportExportKeychain`, no `kSecUseDataProtectionKeychain`, no `SecIdentityCreateWithCertificate`
(it searches keychains), no `security` command. WP-01 adds a check to its tests that greps the built objects' imported
symbols (`nm -u`) for `_SecKeychain` / `_SecItemAdd` / `_SecItemCopyMatching` / `_SecItemUpdate` / `_SecItemDelete` /
`_SecIdentityCreateWithCertificate` and fails if any appear.

#### 4.7.1 API choice: Network.framework, not Secure Transport
Picked: **Network.framework** — `nw_listener_create` with `nw_parameters_create_secure_tcp(configure_tls, …)`, TLS
settings through `sec_protocol_options_*`. Reasons:
- Secure Transport (`SSLCreateContext` …) is deprecated since macOS 10.15, has no TLS 1.3 at all, and every call
  raises a deprecation warning that the CPP_COMMON `-Werror` set turns into an error. TLS 1.3 is a requirement
  (`test_tls.py` asserts a TLS 1.3 handshake), so Secure Transport cannot meet it and is **not** a fallback.
- Network.framework is public, current on macOS 27, supports TLS 1.2 and 1.3, version bounds
  (`sec_protocol_options_set_min_tls_protocol_version(tls_protocol_version_TLSv12)`, `…_set_max_…(TLSv13)`), an
  explicit cipher-suite list (`sec_protocol_options_append_tls_ciphersuite`) and a server identity
  (`sec_protocol_options_set_local_identity`).
Cost: Network.framework owns the socket and is callback/dispatch-queue based, so it cannot hand the `http` library a
file descriptor. The adapter (below) turns each `nw_connection_t` into a blocking `astrala::ByteStream`.

Settings, exactly:
- min TLS 1.2, max TLS 1.3. TLS 1.0/1.1 and SSL are refused.
- Cipher suites appended (the list replaces the defaults, so the TLS 1.3 suites are listed too):
  TLS 1.3 `tls_ciphersuite_AES_128_GCM_SHA256`, `…AES_256_GCM_SHA384`, `…CHACHA20_POLY1305_SHA256`; TLS 1.2
  `tls_ciphersuite_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256`, `…ECDSA_WITH_AES_256_GCM_SHA384`,
  `…ECDSA_WITH_CHACHA20_POLY1305_SHA256`, `…ECDHE_RSA_WITH_AES_128_GCM_SHA256`, `…RSA_WITH_AES_256_GCM_SHA384`,
  `…RSA_WITH_CHACHA20_POLY1305_SHA256`. Nothing else (no RSA key exchange, no CBC, no SHA-1 MAC) — the same set as
  `tlsredirect.TLS12_CIPHERS` (`ECDHE+AESGCM:ECDHE+CHACHA20`).
- No client certificates, no session tickets requirement either way (defaults), ALPN `http/1.1` only (no h2).
- Plain HTTP sent to the HTTPS port gets no HTTP answer: the handshake fails and the connection is closed
  (`test_plain_http_to_the_https_port_gets_nothing`).

#### 4.7.2 Identity from PEM, in memory only
There is no public API that pairs a `SecCertificateRef` and a `SecKeyRef` into a `SecIdentityRef` without a keychain
(`SecItemImport` of PEM without a keychain yields the certificate and the key separately; pairing them needs a
keychain). The one public, keychain-free path is **PKCS#12 imported with `SecPKCS12Import` and
`kSecImportToMemoryOnly = kCFBooleanTrue`** (macOS 15+; "keychain-related import options are ignored since the
keychain will not be used", `SecImportExport.h`). So `pem_identity.cpp` does, all in memory, with CommonCrypto and the
`crypto`/`base` DER and base64 code:
1. Read `tls_cert` (one or more `CERTIFICATE` blocks; leaf first, then intermediates) and `tls_key` (`PRIVATE KEY`
   PKCS#8, `RSA PRIVATE KEY` PKCS#1, or `EC PRIVATE KEY` SEC1 — the last two are wrapped into PKCS#8). Encrypted keys
   (`ENCRYPTED PRIVATE KEY`, `Proc-Type: 4,ENCRYPTED`) are refused with a clear message. Files are read with the
   `base::fs` safe reader (size cap 1 MiB each); key bytes are wiped (`memset_s`) after use.
2. Check the key matches the leaf certificate (`SecCertificateCopyKey` vs. `SecKeyCreateWithData` public key) —
   mismatch is a start-up error naming the two files.
3. Assemble a PKCS#12 PFX (RFC 7292): key in a `pkcs8ShroudedKeyBag` encrypted with PBES2 (PBKDF2-HMAC-SHA256,
   AES-256-CBC), certificates in a `certBag`, `localKeyId` attributes linking key and leaf, MAC HMAC-SHA256 — with a
   fresh random 32-byte password (`SecRandomCopyBytes`, never stored).
4. `SecPKCS12Import(pfx, {kSecImportExportPassphrase: pw, kSecImportToMemoryOnly: true})` → `SecIdentityRef` (+ chain);
   `sec_identity_create_with_certificates(identity, intermediates)` → `sec_identity_t`.
Failure at any step: start-up error `TLS certificate or key could not be loaded: <reason>` → exit 1 (as uvicorn's
`ssl` failure exits). The identity is built once at start; a changed file needs a restart (as Python).

**First task of WP-01's TLS work** (before anything depends on it): a spike test that builds an identity from a
`openssl req -x509` RSA and EC pair in `cpp/tests/app/tls/`, imports it, completes a TLS 1.3 and a TLS 1.2 handshake
with `/usr/bin/curl` or Python's `ssl`, and proves no keychain call happened (the `nm -u` check plus
`kSecImportToMemoryOnly` set). If `SecPKCS12Import` with `kSecImportToMemoryOnly` does not produce a usable identity
for Network.framework on macOS 27, WP-01 stops and reports — see the fallback.

#### 4.7.3 Surfacing as a `ByteStream`, and the http server hook
`astrala/app/tls.hpp` (pure C++; the Objective-C++ stays in `tls_listener.mm`):
```cpp
struct TlsIdentityFiles { std::filesystem::path cert, key; };
Result<std::unique_ptr<TlsListener>> TlsListener::start(host, port, TlsIdentityFiles, max_connections,
                                                        std::function<void(std::unique_ptr<ByteStream>, Peer)> on_conn);
```
Each accepted `nw_connection_t` (after the handshake completed — `nw_connection_state_ready`) becomes a
`TlsStream : ByteStream`: `read` issues `nw_connection_receive(conn, 1, 64 KiB, …)` and waits on a condition variable
with the read timeout; `write` issues `nw_connection_send` and waits for the completion; `close` cancels the connection
and wakes waiters; `set_timeouts` as specified by `stream.hpp`. One serial dispatch queue per connection, no
Objective-C exceptions crossing into C++. The peer address comes from `nw_connection_copy_endpoint` →
`nw_endpoint_get_address`. Handshakes have a 10 s limit; the connection cap (`max_connections`) refuses above it by
cancelling. `on_conn` calls the `http` server's "serve an accepted stream" entry point (§16 request) so the TLS
connection gets the same parser, limits, keep-alive, SSE and WebSocket upgrade as a plain one, with `is_https = true`.

**Redirect-only listener** (`server.http_redirect_port`, port of `astrala/tlsredirect.py`, `tls_redirect.cpp`): only
started in server mode with built-in TLS, on the same `--host`. It never routes, never reads or sets a cookie, and
answers every request — any method — with `308 Permanent Redirect`, headers exactly `Content-Length: 0`,
`Connection: close`, `Cache-Control: no-store`, `X-Content-Type-Options: nosniff`, `Location: …`, empty body.
Target base: https `public_url` origin; otherwise the `Host` header only if it is a plain DNS name or a bracketed IPv6
literal (same regexes as `_HOST_RE` / `_V6_RE`), with `:<https port>` appended unless it is 443; no safe base →
`400 Bad Request`. Path kept when it matches `^/[\x21-\x7e]*$`, otherwise `/` (`location_for`) — no CR/LF can reach a
header. Limits: request head ≤ 8 KiB (`MAX_HEAD_BYTES`), 5 s to read it (`READ_TIMEOUT_S`), ≤ 200 concurrent
connections (`MAX_CONNECTIONS`, above it the connection is closed); a malformed, oversized or slow head → 400 and
close. Plain sockets, its own small accept loop (it does not use the `http` server, so nothing of the app is reachable
on it). C++ port of `tests/unit/test_tlsredirect.py` in `cpp/tests/app/tls/`.

#### 4.7.4 Fallback: TLS-terminating proxy only
If the 4.7.2 spike fails (no usable in-memory identity under the no-keychain rule), there is **no** built-in TLS in
the C++ build — Secure Transport is not an option (no TLS 1.3, deprecated). Then: `server.tls_cert`/`tls_key` set →
start-up error "Built-in TLS is not available in this build; put a TLS-terminating proxy in front and list it in
server.trusted_proxies."; `http_redirect_port` is ignored with a warning; the §1.4 transport refusal is the only path
for a networked server (proxy in `trusted_proxies`, or `allow_insecure_http = true`); step 3a of §4.2 keeps plain-HTTP
browsers off the app behind the proxy; `test_tls.py` is marked expected-to-fail under `ASTRALA_SERVER_BIN` and the
lead decides. `test_https_sessions.py` (proxy path) must pass either way.

## 5. Feature modules in C++ (`feature.hpp`)
```cpp
struct Feature {
    std::string_view name;          // "imagegen" — the Python module name
    int order;                      // Python features.MODULES index + 100; core packages use 0..99
    std::span<const PolicyRule> policy;
    std::span<const SchemaStep> schema;   // idempotent SQL, run at every start
    InstallFn install;              // Status(Router&, Services&)
    HookFn startup, shutdown;       // optional
    MaintenanceFn maintenance;      // optional; Json (daily)
};
```
- Every package that adds routes is a library folder `cpp/src/feat_<name>/` (lib `astrala_feat_<name>`), with one
  `register.cpp` defining `const astrala::app::Feature& astrala_feature_<name>()`. No shared file is edited to add a
  feature: the `astrala-server` target (WP-01, `cpp/src/server/CMakeLists.txt`) globs `cpp/src/feat_*/` directories,
  generates `features_generated.cpp` (declarations + a table of the accessor functions) into the build tree, and links
  every `astrala_feat_*` library. Because the table references each accessor, the static-library linker keeps every
  feature (self-registering static objects would be dropped from static archives — do not use them).
- At startup the table is sorted by `order` (ties: name). Policy rules are appended in that order, which reproduces
  Python's `access.POLICY` + `features.MODULES` precedence. Orders: core routes 0 (WP-01), helpers 5 (WP-25, plugs the HelperHost), auth 10 (WP-02), providers
  20, local models 25, agent 30, chats 35, knowledge 40, mcp 45, `/v1` core routes 48 (WP-10), publish 50 (Python
  installs `publish` before the feature modules), then `100 + index` in `features.MODULES`: media 100, apicompat 101, chatcore 102, chatx 103,
  rules 104, workspace 105, dataops 106, engines 107, imagegen 108, lanserve 109, flows 110, actions 111, studiotest
  112, knowledgex 113, devtools 114, runs 115, mcpx 116, modelsx 117, insights 118, appx 119, videogen 120, threed 121,
  audiogen 122, audioin 123, codeenv 124, selftools 125, appupdate 126, license 127. One package may register several
  `Feature`s (one per Python module) from the same library.
- A feature whose `install` fails is skipped and reported (`/api/status` → `features: {loaded, errors}`), routes it
  added before failing are removed (router transaction), its policy rules stay (fail closed).
- Route registration order matters where FastAPI relied on it: the `http` router matches literal segments before
  parameters; where two templates could match the same path the earlier registration wins. WP-26 compares the
  route table of both servers.
- Agent tools from features: `ToolRegistry::add(ToolDef)` in `startup` (§7.2).

## 6. Data-folder compatibility
- **Same SQLite file, same schema.** The C++ core runs the identical SQL: `db.SCHEMA` (executescript), then
  `db.MIGRATIONS` 1..3 recorded in `PRAGMA user_version` with "duplicate column" tolerated; `auth/schema.py`
  (`CREATE TABLE IF NOT EXISTS` + `_has_column` / `ALTER TABLE ADD COLUMN`); then every feature's `SCHEMA` string
  verbatim (idempotent), plus the column-adding steps in `triggers.py`, `vault.py`, `features/videogen.py`.
  The SQL text is copied from the Python source into the C++ package that owns the table (a `schema.sql.inc` raw
  string per package) — never re-typed. Pragmas: WAL, `synchronous=NORMAL`, `busy_timeout=5000`, `cache_size=-16000`,
  `temp_store=MEMORY`, `mmap_size=134217728`, `foreign_keys=ON`.
- **Recognising a Python-made database**: nothing to recognise — every step is idempotent and keyed by
  `user_version` (core) or by `IF NOT EXISTS` / column presence (auth, features), so a database made by Python 3.x
  opens unchanged, and one made by C++ opens in Python. **Rule for the whole port: no schema change.** A C++-only change
  later uses `user_version` 4+ and is coordinated by the lead. A test (WP-26) opens a data folder produced by the
  Python test suite and compares `sqlite_master` of a Python-created and a C++-created database (must be equal).
- **Values stored as JSON text** (`sessions.transcript`, `agents.data`, `kv.v`, feature JSON columns) are written by
  `Json::dump` in Python's `json.dumps` default form (`", "`/`": "` separators, `ensure_ascii=True`) wherever the Python
  code calls `json.dumps` without arguments, and in the exact form the Python call uses elsewhere (compact
  `separators=(",",":")`, `ensure_ascii=False`, `sort_keys`) — copy the arguments from each call site. Readers accept
  both. Floats: Python `repr` (shortest round-trip, `1.0` keeps `.0`, `1e-05` style exponents) — `base` must provide
  `Json::dump` options for this (request in §15).
- Vectors (`kb_chunks.emb`, `kbx_chunks`): float32 little-endian blobs, unchanged.
- Files: `config.json`, `models.ini` (comments and unknown keys preserved), `agents/<id>.json` (legacy) and the
  `agents` table, `kb/`, `media/<user>/`, `runtime/` (llama key files 0600, pid/registry files), `logs/`, `backups/`,
  `icons/`, `vault.key`, licence files — same names, same formats, same permissions.
- The Python app and the C++ app must never run on one data folder at the same time (the llama.cpp registry and pid
  files assume one owner). The C++ server takes an exclusive `flock` on `<data>/runtime/server.lock` and refuses to
  start when it is held (Python does not take it; documented).

## 7. Providers, the agent loop, tools

### 7.1 Provider interface (`provider.hpp`)
`Provider` mirrors `providers/base.py`: `detect`, `list_models`, `load(name, context)`, `unload(name?)`, `status`,
`loaded`, `verify_unloaded`, `context_size`, `supports_vision`, `concurrency`, `request_features`, `stream`, `embed`,
`shutdown`. `stream()` is blocking and pushes normalized `ProviderEvent`s (`reasoning`, `text`, `tool_call`,
`progress`, `done{stats}`, `error`) into a sink, honouring a stop token. Messages are the canonical OpenAI-shaped
`Json` (tool-call arguments as objects, user `images` as file paths). Implementations: `OpenAICompatProvider` (Ollama,
LM Studio, custom, llama.cpp share `chat_stream`), `LlamaCppProvider` (WP-05: one `llama-server` child per model via
`proc` and the guardian, per-launch API key file 0600, `--host 127.0.0.1 --port <free> --api-key-file … --no-ui
--offline`, pid registry, orphan reaping), `PoolProvider` (`[[backends]]`), `HelperProvider` (MLX through the
`mlx_chat` helper, WP-25). `ModelManager` (the scheduler: slots, `acquire()` → `Lease`, fair queue, eviction, memory
budget, idle reaper, stray sweep, `stream(model, …, user, context, on_wait)`) is the only way to generate (WP-04).

### 7.2 Agent loop and tool registry (`tool.hpp`, `events.hpp`)
`AgentLoop` (WP-06) = `agent.py`: `prepare(ctx, body)` (= `_prepare_run`), `run(req, emit, stop)`, `compact`,
`resolve_permission(call_id, decision, user, rule)`, the `Recorder` that rebuilds the transcript from events so a
session is stored even if the browser goes away. Seams kept from Python: `prompt_parts`, hooks (`pre_tool`,
`post_tool`, `session_start`, `session_stop`), `turn_handlers` (flows), all registered by features at startup through
`AgentLoop` methods. `ToolRegistry` holds tool definitions with an **approval class**: `ToolDef{schema (OpenAI function
JSON), label, kind (builtin|internal|extra|mcp|custom), read_only, needs_approval (or a function of the run), host
(acts on the server machine: needs a grant in server mode), available(run), handler}`. A handler is
`Result<ToolResult>(const Json& args, RunContext&)` returning text and optional `meta` (diff, checkpoint…); it runs on
the run thread and must honour `run.stop_token()`. Tool availability follows `build_tools` exactly (disabled list,
agent allow-list, policy names, plan mode = read-only only, offline switch). Approvals: Ask by default; the broker
emits a `permission` event and waits for `/api/permission`; rules (WP-14) decide deny/allow/always.

### 7.3 Run events (`events.hpp`)
Event names and fields are the Python ones (ARCHITECTURE.md "Chat stream"): `start`, `assistant_start`, `thinking`,
`reasoning`, `text`, `tool_call`, `permission`, `tool_running`, `tool_result` (`meta`), `stats`, `sources`, `todos`,
`topic`, `topic_state`, `context`, `loading`, `notice`, `progress`, `error`, `done`; subagent events carry `parent`.
Events are `Json` objects (the UI is the consumer; no typed struct per event).

## 8. Helper processes (`helper.hpp`, `proc/helper.hpp`, `cpp/helpers/astrala_helper.py`)
- **The wire protocol belongs to the `proc` foundation library** and is already being written:
  `cpp/include/astrala/proc/helper.hpp` (`proc::Helper`: supervised long-lived child, requests multiplexed by
  integer id, events per request, heartbeats, restart with backoff, private 0700 temp dir, stderr log rotation,
  orderly `{"shutdown":true}` then group kill) and its Python side `cpp/helpers/astrala_helper.py` (stdlib only;
  `Helper(name).method(...)`, `req.emit()`, `req.check_cancelled()`, `req.temp_path()`; messages
  `{"hello":{protocol, helper, pid, …}}`, `{"heartbeat":n}`, `{"id","event","data"}`, `{"id","result"}`,
  `{"id","error":{code,message}}`; core → helper `{"id","method","params"}`, `{"cancel":id}`, `{"shutdown":true}`;
  1 MiB line cap). The spec text is `cpp/docs/HELPER_PROTOCOL.md` (owned by the `proc` builder). The app layer does
  **not** define a second protocol: `app/helper.hpp` is the app-level host on top of `proc::Helper`.
- Binary data never goes over the pipe: requests and replies carry **file paths** inside the helper's private temp
  folder (`proc::Helper::temp_dir()`), which the C++ side creates and removes.
- App-level rules (`HelperHost`, WP-25): which program runs for which helper name; the helper Python (below); the
  hardened minimal environment (`modelsafety.harden_env`: `HF_HUB_OFFLINE=1`, no telemetry, no pickle); stderr log at
  `<data>/logs/helper-<name>.log`; idle stop of long-lived helpers; per-request deadlines chosen by the caller; a
  stop token per call (the `proc` client sends `cancel`). Crash handling and restart backoff are `proc`'s; the host
  adds a budget (3 restarts in 5 minutes, then `unavailable` until an admin action or 10 minutes pass).
- Kinds: **long-lived** (mlx_chat, mlx_speech, browser) and **one job per process** (audiogen, threed, mlx_convert,
  custom_tool, template, interpreter): the latter are a `proc::Helper` started for one call and shut down after it,
  so the model's memory is returned to the system as the Python workers do today.
- **Legacy worker protocol**: the test fakes `tests/fake_audiogen_engine.py` and `tests/fake_threed_engine.py` (and
  `ASTRALA_AUDIOGEN_WORKER` / `ASTRALA_THREED_WORKER` pointing at them) speak the *old* one-shot worker format (job JSON
  on stdin, `{"event": …}` lines). WP-22 keeps a small reader for that format (a `proc::Process` with a line reader, not
  `proc::Helper`) so those tests run unchanged.
- **Browser route questions**: the browser helper must ask the core whether each sub-request may go out (the SSRF
  decision stays in C++ `netguard`). The `proc` protocol has no helper → core request. Request to the `proc` library
  (§16): a reply channel (`{"id": <event id>, "reply": …}` answering an event that carried `"ask": true`). Fallback if
  refused: the core resolves and checks the target before `render` and passes the allowed address set; the helper
  refuses every other host (weaker: no per-redirect check) — open decision for the lead.
- **Helper Python**: `ASTRALA_HELPER_PYTHON`, else `<root>/.venv/bin/python` (checkout), else
  `<root>/../python/bin/python3` (bundle); the 3-D worker uses `ASTRALA_THREED_PYTHON` (its own venv) as today; the
  test fakes keep `ASTRALA_AUDIOGEN_WORKER` (+ `ASTRALA_AUDIOGEN_FAKE_MODELS=1`), `ASTRALA_THREED_WORKER`,
  `ASTRALA_THREED_SRC`, `ASTRALA_SDCPP_BIN`, `ASTRALA_ENGINES_PYTHON`.
- Ownership in `cpp/helpers/`: `astrala_helper.py` belongs to the `proc` builder (its test fixture
  `demo_helper.py` and its Python tests live under `cpp/tests/proc/`, so nothing test-only is in the shipped folder); every helper program (`mlx_chat.py`, `mlx_speech.py`, `audiogen_worker.py`, `threed_worker.py`,
  `mlx_convert.py`, `custom_tool.py`, `template.py`, `interpreter.py`, `browser.py`) belongs to WP-25.

## 9. Errors and FastAPI-compatible response shapes
- Handler errors are `astrala::Error` values. Mapping (`app/errors.hpp`, WP-01): explicit `Error.status` wins; else
  `not_found`→404, `invalid`/`parse`/`bad_request`→400, `unauthorized`→401, `forbidden`→403, `conflict`→409,
  `too_large`→413, `limit`/`rate`→429, `unavailable`→503, `timeout`→504, anything else→500. Body:
  `{"detail": message}`; `HttpError` may carry a `Json` detail (object/list — several Python handlers raise
  `HTTPException(status, {…})`) and extra headers (`Retry-After`).
- Unmatched route: 404 `{"detail":"Not Found"}` (HTML error page for browser GETs outside `/api/ /v1/ /ollama/`);
  wrong method on a known path: 405 `{"detail":"Method Not Allowed"}` + `Allow`; `HEAD` is accepted wherever `GET` is
  (Starlette adds it). A number in a path/query that parses but does not fit int64: 400
  `{"detail":"A number in the request is out of range."}`. Unexpected failure: 500 `Internal Server Error`
  (`text/plain`), logged with the request id, never a trace in the body.
- **422 validation bodies** (pydantic v2, what `body: dict` / typed query parameters produce): body not JSON →
  `{"detail":[{"type":"json_invalid","loc":["body",<char offset>],"msg":"JSON decode error","input":{},
  "ctx":{"error":"<reason>"}}]}`; body JSON but not an object → `{"type":"dict_type","loc":["body"],
  "msg":"Input should be a valid dictionary","input":<value>}`; no body → `{"type":"missing","loc":["body"],
  "msg":"Field required","input":null}`; query/path int → `{"type":"int_parsing","loc":["query"|"path","<name>"],
  "msg":"Input should be a valid integer, unable to parse string as an integer","input":"<raw>"}`; float →
  `float_parsing` "Input should be a valid number, unable to parse string as a number"; bool → `bool_parsing`
  "Input should be a valid boolean, unable to interpret input"; missing required query → `missing` "Field required".
  The tests assert the status (422) and that `detail` exists; the UI shows `detail` when it is a string
  (`static/js/core.js`: `j.detail || j.error`). Multipart (`File(...)`/`UploadFile`) missing file → `missing` with
  `loc ["body","file"]`.
- Success bodies: a handler returns `Json` (200, `application/json`), or a `Response` (status, headers, bytes / file /
  SSE). Python handlers that return `None` produce `null`.

## 10. JSON compatibility
FastAPI serialises responses with `json.dumps(..., ensure_ascii=False, allow_nan=False, separators=(",", ":"))`
(compact) — so HTTP JSON bodies are compact UTF-8; SSE frames use `server.sse()`'s `json.dumps(obj,
ensure_ascii=False)` (separators `", "` and `": "`). Python dict order is insertion order and `Json` objects keep it;
build response objects in the Python field order (tests compare values, the UI does not care, but diffs are easier).
Integers that Python stores as floats (`1.0`) must stay floats (`Json(double)`), and `time.time()` timestamps are
floats with microsecond precision.

## 11. Logging and the audit trail
- Process log: stderr, text (`level logger: message`) or JSON lines (`server.log_format = "json"`:
  `{"ts","level","logger","msg"}` as `JsonLogFormatter`); every line passes `redact` (WP-20 provides the patterns; WP-01
  ships a minimal masker for `ak_`/`wk_`/`Bearer`/`password=` until then). Access log lines in server mode only
  (`method path status ms`), never query strings with `token=`.
- Audit trail: the tables stay as they are and owned by their packages — `audit_log` (tool executions and approvals,
  WP-14 rules), `act_audit` (actions, WP-12), `mcpx_audit` (WP-11), `selftools_audit` (WP-24), `api_requests`
  (WP-10), `auth` events in the auth tables (WP-02). `Services::audit()` is the one write path with a fixed shape
  (account, channel, action, target, decision, ok, detail) that the packages call; it never records secrets or
  request bodies.

## 12. Command line and environment (harness compatibility)
`astrala-server` accepts exactly the Python flags: `--model/-m ID`, `--config PATH`, `--host ADDR`, `--port N`,
`--token T`, `--no-load`, `--agents-lan [PORT]` (sets `ASTRALA_AGENTS_LAN`), `--create-admin EMAIL` (password from
`ASTRALA_ADMIN_PASSWORD` or the terminal without echo; prints `Administrator ready: <email> (id <id>)`; exit 0 / 1;
then hardens the data folder), plus `--root PATH`, `--routes` (JSON route table, exit) and `--version`. Unknown
arguments: exit 2 with argparse-like usage. Start-up banner lines as `main()` prints them (the Mac app and docs parse
none of them; tests read `server.log` only for diagnostics, `tests/helpers.read_log`).
Environment variables the server reads (all found in the Python tree; each owning package listed in its brief):
`ASTRALA_DATA` (also `ORRERY_DATA`), `ASTRALA_WORKSPACE`, `ASTRALA_MODELS`, `ASTRALA_CONFIG`, `ASTRALA_MODE`,
`ASTRALA_HOST`, `ASTRALA_PORT`, `ASTRALA_PUBLIC_URL`, `ASTRALA_DATABASE_URL`, `ASTRALA_TLS_CERT`, `ASTRALA_TLS_KEY`,
`ASTRALA_ADMIN_PASSWORD`, `ASTRALA_PARENT_PID`, `ASTRALA_PURGE_INTERVAL`, `ASTRALA_DOWNLOAD_DIR`,
`ASTRALA_NO_GUARDIAN`, `ASTRALA_AGENTS_LAN`, `ASTRALA_AGENTS_LAN_HOST`, `ASTRALA_DATAOPS_INTERVAL`,
`ASTRALA_KBX_WATCH_POLL`, `ASTRALA_RUNS_TICK`, `ASTRALA_RUNS_MIN_INTERVAL`, `ASTRALA_RUNS_APPROVAL_TIMEOUT`,
`ASTRALA_RUNS_GLOBAL`, `ASTRALA_RUNS_PER_USER`, `ASTRALA_RUNS_MAX_QUEUED`, `ASTRALA_RUNS_MAX_SCHEDULES`,
`ASTRALA_HOOK_EVENT` (set for hook children), `ASTRALA_SDCPP_BIN`, `ASTRALA_ENGINES`, `ASTRALA_ENGINES_RUNTIMES`,
`ASTRALA_ENGINES_PYTHON`, `ASTRALA_ENGINES_FAKE_INDEX`, `ASTRALA_ENGINES_LLAMA_PIN`, `ASTRALA_MAINTAINER`,
`ASTRALA_BUNDLED`, `ASTRALA_CONTAINER`, `ASTRALA_AUDIOGEN_WORKER`, `ASTRALA_AUDIOGEN_FAKE_MODELS`,
`ASTRALA_THREED_PYTHON`, `ASTRALA_THREED_SRC`, `ASTRALA_THREED_WORKER`, `ASTRALA_UPDATE_URL`, `ASTRALA_UPDATE_PUBKEY`,
`ASTRALA_UPDATE_DOWNLOAD_HOSTS`, `ASTRALA_UPDATE_AUTO_DELAY`, `ASTRALA_LAUNCHAGENTS_DIR`, `ASTRALA_NO_LAUNCHCTL`,
`ASTRALA_LICENSE_KEYS_FILE` (ignored when `ASTRALA_BUNDLED=1`), `ASTRALA_LICENSE_MACHINE_UUID`, `ASTRALA_LICENSE_TRIAL_DAYS` (test seams of the licence feature, still being written), `ASTRALA_SW_VERSION__` (test seam in appx),
`HF_HOME`, `HF_HUB_CACHE`, `HOME`, `SHELL`, `TZ`, `OLLAMA_MODELS`, `KUBERNETES_SERVICE_HOST`, and the secret
variables named in `astrala.toml` (`client_secret_env`, `api_key_env`). New: `ASTRALA_ROOT`, `ASTRALA_HELPER_PYTHON`.
Child processes get a minimal environment (never the server's `ASTRALA_*` secrets), as each Python call site does.

## 13. The Mac menu bar app
Stays Swift (`macapp/Sources/*.swift`). `Server.swift` today starts `python -s -E -B <Resources>/app/server.py --host
127.0.0.1 --port <p> [--no-load]` with this environment, which the C++ server must honour unchanged: `PATH`
(`/usr/bin:/bin:/usr/sbin:/sbin`), `HOME`, `LANG`, `PYTHONUNBUFFERED` (ignored), `ASTRALA_DATA` (Application
Support), `ASTRALA_MODELS`, `ASTRALA_ENGINES_RUNTIMES`, `ASTRALA_BUNDLED=1`, `ASTRALA_WORKSPACE`, `ASTRALA_ENGINES`,
`ASTRALA_PARENT_PID` (the server stops itself within 2 s when that process is gone), and passes through `USER`,
`LOGNAME`, `TMPDIR`, `HF_HOME`, `HF_HUB_CACHE`. WP-25 changes `ServerProcess.arguments()` to
`[<Contents/MacOS/astrala-server>, "--host", "127.0.0.1", "--port", p, ("--no-load")]`, adds `ASTRALA_ROOT`
(`Contents/Resources/app`) and `ASTRALA_HELPER_PYTHON` (bundled Python, still shipped for the helpers), and changes
`tools/build_macapp.py` to build `astrala-server` in Release, copy it, copy `static/`, `astrala/templates/`,
`astrala/agent_templates/`, the feed/licence-key JSON files and `cpp/helpers/`, and drop the protected Python build.
The bundled Python then carries only the helper requirements (MLX, mlx-lm, mlx-vlm, mlx-audio, transformers,
playwright…), not FastAPI.

## 14. Licensing gate placement
The `license` foundation library verifies licences and revocation lists (format of `astrala/license.py`). The
licence *feature* (`features/license.py`: state, seats, routes `/api/license*`, the 402 gate, choke points in the agent
loop and runs) is ported in WP-23. Placement: the HTTP gate is step 9 of §4.2 (after authentication, before the
router), registered through `Services::set_request_gate()`; the in-process choke points are an `AgentLoop` hook
(`before_run`) and a `RunRegistry` start check — never scattered `if` statements in handlers. `/healthz`, `/readyz`,
static files, sign-in, `/api/me`, `/api/license*`, settings and the update/backup routes stay reachable
(`gate_allows`). Keys come only from `<root>/astrala/license_keys.json` (or `ASTRALA_LICENSE_KEYS_FILE` when not
bundled).

## 15. Test strategy
- **C++ unit tests** per library/package (`cpp/tests/<lib>/`), with the hostile-input and mutation rules of
  CPP_COMMON for every parser; each package ports the behaviour cases of its Python unit tests (listed in its brief).
- **The existing Python HTTP suites run unchanged against the binary.** Smallest harness change (WP-26 makes it; it is
  a change in `tests/`, outside `cpp/`, so the lead applies it): in `tests/harness.py`

  ```python
  BIN = os.environ.get("ASTRALA_SERVER_BIN")          # e.g. cpp/build/astrala-server
  def server_cmd(*args): return [BIN, *args] if BIN else [PY, str(ROOT / "server.py"), *args]
  # Server.start:      subprocess.Popen(server_cmd("--no-load", "--port", str(self.port), *self.args), ...)
  ```
  and the three other places that start `server.py` directly use `server_cmd(...)`: `tests/helpers.py`
  (`ServerMode.start --create-admin`), `tests/ui/test_ui_smoke.py:115`, `tests/integration/test_tls.py:55,60`,
  `tests/security/test_https_sessions.py:37` (`[PY, "server.py", … "--create-admin"]`).
  `tests/security/test_server_mode.py:245` uses `sys.executable server.py --create-admin` — change to `server_cmd`.
  Nothing else in the harness changes: the binary honours `--no-load --port --host --config --token --create-admin`,
  `ASTRALA_DATA`, `ASTRALA_MODELS`, `ASTRALA_ADMIN_PASSWORD`, `/healthz`, writes `server.log` via stdout, stops on
  SIGTERM within 20 s, and its llama.cpp children keep the `--api-key-file <data>/runtime/llama-…` command line that
  `harness.llama_pids()` matches.
- **Run against the binary** (ASTRALA_SERVER_BIN set): every test classified HTTP in `.scratch/cpp/tools` output — 36
  integration files, 30 UI files (all of `tests/ui` except the two MIXED ones need nothing else), and the HTTP parts of
  the MIXED files (`test_isolation.py`, `test_lanserve.py`, `test_appupdate_server.py`, `test_server_mode.py`,
  `test_round5_*`, `test_pentest.py`, `test_videogen_*`, `test_audiogen_real.py`, `test_threed_real.py`,
  `tests/ui/test_ui_admin.py`, `test_ui_create_video.py`): their HTTP tests run; the tests in them that import
  `astrala.*` to monkeypatch or to call Python functions are skipped under `ASTRALA_SERVER_BIN` by a marker WP-26 adds
  (`pytest.mark.python_only`).
- **Cannot run against the binary**: all 73 files in `tests/unit` (918 tests: in-process, import Python), and the
  in-process security files `test_auth.py`, `test_findings.py`, `test_model_safety.py`, `test_round5_lead.py`,
  `test_route_policy.py` (it imports `access` — replaced by a C++ check over `--routes`), `test_selftools_policy.py`,
  `tests/integration/test_media_cleanup.py`, the monkeypatching tests inside the MIXED files, and the packaging tests
  `test_macapp_bundle.py` / `test_protect_bundle.py` (they inspect the Python bundle; WP-25 writes the C++-bundle
  equivalents). Covered instead by: the C++ unit tests each package ports from those files (the brief names the
  Python test file and its cases), plus WP-26's list proving every Python test is either run against the binary or
  has a named C++ counterpart (a CSV `tests→counterpart` kept in `cpp/docs/TEST_COVERAGE.md`).
- `tests/integration/test_appx_server.py:84` asserts the LaunchAgent plist runs `server.py`; under the binary it must
  name `astrala-server` (WP-23 writes `[<binary>, "--host", …]`; WP-26 adjusts the assertion behind the marker).
- HTTPS and session tests that must pass **unchanged** against the binary: `tests/integration/test_tls.py` (WP-01),
  `tests/security/test_https_sessions.py` (WP-01 + WP-02), plus the existing sign-in tests (`test_auth_*`,
  `test_server_mode.py`, `tests/ui/test_ui_admin.py`). Ported to C++: `tests/unit/test_tlsredirect.py` (WP-01),
  `tests/unit/test_sessions.py` (WP-02).
- Security review round 6: `tests/security/test_round6_*.py` run against the binary in WP-26 (HTTP parts; the
  in-process parts get C++ counterparts like the other security files).
- Real-model tests (`*_real.py`, `test_smoke_real_model.py`, `test_memory_real.py`) need the GPU: run by the lead only.

## 16. Requests to foundation libraries (found while designing; the lead forwards them)
- `base`: `Json::dump` must offer Python-compatible float formatting (`repr`) and the two separator styles (§10);
  a `python_json_dumps(Json, {ensure_ascii, sort_keys, separators})` helper is enough.
- `http`: multiple listeners with a listener tag visible to handlers (LAN listener), a router transaction
  (remove routes added by a failed feature), literal-before-parameter matching, HEAD for GET routes, `{path:path}`
  catch-all parameters, **serve an already-accepted `ByteStream`** (`Server::serve(std::unique_ptr<ByteStream>, Peer,
  ListenerTag, bool is_tls)`, counted against the same connection cap and shut down by `stop()`) so the TLS listener
  (§4.7.3) reuses the parser, limits, keep-alive, SSE and upgrades, a **guarantee that the library never interprets
  `X-Forwarded-*` / `Forwarded`** (peer address = socket peer, scheme = listener's), an SSE/chunked response whose producer is the connection thread pulling from a queue, a
  per-request hook before the body is read (body limit), and access to the raw `Cookie` header.
- `db`: a `script()` that runs a multi-statement string exactly as `sqlite3.executescript`; `user_version` get/set;
  the "duplicate column" error code distinguishable from other errors.
- `proc`: a helper → core request/reply message (browser route checks, §8); a resident-memory probe for helpers
  with a limit (template renderer, interpreter); `sandbox-exec` invocation is argv only.
- New library needed: `textlib` (WP-03): linear-time regex with Python syntax subset, the Jinja page subset, unified
  diff, fnmatch/glob, shlex split/quote. Several packages block on its regex.
