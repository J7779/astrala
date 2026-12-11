# WP-02 auth (astrala_feat_auth): status

Status: DONE. Feature "auth" (order 10) builds green with zero warnings in debug, ASan+UBSan, Release and TSan, and
links into `astrala-server` (the configure prints `astrala-server features: auth`).

Build (own folders, -j4):
- library and tests: `cmake -S cpp -B cpp/build-feat_auth -DASTRALA_ONLY="base;crypto;db;http;textlib;feat_auth"`
  (`-asan` adds `-DASTRALA_SANITIZE=ON`, `-rel` adds `-DCMAKE_BUILD_TYPE=Release`, `-tsan` adds `-DASTRALA_SANITIZE_THREAD=ON`)
- server: `cmake -S cpp -B cpp/build-feat_auth-srv -DASTRALA_ONLY="base;http;db;crypto;proc;netclient;textlib;tls;app;server;feat_auth"`

## Files
- `cpp/include/astrala/feat_auth/auth.hpp`: constants, `AuthError`, free helpers (safe_next, idle header rule, hash_token,
  rate_bucket, normalize_email, clean_name, public_sso_code, loggable, login notices/errors), schema, `RateLimiter`,
  `Sessions`, `Users`, `AuthCore` (the `app::AuthService`).
- `cpp/src/feat_auth/`: util.cpp, schema.sql.inc (schema.py verbatim), ratelimit.cpp (limiter + sessions), users.cpp,
  service.cpp, pages.{hpp,cpp} (login/error pages through textlib), routes.{hpp,cpp} (helpers shared with WP-18 + the
  14 routes), register.cpp (`astrala_feature_auth()`), CMakeLists.txt.
- `cpp/tests/feat_auth/`: fakes.hpp, units_test.cpp, routes_test.cpp, hostile_test.cpp, concurrency_test.cpp,
  crosscheck_tool.cpp + crosscheck.sh + crosscheck.py (ctest `feat_auth_python_crosscheck`).

## How it plugs in
`install` loads `<root>/astrala/templates` (textlib), creates the `AuthCore` on `services.db()` (the auth schema is
already applied from the feature's schema steps; `create` re-runs it idempotently and ensures the `owner` row),
connects its log to `services.log()` (logger "astrala.auth"), then `svc.provide<app::AuthService>(core)` and
`svc.provide<app::PersonalSettings>(...)` (users.settings, merge=True, for `/api/settings` in server mode), then adds
the routes. Policy: empty span (the rules for these paths are in `access.POLICY`, WP-01's base list).

## Routes served (14)
GET /login, POST /auth/login, POST /auth/logout, POST /auth/logout-all, GET /api/me, PUT /api/me/password,
GET /api/me/settings, PUT /api/me/settings, GET /api/admin/users, POST /api/admin/users,
PUT /api/admin/users/{user_id}, DELETE /api/admin/users/{user_id}, POST /api/admin/users/{user_id}/reset-password,
POST /api/admin/users/{user_id}/logout.
Not here (WP-18, service halves exist in `Users`): invitation pages, registration, TOTP enrolment, `/api/me/keys`,
`/api/apikeys`, `/api/admin/invitations`, single sign-on.

## Refusals kept (all tested)
One answer (401 invalid_credentials, same body, no cookie) for unknown address / wrong password / disabled / SSO-only /
malformed input; dummy scrypt work at the configured cost for unknown accounts (timing); throttling on the address
bucket (reserve-before-check, released on success: ≤ limit checks even with 24 parallel attempts) and on the client
address (max(4 × attempts, 20) failures/window); lockout 429 "locked" with Retry-After; one TOTP code signs in once
(also in parallel), wrong codes count toward lockout; session rotation on sign-in (fixation impossible); only
SHA-256 of tokens stored; `__Host-` names when Secure and the un-prefixed name ignored then; CSRF bound to the
session, constant-time; sign-out everywhere (logout-all, password change keeps only the current session, admin
reset/disable/delete revoke all); disabled accounts lose sessions immediately (even by direct DB update); API keys
never fall back to the cookie; admin routes 401 → CSRF 403 → session_required → forbidden in Python's order; last
admin and owner protection; safe_next on every redirect.

Sessions (new behaviour): 30 min idle / 12 h absolute defaults; `X-Astrala-Idle` ASCII digits (≤ 12 chars) ≥ 60 is
passive (no last_seen update); touch at most every min(60, idle/4) s; `/login?notice=idle` text.

## Verified against Python data, both directions (ctest `feat_auth_python_crosscheck`, scratch `.test-data/cpp-auth/<build>/`)
- Python → C++: data folder made by `server.py --config … --create-admin admin@example.com` (ASTRALA_ADMIN_PASSWORD)
  plus a Python script (session, builder with TOTP secret, API key with limits, a revoked session). C++ verifies the
  admin's production-cost scrypt hash (and rejects a wrong one), reads the session (user, CSRF, ip, user agent) and its
  principal, keeps the revoked one dead, finds the API key with its rpm/models/surfaces, requires and accepts the TOTP
  code from the Python secret.
- C++ → Python: C++ writes an account (production scrypt), session, revoked session, API key with limits, TOTP
  secret, settings, invitation, and changes the owner's password via create_admin. Python's `astrala.auth` accepts all
  of them (check_password, sessions.get, find_api_key, password_login with TOTP, get_settings, get_invitation).
- Pages: login.html (every branch: providers, notice, error, TOTP, registration, hostile email) and error.html
  rendered by textlib are byte-identical to `astrala.web.render`.

## Tests
`test_feat_auth`: 93 tests, 0 failures in debug, ASan+UBSan, Release and TSan (TSan: no reports). Plus
`feat_auth_python_crosscheck` (passes in debug, ASan+UBSan, Release and the server build; the TSan build ran `test_feat_auth` only). Contents: ports of tests/unit/test_sessions.py (all),
test_ratelimit.py (all), test_users.py (this package's parts), the route parts of test_auth_routes.py, the parallel
and helper parts of tests/security/test_auth.py; the EVIL_NEXT list + backslash/scheme-relative/control/encoded/
invalid-UTF-8 variants; hostile cookies, credential headers, CSRF tokens (every prefix, every flipped character),
sign-in JSON/form bodies truncated at every offset, oversized, NULs, BOM, NaN, field-count limit; fixed-seed mutation
loops (3000 sign-in requests, 1500 admin/settings requests, 800 login-page queries); concurrent sessions, limiter,
principal lookup.

## Python HTTP tests against the binary (`ASTRALA_SERVER_BIN=cpp/build-feat_auth-srv/src/server/astrala-server`)
- tests/security/test_https_sessions.py: 7 passed.
- tests/integration/test_tls.py: 8 passed.
- tests/security/test_server_mode.py: 3 passed (static shell/policy, selfcheck route, `--create-admin`), 9 failed,
  none in this package:
  - test_api_key_cannot_drive_the_app_api, test_model_restricted_key_on_every_model_endpoint: `POST /api/apikeys`
    404/403 — key routes are WP-18 (not landed).
  - test_builder_import_cannot_smuggle_sources_or_cwd, test_published_agent_stops_when_owner_is_disabled,
    test_published_agent_is_unpublished_with_its_owner, test_shared_agent_limits_cannot_be_lifted_per_request:
    agents/publishing routes not landed (404 / KeyError 'id').
  - test_server_locations_are_for_administrators: `/api/models` 404 (models package not landed).
  - test_anonymous_large_body_is_refused_before_parsing: `/v1/chat/completions` chunked → 404 instead of 413
    (route not landed; the chunked cap may also need the core to count bytes before routing — core's to confirm).
  - test_large_body_cap_needs_a_real_credential: `/api/chat` with a forged cookie gives 413, Python 401 — the core's
    pipeline applies the body cap before the auth guard (Python's guard answers 401 first). `credential_checks_out`
    correctly refuses the forged cookie. Core's.
- tests/security/test_auth.py (23 passed) and tests/unit/test_auth_routes.py (100 passed) run the Python service
  in-process only (no `ASTRALA_SERVER_BIN` use); their content is ported into `test_feat_auth` instead.
- Not run here: tests/integration/test_isolation.py, tests/ui/test_ui_smoke.py, tests/ui/test_ui_admin.py (need the
  chat/agents/UI packages).

## Deliberate differences from Python
1. A user row whose role is not admin/builder/user authenticates as nobody (Python builds a principal that then fails
   every role check).
2. `credential_checks_out` does not update last_seen for a passive request (Python touches always there).
3. safe_next refuses invalid UTF-8 (Python's str cannot hold it); its length limit counts code points as Python.
4. The origin check of `/auth/login` is the pipeline's (step 4), not repeated in the route.
5. Internal database errors give the plain 500; the rate limiter fails closed on a database error.
6. Python `str.lower/strip/isprintable` for emails and names use CoreFoundation (Unicode-aware); JSON bodies with a BOM
   or NaN are refused (400); `limit`/`offset` parse Python `int()` syntax, ASCII digits only.
7. Pages set their own CSP and, because the pipeline then skips `apply_headers`, also nosniff, Referrer-Policy,
   Permissions-Policy, COOP, X-Frame-Options and HSTS (same values as security.apply_headers).
(The ASCII-only idle header is no longer a difference: astrala/auth/service.py now does the same.)

## Contract change requests
1. `AuthService::on_account_off(fn(account_id))` lacks Python's `deleted` flag (users.py passes `deleted=True` on
   delete): consumers cannot tell disable from delete. `Users::add_account_off(fn(id, deleted))` has it.
2. A `set_auth` slot (filed by the core too); `provide<AuthService>` works meanwhile.
3. Core (not a contract): run the auth guard before the body cap for non-keyed paths (test_large_body_cap…), and apply
   the standard headers even when a response sets its own CSP.
4. Test framework: `CHECK_EQ` binds `const auto&` to its arguments, so `CHECK_EQ(f().member, x)` or
   `CHECK_EQ(*result_returning_call(), x)` reads a dead temporary (ASan stack-use-after-scope). Worth copying values
   in the macro; this package's tests copy explicitly.

## Other notes
- Python sources of astrala/auth changed during the work only in service.py (idle header ASCII rule) — matched.
- Round-6 reviews: nothing open against these files; supply.md notes local mode has no token (core's area).
- Nothing started is left running; no ports left listening; no keychain access; scratch only under .test-data/cpp-auth/
  (the Python harness used its own .test-data/ folders and free ports).

## API keys: one writer of the api_keys table (added 2026-12-09, WP-01 follow-up item 28)
`feat_auth::Users` is the only code that should write `api_keys`. Besides `create_api_key`, `get_api_key`,
`list_api_keys`, `revoke_api_key` and `find_api_key` it now has, as Python's `Users`:
- `update_api_key(user_id, key_id, name, limits)` (users.update_api_key): `name` is `std::optional<Json>` (nullopt =
  unchanged, Python UNSET; cleaned as at creation, falling back to the current name or "API key"); `limits` is the
  object Python's PATCH passes (rpm, tokens_day, models, surfaces; validated exactly as at creation by the same
  `key_limits`: rpm 1–100000, tokens_day 1–10^12, models up to 20 patterns or a comma string, surfaces from
  openai/anthropic/ollama/responses/runs/mcp; null, "", 0, [] clear a limit; unknown keys ignored). The row must be
  `user_id`'s key: otherwise 404 "No such API key." (so a caller can only change its own keys; Python's route
  passes the signed-in principal's id). Python's update changes neither the expiry, the secret nor a "revoked"
  state (revoking is `revoke_api_key`, which deletes the row), so neither does this one.
- `count_api_key_use(key_id, tokens = 0, count_request = true)` (users.count_api_key_use): requests += 1 and tokens +=
  max(tokens, 0); `count_request = false` adds tokens only (feat_apicompat's gate.cpp:275 does that today with its
  own SQL). An unknown key changes nothing and is not an error.
feat_apicompat (routes_admin.cpp:231, gate.cpp:275 and :370) should call these instead of its own UPDATE statements.
Test: `users_update_api_key_and_count_use` (units_test.cpp), ported from
tests/unit/test_apicompat.py::test_key_limits_validation_and_update.

## A run's principal: `Via::run` (added 2026-12-09, WP-01 follow-up item 31)
The table is the same as in core.md "Item 31"; rows 4 to 11 are this package's.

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

## Re-checking a stored principal: `AuthCore::refresh` (added 2026-12-09, WP-01 follow-up item 32)
`Services::dispatch` (core.md "Item 32") calls `AuthService::refresh(principal)` before every in-process call.
AuthCore re-reads the store as the session path does. It returns nullopt (refused) when:
- the account is gone or disabled, or its role is unknown;
- a session principal's session is revoked, expired or idle (`Sessions::idle_s`);
- a key principal's key is missing, disabled, expired or another account's.

Otherwise it returns the principal with the account's CURRENT role, the session hash kept for a session, and the
key scope re-read from the stored key for a key.
- A run principal needs a valid account only (a run outlives the browser session that started it).
- `web_key` and `local` are refused in server mode; in local mode only the owner passes (local, run, api_key).

Tests: `refresh_rechecks_the_account_as_the_session_path_does`, `refresh_session_expiry`,
`refresh_local_mode_owner_only`.

feat_auth's own handlers call `check_csrf` again (`routes::require`), so an in-process write by a session principal
to `/api/me/*`, `/auth/*` or `/api/admin/users*` is refused with 403, exactly as Python's handlers refuse it under
`selftools.call_route`. Reads work.
