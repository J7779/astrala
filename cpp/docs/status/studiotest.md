# WP-14 studiotest (feat_studiotest): status

Library `astrala_feat_studiotest` (FeatureSet `astrala_features_studiotest()`, `ASTRALA_FEATURE_SET ON`) holds two
features. `rules` is order 104 and `studiotest` is order 112. POLICY and SCHEMA are verbatim from
astrala/rules.py, features/rules.py and features/studiotest.py; this was checked byte for byte by script.

## Release summary (2026-12-09, parts 1 and 2, side text, item 33)

- **Proven on the full server binary, per channel:**
  - Channels: signed-in chat, published page (reasoning shown on), web key (JSON and SSE), `/v1/chat/completions`
    (plain and stream), `/api/runs`, MCP `ask_agent`, and compaction (output only, as Python).
  - A guarded input never reaches the model.
  - A blocked phrase in the reply or in the reasoning, split at every position, never reaches a client in clear and
    is not stored in clear in any file or table.
  - **With the guard feature failed** (studiotest schema, rules schema, or both before the provide): every channel,
    the test pane and the page session answer 503 "Astrala could not start a required part: <feature>. See the
    log.", `/healthz` is 503, and the fake model is called 0 times. After a repair, the same channels work again and
    the model is called. Driver: the database is broken between restarts.
- **Proven only by unit tests:**
  - subagent `text` / `thinking` and flow `var` values;
  - start-up failure of `studiotest` (the real start-up hook cannot fail, so it is forced in the unit test);
  - in-process dispatch refused;
  - the GuardGate refusal below the core (the defence-in-depth test with `critical` cleared).
- **Mutation checks:** 19 of 19 caught, including removing `critical` from either feature.
  - Not mutation-checked: the knowledge-search observer, the GuardGate attach order, the provide-conflict
    refusal, and the per-parent nested release order beyond the ported tests.
- **Counts.**
  - C++: 73/73 tests in debug, ASan+UBSan, Release and TSan.
  - `tests/integration/test_studiotest_server.py` against the full binary: 8/8. The coordinator applied patch items
    1 and 2 (0ef0d6a).
  - The earlier full Python run (105 passed, 5 failed; none of the failures in the guard) was not repeated after
    item 33.
- **Not covered:** tool-call arguments shown in the activity view are not screened, as in Python (reasons under
  "Part 2").

## What it does

- **Permission rules engine** (`rules.hpp`, astrala/rules.py plus tools.command_forms/command_blocked). It is
  `feat_agent::PermissionRules` (evaluate, suggestions, add_rule, command_verdict). It is provided in the `rules`
  feature's install.
  - The agent writes the audit rows itself through `svc.audit()`, as agreed. `RulesService::audit` was removed to
    match the landed header.
- **Rules and audit routes**: `GET /api/audit`, `GET /api/audit/export` (CSV with formula-injection quoting),
  `GET/POST /api/rules`, `DELETE /api/rules/{rule_id}`. Maintenance applies `retention_days`.
  - There is no route that edits or deletes an audit row.
- **Guardrails** (`guardrails.hpp`, astrala/guardrails.py):
  - normalize, blocked phrases/patterns/topics, PII detection and masking, input/output checks, injection signals,
    wrapping, verdicts, the JSON-schema subset;
  - Python's exact JSON decode error texts.
  - User patterns are checked with `regex_problem` and compiled without look-around, so the engine runs in linear
    time with a step budget. Only the built-in detectors use the look-around option.
- **Suite logic** (`studiotest.hpp`, astrala/studiotest.py): Trace, expectations, run_case (QuotaStop and cancel
  propagate), diff_runs, case_from_transcript, templates, solution build/mask/parse, env vars, scan_gaps.
- **Rate gate** (`api.hpp`): `make_gate` uses bucket `chat:<id>`, a wait of min(max(retry, 0.05), 61), at most 600 s
  in total, and Python's QuotaStop texts.
  - It runs before every model call of a suite run: each turn and the judge.
- **Studiotest routes**: 29 routes are registered. Implemented:
  - status, test pane (SSE with a trace), cases/from-chat;
  - suites (list, create, import, get, put, delete, export), run, runs/{id}, cancel, suite runs;
  - guardrails get/put/check/events, templates list/create;
  - solutions: export (with `files=true`), preview, import (new / replace);
  - environments GET, promote, rollback, vars PUT; `version:N` and `env:<name>` run targets;
  - insights, gaps/to-case.
  All 29 routes are implemented; none answers 501 any more.
- **The agent run guard** (`feat_agent::RunGuard`, provided by this package; see "Part 2: the run guard"). Every
  agent run in the binary passes through it: signed-in chat, published pages, web keys, `/v1/chat/completions`,
  background runs, MCP, the test pane and suite turns. It does, in Python's order:
  - input checks on every user message (content, parts lists and attached file text), assistant/summary turns and
    the per-chat system prompt, before any model call;
  - moderation, which fails closed, with Python's verdict cache (`_MOD_CACHE`) and history batching;
  - `{{env.NAME}}` substitution at session start;
  - the trace observers (model calls, knowledge searches);
  - wrapping of retrieved excerpts that look like injected instructions;
  - the output filter: reply text is held and checked whole, then masked or replaced by the refusal;
  - shown side text (Python bf4da12, `screen_side_text`): reasoning, what a subagent says and thinks, and a flow's
    `var` value in the trace. Blocked content and blocking patterns remove the text, PII is redacted, and the schema
    and citation rules do not apply. Reasoning is held and released before the reply it led to. A nested stream is
    held per (parent, type) and released at its parent's next non-text event. Everything is released at done or
    error.
  - events recorded with the question PII-masked.
- **Global post_tool hook**: every run with guardrails gets injection flag+wrap, and the wrapped text replaces the
  result.
- **Agent-deleted cleanup**: via `studio().on_deleted`.
- **`StudioTest::test_chat(principal, agent, body, unattended)`**: for selftools `astrala_test_message` and MCP (WP-24).

## Security behaviour (each piece has a C++ test that fails when the check is removed)

- **AG-3.** A suite run and an unattended test message get:
  - `narrow_policy(caller, unattended_policy(caller, host feature tools))`;
  - permission mode ask, no cwd, no auto_allow, and every approval resolved "deny".

  Test `studiotest_ag3_unattended_runs_get_no_host_tools`: in local mode the attended pane is offered run_command,
  while the suite run and `test_chat(..., true)` never get a host tool.
- **X3.** Unit tests:
  - waits 9×61 s, then stops;
  - the total wait counts over the whole run;
  - the token quota stops the run, and local mode skips the gate;
  - a stop while waiting ends as a cancel.

  The HTTP test checks one gate pass per model call (turns and judge, plus the start's own `_prepare_run` check). A
  quota used up mid-run ends the whole run: one result is kept, the status is error with Python's text, and no
  further model call is made.
- **X5.** Table over all 24 id-taking routes with two builders: the foreign id's status and body equal the missing
  id's byte for byte, and the owner's data is unchanged.
- **Guardrails.** A blocked message never reaches the model.
  - PII is masked before the model and in every SSE event (input and output).
  - `st_guardrail_events` never holds the unmasked text.
  - Catastrophic and look-around patterns are refused (400 with Python's text) and never run.
  - Tested on 1 MiB inputs (time-bounded), invalid UTF-8 and a fixed-seed mutation loop.
- **Rules.**
  - Python's texts for validate / global-scope 403 / 404 / delete-with-scope 400.
  - Deny beats allow, and a global deny beats an account allow.
  - Bypass lists: substitution, redirection, wrappers, respelled commands, `=(...)` and subshells.
  - `rules_an_allow_rule_never_widens_the_role`: a user's allow rule for run_command/write_file gives no host tool.
- **Audit.**
  - Rows are written through `svc.audit()`.
  - Each account reads only its own rows; `scope=all` is admin-only with Python's 403 text.
  - PUT/POST/DELETE on `/api/audit` and `/api/audit/1` give 404/405.

## Python comparison and data compatibility

- `fixtures/guard.json` (`gen_guard_fixtures.py`, `.venv/bin/python -I`, scratch ASTRALA_DATA) covers 4,076
  texts. Every case matches Python exactly:
  - `detect_pii` (all types, and card+phone), with code-point offsets;
  - `injection_signals`;
  - `check_input` under two configs;
  - `check_output`.

  This found and fixed two real bugs: separators in card numbers, and the previous code point before a
  multibyte character.
- `fixtures/compat.json` (`gen_compat_fixtures.py`): the bytes Python writes are identical in C++ for 92 cases:
  - `st_suites.data` (normalize_suite);
  - `st_runs.diff`;
  - `evaluate` results;
  - solution masking.

  Python rows read back by C++ normalize to themselves. Tables and SQL are shared unchanged.

## Tests

- `test_feat_studiotest`: **73 tests, 0 failed checks in all four builds** (rebuilt fully after item 33, which
  changed `app::Feature`):
  debug (`build-wp14`), ASan+UBSan (`build-wp14-asan`), Release (`build-wp14-rel`) and TSan (`build-wp14-tsan`, no
  reports).
  - All four builds use `ASTRALA_ONLY` with feat_localmodels and feat_knowledge, so the knowledge-file paths are
    compiled and tested.
  - The compiler gives zero warnings. The asan, rel and tsan test links print one ld note, "ignoring duplicate
    libraries" (feat_agent, feat_knowledge). It comes from the link line that CMake generates, it is not a compiler
    warning, and -Werror does not cover it.
- **One server binary with every landed package**, `cpp/build-wp14-srv/src/server/astrala-server`. Its
  `ASTRALA_ONLY` is the `build-wp06-srv3` list plus feat_runs and feat_selftools: base http db crypto proc netclient
  textlib tls platform docs media ws license app server feat_auth feat_authx feat_chats feat_dataops feat_appmgmt
  feat_providers_parser feat_providers feat_helpers feat_localmodels feat_knowledge feat_agent feat_mcp feat_actions
  feat_studiotest feat_publish feat_apicompat feat_audio3d feat_workspace feat_modelsx feat_devtools feat_runs
  feat_selftools. feat_flows and feat_imagegen come in as dependencies. `--routes` reports no feature install error.
- **Python against that binary**, with a private `ASTRALA_DATA` two levels deep (`.test-data/cpp-wp14/py6/data`):
  **105 passed, 5 failed**. In-process Python: tests/unit/test_studiotest.py, test_guardrails.py and
  test_activity_map.py pass 133/133. That includes the six side-text tests of bf4da12, which are ported to C++.

  | file | passed | failed |
  |---|---|---|
  | tests/integration/test_studiotest_server.py | 7 (8/8 after the coordinator applied patch item 2) | 1 |
  | tests/security/test_round6_agents.py | 24 | 2 |
  | tests/security/test_round5_supply.py | 35 | 1 |
  | tests/security/test_round5_authz.py | 20 | 1 |
  | tests/integration/test_protect_bundle.py | 11 | 0 |
  | tests/ui/test_ui_studiotest.py | 4 | 0 |
  | tests/ui/test_ui_agent_entry.py | 4 | 0 |

  Each failure, mapped to the package or seam that causes it:
  - `test_trace_records_knowledge_bases_files_and_citations`: the base name is now right; `method` is None. The
    C++ agent searches every knowledge base in one `KnowledgeStore::search` call, and the merged result drops each
    base's method and note. Fix: the feat_knowledge hunk in `cpp/docs/patches/wp14-tests.patch` (adds `"bases"`).
    My search observer already reads it. NOT verified against the binary, because the patch is outside my edit area.
  - `test_ag3_test_message_over_mcp_is_unattended` and `test_ag8_key_model_list_applies_to_test_message`:
    selftools answers "That is not available in this Astrala." before it reaches `StudioTest::test_chat`. Its
    `get_agent` goes through `RouteCaller`, which nothing in production provides yet (see
    `feat_selftools/route_caller.hpp`, a core request). This is not the guard.
  - `test_sup7_image_engine_install_follows_the_update_policy`: feat_imagegen.
  - `test_mcp_quota_survives_deleted_reply_rows`: the MCP `chat` tool does not apply the daily token quota
    (feat_mcp). `ask_agent` was not reached because the test stops at the first tool.
  - The first part-2 run also failed `test_guardrail_parts_list_attached_file_and_other_carriers`: attached file text
    was not checked. That was mine, and it is fixed (Python's `_user_slots`).
- Ports: the C++ tests use TestApp's ephemeral port (0), as every package's tests do. The Python harness picks its own
  free ports. Neither can be pinned to 19200–19249 without editing shared test code. No other port was used.

## NOT IMPLEMENTED

- Nothing answers 501.
- Without the knowledge package in the build, two things change. Solutions carry no knowledge files: export gives an
  empty list and import adds none. The ownership check for a knowledge base with no recorded creator assumes it has
  content, so it fails closed.
- The per-base `method` / `note` in a trace's knowledge searches need the feat_knowledge patch (above). Until it is
  applied they are null.

## Deviations (deliberate)

- **Suite runs are unattended** (policy narrowed and approvals denied), as the brief and AG-3 require. Python only
  denies approvals.
- **Judge tokens** are counted with `usage_add(db, user, tokens, 0)`. Python uses `svc._v1_record`; the V1Gate is
  WP-24/apicompat.
- **`post_tool_replaces` is true:** the C++ post_tool hook's text replaces the result.
- **Published versions are read with the publish package's own SQL** (`agent_versions`, `agent_publish`), not
  through `PublishStore`. Python does the same: it builds `Publisher(db)` on the same database. This avoids a link
  dependency. Without those tables there are no versions, which matches Python's try/except.
- **`server._vet_agent_body` is ported in routes.cpp.** feat_agent keeps its copy in an anonymous namespace. The
  texts and order are the same. One difference: a non-text `cwd` answers 400 "Choose a folder." where Python would
  fail with a 500.
- **Edge cases of untrusted values.**
  - `version:` with more digits than int64 holds answers 404 "No such version". Python raises an overflow, a 500.
  - In a solution, a number where a list belongs (topics, custom_tools, suites, kb_files) counts as empty or is
    refused with 400. Python raises a TypeError, a 500.
  - A non-text reply in insights keeps its first 600 parts, as Python's slice does.
- **A broken guardrail configuration refuses the run** with "The guardrail settings of this agent cannot be read."
  Python's `load_guardrails` returns None for it, and the agent then runs unguarded. The coordinator asked for this
  change.
- **The text stays held across `progress`, `thinking` and other mid-generation events.** It is released only at the
  end of a generation: assistant_start, tool_call, stats, error, permission, tool_result, sources, subagent_*,
  topic, or at finish. Python flushes on every non-text event, but its loop sends no progress events between text
  chunks. The C++ loop does, and flushing there let a phrase split around one through as two halves that each passed
  the check. The channel run found it, and it is fixed.
- **Flow `var` values are screened in nested events too.** Python screens top-level ones only. This is stricter.
- **The moderation cache is per service instance** (one per app). Python's is per process. Same key, same 4096-entry
  oldest-first eviction.

## Lead requests (contract seams)

1–5. ~~Run filter, model observer, search observer, excerpt rewriting, mutable agent at session start~~: landed as
   `feat_agent::RunGuard` and implemented here (part 2).
6. **WP-24:** `StudioTest::test_chat(..., unattended=true)` is implemented and provided. selftools'
   `astrala_test_message` cannot reach it in the binary yet: its `get_agent` needs `RouteCaller`, which the core
   does not provide.
7. ~~Publish and agent vetting~~: done (see "Changes since the first report").
8. **feat_knowledge:** report each base's method, note and error in the merged search result
   (`cpp/docs/patches/wp14-tests.patch`, item 2).
10. **feat_agent:** let a `RunFilter` release `"thinking"` events (patch item 1, a one-line change to
    `allowed_output` plus the run_seams.hpp comment). Without it, the reasoning a guarded run releases masked is
    dropped by the agent, so nothing leaks, but it is neither shown nor stored, where Python shows and stores it.
    Verified in a scratch copy of the tree with the patch applied: 72/72 pass with `ASTRALA_ST_EXPECT_THINKING=1`.
    That setting makes `guard_stored_reasoning_is_the_masked_text` require the masked reasoning in the stream and in
    `reasoning_content`.
9. **Not needed after all:** `PhraseStream`. The filter holds the whole reply text as Python's OutputFilter does, so
   no partial phrase is ever released.

## Part 2: the run guard (2026-12-09)

**Design.**
- `GuardGate` (guard.cpp) is the `feat_agent::RunGuard`. It is provided by whichever of my two features installs
  first (`rules` at 104 or `studiotest` at 112), before anything that can fail. A conflicting provider fails the
  install.
- `GuardGate::begin` hands the run to `StudioTestService::begin_guard` once the studiotest feature has fully
  installed. `attach` is called only after `service->install(routes)` succeeded.
- `begin_guard` reads the guardrail settings (`load_config`), then makes a `StudioFilter` when one of these is true:
  guardrails are enabled, the run is traced (pane), or the agent has environment variables. Otherwise it returns
  nullptr, which means the run is not guarded, as Python.
- `StudioFilter` does the steps in the run_seams order:
  - `check_input`: `check_request`, with its events, replaced messages and system prompt;
  - `on_session_start`: env substitution (env = production on a channel, else `_st_env`, else test or dev);
  - `on_generate` / `on_search`: the trace;
  - `rewrite_sources`: injection wrapping; the guardrail events wait until the next release;
  - `filter` / `finish`: the output filter, then `++guard_finishes`.
- The test pane and suite turns call `svc.agent().run` directly. `guarded_run` is gone, so a test run is guarded
  exactly once.
  - Test `guard_one_begin_and_one_finish_per_run`: chat, pane and a two-case suite give exactly 1/1 per run (2/2
    for the suite). A plain agent gives 0.

**Fail closed.**
- If the guard errors, throws or times out, the agent refuses the run with `kGuardRefusedText` and makes no model
  call (feat_agent's seam). Tests: unreadable settings, and a moderation backend error.
- **Moderation unavailable:** no model, or a failed or unclear verdict, is refused. This is Python's only behaviour;
  Python has no setting for it. Each time is refused and nothing is cached.
- **Unreadable guardrail settings:** refused (the deviation above).
- **The studiotest feature is in the build but did not install:** the gate is still provided by the `rules` feature
  (or by a studiotest install that failed after the provide). When it is not attached, it:
  - refuses an agent whose saved settings are enabled or unreadable with "Guardrails are not available yet for this
    agent.";
  - lets an agent with no settings, or with disabled settings, run.

  Test `guard_refuses_guarded_agents_when_the_feature_did_not_install` forces the install to fail.
- **Both features are `critical` (core.md item 33).** If the policy, schema, install or start-up of `rules` or
  `studiotest` fails, the server refuses everything with 503. That includes the case where both fail before the
  `RunGuard` is provided, which was the gap in the first report.
  - Unit test: `guard_a_failed_guard_feature_refuses_every_channel`. It covers studiotest install, studiotest
    start-up, rules install, and both before the provide. For each, 11 agent routes, in-process dispatch and
    `/healthz` give 503, and no model is called.
  - On the binary: the `wp14_critical.py` driver results in the release summary.
  - Mutations M18 and M19 (`critical` removed from rules, then from studiotest) are caught.
  - The GuardGate's own refusal stays as defence in depth. The test with `critical` cleared still shows it refusing
    guarded agents and letting unguarded ones run.
- **Nothing in this package should degrade instead of stopping the server.** Reasons:
  - The install provides only the guard, the permission rules engine and the test pane service, and registers
    routes. Route registration fails only on a programming error.
  - The schema is Python's single SCHEMA script (CREATE … IF NOT EXISTS). The tables the guard needs (`st_guardrails`,
    `st_env_vars`, `st_guardrail_events`) are created in the same script as the pane-only tables (`st_suites`,
    `st_runs`, `st_env`, `st_env_history`). The rules feature's script creates `permission_rules` and `audit_log`. A failure in any of them means a damaged or foreign
    database. Serving guarded agents on a partly broken schema is the wrong bet: the event log the guard writes could
    be the next thing missing.
  - The rules feature is the permission engine (deny rules), which is itself a security control.
  - The start-up hook only adds the post-tool injection hook and the agent-deleted cleanup. Both are guard
    behaviour, and neither can fail.
  - So there is no split: both features stay critical as they are.

**Every channel with the real guard, one binary** (`build-wp14-srv`; driver: fake streaming model, configured
phrase "purple elephant", a reply split at all 44 cut points into 2–3 chunks; private
`ASTRALA_DATA=.test-data/cpp-wp14/ch7/data`):

| channel | input blocked (no model call) | output masked (44 splits) | reasoning masked (40 splits) | stored text masked |
|---|---|---|---|---|
| signed-in chat `/api/chat` (SSE) | yes | yes | yes | yes |
| published agent page (`ws_` session token, reasoning shown on) | yes | yes | yes | yes |
| web key `/api/pub/chat` | yes | yes | yes | yes |
| web key `/api/pub/chat` (SSE) | yes | yes | yes | yes |
| `/v1/chat/completions` (web key) | yes | yes | yes | yes |
| `/v1/chat/completions` (web key, stream) | yes | yes | yes | yes |
| `/v1/messages`, `/v1/responses` (web key; stream and not) | 401, as Python | n/a | n/a | yes |
| background run `/api/runs` (RunsApi) | yes | yes | yes | yes |
| MCP `ask_agent` (personal API key) | yes | yes | yes | yes |
| compaction `/api/compact` | no input check, as Python | yes | yes | yes |
| subagent text and thinking, flow `var` values | unit tests only (below) | | | |

- **Reasoning.** The fake model streams `<think>…</think>` with the phrase split at every point. No clear text
  reached any client or store. On this binary the masked reasoning was shown in 0 of 40 runs: feat_agent drops the
  `thinking` events the guard releases (patch item 1). The same stream on an unguarded agent does reach the client
  as `thinking`, so the check is not vacuous.
  - With patch item 1, the masked reasoning is shown and stored. This was checked in the unit test on a patched
    scratch tree, not on the server binary.
- **Nested text and flow variables.** Subagent `text` / `thinking` and flow `var` values are proven only by the
  ported unit tests (`guard_what_a_subagent_says_and_thinks_gets_the_content_rules`,
  `guard_a_flow_variable_in_the_trace_gets_the_content_rules`) and not per channel. The fake model cannot drive a
  subagent or a flow through the channels.
- **Tool-call arguments in the activity view: not covered**, as in Python.
  - The arguments are what the tool actually runs with. They are stored as such and shown on the approval card the
    person decides on.
  - Masking only the shown copy would make the activity view and the approval card disagree with what runs.
  - Removing them would make approvals blind.
  - Screening them belongs before the tool runs (a pre-tool check), which neither Python nor this port has.
- "Stored text masked": after all channels, the reply text appears in no file of the data folder and in no row of any
  table: sessions, runs_runs, runs_events, api_requests (the request log), replies, audit_log, and the rest.
  - The configured phrase itself appears only where the rule is named: `st_guardrails` (the settings),
    `st_guardrail_events.detail`, and the `guardrail` notices in the stream and in runs_events. Python's notices
    carry the same `detail`.
- `/v1/messages` and `/v1/responses` do not run agents, in Python or in C++. With a personal key they call the model
  directly, so no agent guardrail applies to them; with a web key they answer 401.
- The trace and the stored pane/suite transcripts are covered by the unit tests: pane trace `system_prompt`, and
  `guard_chat_blocks_input_and_masks_output_split_at_every_position`. That test now has a real session store; before
  this round its stored-text check was vacuous.

**Mutation checks** (remove the enforcement, a test must fail): 19 of 19 caught.
- M1 input check skipped
- M2 text not held
- M3 held text released unchecked
- M4 unreadable settings run unguarded
- M5 gate not ready lets a guarded agent run
- M6 env substitution dropped
- M7 excerpts not wrapped
- M8 model observer dropped
- M9 finish not releasing held text
- M10 moderation failure allows
- M11 a filter made for every agent
- M12 text released at a mid-generation event
- M13 attached-file text not checked
- M14 top-level reasoning not held
- M15 nested text not held
- M16 flow variable not screened
- M17 side text released unscreened
- M18 `rules` not critical
- M19 `studiotest` not critical

**Not mutation-checked:**
- the knowledge-search observer (needs knowledge inside a unit-test run; the server test covers the base name);
- the GuardGate attach order;
- the nested per-parent check;
- the provide-conflict refusal.

## Changes since the first report (2026-12-09)

- **The 501 routes are implemented**, all with the ownership rule: another builder's id answers like a missing
  one. The X5 table now has 26 routes, including solution import with a foreign `target_id` and a `version:1`
  target.
  - **Solutions preview and import.**
    - The steps follow Python in order: parse, `sanitize_import`, non-admin stripping (no cwd, no knowledge
      sources), then `_vet_agent_body`.
    - Custom tools arrive untrusted, and are kept only for an account that may author code.
    - Knowledge-base ids from the file are dropped on a new import. On replace, the target keeps its own knowledge,
      folder, icon and host tools.
    - Guardrails, suites and env vars are merged as in Python.
    - Tests: `studiotest_solution_import_is_vetted_like_an_untrusted_file` (owner, host_tools, cwd, org visibility,
      auto mode, icon, management tools, custom code, a foreign knowledge base with a file source) and
      `studiotest_solution_hostile_archives_are_refused` (Python's texts for every parse refusal, bad base64, a file
      over 20 MiB, a 413 for an 84 MiB body, unknown environments, a non-list suites/kb_files, a foreign
      knowledge-base id on replace, nothing created by a refused file).
  - **Environments.** promote (`version`, or `from: dev|test`; Python's 400/404 texts), rollback (the last promoted
    version that differs and still exists), and history rows. Production also sets `agent_publish.live_version`.
    `versions` and `live_version` are filled.
    - Test: `studiotest_versions_environments_promote_rollback`.
  - **`version:N` and `env:` targets** run the frozen snapshot. The test checks that the model sees the version's
    instructions, not the draft's.
  - **Insights.** Feedback is joined to the agent's visible sessions. A conversation of another agent is never read.
    Gaps come from `scan_gaps`, plus guardrail refusals, sorted, with Python's limits as named constants.
    - Test: `studiotest_insights_feedback_gaps_and_refusals`.
  - **Export with `files=true`.** Pasted texts and uploads are read only from the knowledge files folder (canonical
    path inside it), 20 MiB each and 64 MiB in total. With the knowledge package (optional link, decided at the end
    of the configure), import adds them back.
    - Test: `studiotest_solution_knowledge_files_round_trip`: a source pointed at /etc/hosts is not packed.
- **Moderation verdict cache** (`_MOD_CACHE`, `_moderate_text`, `_moderate_history`):
  - The key is sha256(agent id NUL policy NUL model NUL text). It holds 4096 entries and drops the oldest first.
  - Only definite verdicts are stored. An unclear or failed verdict is asked again and refused each time.
  - Earlier messages are judged in batches of up to 16,000 characters. Only a passing batch is remembered for each of
    its texts.
  - A history refusal is reported with `message_index: "history"`, as in Python.
  - Test: `studiotest_moderation_cache_never_turns_a_block_into_allow`. It checks a cached block refused with no
    model call, a different text judged afresh, a different agent judged afresh, unclear verdicts not cached, and a
    blocked earlier message refusing the conversation.
- **Python's iteration of non-list `suites` / `kb_files`** in a solution is now an error, as in Python. Before, it
  was silently empty.

## Files

- `cpp/src/feat_studiotest/*`, `cpp/include/astrala/feat_studiotest/{rules,guardrails,studiotest,api}.hpp`.
- `cpp/tests/feat_studiotest/*`, including the fixtures and their generators.
- `cpp/docs/patches/wp14-tests.patch`: the requested feat_knowledge change (not applied).
- No Python file, other package, contract header or shared CMake was changed. `git status astrala tests server.py`
  is clean.
