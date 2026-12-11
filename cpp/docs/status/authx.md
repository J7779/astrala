# WP-18 auth-extra (`feat_authx`) — status

Feature "authx" (order 11, no own schema: identities/invitations/oidc_states come from feat_auth's schema steps; policy:
the base access table already covers ^/auth/ public, ^/api/me user, ^/api/admin/ admin, ^/api/migrate/ admin).
AuthCore is obtained as `svc.find<app::AuthService>()` + `dynamic_pointer_cast<feat_auth::AuthCore>` (what feat_auth
provides); the OIDC object is provided as `svc.provide<feat_authx::OIDC>`. Storage (invitations, API keys, TOTP
secrets, identities' users) is feat_auth's `Users`; this package adds the routes, the OIDC flow and the imports.

## Routes served (19)
DELETE/GET/POST /api/admin/invitations, DELETE /api/admin/invitations/{invitation_id}, DELETE/GET/POST /api/me/keys,
DELETE /api/me/keys/{key_id}, DELETE/POST /api/me/totp, GET/POST /api/migrate/llama, GET/POST /auth/invite/{token},
GET/POST /auth/oidc/{provider_id}/callback, GET /auth/oidc/{provider_id}/start, GET/POST /auth/register.

## Files
- src/feat_authx/oidc.hpp/.cpp — port of astrala/auth/oidc.py: presets (12), start (state + nonce + PKCE S256, only
  hashes stored, state 600 s, single use, bound to the browser by the astrala_oidc cookie), discovery (1 h cache,
  issuer must equal the configured/templated issuer), JWKS (6 h cache, ≤100 keys, kid lookup, one forced refetch per
  10 s on an unknown kid), ID token (RS256/PS256/ES256 only — never none/HMAC; iss, aud, azp, exp/iat/nbf with 60 s
  leeway, nonce hash compared in constant time), userinfo fallback and subject check, GitHub/Discord OAuth2 identity,
  email-verified tri-state, Entra tenant rules (tid GUID, per-tenant issuer, allowed_tenants, xms_edov, MSA tenant
  never trusted), Google hd, allowed domains (provider + global), group/role mapping with highest match and the
  last-admin rule, admin_emails only for verified addresses, account linking rule (unverified provider → link_refused;
  existing verified → link; unverified existing admin or no auto_provision → link_refused; else the squatter is set
  aside and a new account made), client secret from env/file. Public error codes/texts as Python; precise reason
  logged as "single sign-on failed (CODE)" with sanitized values.
- src/feat_authx/account_routes.hpp/.cpp — port of the matching handlers of astrala/auth/routes.py (texts, statuses,
  throttles oidc-start 30/60 s, invite-miss 30/300 s, register 10/3600 s, form tokens, reauthentication).
- src/feat_authx/migrate.hpp/.cpp — llama:: (astrala/migrate.py) and orrery:: (astrala/datamigrate.py, backup as
  ustar+gzip through zlib, archive 0600).
- src/feat_authx/register.cpp — the feature; /api/migrate/llama (server.py) and the one-time startup import.
- tests/feat_authx/: main.cpp, harness.hpp/.cpp (real Application in server mode + cookie browser + fake provider
  process), rig.hpp/.cpp (OIDC object with a controllable clock), fake_idp.py (subclass of tests/mock_oidc.py,
  ports 18550/18551, adds oversize/slow/redirect-to-10.255.255.1/deep JSON/other-origin JWKS/nbf/iat/ES256 knobs),
  py_migrate.py and py_authx.py (Python halves of the cross-checks; refuse to run unless ASTRALA_DATA is in .test-data),
  oidc_unit_test.cpp, oidc_flow_test.cpp, routes_test.cpp, hostile_test.cpp, migrate_test.cpp.

## Tests
`test_feat_authx`: 63 tests, 0 failed checks in debug (build-wp18), ASan+UBSan (build-wp18-asan), Release
(build-wp18-rel) and ThreadSanitizer (build-wp18-tsan: 0 reports). Builds: zero compiler warnings (-Werror).
Contents:
- Ports of tests/unit/test_oidc.py (happy path, next safety, returning user + session rotation, wrong/missing/replayed/
  other-browser/other-provider/expired state, ID-token rejection table incl. alg none/HS256, aud lists, azp, issuer,
  expiry, missing token/sub, nonce; provider errors not reflected; discovery issuer mismatch; wrong/missing secret;
  unreachable; unknown/disabled providers; start rate limit; userinfo fallback; email_verified strings; domains, Google
  hd, tenants, Entra multi/any/single tenant; auto_provision off; linking/pre-hijacking; disabled/deleted accounts;
  group roles, last admin, nested/userinfo groups; admin_emails; GitHub/Discord; form_post (Apple)).
- Misbehaving provider: oversized discovery/JWKS/token (>1 MiB), deep JSON, redirects to a private address (never
  followed), JWKS on an unconfigured private origin (never contacted: the second listener records zero calls), wrong
  issuer/audience, expired, replayed nonce, key swapped (rotation picked up after the 10 s cooldown, refetch limited),
  unknown kid (exactly one refetch), nbf/iat in the future, slow token endpoint (timeout), ES256.
- Ports of tests/unit/test_auth_routes.py key/invitation/registration/TOTP cases.
- Mutation loops (fixed seeds): ID tokens 3000; discovery/JWKS/token documents 1200 each and userinfo 400 (each a full
  start+callback with a fresh OIDC object); callback parameters 1500 (object level) + 300×2 HTTP; invitation tokens
  400 HTTP; API key strings 3000×2 header forms; ini text truncated at every offset + 3000 mutations; 400 mutated
  Orrery folders (models.ini + config.json) upgraded by C++ and by Python with identical results.
- Data compatibility both ways (scratch folders, `.venv/bin/python -I`, ASTRALA_DATA in .test-data): Python OIDC
  sign-in + Python invitation + Python API key → C++ signs the same account in, accepts the key and the invitation;
  C++ sign-in + key + invitation → Python's Users/OIDC read them and Python sign-in maps to the same account. Llama
  import compared with Python's migrate.run on identical home folders (result JSON and models.ini byte-equal);
  Orrery upgrade compared with datamigrate.run, and the C++-upgraded folder opened by Python's astrala.db.DB.

## Python HTTP tests against the binary
`ASTRALA_SERVER_BIN=$PWD/cpp/build-wp18/src/server/astrala-server .venv/bin/python -m pytest <file> -q -p no:cacheprovider`
- tests/security/test_https_sessions.py: 7 passed.
- tests/security/test_server_mode.py: 3 passed, 9 failed — the same 9 as in auth.md. The two the coordinator named
  (test_api_key_cannot_drive_the_app_api, test_model_restricted_key_on_every_model_endpoint) fail on
  `POST /api/apikeys`: that route is astrala/features/apicompat.py (the API-compatibility package), not WP-18 (this
  package serves `/api/me/keys`, astrala/auth/routes.py). The second one gets 403 because ^/api/apikeys has no policy
  row yet (apicompat's POLICY).
- tests/integration/test_isolation.py (test_api_keys_are_per_user): not runnable — its module fixture needs /api/chat.
- tests/ui/test_ui_admin.py: not run (needs the UI/chat packages).
- tests/security/test_auth.py, tests/unit/test_oidc.py, tests/unit/test_auth_routes.py run in-process only; ported.

## Deliberate differences from Python
1. Outbound provider requests are stricter than httpx: no redirects followed, no proxy env vars, only origins the
   operator configured (issuer, manual endpoints) may be private/loopback; discovery-named endpoints elsewhere must be
   public addresses (a JWKS on another private origin is refused as provider_unreachable).
2. Provider JSON deeper than 64 levels → provider_unreachable (Python: RecursionError → 500).
3. client_secret_file is read up to 64 KiB.
4. TOTP secret normalisation accepts ASCII whitespace/upper-casing only (Python: Unicode str methods).
5. JWT syntax strictness is the crypto library's (e.g. padding characters refused).
6. Llama import / Orrery upgrade with a non-UTF-8 ini: C++ returns an "invalid" error before changing anything
   (Python raises UnicodeDecodeError; same outcome, different form).

## Not implemented / stubs
None in this package. Not wired: `orrery::run` must be called by the startup code before the database opens (the
feature cannot, its hooks run after the DB is open) — see requests.

## Found while testing (outside this package)
1. Core (src/app/context.cpp lines ~112/118, `for (const auto& [k, v] : raw.headers) r.header(k, v)`): Reply
   headers are copied with `Response::header()`, which replaces, so of several Set-Cookie headers only the last is sent.
   Affects every route that sets two cookies: the OIDC callback's clearing of astrala_oidc (the session cookie, sent
   last, does arrive; the state row is already deleted so the leftover cookie is inert), feat_auth's clear_cookie
   (it emits two Set-Cookie for the __Host- and plain names: only one is cleared), form-cookie clears. Fix: use
   `add_header` for Set-Cookie (or for all repeated names). Test oidc_flow_test.cpp prints a NOTE until fixed.
2. Clean builds of astrala-server print `ld: warning: ignoring duplicate libraries: libastrala_app.a,
   libastrala_feat_auth.a` once a feature depends on another feature (server CMake links every feature and their
   deps); not a compiler warning, but the server CMake could add `-Wl,-no_warn_duplicate_libraries` or link features
   only.

## Requests for the lead
1. Call `feat_authx::orrery::run(paths.data)` at startup before `Application::create` opens the database (server.py
   line 71 does it at import). It returns an error for a non-UTF-8 models.ini (Python would fail to start).
2. feat_auth: also `provide<feat_auth::AuthCore>` (avoids the dynamic_pointer_cast), and make `reauthenticate` /
   `start_session` public (re-implemented privately here from the Python).
3. A shared Presets service (models package) for /api/migrate/llama; models.ini is written directly here, and
   `manager._models_at = 0` (model list refresh) is not done.
4. Core: the Set-Cookie fix above.

## Other
- Python sources astrala/auth/oidc.py, routes.py, users.py, astrala/migrate.py, datamigrate.py: unchanged since start
  (sha1 check). No change to tests/ needed (no patch file).
- Scratch only under .test-data/cpp-wp18/; the fake provider is started per test run and stopped at exit; no listening
  ports left; no keychain access; no writes under ~/Library (tests use a scratch HOME).

## Changes since the first report (2026-12-09)
Build line now: `-DASTRALA_ONLY="base;http;db;crypto;proc;netclient;textlib;tls;app;server;feat_auth;feat_providers;feat_localmodels;feat_authx"`
(feat_authx links feat_localmodels only when it is in the configure; `ASTRALA_AX_HAVE_LOCALMODELS` 1/0).
1. **State cookie.** The core's Set-Cookie fix landed; the core builder's change to oidc_flow_test.cpp (requires
   both the astrala_oidc clearing cookie and the session cookie on a successful callback) is correct and kept. New
   binary_test.cpp drives the real astrala-server (port 18560, scratch folder, `[[auth.oidc]]` at the fake provider,
   public_url = its own loopback address, which config.py requires with a provider): astrala_oidc is cleared
   (`Max-Age=0`) after a successful callback (session cookie set, /api/me answers), after a replayed callback
   (`/login?error=failed`, no session cookie), after a tampered state, and after a provider error answer
   (`/login?error=provider_error`).
2. **Before the database.** `astrala_feature_authx()` registers `add_before_database("authx", 11, ...)` running
   `orrery::run(paths.data)`; a failure becomes "authx: could not upgrade the Orrery 2 data folder <dir>: <reason>".
   Binary tests: an Orrery 2.x folder (Python fixture of test_migration.py) is upgraded before the database opens
   (orrery.db gone, astrala.db is the upgraded file: Python's DB finds the 2.x chat/replies/kb rows in it, one
   backup); a folder whose models.ini is not UTF-8 stops the server (exit 1, the message above with "models.ini is
   not valid UTF-8."), nothing listening, and orrery.db, models.ini, config.json byte-identical, no astrala.db, no
   backups/ (orrery::run checks the encoding before the backup — Python fails at needs_migration, before anything).
3. **One implementation.** `svc.find<feat_auth::AuthCore>()` (no dynamic cast); `feat_auth::routes::reauthenticate`
   and `routes::start_session` are used directly (private copies removed). The test harness's auth feature mirrors
   feat_auth's install (provides AuthCore too, seat check wired).
4. **Presets.** `llama::run(where, PresetSink, dry)`: has/ensure/update go to `feat_localmodels::Presets`, looked up
   with `svc.find` when the import runs; after a run `feat_providers::ProviderManager::invalidate_models()`
   (`manager._models_at = 0`). Without a Presets store (package not in the build or not installed) the run fails
   before touching anything: POST /api/migrate/llama answers 500 text/plain "Internal Server Error" (Python: an
   exception out of migrate.run reaches Starlette's ServerErrorMiddleware), the reason is logged, the startup import
   records `{"error": ...}` as "last" and no date. Byte-for-byte comparison with Python kept: result JSON and
   models.ini equal after an import into an existing models.ini, a second import, and an import with no models.ini
   (Presets' header). A non-UTF-8 ini also gives "invalid" (Python: UnicodeDecodeError).
5. **Seats.** With a refusing `add_before_seat` hook (402, the licence's trial text): registration JSON 402
   `{"error": text, "code": "license_seats"}`, form 400 page with the text and the typed address; invitation accept
   JSON 402, form 400 page, invitations not consumed (still usable), no account; first SSO sign-in → 303
   `/login?error=no_account` (oidc.py turns any create error but domain_not_allowed into not_provisioned), no account,
   no identity row, state row consumed, no session.

Tests now: `test_feat_authx` 71 tests (counts per configuration below).
Counts (2026-12-09, after a full `--clean-first` rebuild of each folder with `-j2`): debug 71 tests / 0 failed,
ASan+UBSan 71 / 0 (no reports), Release 71 / 0, TSan 71 / 0 (no reports); zero compiler warnings in all four.
Note: the core's feature.hpp/pipeline.hpp/pipeline.cpp changed at 12:53 while the first debug/ASan rebuilds ran; the
ASan run of those mixed objects hit a stack-buffer-overflow in the inline `Routes::put` (RouteOptions layout changed
under it). Rebuilding debug and ASan after the change gave the counts above; services.hpp changed again at 13:05
(after the Release/TSan builds; header-only, additive).
