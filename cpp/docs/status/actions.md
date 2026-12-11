# WP-12 actions (feat_actions): status

Status: IN PROGRESS. The public surface below is stable; the final report follows at the end of the package.

## API for other packages

Library `astrala_feat_actions`, public headers in `cpp/include/astrala/feat_actions/` (namespace
`astrala::feat_actions`). The feature `actions` (order 111) provides `svc.find<feat_actions::ActionsService>()`
(`api.hpp`) during install.

```cpp
auto actions = svc.find<astrala::feat_actions::ActionsService>();   // null when the feature is not linked
// Run an action of an agent for a principal (no approval asked here: the caller decides). Returns
// actions.execute's masked JSON {ok, status, duration, unmasked_secret, request, response, text}.
auto out = actions->call_action(principal, agent_id, "get_weather", Json::object({{"city", "Oslo"}}), stop);
// Fire a trigger as start_run does (unattended run, the trigger's own policy). Returns the run id or
// Python's refusal (409 paused / 429 runs waiting / 404).
auto rid = actions->fire_trigger(trigger_id, "flow", std::optional<std::string>(payload_text));
// The vault: list / put / remove / exists / delete_owner. Vault::get (decryption) is for feat_actions' own
// request layer only.
auto& vault = actions->vault();
```

Agent runs: `call_action` asks through `feat_agent::RunBridge::approve(run, "action:<name>", args, false)` and
`ask_agent` hands off through `RunBridge::run_nested` (header-only use of `run_seams.hpp`). This package keeps no
allow list and no nesting code. Accounts are read through `svc.find<feat_auth::AuthCore>()` (linked when feat_auth is
configured); there is no SQL on the users table.

Secrets: no function returns a secret value. `{{secret:NAME}}` references are resolved only inside feat_actions
when a request to the connection's own host is built; results are masked (`vault.mask`, 15 encodings).

Test seam: `svc.provide<feat_actions::ActionsNet>(...)` before install replaces the DNS resolver and maps pinned
addresses to loopback test servers; the outbound guard stays in force.

MCP seam: in builds that also configure feat_mcp, this package provides `feat_mcp::SecretVault` (put / get with a
purpose recorded in the vault audit / mask) from its vault (`src/feat_actions/optional/mcp_vault.cpp`, compiled only
then; header-only use of the MCP header, the server links feat_mcp).

## Final report (WP-12)

Status: DONE, with the stubs and requests listed below.

Files: `cpp/src/feat_actions/` (vault.cpp, yaml.cpp, engine.cpp, http.cpp, openapi.cpp, triggers.cpp, state.cpp,
routes.cpp, tools.cpp, register.cpp, optional/mcp_vault.cpp, schema.sql.inc = Python SCHEMA verbatim),
`cpp/include/astrala/feat_actions/` (api.hpp, vault.hpp, yaml.hpp), `cpp/tests/feat_actions/` (vault, yaml, engine,
routes tests; vault_interop.py; YAML fixtures + gen_yaml_expected.py + expected.json from PyYAML).

Routes served (feature "actions", order 111, POLICY verbatim): GET/PUT/DELETE `/api/actions/secrets[/{name}]`,
the same under `/api/actions/deployment/secrets` (admin), GET `/api/actions/audit`, GET/POST
`/api/actions/connections`, PUT/DELETE `/api/actions/connections/{cid}`, GET `/api/actions/agents/{agent_id}`,
POST `.../{agent_id}/actions`, PUT/DELETE `/api/actions/items/{aid}`, POST `/api/actions/items/{aid}/test`,
POST `/api/actions/openapi/parse` (1.5 MB cap), POST `.../{agent_id}/import`, PUT `.../{agent_id}/handoffs`,
POST `.../{agent_id}/triggers`, PUT/DELETE `/api/actions/triggers/{tid}`, POST `.../{tid}/token`, POST `.../{tid}/run`,
GET `.../{tid}/runs`, POST `/api/pub/hooks/{tid}/{token}` (public, 64 KiB cap, Python's limiter order).
Tools: `call_action`, `ask_agent`; a prompt part; the trigger loop (schedule + folder watch, 20 s tick), owner-gone
callbacks (account off / deleted), daily maintenance.

Verified against Python:
- Vault: Python-written secrets read by C++ and C++-written read by Python; wrong key refused both ways; a flipped
  byte in the nonce, ciphertext and tag (7 positions) refused by both implementations, with nothing returned.
- YAML: 12 hand-written fixtures give the same result as PyYAML (the SafeLoader with aliases refused); hostile
  inputs are refused; a fixed-seed mutation loop (4000 rounds) runs clean under ASan and UBSan.
- Unit tests ported from `tests/unit/test_actions.py`: bad base URLs, local-only, plain credentials, action
  validation, template mapping, extraction, masking, OAuth caching, guard, redirects, size cap, OpenAPI, reference
  fan-out. Added: hostile path, header and redirect cases and a gzip bomb.
- Marker-secret test: every route, a full action call against the fake API, call_action through ActionsService and
  error paths. The response bodies and headers, every DB cell outside act_secrets and every file in the data folder
  contain no secret value.

C++ tests (test_feat_actions, 29 tests): 0 failures in build-wp12, build-wp12-asan, build-wp12-rel, build-wp12-tsan;
zero warnings. Also passes in build-wp12-full (with feat_mcp linked).

Python HTTP tests, run against build-wp12-full: base, app, server, feat_actions, feat_agent, feat_chats,
feat_providers, feat_auth and feat_mcp.
- `test_actions_server.py`: 5 passed. Two fail and are waiting for feat_agent:
  - `test_non_get_action_asks_and_deny_blocks`: the approval card must carry the real tool-call id.
  - `test_handoff_nested`: subagent_start needs `parent` = call id.
- Round-5 security tests (actions parts of `test_round5_exec.py` and `test_round5_supply.py`): 13 passed.
  `test_az5_8_delete_my_data_removes_vault_secrets_and_keeps_the_audit` is waiting for feat_dataops.
- `test_mcpx_server.py::test_stdio_server_lifecycle_and_agent_call`: passed.
- `test_ui_actions.py`: 2 failing, both on 404s for resources the page loads. Not yet traced to the package that
  serves them; unresolved.

Deliberate differences:
- YAML refuses `?` complex keys, every tag (even `!!str`) and %TAG. U+2028 and U+0085 are not line breaks.
  inf/nan become null, big integers become doubles, timestamps stay text. Depth above 200 is a RecursionError.
  The `1`/`true` key collision of Python dicts is not reproduced.
- Header and parameter names are checked strictly (Python's `$` also accepts a trailing newline).
- Network error texts are mapped from netclient codes: timeout, connect, read.
- OpenAPI `$ref` expansion has a node budget (C++ only).
- allow_local in local mode cannot reach the app's own listeners (netclient rule).
- The 422 bodies of `/token` for a non-object or invalid JSON body are approximations of FastAPI's.
- (Superseded 2026-12-09, see "Changes since the first report": channels no longer carry `policy_key`; hand-offs are
  in-loop nested runs; accounts come from AuthCore.)
- Trigger runs act as `Via::run` (Python via="trigger"; the text is not visible anywhere).
- Inside a hand-off the target may call only actions whose operation the caller's run has (C++ only).

Stubs: none remaining. The three listed in the first report (card id, published pre-approved lists, "always") are
done through RunBridge (2026-12-09).

Requests for the lead:
1. RunContext: add the current tool-call id and the run's preapproved list / auto_allow set (or expose
   AgentService::approve) so `call_action` approvals go on the real card and nested `ask_agent` events get `parent`.
2. AuthService: add a lookup of an account by id (role, disabled) for trigger owners.
3. Full builds currently fail in other packages: feat_apicompat's test does not link (`provide_mcp_gate`) and
   feat_devtools calls `db::kv_get`, which does not exist.
4. `test_ui_actions.py` fails on page-resource 404s: please check which package should serve them.

## Changes since the first report (2026-12-09)

Rebuilt from scratch in all four configurations after the core, auth and agent header changes (`-j2`, one build at a
time). The test configurations now also configure feat_auth and feat_agent:
`ASTRALA_ONLY="base;http;db;crypto;proc;netclient;textlib;tls;app;server;feat_auth;feat_agent;feat_actions"`.

1. **Approvals go through the agent loop.** `call_action` calls `RunBridge::approve(run, "action:<name>", args, false)`.
   - The order is the loop's (Agent._approve): deny rule, Auto, the chat's "always" names, the pre-approved names of an
     unattended or published run, an allow rule, then the card on the running call. The card id is the call id.
   - The package's own allow list is gone: `remember_run_policy` / `forget_run_policy` / `run_policy`, the
     `caller_policy` helper, and `policy_key` in trigger channels. A trigger run's policy reaches the loop as its
     `_policy` (`no_approval` plus `preapproved` = `action:<name>` and the granted tools).
   - Which actions ask is Python's rule, unchanged: an action asks when its `needs_approval` is set. That defaults to
     `method != "GET"`. **A GET with side effects runs without a card** unless its author ticks "needs approval"
     (Python does the same). On a deployment connection, an action whose author is not an enabled admin always asks.
   - Without a RunBridge (no agent loop in the build), an action that needs approval is refused ("no_card").
2. **Hand-offs are in-loop nested runs.** `ask_agent` calls `RunBridge::run_nested`.
   - Events are forwarded with `parent` = the call id, and `subagent_start` lists the tools.
   - The loop narrows the policy and the permission mode and never gives the target a tool the caller's run lacks.
   - The package's own nesting code is gone: `prepare_for` + `run`, `handoff_chain`, `handoff_depth`, `policy_key`,
     `stricter_mode`, `narrow_policy` and `policy_json`.
   - New, C++ only: inside a hand-off, the target may call only actions whose operation (connection, method, path) the
     caller's run could call too. The grant is keyed by account, chat and call id. Two grants under the same key
     intersect.
   - A target that is gone or not visible (another account's private agent) answers exactly like a missing agent:
     "No agent named '…' to hand off to. Available: …". The loop text ("'X' is already working on this conversation
     (handoff loop refused).") and the depth text ("Handoff depth limit reached: answer with what you have.") are
     the bridge's, which are Python's.
   - At depth 2 `ask_agent` is not offered at all (Python's `available()` does the same). So the depth text is a
     second line of defence that the model cannot reach.
3. **No SQL on tables this package does not own.** `principal_for` (trigger owners) and the deployment-author check
   read the account through `AuthCore::users().get(id)` (id, email, name, role, disabled). Without feat_auth in the
   build a server-mode lookup finds nobody: no trigger run, and the action asks.
4. **Trigger runs use `Via::run`** (core item 31). Python builds the trigger principal with `via="trigger"`.
   - Deliberate difference: Python's text "trigger" becomes "run".
   - Python never shows that text anywhere: it is not in a log line, an audit row (act_audit has no via column), the
     request log or a response, and no Python test compares it. In C++ the value travels only inside the prepared
     run (`_principal.via` = 4). No text needs to be kept.
   - Effect: such a principal has no CSRF token, so feat_auth refuses every state-changing request with it (403). It is
     refused session-only actions. feat_selftools refuses it management tools, as it does for any run with a
     channel, `no_approval` or via api_key/run.
5. **Tests** (`cpp/tests/feat_actions/with_agent/bridge_test.cpp`, the real agent loop with a scripted model, real
   feat_auth AuthCore accounts; `accounts.hpp` is shared with routes_test, whose stand-in users table is gone; fake
   API on 127.0.0.1:19103):
   - `bridge_deny_sends_nothing_upstream_and_get_runs_without_a_card`: a denied POST sends nothing upstream (a counting
     listener). The GET runs without a card. The card id is the call id, and the echoed credential reaches the model
     masked.
   - `bridge_always_is_per_action_per_chat_per_account`: "always" answers the same action in the same chat only. It is
     stored with that chat. Another action asks; another chat of the same account asks; another account asks.
   - `bridge_unattended_and_published_runs_only_run_preapproved_actions`:
     - a trigger run never asks and runs only its pre-approved action (approvals rows: `preapproved` / `deny`);
     - a published run's request `auto_allow` approves nothing, and only the admin's pre-approved names run, with no
       card.
   - `bridge_handoff_never_gets_a_tool_or_action_the_caller_lacks`:
     - the target loses `write_file`;
     - only the actions whose operation the caller's run has are offered ("No action named 'helper_post'. Available:
       helper_get.");
     - a caller without `call_action` gives the target none.
   - `bridge_handoff_other_accounts_loop_and_depth`: another account's private agent (linked behind the route's back),
     its id, and a missing name all answer as a missing agent. Also covered: the loop text, and that depth 2 is not
     offered `ask_agent`.
   - `bridge_secrets_never_leave_and_every_upstream_url_is_guarded`:
     - the marker secret is never in the approval card, the run's events, the stored chat, the trace (every model call,
       through a RunGuard observer), the model's requests, or any file of the data folder (database with approvals and
       act_audit, logs);
     - an upstream 401 body that echoes the credential reaches the model as `Bearer ****`;
     - model arguments are never resolved: `{{secret:TOKEN}}` is sent literally;
     - template substitution of hostile path arguments (`@127.0.0.1:19103/x`, `../../169.254.169.254`, `x?#http://…`)
       keeps the host;
     - redirects to 169.254.169.254, to 127.0.0.1, and a same-origin hop followed by `localhost` are refused at the hop;
     - every connection attempt went to the public address;
     - 18 pen-test address shapes are tested: 127.0.0.1, localhost, `[::ffff:127.0.0.1]`, `[::1]`, 169.254.169.254,
       0x7f000001, 2130706433, 0177.0.0.1, 0.0.0.0, 10.0.0.1, `[fe80::1]`, 127.1, `[::ffff:7f00:1]`, `localhost.`,
       userinfo `@127.0.0.1`, and names resolving to 127.0.0.1, `::ffff:169.254.169.254`, or public plus 10.0.0.7.
       Literal ones are refused when saved. Names pass the save check, as in Python. All are refused at call time when
       the row exists, with zero connection attempts.
   - `bridge_trigger_run_is_a_run_principal_without_management_tools_or_cards`:
     - stand-ins under the management tools' real names (settings_set, schedule_create, schedule_update,
       trigger_update, trigger_delete, agent_update, publish) never run in a trigger run, and nothing is asked;
     - the run's principal is builder_a with via = run on the trigger channel, `no_approval`, and no `auto_allow`;
     - the policy names hold none of the management tools;
     - feat_auth's `check_csrf_parts` refuses that principal (403) for writes to settings, keys, schedules and
       triggers, with or without a forged token.

Results of the follow-up:
- test_feat_actions, 36 tests (29 earlier + 7 bridge tests): 0 failures in build-wp12, build-wp12-asan (ASan+UBSan),
  build-wp12-rel and build-wp12-tsan (no ThreadSanitizer report); zero warnings in all four.
- Python, against `cpp/build-wp12-srv` (every landed package, agent.md's srv3 list; built with zero warnings), with
  a private `ASTRALA_DATA=.test-data/cpp-wp12/pyrun-N/data` and ports 19110–19149 (a scratch pytest plugin):
  - `tests/integration/test_actions_server.py`: 7/7, including `test_non_get_action_asks_and_deny_blocks` and
    `test_handoff_nested`.
  - `test_mcpx_server.py::test_stdio_server_lifecycle_and_agent_call`: passed.
- Python sources unchanged. Nothing of mine left running or listening.
- Note: a concurrent edit of feat_agent's CMakeLists (flows_test.cpp listed before the file existed, then a
  `feat_flows` namespace error in register.cpp) briefly broke configuring. It cleared on its own and nothing was
  changed there.
