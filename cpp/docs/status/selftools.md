# WP-24 selftools — `astrala_feat_selftools` status

Library `cpp/src/feat_selftools/` (feature `selftools`, order 125). Tests `cpp/tests/feat_selftools/`. No file
outside these two folders and this document was changed.

## What is implemented

| File | Python it matches |
|---|---|
| `selftools.hpp` | private header: constants (AREAS, LEVELS, limits, MAX_RESULT, DATA_NOTE), `Tool`, `Caller`, errors, state |
| `policy.cpp` | `selftools.py` validate (Python's texts), `_short`/`_diff`/`_page`, prefs / role caps / limits (load, save, texts), `feature_ok`, `role_allows`, `in_app_block`, `mcp_allows`, `mcp_tools`, `gate`, `audit`, `_audit_text`, the audit query |
| `execute.cpp` | `dump` (redact_obj, 8000 code points + `...[truncated]`), `_key` / key model check, `check_before_start`, `call_route` (path and id checks, route role, API-key rules), `_ask` (Plan / rules / Auto / always / card / approvals row), mutation limits, `execute`, registration as agent tools (pre-tool mark, session hooks) |
| `tools.cpp` | the whole CATALOGUE (74 tools, in Python's order, every schema byte for byte) and every tool body with its helpers (`_agent`, `_grantable`, `_vet`, `_agent_view`, `_save_agent`, `_kb`, `_job_view`, `_start`) |
| `register.cpp`, `schema.sql.inc`, `route_caller.hpp` | `features/selftools.py`: POLICY (verbatim), SCHEMA (verbatim), the 5 routes, startup; the MCP face (`feat_mcp::ManagementTools`) |

Routes served (all of `features/selftools.py`): `GET /api/selftools/state`, `PUT /api/selftools/prefs`,
`GET /api/selftools/audit`, `PUT /api/selftools/admin`, `POST /api/selftools/try`. Agent tools: the 74 `astrala_*`
tools (registered in `startup`). MCP: `ManagementTools` (tools/list and tools/call of `/v1/mcp`).

## How a tool reaches the app

Python's tools call the route handler the UI calls, in process, as the caller (`call_route`). C++: after the
package's own backstop (path segments and ids, the route's role row in server mode, the API-key rules, the model
check for keys), `call_route` hands the call to the `feat_selftools::RouteCaller` seam. In production that is
`DispatchCaller` (`register.cpp`) on `Services::dispatch` (core item 32), passing the caller's own principal
unchanged; dispatch re-checks the account and runs the same guard as HTTP. A 2xx reply is the result; the router's
own 404 "Not Found" / 405 is Python's "That is not available in this Astrala."; any other status keeps the
handler's detail (401/403 = refused, else failed). Every route-backed tool, schedules and triggers included, goes
this one way (see "Changes since the first report").

## Verification against Python

- `cpp/tests/feat_selftools/gen_fixtures.py` (run: `ASTRALA_DATA=$PWD/.test-data/cpp-wp24/pydata .venv/bin/python
  -I cpp/tests/feat_selftools/gen_fixtures.py`) writes from the Python module:
  - `fixtures/catalogue.json`: every tool's name, area, title, description, flags, min role, feature, and the compact
    JSON of `input_schema`, `openai_schema`, `public`; AREAS, LEVELS, DEFAULT_APP / MCP / ROLES, limits, DATA_NOTE,
    MAX_RESULT, SCHEMA. C++ equals it byte for byte (`catalogue_equals_python_byte_for_byte`).
  - `fixtures/matrix.json`: 58 608 rows = 5 prefs scenarios x 2 role tables x 6 callers (local owner, admin,
    builder, user, builder key, admin key) x features loaded / not x 74 tools x 12 caller kinds (chat, agent with
    the tool listed / unlisted / someone else's / all tools, trigger, published, no_approval, subagent, no
    principal, MCP, try): `in_app_block` or `mcp_allows` reason, `gate` refusal, `role_allows`. C++ equals every row
    (removing one check, e.g. the subagent rule, fails 4 884 rows).
  - `fixtures/validation.json`: 4 542 hostile argument cases over every tool; C++ `validate` gives the same cleaned
    arguments or the same refusal text for every one.
- Data both ways: Python-format `selftools_prefs` rows (and broken JSON) are read by C++ as Python reads them; C++
  writes prefs and kv (`selftools_roles`, `selftools_limits`) as Python's `json.dumps` text; Python's
  `ST.prefs` / `ST.limits` / `ST.role_caps` read a C++-written database (checked with `.venv/bin/python -I` on
  the test scratch DBs); audit rows have Python's columns and truncations.
- `tests/security/test_selftools_policy.py` cases ported to C++: policy matrix (fixture), always-ask / no approver
  (`approval_in_ask_plan_auto_and_without_an_approver`), builder escalation, account isolation, secrets in results
  (marker sweep over all 74 tools + audit table), role matrix and user caps, create area (in the fixture matrix).

## Tests (counts filled in below per configuration)

| Test | What it proves |
|---|---|
| `catalogue_equals_python_byte_for_byte` | names, descriptions, schemas, flags |
| `validate_equals_python_on_hostile_arguments` | 4 542 validation cases |
| `policy_matrix_equals_python_for_every_tool_caller_and_kind` | 58 608 policy rows |
| `settings_validate_exactly_as_python` | prefs / role caps / limits texts |
| `execute_validates_gates_confirms_and_audits_argument_names_only` | order, outcomes, audit summary = argument names only |
| `approval_in_ask_plan_auto_and_without_an_approver` | card texts, deny, always, always-ask, Plan, Auto, self-delete |
| `mutation_limits_per_run_per_minute_and_creates_per_day` | the three limits and texts |
| `check_before_start_is_consulted_before_runs_generations_and_loads` | 10 starting tools refused, nothing started |
| `test_message_is_unattended_and_api_keys_are_held_to_their_models` | AG-3 (unattended=true in app and MCP), AG-8 (key models; unreadable key = nothing) |
| `marker_secret_never_appears_in_any_tool_result_or_audit_row` | every route answer carries `sk-...` marker; 74 tools |
| `hostile_arguments_fixed_seed_mutation_loop_over_every_tool` | seed 0x5e1f7001, 3 000 iterations through validate + execute |
| `concurrent_tool_calls_from_several_accounts` | 4 accounts x 25 x (change + read + MCP list + in_app_block); TSan |
| `accounts_are_isolated_through_the_real_routes` | another account's agent / chat answers exactly like a missing id (builder, user; chats also admin) |
| `users_get_the_role_refusal_for_every_change` | Python's role text for every change outside Create; role-matrix switch |
| `a_builder_cannot_escalate_an_agent` | host tools, cwd, management tools, Auto, tools not in the role, admin-only tools |
| `registered_agent_tools_never_reach_published_triggered_or_sub_runs` | 74 registered tools: flags, `available` false for published / trigger / subagent |
| `routes_state_prefs_admin_try_in_server_mode` | the 5 routes, Python's 403/404 texts, role caps on prefs, destructive admin-only |
| `audit_is_readable_only_as_python_allows_and_cannot_be_edited` | own rows only for non-admins, filters, no write route |
| `stored_formats_match_python_both_ways` | stored text formats |
| `background_runs_never_get_management_tools` | `RunsApi::session_busy` |
| `only_signed_in_people_get_management_tools_in_the_app` | API key, web key, `Via::run` refused in the app |
| `api_keys_cannot_touch_schedules_or_triggers_over_mcp` | AG-8 key route rules |
| `e2e_no_tool_returns_changes_or_reveals_another_accounts_data` | real dispatch, all 74 tools, two accounts (below) |
| `e2e_disabled_account_admin_routes_and_limits_across_dispatch` | disabled account, admin-only route (also for a key with the item 34 opt-in), three limits (below) |
| `only_an_api_key_over_mcp_asks_dispatch_for_the_app_routes` | item 34 opt-in: set only for an API key over MCP after the backstop; never local / session / run / web key, nor a key outside MCP |
| `a_keys_call_outside_pythons_allowed_routes_never_reaches_dispatch` | schedules, triggers, run approvals, model routes, bad ids refused by the backstop; nothing dispatched |
| `a_keys_route_role_refusal_never_reaches_dispatch` | server mode: route-role refusal for a key before dispatch |
| `e2e_a_failed_critical_feature_leaves_every_tool_refused_and_nothing_changed` | item 33: 74 tools against a refusing core, no table changed |

## Results

| Configuration | Build folder | Result |
|---|---|---|
| Debug (RelWithDebInfo) | `cpp/build-wp24` | 23 tests, 0 failed checks, 0 warnings |
| ASan + UBSan | `cpp/build-wp24-asan` | 23 tests, 0 failed checks (mutation loop: seed 0x5e1f7001, 3 000 iterations; leak checking is not supported on macOS) |
| Release, full package list | `cpp/build-wp24-rel` | 23 tests, 0 failed checks; `astrala-server` with every landed package |
| ThreadSanitizer | `cpp/build-wp24-tsan` | 23 tests, 0 failed checks, no reports (`concurrent_tool_calls_from_several_accounts`: 4 accounts) |

Debug/ASan/TSan list: `-DASTRALA_ONLY="base;http;db;crypto;proc;netclient;textlib;tls;platform;docs;app;server;feat_auth;feat_dataops;feat_providers;feat_agent;feat_chats;feat_selftools"`.
Release list: the same plus `media;ws;license;feat_authx;feat_appmgmt;feat_helpers;feat_localmodels;feat_modelsx;feat_knowledge;feat_studiotest;feat_publish;feat_workspace;feat_mcp;feat_apicompat;feat_audio3d;feat_actions;feat_devtools;feat_runs;feat_flows;feat_imagegen`.

### Python HTTP tests against the binary

Port plugin (scratch, not in `tests/`): `.test-data/cpp-wp24/plugin/wp24_ports.py` keeps every harness server on
127.0.0.1:19500-19549. Command:

    ASTRALA_SERVER_BIN=$PWD/cpp/build-wp24-rel/src/server/astrala-server PYTHONPATH=$PWD/.test-data/cpp-wp24/plugin \
      .venv/bin/python -m pytest <file> -q -p no:cacheprovider -p wp24_ports

| Test | Result | Owner of the failure |
|---|---|---|
| `tests/security/test_round6_agents.py::test_ag8_key_cannot_touch_schedules_or_triggers_over_mcp` | PASSED | |
| `tests/integration/test_selftools_server.py::test_server_mode_roles_and_isolation` | PASSED | |
| `test_selftools_server.py::test_chat_run_creates_and_updates_an_agent_after_approval` | FAILED: the card, its summary and the deny path pass; after Allow the create answers "That is not available in this Astrala." | core (in-process route dispatch, request 1) |
| `test_selftools_server.py::test_mcp_switches` | FAILED: switches, listing and refusals pass; the allowed change answers "not available" | core (request 1) |
| `test_selftools_server.py::test_chat_run_generation_asks_first` | FAILED: the card and deny pass; the allowed generation answers "not available" | core (request 1) |
| `test_selftools_server.py::test_server_mode_generation_isolation_web_keys_and_published` | FAILED: role and key checks pass; the allowed generation answers "not available" | core (request 1) |
| `tests/ui/test_ui_selftools.py::test_settings_section` x2 | FAILED: the section and the prefs select work; "Try" of `astrala_status` answers "not available" | core (request 1) |
| `tests/ui/test_ui_selftools.py::test_approval_card_for_a_management_tool_in_the_code_page` | FAILED: the first card shows with its summary and Allow works; the create then answers "not available", so the second card never comes | core (request 1) |
| `tests/security/test_selftools_policy.py` (7 tests) | PASSED (in-process Python; every case is also ported to C++) | |

No listening port was left in 19500-19549 and no server process remained after the runs.


## Deliberate differences from Python

- `in_app_block` treats `Via::web_key` like `api_key` (fails closed; Python has no web_key principal in runs).
- An exception inside a tool answers "The tool failed (Exception)." (Python names the exception class).
- Approval card id: the running call's id from `RunBridge::current_call_id` (Python capture_call_id); `selftools-<16 hex>`
  only when no bridge is provided (the agent loop puts the card on the running call either way).
- `selftools_roles` / `selftools_limits` are written as Python's `json.dumps` text (`kv_set_text` +
  `python_json_dumps`); the core's `db::kv_set` writes compact JSON (Python reads both).

## Changes after the first draft (coordinator notes)

- One rule for in-app use: `management_allowed(principal)` (allow-list: local owner or session). Refuses API keys,
  web keys and `Via::run` (core Item 31; test `only_signed_in_people_get_management_tools_in_the_app` checks all
  three); `in_app_block` and the routes' `_interactive` both use it. Runs still marked `Via::session` are caught by
  `feat_runs::RunsApi::session_busy` (`background_runs_never_get_management_tools`). MCP callers are deliberately
  NOT refused there: Python lets a personal API key use the tools over MCP (`mcp_allows`; the HTTP test
  `test_mcp_switches` needs it). They never get an approval card, the key's model list and the key route rules
  apply, and `astrala_test_message` always runs unattended.
- The background-run check uses `RunsApi::session_busy` (the BackgroundRuns stand-in is gone).

## Stubs (NOT IMPLEMENTED)

None in this package.

## Requests for the lead

None open. Request 1 (dispatch applied the HTTP key rule) is answered by core item 34
(`DispatchOptions::key_may_use_app_routes`); request 2 (current call id) by `feat_agent::RunBridge::current_call_id`.
Both are used (see "Third round").

## Changes since the first report (2026-12-09)

- **Production RouteCaller** (`DispatchCaller`, `register.cpp`): `Services::dispatch` with the caller's own
  principal (never built here); provided in `install` unless a unit test provided its own. The package's backstop
  checks still run first (they are Python's `call_route` policy). The router's 404 "Not Found" / 405 = "That is not
  available in this Astrala."; a handler's 404 keeps its own text (Python surfaces the handler's detail).
- **`feature_loaded`**: the POLICY-rule probe is gone; `default_feature_probe` is `Services::feature_loaded`.
- **Schedules and triggers**: both go through dispatch, like every other route-backed tool. I chose dispatch over
  `RunsApi::schedule_*` because Python's tools call the route handler: the same handler, error texts
  (`HTTPException` detail), audit summary and target, plus the guard's licence / lock / run-principal rules. The
  RunsApi adapter (and its fake-based test) is removed; `RunsApi::session_busy` is still used for background runs.
- **End-to-end isolation over the real routes** (`e2e_test.cpp`, server mode, packages agent, chats, runs, actions,
  workspace, studiotest, knowledge installed in the test app):
  - A (builder) owns an agent with a topic, a chat, a memory, a project, a schedule, a trigger, a vault secret, a test
    suite and a knowledge base, all holding a secret-shaped marker and a plain-word marker (memory refuses secrets);
    the test checks every one was really created.
  - B (builder, every area switched on, destructive on) runs all 74 tools with A's ids in every id argument. No
    result and no audit row contains either marker; each answer equals the answer for a missing id of the same
    shape (ids replaced); A's objects, as A reads them, are byte-identical before and after.
  - A disabled account's next call is refused at dispatch ("This account is no longer active."); an admin-only
    route (`PUT /api/selftools/admin`) is refused through the production RouteCaller for a builder, also for a
    stale principal claiming admin (the store's role wins), and by the tool's own backstop; per-run, per-minute and
    creates-per-day limits hold with real routes behind them.
- **Fixtures** (`cpp/tests/feat_selftools/fixtures/`, 964 KB in all, was 15 MB): `matrix.json` is stored compactly
  (one group per prefs/roles/caller/features scenario; 5 characters per tool x kind cell indexing a table of the
  Python texts; 58 608 rows, 302 KB); `validation.json` stores long generated strings run-length encoded
  (`\x01<count>\x02<unit>\x03`, 559 KB). `gen_fixtures.py` writes both; the C++ tests expand them. Same row and
  case counts as before.
- **All four configurations, built with every landed package** (`ASTRALA_ONLY` = base;http;db;crypto;proc;netclient;
  textlib;tls;platform;docs;media;ws;license;app;server and the 23 feat_* libraries: auth, authx, chats, dataops,
  appmgmt, providers, helpers, localmodels, modelsx, agent, knowledge, studiotest, publish, workspace, mcp,
  apicompat, audio3d, actions, devtools, runs, flows, imagegen, selftools; every package compiled):

| Configuration | Folder | Result |
|---|---|---|
| RelWithDebInfo | `cpp/build-wp24` | 24 tests, 0 failed checks |
| ASan + UBSan | `cpp/build-wp24-asan` | 24 tests, 0 failed checks, no sanitizer report |
| Release (+ `astrala-server`) | `cpp/build-wp24-rel` | 24 tests, 0 failed checks |
| ThreadSanitizer | `cpp/build-wp24-tsan` | 24 tests, 0 failed checks, no report |

  No compiler warnings. The linker prints "ignoring duplicate libraries" for feat_agent / feat_flows / feat_publish
  (the same static library reached through several packages' dependencies), not a compiler diagnostic.

- **Python HTTP tests** against `cpp/build-wp24-rel/src/server/astrala-server` (all landed packages), command:

      ASTRALA_SERVER_BIN=$PWD/cpp/build-wp24-rel/src/server/astrala-server PYTHONPATH=$PWD/.test-data/cpp-wp24/plugin \
        .venv/bin/python -m pytest tests/integration/test_selftools_server.py tests/ui/test_ui_selftools.py \
        tests/security/test_selftools_policy.py tests/security/test_round6_agents.py -q -p no:cacheprovider -p wp24_ports

  The harness writes `llama_app_imported` into each scratch `config.json` and uses `.test-data/<name>/`.
  **37 passed, 4 failed.**

| Test | Result | Owner |
|---|---|---|
| test_selftools_server: chat_run_creates_and_updates_an_agent_after_approval, server_mode_roles_and_isolation, chat_run_generation_asks_first | PASSED | |
| test_selftools_server: test_mcp_switches | FAILED: "API keys work on /v1 and /ollama only." from dispatch | core (dispatch applies the HTTP key rule; request 1) |
| test_selftools_server: test_server_mode_generation_isolation_web_keys_and_published | FAILED: same | core (request 1) |
| test_ui_selftools: all 3 | PASSED | |
| test_selftools_policy: all 7 | PASSED (in-process Python) | |
| test_round6_agents: 24 of 26 (incl. test_ag8_key_cannot_touch_schedules_or_triggers_over_mcp, test_ag6_ag7_management_tools_over_http, test_x5_foreign_suite_and_run_ids_look_missing) | PASSED | |
| test_round6_agents: test_ag3_test_message_over_mcp_is_unattended | FAILED: same text (the agent lookup route) | core (request 1) |
| test_round6_agents: test_ag8_key_model_list_applies_to_test_message | FAILED: same | core (request 1) |

  No port in 19500-19549 was left listening; no server process remained.

## Third round (2026-12-09): key opt-in, critical-feature state, Python all green

- **Core item 34 used.** `RouteCaller::call` gained a `RouteCallOptions` argument (this package's own interface).
  `call_route` sets `key_app_routes` only when all of: the caller came through `/v1/mcp` (`via == "mcp"`), the
  principal is `Via::api_key`, and the key backstop just passed (route role in server mode, the
  schedules / triggers / run-approval refusal, the key's model list on model routes). `DispatchCaller` turns it into
  `DispatchOptions::key_may_use_app_routes` through `dispatch_options_for(principal, options)`, which also requires
  `principal.via == api_key`, so a session, the local owner, a run or a web key never gets it. Everything else in
  dispatch still applies to the key (account and key re-check, role policy, sign-in package writes, admin routes,
  revocation).
- **Request 2 used.** The approval card id is `RunBridge::current_call_id(run)` when the bridge is provided
  (Python `capture_call_id`); a random `selftools-<hex>` only without one.
- **Core item 33.** With a critical feature failing at install, `Services::dispatch` answers 503. Test
  `e2e_a_failed_critical_feature_leaves_every_tool_refused_and_nothing_changed` (server mode, every package in the
  test app plus a critical feature that fails): an admin with every area on runs all 74 tools. 61 answer "Astrala could not start a
  required part: wp24_guard. See the log." The other 10 answer another refusal before or without a route call (each a non-empty error; not itemised).
  3 answer ok, and none of them changes anything: `astrala_usage` (reads the usage ledger), `astrala_help`, and
  `astrala_create_models`. Those 3 are reads with no route behind them, so in that state they would still answer
  if reached. Nothing reaches them in practice: HTTP and MCP are refused before any handler and no run starts. No
  mutating tool answers ok. Every table except `selftools_audit` (and `sqlite_sequence`) is byte-identical before
  and after; a table a read created lazily while empty is ignored. The audit still records the refused attempts
  (outcome error).
- **New tests:** four (listed in the Tests table). Also, `e2e_disabled_account_admin_routes_and_limits_across_dispatch`
  now checks that the builder's API key, with the opt-in set, is still refused (403) on the admin-only
  `PUT /api/selftools/admin` by dispatch itself.

| Configuration | Folder | Result |
|---|---|---|
| RelWithDebInfo | `cpp/build-wp24` | 28 tests, 0 failed checks |
| ASan + UBSan | `cpp/build-wp24-asan` | 28 tests, 0 failed checks, no sanitizer report |
| Release (+ `astrala-server`) | `cpp/build-wp24-rel` | 28 tests, 0 failed checks |
| ThreadSanitizer | `cpp/build-wp24-tsan` | 28 tests, 0 failed checks, no report |

All four builds were fully rebuilt after the `Feature` / `DispatchOptions` change, with every landed package (same
`ASTRALA_ONLY` list as above). There were no compiler warnings; the only linker notes were "ignoring duplicate libraries".

**Python HTTP tests**: run against `cpp/build-wp24-rel/src/server/astrala-server`, one file at a time.
`ASTRALA_DATA=.test-data/cpp-wp24/py3/data` was set, with `{"llama_app_imported": true}` written into its
`config.json` first. The harness gives each server its own `.test-data/<name>/` and config. Ports were 19500-19549.

| File | Result |
|---|---|
| `tests/integration/test_selftools_server.py` | 5 passed, 0 failed (incl. test_mcp_switches, test_server_mode_generation_isolation_web_keys_and_published) |
| `tests/ui/test_ui_selftools.py` | 3 passed, 0 failed |
| `tests/security/test_selftools_policy.py` | 7 passed, 0 failed |
| `tests/security/test_round6_agents.py` | 26 passed, 0 failed (incl. test_ag3_test_message_over_mcp_is_unattended, test_ag8_key_model_list_applies_to_test_message) |

**41 passed, 0 failed.** The four tests that were red before were first re-run on their own, and all four passed.
Afterwards, no port in 19500-19549 was listening and no server process remained.
