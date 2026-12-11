# WP-17 runs-insights — `astrala_feat_runs` status

Library `cpp/src/feat_runs/` (FeatureSet `astrala_features_runs()`: features `runs` order 115, `insights` order 118).
Tests `cpp/tests/feat_runs/`. No file outside these folders and this document was changed.

## What is implemented

| File | Python it matches |
|---|---|
| `tz.hpp/.cpp` | `zoneinfo` as `astrala/runs.py` uses it: TZif v1–v3 reader, POSIX TZ footer, fold=0 local lookup, the same TZPATH and key checks |
| `schedule.hpp/.cpp` | `runs.py` schedule language: `parse_schedule`, `next_run`, `min_gap`, `describe`, `decide` (missed fires after a restart), `local_tz_name`, exact error texts |
| `spec.hpp/.cpp` | `runs.py` `clean_spec`, `build_request`, `parse_inputs` (csv excel dialect / jsonl), `fill_template`, `valid_id`; `analytics.csv_safe` |
| `manager.hpp/.cpp` | `runs.py` `RunManager` (recover, start, pump fairness, batch one-at-a-time, status machine, event store incl. MAX_EVENTS / LIVE_ONLY, approvals and their timeout, refusal of non-interactive approvals, cancel, purge) and `features/runs.py` `LIMITS`, `principal_for`, `key_problem`, `key_budget`, `key_policy`, `run_model`, `apicompat.model_allowed` |
| `runs_routes.cpp` | every `/api/runs` route of `features/runs.py`, `fire`, `tick`, `_on_finish`, `_book_on_key` |
| `insights.hpp/.cpp` | every function of `astrala/insights.py` |
| `insights_routes.cpp` | every `/api/insights` route of `features/insights.py`, `check_alerts`, `report_due`, `sample_memory`, the 5-second background loop, `maintenance` |
| `register.cpp`, `schema.sql.inc` | POLICY lists (verbatim), SCHEMA strings (verbatim), startup/shutdown/maintenance |

Routes served: all 45 of the brief (21 insights paths/methods, 24 runs paths/methods).

Execution: a run goes through the core `AgentLoop` contract (`svc.agent().prepare_for` + `svc.runs().start` running
`agent.run`), behind a seam `feat_runs::Executor` (tests provide a fake with `svc.provide<feat_runs::Executor>`).
Before every start: the owner's CURRENT account (`users` row: role, disabled; local mode the owner), the licence
hook `svc.check_before_start("run", {model, user, kind})`, the session owner, the API key's state, budget and model
list. Unattended runs (API key, or a non-interactive run of a non-admin in server mode) get the account policy
narrowed to: no host tools, no MCP / custom tools / Auto mode / code authoring, SSRF guard on. Approvals of a
non-interactive run are refused at once (notice "Approval for X refused: not interactive."); interactive ones wait
in the inbox until `ASTRALA_RUNS_APPROVAL_TIMEOUT`. Account off / deleted (`auth().on_account_off`,
`on_account_deleted`): that account's queued runs fail now and running runs are stopped (error
"The account that owns this run is disabled or gone."); its schedules do not fire (tick checks the account each time).

Limits and constants (as Python): per user 2, global 4, approval timeout 900 s, tick 30 s (min 0.2), min interval
300 s (min 1), 20 schedules, 200 queued, 500 batch items, 2 MB inputs, MAX_EVENTS 20000, MAX_RESULT 100000, summary
300, error 2000, MAX_ALERTS 50, insights span 92 days. C++ only: TZif ≤ 1 MiB, ≤ 100000 transitions, ≤ 256 types;
interval numbers ≤ 13 digits; flusher every 500 ms; 60 s stop grace at shutdown.

## Verification against Python

- Schedules: `cpp/tests/feat_runs/gen_fixtures.py` (run with `.venv/bin/python -I`, seed 20261209) writes
  `fixtures/schedules.json`: 2500 parse cases (texts and errors), 5000 `next_run` cases over 16 zones with DST gap and
  fold instants (Dublin negative DST, Lord Howe 30-minute DST, Troll), 300 interval and 500 `decide` (missed-fire) cases.
  All agree exactly.
- Port of `tests/unit/test_runs_schedule.py`, `test_runs.py` (state machine, tokens/result/replay, failure, limits and
  fairness, batch order, approval inbox, timeout, non-interactive refusal, cancel, recover, retention, clean_spec,
  inputs) and `test_insights.py` (every case, including the empty-database pass).
- Data both ways: a database written by the C++ manager is read by Python's `RunManager.recover`, `clean_spec`,
  `parse_schedule` (checked by hand with `.venv/bin/python -I` on a copy under `.test-data/cpp-wp17/compat`); a database
  written by Python (`fixtures/python_runs.db`, made with astrala/runs.py) is read by C++
  (`runs_reads_a_python_data_folder`: events, result, Unicode, recovery, identical `next_run` for three schedules).

## Security tests (each fails if its check is removed)

- `runs_ownership_on_every_route_two_accounts`: 12 id routes x {other user, admin}: 404 with a body identical to a
  missing id; lists stay per account.
- `runs_execute_as_owner_with_current_role_and_disabled_schedules_do_not_fire`: role changed after scheduling is seen
  at start; disabled and deleted accounts' schedules do not fire.
- `runs_account_off_listener_fails_queued_and_stops_running`, `runs_licence_gate_refuses_at_start`,
  `runs_non_interactive_run_is_refused_at_once_and_unattended`, `runs_api_key_rules`, `runs_per_account_limits`,
  `runs_hostile_ids_and_inputs`, `runs_recover_after_restart_and_nothing_runs_twice`.
- `insights_routes_numbers_are_per_account_two_accounts`: 9 views x {own, scope=all} for two accounts with no
  other account's sessions, agents or models in the body; admin-only views 403/401; alert threshold text
  "threshold must be a number."; alert ownership; per-account prefs; report download path guard.
- Markdown report: `|` in names becomes `/` (Python has no HTML report; nothing else is rendered as markup).
- Hostile input: schedule parser 20000-iteration fixed-seed mutation loop (seed 0x5EED17); TZif truncated at every
  offset plus 4000 mutations (seed 0x7217); POSIX TZ hostile list plus 4000 mutations; all under ASan+UBSan.

## Test counts

| Configuration | Result |
|---|---|
| `cpp/build-wp17` (Debug) | 60 tests, 0 failed checks, 0 warnings |
| `cpp/build-wp17-asan` (`-DASTRALA_SANITIZE=ON`) | 60 tests, 0 failed checks, 0 warnings, no ASan/UBSan report |
| `cpp/build-wp17-rel` (`-DCMAKE_BUILD_TYPE=Release`) | 60 tests, 0 failed checks, 0 warnings |
| `cpp/build-wp17-tsan` (`-DASTRALA_SANITIZE_THREAD=ON`) | 60 tests, 0 failed checks, 0 warnings, no ThreadSanitizer report |

All four configured with `ASTRALA_ONLY="base;http;db;crypto;proc;netclient;textlib;tls;app;feat_auth;feat_providers;feat_runs"`
(feat_auth for `count_api_key_use`; feat_providers is not linked by feat_runs, the scheduler view is header-only), built
`-j2`, zero warnings (-Werror). ThreadSanitizer covers the scheduler stress test, every manager test and the four
live-stream tests (watcher threads against the run thread).

An earlier SIGTRAP (exit 133, no report) came from a test reading `seen().back()` on an empty vector (libc++
hardening); fixed in the third round.

## Python HTTP tests (against the C++ server)

Server: `cpp/build-wp17-srv` (RelWithDebInfo), every landed package that compiles:
`ASTRALA_ONLY="base;http;db;crypto;proc;netclient;textlib;tls;platform;docs;media;ws;license;app;server;feat_actions;feat_agent;feat_apicompat;feat_appmgmt;feat_audio3d;feat_auth;feat_authx;feat_chats;feat_dataops;feat_devtools;feat_helpers;feat_localmodels;feat_mcp;feat_modelsx;feat_providers;feat_publish;feat_studiotest;feat_workspace;feat_runs"`
(feat_flows, feat_imagegen and feat_knowledge are in progress in the tree and left out).

Plugin (scratch, not in tests/): `/private/tmp/claude-501/s/597798690409/scratchpad/wp17plug/wp17_ports.py` maps every
loopback bind to port 0 onto 127.0.0.1:19350–19399, moves the harness scratch to `.test-data/cpp-wp17/py`, and makes
`harness.lfm_files()` return None (no model file is offered, nothing can load). Command (from the repo root; `-I` is
not used because pytest must find the plugin through PYTHONPATH):

    ASTRALA_SERVER_BIN=$PWD/cpp/build-wp17-srv/src/server/astrala-server ASTRALA_DATA=$PWD/.test-data/cpp-wp17/pydata \
    PYTHONPATH=<scratchpad>/wp17plug .venv/bin/python -m pytest <file> -q -p no:cacheprovider -p wp17_ports [-k ...]

| Tests | Result |
|---|---|
| tests/integration/test_runs_server.py | 7 passed |
| tests/integration/test_cli_runner.py (unchanged tools/astrala_cli.py) | 7 passed |
| tests/integration/test_insights_server.py | 13 passed |
| tests/security/test_round5_exec.py `-k "exec6 or az52 or batch_csv"` | 3 passed |
| tests/security/test_round6_agents.py `-k "ag6_run_cwd or ag8_key_cannot_touch_schedules"` | 1 passed, 1 failed |

The failure, `test_ag8_key_cannot_touch_schedules_or_triggers_over_mcp`, calls the management tools
`astrala_schedule_create` / `astrala_trigger_run` over MCP. Those tools are not in any C++ build yet, so the MCP
answer has no `result` (KeyError). Owner: WP-24 (management tools). The check the test cares about (a key cannot
create schedules) is the core's session-only rule for `/api/runs/schedules` (src/app/pipeline.cpp, as server.py's
guard); the schedule list stayed unchanged in this run. No changes to tests/ were needed (no wp17-tests.patch).

## API for other packages

`cpp/include/astrala/feat_runs/runs.hpp`, `svc.find<astrala::feat_runs::RunsApi>()` (provided by the "runs" feature
at install; nullptr when feat_runs is not in the build). Thread-safe.
- `Result<std::string> start_api(user, spec)`: Python's `runs.start` / `_STARTER` (features/runs.start_api). Kind
  "api". `principal_for` (400 "Unknown or disabled account."), `clean_spec` (400 with its text), `validate_for`
  (404 "No such chat" / "No such agent", 403 / 400 for cwd), then the manager's queue. When the run starts the same
  checks as every run apply again: current role and account state, licence, chat owner, key checks (none: a spec
  cannot carry a key), and the unattended policy for a non-interactive non-admin run in server mode. 503
  "Background runs are not available." before startup / after shutdown. No queue-length check (Python has none here).
- `bool session_busy(session_id)`: selftools._background_run.
- `Result<Json> status(user, run_id)`: the GET /api/runs/{id} body; 404 "No such run" for missing and foreign alike.
- `Result<bool> cancel(user, run_id)`: POST /api/runs/{id}/cancel; same 404.
- Schedules of an account, exactly the /api/runs/schedules routes (shared code: `sched_list`, `sched_create`,
  `sched_update`, `sched_delete`, `sched_run_now` in runs_routes.cpp), acting as the account's CURRENT role
  (400 "Unknown or disabled account."; 503 when not running). Another account's schedule answers like a missing
  one (404 "No such schedule"). A caller acting for an API key or a run must refuse before calling (Python's
  management tools refuse both; over HTTP the core's session-only rule and its run-principal drop do it):
  - `Result<Json> schedule_list(std::string_view user)`: `{"schedules": [...], "tz", "min_interval"}`.
  - `Result<Json> schedule_create(std::string_view user, const Json& body)`: the new schedule (429 at the limit,
    400 parser / name / gap / zone texts, 404 agent, 403 / 400 cwd, 403 pre-approval of host tools by a
    non-admin in server mode, 422 when `body` is not an object).
  - `Result<Json> schedule_update(std::string_view user, std::string_view schedule_id, const Json& body)`.
  - `Status schedule_delete(std::string_view user, std::string_view schedule_id)`.
  - `Result<std::string> schedule_run(std::string_view user, std::string_view schedule_id)`: run id; kind
    "schedule", never interactive, so the unattended policy applies in server mode for a non-admin owner, as when
    it fires; 409 "The previous run of this schedule is still in progress.".
Tests: `runs_api_for_other_packages`, `runs_api_schedules_for_other_packages`.

## Deliberate differences from Python

1. `GET /api/runs/{id}/events` streams live as Python (frames with `id:` lines as they happen, `: keep-alive`,
   Last-Event-ID / `?after=` through the core's `resume_after`, end frame). Python's subscriber queues are
   unbounded; here each watcher holds at most 2048 events (`kWatchQueue`); a watcher that falls behind re-reads
   the stored events after its last id (live-only `progress` frames in the gap are lost). Each open stream is a
   registry run, so the core's 32-per-account / 256 global limits apply (429).
2. Account off/deleted: queued and running runs of that account fail at once (Python fails them only when they start).
3. `cpu_percent`: from Mach host CPU tick counters (Python sums `ps -A -o %cpu`); `swap_gb` from `sysctlbyname
   ("vm.swapusage")`. No child processes.
4. `GET /api/insights/live`: with the provider package, `queue` and `in_flight` are the scheduler's counts as in
   Python. Without it (a build without feat_providers) the core status is used and `in_flight` is 1/0.
5. CSV inputs with a field over 131072 bytes or a bare CR: 400 with csv's text (Python answers 500).
6. Schedule interval numbers longer than 13 digits are refused as unreadable (Python overflows later).
7. A run's principal is `Via::run` (core item 31), as Python's via="run". Where the core is stricter than Python
   for runs (CSRF refuses a run principal, sign-out refuses it), feat_runs never meets it: runs call the agent and
   the RunsApi functions in-process, never an HTTP-shaped check. In local mode a run's principal is the local
   owner (via local), as Python's LOCAL_OWNER.

## Stubs / not implemented

None.

## Requests for the lead

1. feat_agent (src/feat_agent/loop.cpp:237): `via >= 0 && via <= 3` must become `<= 4` (core.md item 31 lists it),
   or a run principal the agent loop stores comes back as `session`. feat_runs rebuilds its principal from the
   account at every start, so its own runs are not affected.
2. Port range: the shared `TestApp` still listens on a kernel-chosen port; a port option would keep packages in
   their range.
3. Triggers (`astrala_trigger_list/update/delete/run`) are features/actions (WP-12, feat_actions), not runs: the
   management tools need them from feat_actions' `api.hpp` (it has `fire_trigger`; list/update/delete are not
   there yet).

## Changes since the first report (2026-12-09)

- Live event stream written (`live_events` in runs_routes.cpp; `RunManager::subscribe / unsubscribe / pull /
  watchers`, bounded `Watch` queues): frames as they happen, `: keep-alive` comments, Last-Event-ID / `?after=`
  resume, end frame; on automatically once the core has request 1. Tests (run with the live path forced through
  `RunsState::live_without_ids`, a test-only switch): `runs_events_stream_live_frame_before_the_run_ends`,
  `runs_events_stream_resume_after_a_disconnect_misses_and_repeats_nothing`,
  `runs_events_stream_other_account_gets_the_missing_404`,
  `runs_events_stream_slow_watcher_cannot_stall_the_run_or_grow_memory` (a client that never reads, with a 4 KB
  receive buffer, while a run emits 6000 events: the run finishes, the watcher keeps at most 2048 and is marked
  lagged).
- Public header `astrala/feat_runs/runs.hpp` (`RunsApi`: start_api, session_busy, status, cancel), provided at
  install; `validate_for` split into `validate_spec(svc, principal, spec)` so start_api runs the same checks.
- `via`: one constant `kRunVia`; contract request 2; test `runs_principal_via_is_not_branched_on`.
- `insight_model_events` is written: `persist_events` every 5 s from the provider package's
  `feat_providers::SchedulerView::events()` (header-only, `svc.find`), newest copied `t` remembered as Python's
  STATE["last_event"]. `/api/insights/live` `queue` / `in_flight` are `queued()` / `generating()` counts. Without the
  provider package: unchanged. Test `insights_model_events_and_live_counts_from_the_scheduler_view` (fake view).
- API key use is booked through `feat_auth::AuthCore::users().count_api_key_use(key_id, pt + ot)` (feat_auth linked
  when in the build); the direct UPDATE of api_keys is gone. If the api_requests insert fails the counters are not
  touched, as Python's exception path.
- Python HTTP tests run against a full server (table above).

### Third round (2026-12-09)

- Live stream on in every build: the core's `sse_raw_event(data, event_name, id)` writes `id:` first; the start
  position is `app::resume_after(ctx, after)`. The detection switch (`kSseIds`), the complete-body fallback
  (`replay_events`) and the test-only `RunsState::live_without_ids` flag are deleted. The resume test now reads
  the `id:` lines (ids are 1..n for stored events, the resumed stream starts at last+1 with no gaps).
- astrala-cli follows a run live: patch `cpp/docs/patches/wp17-tests.patch` adds `test_cli_follows_a_run_live` to
  tests/integration/test_cli_runner.py (the fake model slowed to 0.25 s per chunk; the CLI's first stream-json
  line arrives while the run is still queued or running). Run from a copy (`.test-data/cpp-wp17/pytests/`): 8 passed.
- `RunsApi` gained schedule_list / schedule_create / schedule_update / schedule_delete / schedule_run (signatures
  under "API for other packages"), sharing one implementation with the routes. Test
  `runs_api_schedules_for_other_packages`. Triggers are feat_actions' (request 3).
- `kRunVia = app::Via::run` (core item 31). Scan test updated with the core's new comparisons (pipeline run drop,
  `via_name`, CSRF refusal, reauthenticate, sign-out). Test `runs_via_run_consequences`: a requeued run resumed by a
  new manager after a restart runs as `Via::run` (rebuilt from the account, nothing stored), and a request carrying a
  run principal is dropped by the pipeline (401) for creating, changing and deleting a schedule and for starting a
  run. API keys: the core test `via_run_site_decisions` covers key management; feat_runs has no key routes.
- The scan test also lists the core's in-progress item 32 comparisons (src/app/dispatch.cpp: web keys refused,
  the re-read principal must keep its `via`; feat_auth `AuthCore::refresh`: a run is refreshed from the account
  like a session, without the session-row check). While I worked, dispatch.cpp briefly had and then dropped a
  "a run may only read through in-process calls" rule; whether Services::dispatch lets a run change state is the
  core's item 32 decision. My routes and RunsApi do not depend on it (RunsApi takes an account id and runs
  in-process; WP-24 must refuse runs and keys before calling, as Python's selftools does).
- Flaky-test fix: two tests read `seen().back()` as soon as a run was "running", which is set just before the
  executor starts; with libc++ hardening an empty vector traps (SIGTRAP, exit 133, no report). They now wait for the
  executor. This is the likely cause of the unexplained ASan SIGTRAP reported in the second round.
- Python HTTP tests re-run against the rebuilt `cpp/build-wp17-srv`: test_runs_server.py 7 passed,
  test_cli_runner.py 7 passed (8 with the patch), test_insights_server.py 13 passed.
- Note: test_cli_runner.py's own `cli()` sets HOME to `.test-data/runs-cli-home` (the test's path, outside
  `.test-data/cpp-wp17`); the plugin does not move it.

## Files created

`cpp/include/astrala/feat_runs/runs.hpp`; `cpp/src/feat_runs/{CMakeLists.txt, tz.hpp, tz.cpp, schedule.hpp, schedule.cpp, spec.hpp, spec.cpp, manager.hpp,
manager.cpp, routes.hpp, runs_routes.cpp, insights.hpp, insights.cpp, insights_routes.cpp, register.cpp,
schema.sql.inc}`; `cpp/tests/feat_runs/{main.cpp, gen_fixtures.py, schedule_test.cpp, runs_test.cpp,
insights_test.cpp, fixtures/schedules.json, fixtures/python_runs.db}`; this file.
