# WP-01 core (astrala_app + astrala-server): status

Status: DONE for the core machinery (green in default, ASan, Release; TSan once). Feature slots are stubs until
their packages land (list below). Built-in TLS (astrala_tls) and textlib (regex + templates) are used.

Build: `cmake -S cpp -B cpp/build-wp01 -DASTRALA_ONLY="base;http;db;crypto;proc;netclient;textlib;tls;app;server"`
then `cmake --build cpp/build-wp01 -j4`. Binary: `cpp/build-wp01/src/server/astrala-server`. Tests:
`cpp/build-wp01/src/app/test_app` (31 cases).

## How a feature package plugs in

### 1. CMake (`cpp/src/feat_<name>/CMakeLists.txt`)

```cmake
# astrala_feat_<name>: <one line>.
astrala_library(feat_<name>
  SOURCES register.cpp routes.cpp ...
  DEPS app            # astrala_app brings base, http, db, proc, textlib
  FRAMEWORKS ...)     # only if you need one
target_include_directories(astrala_feat_<name> PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

astrala_test(feat_<name> SOURCES
  ${CMAKE_SOURCE_DIR}/tests/feat_<name>/main.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_<name>/routes_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/app/support.cpp)          # TestApp (optional)
target_include_directories(test_feat_<name> PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/tests
                                                    ${CMAKE_SOURCE_DIR}/tests/app ${CMAKE_SOURCE_DIR}/src/app)
target_compile_definitions(test_feat_<name> PRIVATE        # needed by support.cpp
  ASTRALA_APP_ROOT="${CMAKE_SOURCE_DIR}/.."
  ASTRALA_APP_FIXTURES="${CMAKE_SOURCE_DIR}/tests/app/fixtures"
  ASTRALA_APP_SCRATCH="${CMAKE_SOURCE_DIR}/../.test-data/cpp-<name>")
```

Nothing else: `cpp/src/server/CMakeLists.txt` globs `cpp/src/feat_*/` at the end of the configure, and for every
folder whose target `astrala_feat_<name>` exists it links the library and calls your accessor from the generated
`features_generated.cpp`. Configure with your folder in `ASTRALA_ONLY`
(`-DASTRALA_ONLY="base;http;db;crypto;proc;netclient;textlib;app;server;feat_<name>"`). The configure prints
`astrala-server features: <names>; built-in TLS: 0|1`.

Several features from one folder: `set_target_properties(astrala_feat_<name> PROPERTIES ASTRALA_FEATURE_SET ON)` and
define `astrala::app::FeatureSet astrala_features_<name>()` instead.

### 2. Registration function (`register.cpp`, global namespace)

```cpp
#include "astrala/app/feature.hpp"
#include "astrala/app/services.hpp"

namespace {
constexpr astrala::app::PolicyRule kPolicy[] = {   // the module's POLICY list, verbatim and in order
    {astrala::app::methods(astrala::app::Method::get), R"(^/api/things(/|$))", astrala::app::Role::user},
};
constexpr astrala::app::SchemaStep kSchema[] = {
    {R"(CREATE TABLE IF NOT EXISTS things (id TEXT PRIMARY KEY, ...))", {}, {}, {}},   // one statement or a script
    {{}, "things", "colour", "TEXT DEFAULT ''"},                                       // add-column step
};
astrala::Status install(astrala::app::Routes& routes, astrala::app::Services& svc);
}

const astrala::app::Feature& astrala_feature_<name>();
const astrala::app::Feature& astrala_feature_<name>() {
    static const astrala::app::Feature f{
        .name = "<python module name>", .order = <ARCHITECTURE §5 order>,
        .policy = kPolicy, .schema = kSchema, .install = install,
        .startup = {}, .shutdown = {}, .maintenance = {},
    };
    return f;
}
```

Order of what the core does with each feature (sorted by `(order, name)`, core routes first):
policy rules appended (a rule with the same pattern and methods as an existing one is ignored; existing rules win),
then each schema step (`sql` through `Database::script`, or `add_column_if_missing`), then `install(routes, svc)`.
A failing step skips the feature (its routes are rolled back) and is reported in `/api/status` →
`features.errors` as `"<step>: <message>"`; the server still starts. `startup` hooks run after every install, then
`/readyz` turns ready; `shutdown` hooks run in reverse order; `maintenance` runs daily on the retention thread
(result stored in the status board under `feature_maintenance`).

### 3. Getting Services

`install`, `startup`, `shutdown` and `maintenance` receive `Services&`; it lives as long as the server. Inside a
handler use `ctx.services()`. Keep a `Services*` in your lambdas if you need it later.

Plugging a service implementation (only during `install`/`startup`):
- the fixed slots: `svc.set_models(...)`, `set_agent`, `set_tools`, `set_studio`, `set_embeddings`,
  `set_knowledge`, `set_mcp`, `set_publisher`, `set_helpers`, `set_request_gate`. A second plug of the same slot is
  "conflict".
- Guard flags for handlers with their own rule (request.state.cross_origin / cross_site / token_ok):
  `astrala::app::request_flags(ctx)` from `astrala/app/pipeline.hpp` (WP-10's `/v1` needs it).
- Access-token mode (`--token` in local mode; Python `ARGS.token and not CFG.is_server`):
  `request_flags(ctx).token_mode` says it is on and `token_ok` that the request presented the token (Bearer,
  X-API-Key or the astrala_token cookie). `/v1/*`, `/api/pub/*`, `/embed/*` and `/a/*` pass the middleware without
  it (published agents' web keys), so a handler for the owner's own API ports `_v1_principal` as
  `if (f.token_mode && !f.token_ok) return 401 "Send the access token as a Bearer token."`.
  `access_token_matches(ctx, presented)` compares any other value with the token in constant time; the token
  itself is never handed to features. Test `access_token_mode_for_features`.
- **AuthService (WP-02)**: `svc.provide<astrala::app::AuthService>(std::shared_ptr<AuthService>)`. From then on
  `svc.auth()` returns it (before that it is the core's local-only stand-in: local mode = the implicit owner, server
  mode = nobody). WP-02's current `install` does `dynamic_cast<AuthCore*>(&services.auth())`; it should instead
  create its `AuthCore` (the auth schema has already been applied at that point) and `provide` it, then install
  its routes. Contract request filed: a `set_auth` slot.
- Other shared services (core interfaces in `astrala/app/store_impl.hpp`): `svc.provide<PersonalSettings>(...)`
  (per-account settings, WP-02 or chatcore: `/api/settings` uses it in server mode), `svc.provide<RetentionPlan>(...)`
  (chatcore: retention window and per-agent windows for `/api/status` and the daily purge),
  `svc.provide<LanGate>(...)` (lanserve: Host check for requests on the "lan" listener), and
  `svc.find<SettingsListeners>()->add(fn)` (called after `PUT /api/settings` with the changed keys). Any package may
  `provide<T>` its own type for another package to `find<T>()`; a second provide of a type is "conflict".
- Provided by the core itself: `svc.find<SchemaMaintenance>()->reapply_all()` (store_impl.hpp) re-applies the core
  schema and every installed feature's `schema` steps in feature order with the start-up code path; all run, the
  first error is returned. dataops calls it after a restore (Python `_after_db`). `svc.settings().reload()` re-reads
  config.json (Python `svc.store.__init__()` after a restore; a missing/bad file gives the defaults, as `Store()`).
- Log redaction: if a package provides `feat_dataops::Redactor` (redact.hpp) during install, the core routes every
  `svc.log()` line and every audit `detail` value through it (looked up once after all installs); without it the
  base log's built-in `log::redact` is used. The base log still redacts every line itself afterwards.
- Hook registries on `Services` (header-only, register during install/startup):
  - `set_response_gate(fn)`: like `set_request_gate` but may answer any response (`RawReply`: status, headers,
    body), e.g. the app lock's `303 Location: /lock`. Consulted right after the JSON request gate; standard headers
    are added.
  - `add_before_start(fn)` / `check_before_start(kind, info)`: the licence gate for expensive starts. A package that
    starts something that is NOT an agent run (an image/audio/video/3D generation, a model load) calls
    `if (auto no = svc.check_before_start("generate", Json::object({{"model", id}, {"user", p.id}}))) return
    fail("license", no->message, no->status);` before starting; use kind "load" for model loads, "generate" for
    generations. Agent runs keep `ToolRegistry::add_before_run` (WP-06) and should also call it with kind "run".
  - `add_before_seat(fn)` / `check_before_seat(account)`: consulted by feat_auth's `Users::create` (every way an
    account is made: admin create, register, invitation accept, first SSO sign-in) and by `Users::update` when a
    disabled account is re-enabled; a refusal becomes `AuthError{"license_seats", text, status}` and nothing is
    written. The licence package registers `check_new_seat` here.
  - `add_nav_badges(name, fn)` / `nav_badges(principal)`: sidebar badge providers. As appx.badges, the counts of
    every provider are added up per page; only positive whole numbers count (not booleans), each sum is capped at
    999 (`kMaxNavBadge`), a provider that throws is skipped. Filtering to NAV_PAGES stays in feat_appmgmt's route.
  - `add_after_restore(name, fn)` / `run_after_restore()`: the restore route calls `run_after_restore()` after
    `settings().reload()`; packages re-read what they keep in memory (feat_localmodels: its presets, Python's
    `svc.presets.load()`). Listeners run in registration order; one that fails or throws is logged
    ("astrala.dataops": "after restore: <name> failed: ...") and skipped; the call returns how many failed.
  - `listen_info()` (read-only `ListenInfo`): the main port actually bound (the HTTPS port with built-in TLS; 0 when
    not listening), the effective bind host, whether `--host` was given, server or local mode, TLS on/off. Set by
    the core when it starts listening and by astrala-server after the TLS listener starts. Never the access token
    (see `access_token_matches`). Use it instead of guessing the port from the Host header.
  - `request_restart()`: the server binary installs a handler that sends itself SIGTERM after 0.5 s (so the reply
    goes out), runs the normal graceful stop (listeners, features' shutdown, helpers), then `execv`s the same binary
    with the same arguments (same pid). Without a handler (tests, `--routes`) it answers 409 "This launch mode cannot
    restart itself; restart Astrala by hand." (engines.py). Python does not refuse under `ASTRALA_PARENT_PID`: it
    re-execs in place, so the Mac app's parent watch keeps the same pid; the C++ server does the same.
- `AuthService::on_account_deleted(fn)` (services.hpp): called with the user id after an account is deleted
  (feat_auth fires it from its account-off listener).
- A `feat_<name>` folder whose library target exists must define `astrala_feature_<name>()` (register.cpp): the
  server's generated feature table references it, so a missing accessor breaks the server link of a full build.
- feat_auth also provides its concrete `feat_auth::AuthCore` (`svc.find<feat_auth::AuthCore>()`, no dynamic_cast),
  and `feat_auth::routes::reauthenticate(core, principal, data)` / `start_session(core, ctx, headers, user_id)` are
  public in cpp/src/feat_auth/routes.hpp.
- **Before the database opens** (old data-folder upgrade, Python `datamigrate.run()`): call
  `astrala::app::add_before_database("<feature name>", <order>, [](const Paths& p) -> Status { ... })`
  (pipeline.hpp) from your accessor `astrala_feature_<name>()`, which the server calls before
  `Application::create`. Create runs the steps of the features it was given in (order, name) order, after the data
  folders exist and the data-folder lock is held, before config.json and the database are opened; in-memory runs
  skip them. An error is fatal: the server prints "<feature>: <message>" and exits 1. feat_authx registers
  `feat_authx::orrery::run(paths.data)` here.
- **Reply headers**: a name listed more than once in a reply's `headers` is sent once per entry (several
  `Set-Cookie`, `Vary`, `Link`, `WWW-Authenticate`); the first entry of a name replaces the core's default (e.g.
  `Cache-Control`, `Content-Type`).

### 4. Registering routes with policy

A route's own 413 text: `RouteOptions{.max_body = N, .too_large_message = "Too large: the limit is N MB."}` (a
string literal or other static text). It is used, as `{"detail": text}`, when THIS route's cap is the one hit (a
declared Content-Length over it, or a streamed body read past it through `body_to_file()`, `form()`, `json_*()`);
when the caller's own cap is smaller (anonymous 1 MB, `max_body_mb`) the generic body-limit answer stays, as
Python's BodyLimitMiddleware.

Raw server-sent events (OpenAI-compatible streams): return `StreamReply` with `.raw = true` and emit only
`sse_raw_event(data, event_name)` / `sse_comment_event(text)` (events.hpp) from the run body, ending with
`emit(sse_raw_event("[DONE]"))`. In raw mode the run's own events (start, done, error, text, ...) are not written;
"done" still ends the stream; back-pressure, disconnect detection and stop are those of every stream. CR, LF and
CRLF inside data or comment text start another `data: ` / `: ` line of the same frame, and an event name is cut at
its first CR/LF, so caller text can never end a frame or forge another event.

Large uploads: register the route with `RouteOptions{.max_body = <cap>, .streaming_body = true}` and read the body
with `ctx.body_to_file()` (raw body, streamed to a 0600 temp file under `<data>/runtime/uploads-tmp`, removed when the
request ends unless you rename it first) or `ctx.form(...)` (multipart, files spooled). The cap is min(the caller's
cap: 1 MB anonymous / unchecked credential, `max_body_mb` with a credential that checks out; the route's
`max_body`), enforced while reading: 413 "Request body too large.". `ctx.json_any()` / `bytes()` buffer the body and
are refused (500) on a streaming route.

```cpp
astrala::Status install(astrala::app::Routes& routes, astrala::app::Services& svc) {
    using namespace astrala::app;
    if (auto st = routes.get("/api/things", [&svc](Context& ctx) -> HandlerResult {
            auto limit = ctx.query_int("limit");            // 422 int_parsing / 400 out of range as FastAPI
            if (!limit) return std::unexpected(limit.error());
            return Reply(JsonReply{Json::object({{"items", Json::array()}}), 200, {}});
        }); !st) return st;
    if (auto st = routes.post("/api/things", [](Context& ctx) -> HandlerResult {
            auto body = ctx.json_object();                  // 422 json_invalid / dict_type / missing as FastAPI
            if (!body) return std::unexpected(body.error());
            if (!ctx.me().is_admin()) return std::unexpected(http_error(403, "Only an administrator can do this."));
            return Reply(JsonReply{*body, 200, {}});
        }, RouteOptions{.max_body = 4 << 20}); !st) return st;
    return {};
}
```

- Paths: `{name}` for one segment, `{name:path}` for the rest; read with `ctx.path_param` / `ctx.path_int`.
  Literal routes win over templates at the same position (Starlette's registration order is NOT used; see
  ARCHITECTURE §4).
- Policy is not attached to a route: the pipeline asks the policy table (base `access.POLICY` + every feature's
  `policy` span) for `(method, path)` before your handler runs. A path no rule matches needs admin. `ctx.me()` is the
  signed-in principal inside any non-public route; on public routes use `ctx.principal()` (may be null).
- Errors: `std::unexpected(http_error(status, "message"))` gives `{"detail": "message"}` as FastAPI's
  HTTPException; `to_http_error(Error)` maps a `Result` error (its `status`, else by code). Error texts must match
  the Python ones exactly.
- Streams: `RouteOptions{.stream = true}` and return `StreamReply{run}` where `run` comes from
  `svc.runs().start(RunSpec{...})`; the core writes `data: {json}\n\n` frames, `: ping` while idle, stops the run
  when the client leaves.
- Files and downloads: `RawReply` with `FileBody{path, allow_range}`, or `download_reply(content, media, filename)`
  from `astrala/app/errors.hpp`.
- Headers the pipeline adds afterwards: the security headers (CSP only when you set none and the body is HTML),
  HSTS on https, and Cache-Control `no-store` for `/api/ /v1/ /ollama /auth/` unless you set one. Pages that render
  HTML with a nonce: use `ctx.csp_nonce()` and set your own `Content-Security-Policy`.

### 5. Writing an HTTP test on a scratch folder

Unit tests (in-process, no network): `cpp/tests/app/support.hpp` (include dir `${CMAKE_SOURCE_DIR}/tests/app`)
offers `TestApp`:

```cpp
#include "support.hpp"
TEST(things_list) {
    astrala::testing::TestApp app({.features = {&astrala_feature_<name>()}, .mode = "local"});
    auto r = app.get("/api/things?limit=2");
    CHECK_EQ(r.status, 200);
    CHECK(r.json()["items"].is_array());
}
```

`TestApp` builds an `Application` on a fresh scratch folder under `.test-data/cpp-core/<build>/` (data, workspace,
models), with the repository root for `static/` and templates, starts it on `127.0.0.1:0` and sends real HTTP
requests (`get/post/put/del(path, body, headers)`). Your scratch base is ASTRALA_APP_SCRATCH above (or pass `.scratch`). Server mode: `.mode = "server"` plus a fake principal via `.principal` (an `AuthService` stand-in that
returns it), until WP-02's real service is linked.

Python HTTP suites against the binary: see "Python tests" below (private harness copy, ports 18300–18349 for this
package; use your own range).

## Final report

### Implemented (astrala_app, cpp/src/app/, headers cpp/include/astrala/app/{pipeline,store_impl,errors,limits,version}.hpp)
- config.py port (all sections, env overrides, validate, warnings); a PostgreSQL `database.url` is refused at start:
  "database.url names a PostgreSQL database, but this build of Astrala supports SQLite only ...". SQLite only.
- security.py port (trusted proxies, client IP, scheme/host, HSTS, CSP + nonce, Host/Origin checks, cookie_secure,
  plain-http-via-proxy and the https redirect target); selfcheck.py port incl. the `transport` refusal
  (allow_insecure_http drops it) and harden_data_dir.
- Pipeline in Python's order (the guard is the outermost middleware, the body cap inside it): /static/index.html 307, Host, 3a (308 GET/HEAD no-store, else 403 "HTTPS is required."),
  Origin / Sec-Fetch-Site, legacy `--token` (cookie astrala_token, 401 text), authenticate, API-key surface rule,
  policy (303 to login for HTML / 401 "Sign in first." / 403), CSRF, licence gate slot, response gate, body cap (local 512 MB, server 1 MB unless a credential checks
  out, then max_body_mb; route caps; a declared Content-Length is refused at once, a chunked body is counted while
  it is read; an unmatched path keeps the router's 404/405 without reading), router, response headers +
  Cache-Control, access log in server mode. Match order literal-first; error renderer gives the 413 body
  `{"error":"Request body too large.","detail":"Request body too large."}`, HTML 404 page for browsers,
  `{"detail":"Not Found"}` otherwise, text/plain 500.
- access.POLICY verbatim + feature rules (textlib regex, Python `re` semantics), fail-closed admin default.
- Services with every slot, provide/find registry, status board, audit to DB, background loops/jobs (jthread),
  run registry (limits 256 / 32 per owner, start/text/error/done events, owner-checked stop, coalescing queue),
  SSE framing (`data: …\n\n`, `: ping`).
- Context: typed query/path parsing with FastAPI's 422 / 400 shapes, JSON body (json_invalid / dict_type /
  missing), bytes, multipart form, nonce, extra headers.
- Settings store (data/config.json, Python's defaults/filters/0600 atomic save), Paths (env + ASTRALA_ROOT), core
  schema via db::apply_core_schema, daily retention loop (db::purge + uploads sweep + auth/feature maintenance).
- Core routes: `/`, `/favicon.ico`, `/healthz`, `/readyz`, `/api/admin/security`, `/api/status`, GET/PUT
  `/api/settings`, `/static/*` (gzip for compressible files 1 KiB–8 MiB). Pages via textlib Templates
  (byte-identical to jinja2: fixtures in cpp/tests/app/fixtures, regenerate with make_fixtures.py).
- astrala-server: run_builtin_mode first; Python's flags + `--root --routes --version`; banners; selfcheck refusal
  (exit 2); `<data>/runtime/server.lock` (second server refused); built-in TLS via astrala_tls (identity load failure
  exit 1, same max_connections, redirect port like Python: failure only printed), refusal with a clear message
  when astrala_tls is not in the build; sigwait SIGINT/SIGTERM/SIGHUP (graceful 20 s, second signal exits 130);
  ASTRALA_PARENT_PID watch; generated feature table (glob of cpp/src/feat_*, deferred to the end of configure).

### Stubs and who replaces them
| Stub | Behaviour now | Replaced by |
|---|---|---|
| AuthService local-only stand-in | local: implicit owner; server: nobody (401/303); create-admin fails exit 1 | WP-02 via `provide<AuthService>` |
| ModelManager, AgentLoop, ToolRegistry, Studio, Embeddings, Knowledge, McpClients, Publisher, HelperHost | fail "… is not available in this build." (503) / empty | their packages via `set_*` |
| PersonalSettings absent | server mode: personal keys in PUT /api/settings → 503 | WP-02 or chatcore `provide<PersonalSettings>` |
| RetentionPlan absent | retention 28 days, no per-agent windows | chatcore `provide<RetentionPlan>` |
| LanGate absent | every request on a "lan" listener 403; `--agents-lan` only sets ASTRALA_AGENTS_LAN | lanserve |
| Status keys downloads_active / llama_runtime / migration | defaults 0 / null / null | models, engines, migration packages |
| legacy chat import (`DB.import_legacy_chats`) | not done in the core: it is conversation-package code (db.md lists it under feat_chats) | feat_chats |
| `--model` preload | done: after the feature startups, `models().load()` (id without "::" → `llamacpp::` if `find<feat_providers::PresetStore>()->has(id)`, else `mlx::`); a failure is only logged (no manager error setter in the contract) | — |
| `/api/status?model=` | done via `find<feat_providers::ModelStatusQuery>()`; without it, `models().status()` | — |

### Python HTTP tests against the binary
Private harness copy (`.test-data/cpp-core/py/tests`, harness.patch applied, SCRATCH in .test-data/cpp-core,
ports 18301–18349):
`cd .test-data/cpp-core/py && ASTRALA_SERVER_BIN=$PWD/../../../cpp/build-wp01/src/server/astrala-server ../../../.venv/bin/python -m pytest tests/integration/test_api.py -q -p no:cacheprovider -k "health_ready_status or settings_roundtrip or cross_origin_and_host or shell_headers_and_gzip or legacy_token_mode"`
→ 4 passed, 1 failed: test_cross_origin_and_host fails only on `/v1/chat/completions` (404: the route belongs to
WP-10, which must refuse with `request_flags(ctx).cross_origin`). Everything else in test_api needs model/agent
packages. test_tls.py and test_https_sessions.py need `--create-admin` (WP-02); built-in TLS itself was checked by
hand (HTTPS /healthz 200 with HSTS, redirect port up, clean stop).
`cpp/docs/harness.patch` (git apply --check passes): ASTRALA_SERVER_BIN switch in harness.py and the five other
start sites (helpers.py, test_ui_smoke.py, test_tls.py, test_https_sessions.py, test_server_mode.py).

### Contract change requests
1. `Services::set_auth(std::shared_ptr<AuthService>)` (works today through `provide<AuthService>`).
2. `Context::cross_origin() / cross_site() / token_ok()` (today: `request_flags(ctx)` in pipeline.hpp).
3. ~~`ModelManager::status(std::string_view model)`~~ answered by feat_providers' `ModelStatusQuery`.
4. http: a `Server` that starts without binding (TLS-only); today a 127.0.0.1:0 socket that refuses every
   connection is bound (`Application::listen_streams_only`).
5. Move PersonalSettings, RetentionPlan, LanGate (store_impl.hpp) into the contract headers if the lead agrees.
6. ~~`app::RouteOptions::streaming_body`~~ approved and done (2026-12-09).

### Notes for feature builders
- WP-02: create your AuthCore in `install` (schema already applied) and `provide<AuthService>` it; the current
  `dynamic_cast<AuthCore*>(&services.auth())` fails because the core never constructs AuthCore.
- `ctx.me()` outside a pipeline-authenticated route returns a nobody principal (role public), never the owner.
- Test against the core with `TestApp` (cpp/tests/app/support.hpp): real HTTP, scratch folder, fake principal.

## Changes since the first report (2026-12-09)
- **Body cap order** (Python): the guard runs first, the body cap after it. A forged cookie on a capped route now
  gets 401 "Sign in first." (was 413); a chunked body is counted while it is read (413 when it passes the cap).
- **Standard headers** are now applied to every response unless it already has that header, including pages with
  their own CSP (X-Frame-Options DENY only when that CSP says `frame-ancestors 'none'`).
- **Server-mode access log** is uvicorn's line: `127.0.0.1:PORT - "GET /path HTTP/1.1" 200 OK` (logger
  `uvicorn.access`; JSON format without the reason phrase). `server.log_format = "json"` is ported (`log::Format::json`).
- **`AuthService::on_account_deleted(fn)`** (additive, services.hpp); feat_auth calls it from its account-off listener.
- **`CHECK_EQ`** (tests/test.hpp) copies its operands (no dangling reference to temporaries).
- **`/api/status?model=`** via `feat_providers::ModelStatusQuery`; **`--model` preload** wired (see the stub table).
- **Audit writes were broken** (defect): `DbAudit::write` passed ":"-prefixed column names to `Database::insert`,
  which refused them, so NO audit row was ever written (only a warning was logged). Fixed (bare column names, as
  Python's `DB.insert`); no other `insert` call in the core is built that way. `TestApp` now fails a test when any
  audit write failed ("audit write to T failed: ..."). Audit `detail` values pass through the redactor.
- **Log redaction through `feat_dataops::Redactor`** when the package is installed (fallback: built-in).
- **`SchemaMaintenance::reapply_all()`** (store_impl.hpp, provided by the core) and **`SettingsStore::reload()`**
  (additive virtual, default "unavailable"; FileSettingsStore re-reads the file) for dataops' restore. Python after a
  restore re-runs every schema, deletes auth_sessions, re-reads the store and presets (`svc.store.__init__()`,
  `svc.presets.load()`), and leaves everything else to the restart (`restart_required: true`). Presets belong to
  feat_providers.
- **Hook registries on Services** (additive, header-only): response gate, before-start, before-seat (wired into
  feat_auth `Users::create` / re-enable), nav badges, restart handler (installed by astrala-server). See "Getting
  Services".
- **Encoded separators** (`%2F`, `%5C`): the http library flags them and the router never matches; the core's policy
  lookup uses the decoded path and the not-found path serves nothing (test `encoded_separator_never_served`).
  Pen-test paths from .test-data/pentest/p2_guard.py are a pipeline test (`encoded_separator_paths_match_python_guard`):
  `/api/admin/users%2f`, `/api/admin%2fusers`, `/api/admin%5Cusers` give 401 anonymous / 403 user as Python; an admin
  gets 404 (Python's Starlette would route the decoded path; C++ never serves it). `/api/pub/..%2fadmin/users` is 404
  (Python 405 from the /api/pub route); `/static/..%2fapi/admin/users` 404 as Python.
- **TLS-only** (`Application::listen_streams_only`): `ServerOptions::streams_only = true`; no 127.0.0.1:0 socket.
- **Streaming routes** (`http::RouteOptions::streaming_body`): the body cap is the same as for any route, min(the
  pipeline's credential-dependent cap, the route's `body_limit`), set before the handler and enforced by the http
  library while the body is read (413 at the cap); a declared Content-Length over it is refused before reading. As
  in Python, no route gets more than `max_body_mb`. Packages set it with `app::RouteOptions::streaming_body`.
- **Test client** (tests/app/support.cpp): `SO_NOSIGPIPE` on the client socket; a send that fails (EPIPE/ECONNRESET
  after an early 413) stops sending and reads the reply already there. Packages no longer need to ignore SIGPIPE.
- Apple ld `-no_warn_duplicate_libraries` on astrala-server and test_app (feature libraries link astrala_app again).
- `request_flags(ctx)` in pipeline.hpp (cross_origin / cross_site / token_ok) for handlers with their own rule.
- Item 26: `Services::add_after_restore` / `run_after_restore` (test `after_restore_listeners_run_guarded`).
- Item 27 (defect): the server-mode access line is now written for EVERY response the pipeline produces: guard
  refusals (401/403, the Host check), request- and response-gate replies (licence 402, lock 303), the body-cap 413,
  handler answers and router 404/405. Same format as before (text with the reason phrase, json without), logger
  `uvicorn.access`, passed through the redactor (the dataops Redactor when installed), then the base log's redact:
  headers (Cookie, Authorization, keys) are never part of the line and secret-named query values are masked. Not
  seen by the pipeline, so not logged: a 400 the http parser gives before a request exists, and the HTTP-to-HTTPS
  redirect port (Python's tlsredirect has no access log either). The lines are written by one background thread
  from a bounded queue (`AccessLog`, 4096 lines): a request never waits on log I/O; when the queue is full a line
  is dropped and counted, and "N access log line(s) dropped: the log output was too slow" is logged once the writer
  catches up. Tests: `access_line_for_every_refusal` (exactly one line per refusal kind, no credential or query
  secret in the log), `access_line_json_format_for_a_refusal`, `refused_flood_never_stalls_on_the_log` (stalled
  sink: 300 refused requests answered, queue bounded at 4096, drops counted, server still serving).
- Items 23-25 (2026-12-09): `Services::listen_info()` (+ `ServerArgs::host_given`), raw SSE
  (`StreamReply::raw`, `sse_raw_event`, `sse_comment_event`, `sse_raw_frame`, `sse_comment_frame`), nav badges added
  up and capped at 999, `RouteOptions::too_large_message`. Tests: `nav_badges_add_up_like_python`,
  `listen_info_for_features`, `raw_sse_frames_are_line_safe`, `raw_stream_reply_ends_with_done_line`,
  `route_too_large_message`. The TLS branch of listen_info (set in main.cpp) is not covered by a test.
- Item 22: `RequestFlags::token_mode` (new last field) and `access_token_matches(ctx, presented)` (pipeline.hpp)
  for the /v1 and /v1/mcp handlers' --token rule.
- **Set-Cookie defect** (item 17): reply headers were copied with replace, so only the last of several `Set-Cookie`
  was sent (sign-out cleared one of its two cookies; the OIDC state cookie clearing was lost). Fixed in
  context.cpp (`apply_reply_headers`, also used for the gate replies in the pipeline). Through the binary, sign-in
  and sign-out Set-Cookie lines now equal the Python server's, plain http and behind a trusted TLS proxy
  (probe: .test-data/cpp-core/py/probe/logout_cookies.py). No other replace-on-copy loop in the core (pipeline's
  standard headers are set-if-missing on purpose; error headers and gzip headers were already added).
- **Before-database hook** `add_before_database` (pipeline.hpp, see "Getting Services").
- **feat_auth**: `provide<feat_auth::AuthCore>`; `routes::reauthenticate` and `routes::start_session` public.
- **`RouteOptions::streaming_body`** (feature.hpp, last field, default false) passed through to the http route, and
  `Context::body_to_file()` (virtual with a default) for streamed raw bodies; test `streaming_route_caps_while_reading`.

- **Settings defaults table** (item 21): the store now has Python's complete table: store.DEFAULT_SETTINGS plus
  every key the feature modules add at install (media_stt_max_seconds, media_storage_mb,
  generation_max_seconds_{image,video,3d,audio}, imagegen_*, videogen_*, threed_*, audiogen_*), in Python's order
  (features.MODULES install order). Python validates only `permission_mode` and `retention_days` (store.py); the
  feature keys are stored as sent, so the C++ store does the same (no ranges exist to port). Who may set them is
  unchanged: in server mode only access.PERSONAL_SETTINGS are per-account, every other key is admin-only (403 "Only
  an administrator can change: ..."). Test `settings_defaults_match_python_table` compares key, default value,
  order and the personal list with tests/app/fixtures/settings_defaults.json, generated from Python by
  tests/app/fixtures/make_settings_defaults.py (run with a scratch ASTRALA_DATA).

### Item 35: the server's own listeners are declared to the guarded clients (2026-12-09, security)
**The defect.** `netclient::own_listeners()` (Python `netguard.register_own_listener`) was consulted by every guarded
client, but nothing in the C++ server ever declared a listener. In local mode a loopback request is the owner. So a
guarded fetch (web fetch, crawler, browser, actions, remote MCP, providers...) could read or change the owner's data
through the app's own API, directly or through a redirect. The Python test that showed it:
`test_web5_1_the_server_process_refuses_it_end_to_end`, a crawl redirected to `/api/export/sessions?format=md`.

**API** (pipeline.hpp, astrala_app; additive):
- `Status register_own_listener(std::string_view host, std::uint16_t port)`. Error "io" for port 0 (a port that is
  not known cannot be protected).
- `void unregister_own_listener(std::string_view host, std::uint16_t port) noexcept`
- `std::vector<std::pair<std::string, std::uint16_t>> own_listener_list()`
- `std::vector<std::uint16_t> listening_ports_of_this_process()`. Every TCP socket of this process in LISTEN state,
  from the kernel's per-descriptor socket info (`proc_pidfdinfo`; macOS has no `SO_ACCEPTCONN` getsockopt). It
  exists for the structural test.
- `Status Application::add_own_listener(std::string_view host, std::uint16_t port)`. Declares another socket of this
  server until `shutdown()`.

astrala_app links netclient when it is in the configure (`$<TARGET_NAME_IF_EXISTS:astrala_netclient>`,
`ASTRALA_HAVE_NETCLIENT`). Without netclient in the build no guarded client exists, so the functions do nothing and
`own_listener_list()` is empty.

**What is declared, and when:**
- **The main plain listener** (`Application::listen`). A known port is declared before the bind; the bound port is
  declared right after `http::Server::start()` (an ephemeral port 0 resolves only then; a wildcard bind is
  declared as bound, e.g. `0.0.0.0`). If the bound port cannot be declared, the server stops and `listen()` returns
  "io"; main prints "Could not listen on ..." and exits 1.
- **A request accepted in the instant between bind and declaration** waits in the router's outer middleware until
  the declaration is complete. That is `ServicesImpl::wait_listeners_ready`, at most 5 s; if registration failed it
  gets 503 "The server is stopping.". The wait never applies to in-process dispatch.
- **Built-in TLS** (`listen_streams_only`, the TLS listener in main). No connection the TLS listener hands over is
  served before the first `add_own_listener`. main's TLS start now lives in `src/server/tls_listeners.{hpp,cpp}`
  (`server::start_tls_listeners`, shared with test_server; console text unchanged). It declares the TLS listener's
  bound port, then the HTTP-to-HTTPS redirect port. If either cannot be declared, both are stopped and the server
  exits 1.
- **The LAN listener** (feat_publish `lanserve`, changed by WP-01 with the coordinator's go-ahead; publish.md item 7).
  It is declared while it runs (before it can serve, with the port the system picked for port 0) and removed when
  it is switched off. It does not start if it cannot be declared.
- **Other sockets the core opens:** none. `listen_streams_only` binds no socket. `lan_ip()` in main connects a UDP
  socket and sends nothing.
- **Removal:** `Application::shutdown()` removes every registration once the plain server is stopped. main stops the
  TLS and redirect listeners before calling it.

**Tests** (real sockets; the outside world is a fake resolver plus netclient's connect seam, loopback only):

`test_app guarded_clients_never_reach_the_servers_own_listener` runs against a TestApp on an ephemeral port P, under
both `Policy::public_only()` and `Policy::local_owner()`:
- **Refused:** `127.0.0.1`, `localhost`, `LOCALHOST`, `0.0.0.0`, `[::1]`, `127.1`, `2130706433`, `[::ffff:127.0.0.1]`,
  this machine's LAN address and host name, a name resolving to loopback, and a name resolving to an outside
  address AND loopback.
- **Each spelling is tried two ways:** directly, and as the 302 target of an outside-looking site.
- **What it checks:** every fetch is "blocked" (local_owner: "That address is this app's own interface; tools cannot
  read it."); the probe route on P was hit 0 times; the connect seam saw 0 connection attempts to P.
- **Another loopback port** (a fake local model server, as LM Studio or Ollama) still answers 200 for `local_owner`.
- **After `shutdown()`** P is no longer declared, and once the app is gone the registry is empty.

Also in test_app:
- `own_listener_registration_rules` (port 0 is refused).
- `no_request_is_served_before_the_listener_is_declared`: in TLS mode, a stream handed over before
  `add_own_listener` is not served (0 hits after 400 ms) and is served right after it; the port is removed at
  shutdown.

**Structural guard** (test_server, the real feature table, `listeners_test.cpp`):
- `every_listening_socket_is_an_own_listener` starts the server and requires every port this process really listens
  on to be declared. It turns lanserve on (PUT /api/lanserve) when that feature is in the build and checks again,
  then checks the LAN port is removed when switched off. After shutdown nothing is declared and nothing listens. A
  new listener anywhere in the server that does not declare itself fails this test.
- `tls_listener_and_redirect_port_are_own_listeners` uses a throw-away self-signed certificate made with openssl in
  the scratch folder; no keychain is involved. It runs `start_tls_listeners` with an ephemeral TLS port and redirect
  port 18333 and requires both to be declared, every listening port to be declared, a guarded client to refuse
  both, and both to be removed after stop and shutdown.

feat_publish: `lan_listener_is_an_own_listener_while_it_runs` (a fixed port and port 0; a start that fails leaves
nothing declared) and `lanserve_switch_declares_and_removes`.

Mutation check (each mutation built and the named test run):

| Mutation | Caught by |
|----------|-----------|
| R1 the bound main port not declared | test_app guarded_clients_never_reach_the_servers_own_listener (27 failed checks); test_server every_listening_socket_is_an_own_listener |
| R2 not removed at shutdown | test_app guarded_clients_never_reach_the_servers_own_listener |
| R3 the request gate removed | test_app no_request_is_served_before_the_listener_is_declared |
| R4 the TLS listener not declared | test_server tls_listener_and_redirect_port_are_own_listeners |
| R5 the redirect port not declared | test_server tls_listener_and_redirect_port_are_own_listeners |
| R6 the LAN listener not declared | test_feat_publish lan_listener_is_an_own_listener_while_it_runs |

**Every package's outbound requests.** The registry is consulted inside netclient, not by each package:
- `plan_hop` checks every resolved address of every hop. `Client` follows redirects itself (libcurl's
  FOLLOWLOCATION is off), so `plan_hop` runs once per hop.
- `check_peer` checks the address the connection really reached, in the socket-open callback.
- Both use the process-wide registry unless a `Policy::listeners` is set, and no package sets one.
- A trusted origin (a configured provider or endpoint) allows a private address but NOT an own listener: the
  own-listener check comes first.

So every package that uses `netclient::Client` consults the registry on every hop, whether or not its source
mentions it:

| Package | Outbound client | Every hop + peer checked |
|---------|-----------------|--------------------------|
| feat_agent (web fetch tool) | netclient::Client, public_only / local_owner | yes |
| feat_devtools (browser tool) | FetchBroker: the helper's every request through netclient::Client (plan_hop pre-check too) | yes |
| feat_providers (openai_compat, `endpoint_client`) | netclient::Client, public_only + trusted origin; redirects off | yes |
| feat_mcp (remote MCP transport) | netclient::Client, public_only + trusted origin / local_owner | yes |
| feat_knowledge (crawler, store) | netclient::Client, public_only / local_owner | yes |
| feat_actions (http actions) | netclient::Client, public_only + trusted origins; redirects off | yes |
| feat_imagegen (remote image endpoints) | feat_providers `endpoint_client` | yes |
| feat_apicompat (media) | netclient::Client | yes |
| feat_authx (OIDC discovery/token/JWKS) | netclient::Client, public_only + trusted origin; redirects off | yes |
| feat_localmodels (HF hub; llama.cpp transport) | netclient::Client (hub public_only; llama-server local_owner, redirects off) | yes |
| feat_appmgmt (engines) | netclient::Client | yes |
| feat_helpers (update check, appupdate) | netclient::Client, redirects off | yes |

Not covered by this guard (no C++ client involved):
- The `ws` library's `connect_tcp`, a raw TCP connect. No package uses it today; a future WebSocket client must plan
  the hop with `plan_hop` first.
- Child programs: Python helpers, MCP stdio servers, llama.cpp. They make their own connections, outside any
  in-process guard (as in Python).

### Item 34: `DispatchOptions::key_may_use_app_routes` (2026-12-09, security)
`DispatchOptions` gains `bool key_may_use_app_routes = false;` (additive, at the end of the struct). It exists for
one caller: the selftools management tools over `/v1/mcp`, which Python runs through `call_route` (the handler,
called directly, so the HTTP rule "API keys work on /v1 and /ollama only. Sign in to use the app." never applied
there). The selftools package applies the management tools' own key rules first and then dispatches with the option.
- **Only for API keys.** dispatch narrows it at once: `InternalCall::key_app_routes = option && fresh principal is
  Via::api_key`. For a session, a run or the local owner it changes nothing; a web key is still refused before
  anything else ("A published agent's web key cannot make in-process calls.").
- **Only that one rule.** The guard skips the app-surface rule (pipeline step 7, `key_may_use_app`) and nothing
  else: the account and the key are re-checked at call time (the key must still exist, be enabled, unexpired and
  belong to the account: `AuthCore::refresh`), the role policy is that of the key's account role, then the licence
  gate, the app lock, body caps, the run rule and every handler check.
- **The handler still sees a key.** `ctx.me().via` / `ctx.principal()->via` stay `api_key`, so handlers that
  refuse keys themselves keep refusing them (feat_auth `require(..., session=true)`: the admin user list answers 403
  "This action needs a signed-in browser session, not an API key."; feat_devtools' workbench `me()` refuses
  `api_key` the same way). An audit row a handler writes names the key's account, with `via` api_key.
- **Sign-in package writes stay refused.** Item 32 relies on the handlers' CSRF re-check to refuse in-process
  writes through feat_auth; an API key is exempt from CSRF (as in Python), so with the option a key could have
  written `PUT /api/me/settings`. dispatch now refuses, before the request runs, any non-GET/HEAD call with the
  option and an API key to a route whose owner (route tag) is `auth` or `authx`: 403 "This action needs a signed-in
  browser session, not an API key." (feat_auth's existing text). Found by the test below; it was never reachable
  before item 34, because the app-surface rule stopped keys first.
- **The access line says so:** `internal(key) - "GET /api/... HTTP/1.1" 200` (plain `internal - ...` otherwise).

Tests: test_app `dispatch_key_opt_in_skips_only_the_app_surface_rule` (default false keeps the 403 and its text; true
reaches an ordinary user route, the handler sees `via` api_key; not an admin route as a user, the licence gate 402
and lock 303 still answer; no effect for a web key, a run's POST, a session; a disabled account refused),
`dispatch_key_opt_in_access_line_says_so`; test_server `dispatch_key_opt_in_real_routes` (real feat_auth: default 403;
true: `GET /api/me/settings` 200 and `/api/me` says api_key; `/api/admin/users` 403 as a user key, and 403 "not an API
key" from the handler as an admin key; `PUT /api/me/settings`, `PUT /api/me/password`, `POST /api/admin/users`,
`POST /auth/logout-all` refused and nothing written; after `revoke_api_key` a moment ago, every call 403).

Mutation check (each mutation built and the named test run; all caught):

| Mutation | Caught by |
|----------|-----------|
| K1 the option not limited to API keys (dispatch) | test_app dispatch_key_opt_in_access_line_says_so |
| K2 default `true` | test_app dispatch_key_opt_in_skips_only_the_app_surface_rule |
| K3 the guard ignores the option | test_app dispatch_key_opt_in_skips_only_the_app_surface_rule |
| K4 the sign-in write refusal removed | test_server dispatch_key_opt_in_real_routes |
| K5 the `internal(key)` marker dropped | test_app dispatch_key_opt_in_access_line_says_so |

### Item 33: a critical feature that fails stops the server from serving (2026-12-09, security)
**Every feature library must be rebuilt**: `Feature` gains two fields at the end of the struct (additive; with
default member initializers, so existing designated initializers still compile under -Werror):
- `bool critical = false;`
- `std::span<const std::string_view> needs = {};`: features this one cannot work without (see "Leaving a package
  out" below).

**When a critical feature fails**, the server still starts, so the owner can see why, but it is in a refusing state
(`ServicesImpl::degraded()`, set once, never cleared). A failure is any of: its policy rows, schema steps or install
returning an error, throwing a `std::exception`, throwing anything else (`catch (...)`), or its startup hook doing
any of those. In that state:
- **Every request** goes to the refusal in the router's outer middleware, before the guard, so no handler, gate or
  route of any feature runs: a plain-text 503 "Astrala could not start a required part: <feature>. See the log."
  (`Cache-Control: no-store`, `nosniff`). That covers every API, `/v1`, `/ollama`, MCP, published pages, the UI,
  static files and unknown paths. A websocket upgrade is refused there too; the HTTP layer then answers the upgrade
  with its usual 403 (uvicorn's answer for an upgrade no route accepted), and no handler runs.
- **Only these pass:** `/healthz` and `/readyz` answer 503 `{"ok": false, "error": "<the message>"}` (unhealthy, not
  ready), and in local mode `GET /api/status` is served normally so the owner sees `features.errors` (local mode
  has only the owner). In server mode `/api/status` is refused like the rest; the reason is in the log.
- **In-process `Services::dispatch`** answers 503 with the same message before doing anything.
- **Nothing in the background starts.** A failure at install: `Application::startup()` logs the reason and runs no
  startup hook at all (no runs, schedules, triggers or LAN server), no retention job and no model preload. A
  failure at startup: every run is stopped, the startup hooks that already ran are undone by calling those
  features' shutdown hooks in reverse order, the background jobs stop, and `ready` stays false.
  `Application::shutdown()` then calls no shutdown hook a second time.
- **No route of the failed feature is reachable**: an install failure rolls its routes back (as before), and every
  request is refused anyway.
- **Logged at error level** (`astrala.features`) when the failure happens and then for refused requests, rate-limited
  to one line per 10 seconds, carrying the count since the last line: `refused N request(s): Astrala could not
  start a required part: <feature>. See the log.`
- **A crash** (SIGSEGV etc.) in a hook ends the process through the item 29 crash reporter, which names the hook and
  the feature and re-raises the signal, so nothing is ever served. Test: `critical_feature_crash_never_serves`.

A **non-critical** feature that fails behaves exactly as before: named in `features.errors`, its routes rolled back,
the server serving.

**The core's own decisions** (`core_critical()` in app.cpp; they apply whatever the package's flag says):
- `auth` is critical **in server mode**. Without it the core's sign-in stand-in (`LocalOnlyAuth`) answers. In server
  mode the stand-in refuses everyone (no principal), which fails closed for signed-in routes but leaves public routes
  served while the owner is told nothing: wrong for a shared server. In local mode the stand-in is the Python
  owner-only behaviour and every API key is refused (closed), so `auth` is not core-critical there.
- `license` is critical **always**. It installs the request gate (licence limits, the app lock's 403/303), the
  before-start and before-seat checks; if it failed, all of them would be open.
- These apply only when the feature is **in the build**. A build without `auth` or `license` is a build choice and
  never trips this (in server mode without `auth`, the stand-in already refuses everyone).

**Leaving a package out.** A build without a package is not a failure. A feature that cannot work without another
lists it in `needs`. When a listed feature is not in the build, the dependent is not installed: it appears in
`features.errors` as `install: needs feature "x", which is not in this build`, and it never trips the refusal, even
when critical. A need that **is** in the build but failed is not excused: the dependent's own install decides.
test_server `leaving_out_a_package_never_trips_a_critical_feature` marks **every** linked feature critical and, in
local and server mode, starts the server once with all of them and once with each one left out. It requires
`/healthz` 200 with all of them. For each feature left out, it prints any feature that then fails, sets exactly
that need, and requires the server to serve. In the largest build (build-wp01-all) it prints one, in both modes:
`authx needs auth` ("install: authx needs the sign-in package (feature "auth") in this build"). With that need
declared, the server serves. **feat_authx should set `needs = {"auth"}`** (with `critical = true`): authx then is
simply not installed in a build without auth, instead of failing. In build-wp01-full (every library, item 35) the same test also printed:
`mcpx needs mcp`, `lanserve needs publish`, `knowledgex needs knowledge` (server mode), `localmodels needs presets`
(server mode) and `actions needs agent` (server mode, at startup). Each passes once the need is declared. They
matter only once those features are marked critical.

**Packages that should set `critical = true`** (for the coordinator to forward; I did not edit them):

| Package / feature | Why |
|-------------------|-----|
| feat_studiotest `rules` | provides the agent `RunGuard` (with `studiotest`, whichever installs first) and `PermissionRules` |
| feat_studiotest `studiotest` | the guardrails run guard on every channel |
| feat_auth `auth` | sign-in (the core already treats it as critical in server mode; marking it makes local mode critical too, which the owner may prefer) |
| feat_authx `authx` | single sign-on and TOTP; a failed authx must not leave SSO-only accounts in an undefined state. Also `needs = {"auth"}` (found by the leave-one-out test) |
| feat_appmgmt `license` | the request gate (licence, app lock), before-start, before-seat (already core-critical) |
| feat_appmgmt `appx` | provides the `AppLock`. `license` looks it up at install, and without it the app lock is silently absent from the gate. Do **not** solve this with `license.needs = {"appx"}`: a build without appx would then skip the licence gate entirely |
| feat_publish `lanserve` | provides `LanGate` (the LAN listener's Host check). Without it every LAN request gets 403, which is closed, so this one is optional |
| feat_dataops `dataops` | provides the log/audit `Redactor`; without it secrets in query strings reach the log (suggested) |

Not critical: everything else (chats, providers, media, models, tools, knowledge, flows, ...). Their failure
removes a function and does not open a gate. If any package registers a guard, request or response gate, or a
before-start, before-seat or before-run check that is not in the table, it should set `critical` too. Today, by
grep, only the ones above do.

Tests (test_app): `critical_feature_failing_refuses_every_route` covers a critical feature failing in install (an
error), in install (`throw 7`, not a std::exception), in startup (an error) and in startup (`throw 42`), each in
local and server mode. It probes every route class (API, `/v1/chat/completions`, `POST`/`GET /mcp`, a published
page `/a/{slug}`, a websocket upgrade, `/`, the failed feature's own route, a core route, static files, unknown
paths), plus `/healthz`, `/readyz`, `/api/status` (local 200 with `features.errors`, server 503) and dispatch. No
handler ran, no later feature started, an earlier feature's startup was undone exactly once.
`critical_refusals_are_logged_rate_limited`, `non_critical_failure_keeps_serving`,
`critical_feature_needing_an_unbuilt_package_is_skipped_not_fatal`, `critical_feature_crash_never_serves`
(posix_spawn child; dies by signal, never prints SERVING), `core_critical_choices`. test_server:
`leaving_out_a_package_never_trips_a_critical_feature`.

Mutation check (all caught):

| Mutation | Caught by |
|----------|-----------|
| C1 the pipeline refusal removed | critical_feature_failing_refuses_every_route (116 failed checks) |
| C2 the dispatch refusal removed | critical_feature_failing_refuses_every_route |
| C3 an install failure not marked | critical_feature_failing_refuses_every_route |
| C4 a startup failure not marked | critical_feature_failing_refuses_every_route |
| C5 startup hooks run while degraded | critical_feature_failing_refuses_every_route |
| C6a / C6b the core's `license` / `auth` (server) choice dropped | core_critical_choices |
| C7 the refusal log not rate-limited | critical_refusals_are_logged_rate_limited |
| C8 `/api/status` passes in server mode | critical_feature_failing_refuses_every_route |
| C9 `/healthz` stays healthy | critical_feature_failing_refuses_every_route |
| C10 the `needs` check removed | critical_feature_needing_an_unbuilt_package_is_skipped_not_fatal |
| C11 already-started features not shut down | critical_feature_failing_refuses_every_route |

### Item 32: in-process route calls (`Services::dispatch`) and `Services::feature_loaded` (2026-12-09, security)
This is a second way into every route, so it is an auth surface. It unblocks cpp/docs/status/selftools.md
"Requests" 1 and 2.

**Signatures** (include/astrala/app/services.hpp; additive, non-pure virtuals with fail-closed defaults):
```cpp
inline constexpr int kDispatchMaxDepth = 2;
struct DispatchOptions { std::chrono::milliseconds time_limit{std::chrono::seconds(60)};
                         std::uint64_t max_reply_bytes = 8ULL * 1024 * 1024; };
struct DispatchReply { int status = 0; std::string content_type;
                       std::vector<std::pair<std::string, std::string>> headers; std::string body;
                       Json json() const; };   // body as JSON, or as a JSON string (Python _resp_json)
Result<DispatchReply> Services::dispatch(const Principal& as, std::string_view method, std::string_view path,
                                         const Json& query = Json::object(), const Json& body = Json(),
                                         DispatchOptions options = {});
bool Services::feature_loaded(std::string_view name) const;   // installed and its install hook succeeded
// AuthService (new virtual; the default refuses with 503):
Result<std::optional<Principal>> AuthService::refresh(const Principal& principal);
// pipeline.hpp: RequestFlags::internal (true for an in-process call)
```
For the selftools seam (`feat_selftools::RouteCaller::call(principal, method, path, body, query)`):
`svc.dispatch(principal, method, path, query, body)`.
- An error result maps to a `RouteFailure` with the error's status and message.
- A reply maps by status: 2xx gives `reply.json()`; any other status gives `RouteFailure{status, reply.json()["detail"]}`,
  with `no_route` set for 404 and 405.

**How it works.** `dispatch` builds an `http::Request` with `http::Request::synthetic`, so the target is parsed and
normalised by the same code as a request from a socket. It puts an `InternalCall` (the re-checked principal and the
depth) in the request's context slot and calls `Router::handle`, so the same middleware chain, guard, router and
handler run. A request read from a socket always starts with an empty context slot, so no header, cookie or query
can mark a request internal. The only entry is a C++ call with a `Principal` object a package already holds.

The guard (pipeline.cpp) checks `internal_call_of(r)` and changes only these steps:

| Step | For an in-process call | Why |
|------|------------------------|-----|
| 3 Host header | skipped | Guards against DNS rebinding: a browser reaching the server under a foreign name. No browser and no network name are involved. |
| 3a HTTPS behind a proxy | skipped | About the transport of a network connection; there is none. |
| 4 Origin / Sec-Fetch-Site | skipped (`cross_origin` and `cross_site` false) | Stops a foreign web page from riding on the browser's cookies; there is no page. |
| 5 `--token` shared token | skipped; `token_mode` is as the server's, `token_ok` = true | The token admits a network connection to a local server opened to the network. The in-process caller already holds a principal that came through that door. |
| 6 authenticate | the principal from dispatch, re-checked (below) | |
| 8 CSRF token | skipped | Proves a write comes from the app's own page holding the session's token; there is no page. Handlers that check CSRF themselves (feat_auth `routes::require`) still refuse writes, exactly as Python's handlers do under `call_route`. |
| 7 "API keys work on /v1 and /ollama only" (`key_may_use_app`) | applied; skipped **only** with `DispatchOptions::key_may_use_app_routes` and an API-key principal (item 34) | Python's `call_route` runs a management tool's handler directly, so this HTTP rule never applied to the management tools; selftools applies their own key rules first. Everything else (re-check, role policy, licence, lock, caps, handler checks with `via` api_key) stays, and dispatch refuses such a key's writes to `auth`/`authx` routes. |

Everything else is the same code for both kinds of request:
- the static-index redirect;
- the item 31 rule, now also in the guard: a run principal may only GET, on every route, public ones included;
- API-key app rules (`key_may_use_app`) and the role policy (`required_role` + `allowed`);
- the licence request gate and the response gate (lock);
- the body caps: an in-process call gets the configured cap, since its principal was just re-checked, which is what a
  credential "checking out" proves; a route's own smaller cap still binds;
- router matching on the one normalised path (`guard_and_router_decide_on_one_path` now also dispatches every shape);
- the handler, error rendering and response headers;
- the access line. It is marked `internal - "GET /path?query HTTP/1.1" 200 OK` where the client address would be, and
  passes through the same redactor. As for every access line, it is written in server mode only.

**Refused before running** (an error result, never a reply):

| Case | Code / status |
|------|---------------|
| No principal (empty id) | unauthorized / 401 |
| Method other than GET HEAD POST PUT PATCH DELETE | invalid / 405 |
| Web-key principal (no account to re-check) | forbidden / 403 |
| Account no longer valid (`AuthService::refresh` says nullopt) | forbidden / 403 "This account is no longer active." |
| Depth over `kDispatchMaxDepth` (a dispatch from a dispatched handler is depth 2; a third level is refused) | loop / 508 |
| Path not plain printable ASCII starting with '/', or holding '?', '#', space or controls, or over 2048 bytes | invalid / 400 |
| Query that is not an object of scalars (null values left out; bools as Python's "True" / "False") | invalid / 400 |
| Upload route (`streaming_body`); streaming route (`RouteOptions::stream`), decided on the path the router will match; a stream or upgrade (websocket) reply | unsupported / 400 |
| Reply over `max_reply_bytes` (a file reply is read up to the cap) | reply_too_large / 413 |
| Over `time_limit` | timeout / 504 |
| Server stopping | unavailable / 503 |

The time limit only bounds the caller's wait. Each call runs on its own worker thread (`std::jthread`); nothing
interrupts a handler, so on timeout it finishes on its worker. `Application::shutdown` calls `stop_dispatch()`
(refuse new calls, join the workers) before the runs, background tasks, router and Services go.

**Re-check at call time** (`AuthService::refresh`, implemented in feat_auth's `AuthCore`):
- The account must exist and not be disabled. The CURRENT role is used, so a principal claiming more than the store
  says gets the store's role.
- A session principal's session must still be live (not revoked, not expired, not idle).
- A key principal's key must still exist, be enabled, be unexpired and belong to the account; its scope comes from
  the stored key.
- A run principal needs a valid account only: a run outlives the browser session that started it.
- Web-key and `local` principals are refused in server mode.
- In local mode, only the owner passes (local, run or api_key).
- The core's stand-in auth passes only the local owner in local mode, and nobody in server mode.

**Differences from Python's `call_route`, all stricter:**
- Python applies only the role row (in server mode) and its own copy of the key rules. C++ runs the whole guard:
  licence and lock gates, body caps, key rules, item 31.
- Python has no depth or time limit, and no re-check of a stored principal.
- Python's `call_route` refuses paths with `.`, `..`, `%2f`, `?` or `#` segments itself. C++ refuses `?`, `#` and
  non-printable characters, then normalises like an HTTP request, so `..` and encoded shapes resolve exactly as they
  would over HTTP. The test compares every shape with the HTTP answer.

**Tests:**
- test_app: `dispatch_role_table` (user / builder / admin / key / run / admin-run / disabled / anonymous / web key, over
  user, builder, admin and public routes, GET and POST, and an unknown path), `dispatch_path_shapes_decide_on_one_path`
  (16 shapes, dispatch = HTTP for user and admin, one-path traces), `guard_and_router_decide_on_one_path` (now
  dispatches each shape too), `dispatch_recursion_is_bounded`, `dispatch_refuses_streams_uploads_and_limits` (upload,
  stream, route cap 413, general cap 200 / 413, reply cap, time limit, licence 402, lock 303),
  `dispatch_internal_marker_is_unreachable_from_the_network`, `dispatch_access_line_is_marked_internal` (no query
  secret in the line), `dispatch_concurrent` (8 threads x 25 calls; run under TSan), and
  `feature_loaded_names_installed_features`.
- test_server: `dispatch_real_routes_role_table`, real routes with the real AuthCore:
  - `/api/me`, `/api/status`, `/api/me/settings`, `/api/admin/users`, `PUT /api/settings`, `/api/admin/security`,
    `/auth/logout-all`;
  - callers: user, builder, admin, key, run started by an admin, a stale principal claiming admin, a disabled admin.
- test_feat_auth: `refresh_rechecks_the_account_as_the_session_path_does`, `refresh_session_expiry`,
  `refresh_local_mode_owner_only`.

**Mutation check** (each check removed in turn, rebuilt, its test run; the originals restored and rebuilt):

| Check removed | Test that fails |
|---|---|
| M1 anonymous refused | dispatch_role_table (7 checks) |
| M2 web key refused | dispatch_role_table (7) |
| M3 depth limit | dispatch_recursion_is_bounded (4) |
| M4 path shape | dispatch_path_shapes_decide_on_one_path (3) |
| M5 query shape (parser made to ignore non-scalars) | dispatch_role_table (2) |
| M6 account re-check (refresh) | dispatch_role_table (7) |
| M7 upload refused | dispatch_refuses_streams_uploads_and_limits |
| M8 stream refused | dispatch_refuses_streams_uploads_and_limits |
| M9 time limit | dispatch_refuses_streams_uploads_and_limits |
| M10 reply cap | dispatch_refuses_streams_uploads_and_limits |
| M11 run may only GET (guard) | dispatch_role_table (4) |
| M12 internal body cap | dispatch_refuses_streams_uploads_and_limits |
| M13 access line marked internal | dispatch_access_line_is_marked_internal (2) |
| M14 handler sees `internal` | dispatch_internal_marker_is_unreachable_from_the_network |
| M15 feature_loaded | feature_loaded_names_installed_features |
| M16 guard uses the dispatch principal | dispatch_role_table (38) |
| M17 CSRF skipped for internal calls (real AuthCore) | test_server dispatch_real_routes_role_table |

Not covered by a mutation: the file-reply path (no file route in the tests), the core stand-in's `refresh`
(local-mode only), and stop_dispatch at shutdown (exercised by every TestApp teardown, not asserted).
TSan: dispatch_concurrent, dispatch_recursion_is_bounded, dispatch_refuses_streams_uploads_and_limits and
dispatch_role_table run clean in build-wp01-tsan.

TestApp change: in server mode, the stand-in auth is no longer added when the feature list holds the real "auth"
feature and no principal is forced; otherwise the two AuthService providers collide.

### Item 31: `Via::run` for background runs (2026-12-09, security)
`app::Via::run` (value 4, after `web_key`, so stored integers stay valid; text "run" through `app::via_name`, an
inline function in principal.hpp, and feat_auth's `via_text`). A run's principal is built in-process only
(feat_runs). Python's `via` values are local, session, api_key, run and trigger (actions.py). This item adds `run` only.

| # | Site | Python for via="run" | C++ decision for `Via::run` | Test |
|---|------|----------------------|-----------------------------|------|
| 1 | src/app/pipeline.cpp key gate `principal->via == Via::api_key` | not "api_key": no gate | unchanged: the gate is for keys; a run never reaches HTTP (see 2) | `via_run_never_comes_from_a_request` |
| 2 | src/app/pipeline.cpp after authenticate (NEW) `principal->via == Via::run` | n/a (Python's authenticate never returns "run") | an authenticator that returns a run principal is a bug there: the principal is dropped and logged, so the request runs anonymous (401 / sign-in redirect where a role is needed) | `pipeline_drops_a_run_principal_from_a_request` |
| 3 | src/app/services.cpp stand-in `/api/me` text | "run" | `via_name(p.via)` = "run". The old ternary fell through to "web_key" | `via_run_text_and_value` |
| 4 | feat_auth service.cpp `via_text` (`/api/me` "via") | "run" | case added: "run" | `via_run_site_decisions` |
| 5 | feat_auth service.cpp `csrf_of`: `via != session` → "" | csrf None | unchanged: no session, no token | `via_run_site_decisions` |
| 6 | feat_auth service.cpp `check_csrf_parts` (NEW) `via == Via::run` → 403 | `via != "session"`: exempt | **stricter than Python, on purpose**: a session without its token is refused, and a run has no token, so exempting it would make it more privileged than a session. Every unsafe-method request with a run principal gets 403 "CSRF token missing or invalid.". This covers settings writes and every other state change through the pipeline or `require()`. GET/HEAD/OPTIONS pass. API keys and the local owner stay exempt, as in Python | `via_run_site_decisions` |
| 7 | feat_auth service.cpp `describe`: csrf only for session | csrf null | unchanged: null | `via_run_site_decisions` |
| 8 | feat_auth routes.cpp `require(session=true)`: `via != session` → 403 session_required | refused | unchanged: refused. Covers logout-all, `PUT /api/me/password`, all `/api/admin/users*` routes, and authx's TOTP enable/disable | `via_run_site_decisions` (each route 403) |
| 9 | feat_auth routes.cpp `reauthenticate` (NEW) `via != session && via != local` → 403 session_required | no via check (every caller first requires a session) | refused. Re-authentication confirms a person; a run, or a key on a single-sign-on account with no password, would otherwise pass with nothing entered. No change for current callers, which all require a session first | `via_run_site_decisions` |
| 10 | feat_auth routes.cpp `logout` (NEW) `p->via == Via::run` → 403 session_required | not session: nothing revoked, `{"ok": true}` | refused. Sign-out is session-only; Python's answer is a harmless no-op, the C++ answer is an explicit refusal | `via_run_site_decisions` |
| 11 | feat_auth `authenticate()` (cookie, Bearer `ak_`, X-Api-Key, local owner) | never "run" | never `Via::run`: only session, api_key and local are produced | `via_run_never_comes_from_a_request`: 11 header/cookie sets × 2 queries (`via=run`, `run=1`, `token=run`, forged `Authorization: Run`, `X-Via`, an `astrala_session=run` cookie) |

Read-only for a run, as for a session: `/api/me`, `/api/me/settings` (GET).

Lines in other packages that must change (not edited here):
- src/feat_runs/manager.hpp:84: `kRunVia = app::Via::session` → `app::Via::run`.
- src/feat_agent/loop.cpp:237: `via >= 0 && via <= 3` → `<= 4`. Otherwise a run principal saved by the agent loop comes back as `session`.
- src/feat_selftools/policy.cpp:440: add `|| p->via == app::Via::run` (Python `selftools.in_app_block`: `via in ("api_key", "run")`).
- src/feat_selftools/register.cpp:48 (`via != local && via != session` → 403) and src/feat_apicompat/routes_admin.cpp:36 `owner_ok` already refuse `run`.
- src/feat_devtools/routes.cpp:144 refuses api_key and web_key; add `run` if a run must not use it, as for keys.
- src/feat_apicompat/gate.cpp:191 and src/feat_mcp/endpoint.cpp:82: CSRF only for session, so a run would be exempt there. A run never reaches HTTP (row 2), so this is safe, but the same refusal as row 6 would be consistent.
- Not in this item: Python's actions use via="trigger", while C++ feat_actions/state.cpp:277 uses `Via::session`.

Comparisons this item adds (the runs scan test `runs_principal_via_is_not_branched_on` will list them):
- src/app/pipeline.cpp: `if (principal && principal->via == Via::run) {`
- src/app/services.cpp: `{"via", std::string(via_name(p.via))},` (replaces the allowed `{"via", p.via == Via::local ...` line)
- src/feat_auth/service.cpp: `if (principal.via == app::Via::run) return fail("forbidden", "CSRF token missing or invalid.", 403);`
- src/feat_auth/routes.cpp: `if (p.via != app::Via::session && p.via != app::Via::local)` (reauthenticate)
- src/feat_auth/routes.cpp: `if (p != nullptr && p->via == app::Via::run)` (logout)

### Item 30: NDJSON streams, SSE ids and Last-Event-ID (2026-12-09)
All additive; a StreamReply built as before writes exactly the same bytes and headers.
- `StreamReply::content_type` (default empty = `text/event-stream; charset=utf-8`, as before). Set, e.g. to
  `application/x-ndjson`, the reply is the same stream (the same bounded event queue and back-pressure,
  client-gone detection that stops the run, stop on shutdown) under that type, never gzip-compressed, with
  `Cache-Control: no-cache` and `X-Accel-Buffering: no`. `idle_ping` is ignored on an NDJSON stream (an SSE
  comment is not valid NDJSON).
- `stream_bytes_event(bytes)` (events.hpp): with `raw = true`, written exactly as given: no prefix, no frame
  end. **The caller owns the framing.** On an `application/x-ndjson` stream each chunk must be one whole line
  (`ndjson_line_ok`: ends with exactly one LF, no other LF). Every build but Release checks this and aborts with
  "astrala: an NDJSON chunk must be exactly one line ending in one LF (stream_bytes_event)". A plain `assert`
  would never fire: the default build type, RelWithDebInfo, defines NDEBUG. The check is switched on by
  `ASTRALA_STREAM_CHECKS` in src/app/CMakeLists.txt.
- `sse_raw_event(data, event_name, id)` / `sse_raw_frame(..., id)`: a non-empty id writes `id: <id>` as the first
  line of the frame, as Python's runs stream does (`id: {seq}\ndata: ...`). Like the event name, the id keeps only
  what comes before the first CR, LF or NUL (a browser ignores an id holding NUL), so caller text cannot end the
  frame, add a field or forge an event through it.
- `last_event_id(ctx)`: the request's `Last-Event-ID` when it is non-empty ASCII digits (Python's
  `hdr.isdigit()`; past int64 it is held at the int64 maximum, where Python's int is unbounded; Python's
  `isdigit` also accepts non-ASCII digits and then fails in `int()`, which C++ treats as "not digits").
  `resume_after(ctx, after)` is runs.py's start: the header when it is digits, else `max(after, 0)`.
- Tests (test_app):
  - `raw_sse_id_field_and_forgery`;
  - `raw_sse_stream_with_ids` (a full stream, then resumed with `Last-Event-ID: 2`);
  - `last_event_id_as_python` (digits, 0, absent, negative `after`, `abc`, `-1`, `+5`, `5x`, overflow);
  - `ndjson_stream_written_verbatim` (exact bytes, content type, no-cache, not compressed, no ping, the run's own
    events not written);
  - `ndjson_stream_stops_when_the_client_goes` (the producer is held back while the client does not read; closing
    the socket stops the run);
  - `ndjson_merged_line_asserts_in_debug` (a spawned copy of the test binary aborts with the message).

### Item 29: a feature hook can no longer crash the server anonymously (2026-12-09)
Reported: a server with feat_audio3d, feat_workspace and feat_publish added to auth, authx, localmodels, providers,
chats, helpers, knowledge and agent died with SIGSEGV in `Application::startup()` (fault address 0x10).
Reproduction in a clean folder (cpp/build-wp01-crash, ASan, `-j2`, exactly that list; features agent, audio3d,
auth, authx, chats, helpers, knowledge, localmodels, providers, publish, workspace = 20 Feature entries): no crash.
The binary started 3 of 3 times on a fresh data folder (local mode, and twice more in server mode), and
`test_server` (below) started every combination without a crash or sanitizer report. The fault is not in that
package list. The likely cause is objects compiled against an older `Feature` struct (feature.hpp gained
`streaming_body` / `too_large_message` in item 20): a feature library built before that change read `startup` at
the wrong offset. Another cause seen during the reproduction: feat_agent was being edited while it was built (its
`make_run_bridge` was declared in register.cpp before loop.cpp defined it). Rebuild feature libraries after any
change to include/astrala/app/*.hpp.
What changed so the class of bug is named, and cannot hide:
- install / startup / shutdown / maintenance hooks: anything thrown (not only `std::exception`) is caught; the
  feature is named in the log and in `/api/status` `features.errors` ("startup: unknown exception"), and the server
  keeps serving, as Python's `_each` does.
- `app::install_crash_reporter()` (pipeline.hpp; astrala-server's main calls it first; idempotent): while a feature
  hook runs, a SIGSEGV / SIGBUS / SIGILL / SIGFPE writes
  `astrala-server crashed in the startup hook of feature "<name>" (signal N). ...` to stderr (async-signal-safe
  writes only), then the previous handler runs (a sanitizer's report, or the default core dump).
- `test_server` (tests/server/features_test.cpp, built next to astrala-server from the same generated feature
  table, registered with ctest as `server`): starts the app with each linked feature left out in turn, and with
  each feature alone in local and server mode, and probes /healthz, /readyz and /api/status. A missing optional
  package may give a named install error (authx without auth, localmodels without presets, lanserve without
  publish, knowledgex without knowledge), never a crash.
- test_app: `startup_hook_throwing_anything_is_named_and_server_keeps_running`,
  `startup_hook_crash_names_the_feature` (a hook that dereferences a service nobody provided, run in a spawned copy
  of the test binary, must print the feature's name).

### One path string for the guard and the router (2026-12-09)
- The http server builds `Request::path()` once, in src/http/server.cpp via `http::normalize_path_flagged`
  (src/http/parser.cpp): each segment is percent-decoded first, then `.` and `..` (including `%2e`, `.%2e`, `%2E%2E`)
  and empty segments (`//`) are resolved; a trailing slash is kept; a decoded `/` or `\` is kept escaped and flags
  the request (never routed); NUL / control characters, invalid UTF-8 and a `..` above the root are a 400.
- The guard (src/app/pipeline.cpp) copies `r.path()` once and uses that copy for every check, including
  `policy().required_role(method, path)`; the router (src/http/router.cpp) matches `request.path()`, the same
  string. So no request is judged as one path and routed as another, and a `{param}` can never be `.` or `..` (the
  normaliser removes such segments before matching).
- Pinned by `guard_and_router_decide_on_one_path` (pipeline_test.cpp, real feat_chats and feat_dataops routes when
  built, stand-ins with feat_auth's admin route templates because the real feat_auth would replace the test
  sign-in): a test-only trace (`set_guard_trace`, internal.hpp) records the policy string, the role applied, the
  route that ran, the router's string and the bound parameters. Asserted for every shape and caller: policy string ==
  router string, the role applied equals the policy row of the string routed, no parameter is `.` or `..`.
- Status codes through the real binaries (server mode, cpp/build-wp01-all vs the Python server, scratch data, raw
  sockets; probe .test-data/cpp-core/py/probe/path_shapes.py), anonymous / user / admin:

| shape | C++ | Python |
|---|---|---|
| `/api/chats/..` | 401 / 403 / 404 | 401 / 404 / 404 |
| `/api/chats/../admin/users` | 401 / 403 / 200 | 401 / 404 / 404 |
| `/api/pub/../admin/users` | 401 / 403 / 200 | 405 / 405 / 405 |
| `/api/admin/users/../../pub/x` | 404 / 404 / 404 | 401 / 403 / 404 |
| `/api/pub/x/../../admin/users` | 401 / 403 / 200 | 405 / 405 / 405 |
| `/api/chats/%2e%2e/admin/users` | 401 / 403 / 200 | 401 / 404 / 404 |
| `/api/chats/.%2e/admin/users` | 401 / 403 / 200 | 401 / 404 / 404 |
| `/api//admin/users` | 401 / 403 / 200 | 401 / 403 / 404 |
| `/api/admin/users/` | 401 / 403 / 307 | 401 / 403 / 307 |
| `/api/admin/./users` | 401 / 403 / 200 | 401 / 403 / 404 |
| `//api/admin/users` | 401 / 403 / 200 | 401 / 403 / 404 |
| `/api/admin/users;x=1` | 401 / 403 / 404 | 401 / 403 / 404 |
| `/API/admin/users` | 401 / 403 / 404 | 401 / 403 / 404 |
| `/api/admin/users%00` | 400 / 400 / 400 | 401 / 403 / 404 |
| `/api/admin%2fusers` | 401 / 403 / 404 | 401 / 403 / 200 |
| `/api/admin/users/.` | 401 / 403 / 307 | 401 / 403 / 405 |
| `/api/admin/users/%2e` | 401 / 403 / 307 | 401 / 403 / 405 |
| `/api/admin/users/%2e%2e` | 401 / 403 / 404 | 401 / 403 / 405 |
| `/api/pub/./info` | 404 / 404 / 404 | 405 / 405 / 405 |
| `/api/pub/%2e/info` | 404 / 404 / 404 | 405 / 405 / 405 |
| `/api/chats/%2E` | 401 / 307 / 307 | 401 / 404 / 404 |
| `/api/dataops/backups/..%2Fconfig.json` | 401 / 403 / 404 | 401 / 403 / 404 |

  Every difference comes from one rule: C++ normalises first, then guards and routes the normalised string; Python
  guards and routes the raw decoded path, which with dot segments matches no route (404/405). No shape reaches a
  handler under a more permissive row than its own in either server; where the C++ admin gets 200
  (`/api/chats/../admin/users` and similar) it reached `/api/admin/users` under that route's own admin row.

### Deliberate differences from Python (accepted by the lead)
- Restart under `ASTRALA_PARENT_PID` is not refused (Python has no such refusal; it re-execs in place).
- A path with an encoded separator (`%2F`, `%5C`) is never served: an admin gets 404 where Starlette would route the
  decoded path; anonymous / user get Python's 401 / 403 from the guard.
- `/api/pub/..%2fadmin/users` gets 404 (Python 405 from the /api/pub route).
- Dot segments (also percent-encoded) and empty segments are resolved before the guard and the router, so both
  decide on the normalised path; Python decides both on the raw decoded path. Status differences are in the table
  under "One path string for the guard and the router" (e.g. an admin's `/api/chats/../admin/users` is 200 in C++,
  404 in Python; a user's `/api/chats/..` is 403 in C++, 404 in Python).
- `%00` (and other control characters) in the path is a 400 from the http parser; Python guards it (401/403/404).
- `/api/admin%2fusers` as an admin: 404 in C++ (flagged, never routed), 200 in Python (Starlette routes the decoded
  path).

### Python suites against the binary (feat_auth + feat_dataops build)
`ASTRALA_SERVER_BIN=cpp/build-wp01/src/server/astrala-server .venv/bin/python -m pytest tests/security/test_server_mode.py tests/security/test_https_sessions.py tests/integration/test_tls.py -q -p no:cacheprovider`
(private harness copy in .test-data/cpp-core/py): **18 passed, 9 failed**. test_https_sessions 7/7, test_tls 8/8,
test_server_mode 3/12. Every failure is a route of a package not yet landed: `/api/apikeys` (apicompat:
api_key_cannot_drive, large_body_cap, published_agent_stops, model_restricted, unpublished, shared_agent_limits),
`/v1/chat/completions` (WP-10: anonymous_large_body's chunked case; Python's handler reads the body and answers 413),
`/api/agents/import` (agents: builder_import), `/api/models` (models: server_locations). The two body-cap tests pass
every check up to those routes.

### Largest server that links (2026-12-09)
`ASTRALA_ONLY="base;http;db;crypto;proc;netclient;textlib;tls;platform;docs;media;ws;license;app;server;feat_auth;feat_authx;feat_chats;feat_dataops;feat_appmgmt;feat_providers;feat_helpers"`
(features: appmgmt, auth, authx, chats, dataops, helpers, providers; built-in TLS), built in cpp/build-wp01-all:
zero warnings, ctest 26/26 passed. The three Python files of item 7 against it: 18 passed, 9 failed, all in
test_server_mode and all on routes of packages not in the build: `/api/apikeys` and `/v1/*` (apicompat; without it
`/api/apikeys` falls to the fail-closed admin default, so a user gets 403 and an admin 404), `/api/agents`,
`/api/publish`, `/api/chat` (agents, publish).

### Test counts (2026-12-09)
After item 35: test_app 87 / 0, test_server 7 / 0, test_feat_auth 101 / 0 (build-wp01); in build-wp01-full (every
library, my own folder) test_server 7 / 0 and test_feat_publish 42 / 0; tests/security/test_round5_web.py against
build-wp01-full's binary 34 passed / 0 failed. After items 33 and 34: test_app 84 / 0, test_server 5 / 0, test_feat_auth 101 / 0 (build-wp01, default only);
build-wp01-all ctest 28 / 28 passed. ASan, Release and TSan were not rerun for items 33/34. Before them:
test_app 76 / 0 failed, test_feat_auth 101 / 0, test_server 3 / 0, test_feat_dataops 20 / 0 in default, ASan, Release and TSan
(ASTRALA_ONLY with feat_auth, docs, feat_dataops), zero warnings; test_feat_authx 63 / 0 (its OIDC NOTE is gone).
Not exercised end to end: the restart re-exec (no route calls `request_restart()` until feat_appmgmt's
`POST /api/engines/restart` uses it); only the no-handler refusal is tested.
