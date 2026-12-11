# WP-11 mcp (feat_mcp): status

Status: DONE for everything this package owns. The parts that need other packages are listed under "Stubs".

## API for other packages

Library `astrala_feat_mcp`, public headers in `cpp/include/astrala/feat_mcp/` (namespace `astrala::feat_mcp`).
One folder registers two features through `astrala_features_mcp()`: "mcp" (order 45: URL servers, `/api/mcp`) and
"mcpx" (order 116: stdio servers, pins, resources, prompts, Astrala as an MCP server, tool files).

- `svc.mcp()` is the `Hub` (`app::McpClients`): `tool_schemas()` lists `mcp__<server>__<tool>` functions;
  `call(name, args, run)` runs one. The agent loop's approval and policy path (default Ask), `check_arguments` and
  `MAX_RESULT_CHARS` stay in the loop. The hub also caps each result at the server's `max_output`.
- `svc.find<feat_mcp::McpState>()` gives `{pins, urls, stdio, hub}`.
- Seams other packages provide before install (all optional; `svc.provide<T>(...)`):
  - `feat_mcp::SecretVault` (WP-12): `put` / `get` / `mask` for `{{secret:NAME}}` values. Without it, adding a
    stdio server with `secret_env` answers 400 "Could not store the secret: Unavailable", and a server that needs a
    secret stops with "RuntimeError: Secrets are not available.".
  - `feat_mcp::ManagementTools` (WP-24): `mcp_tools(p)`, `known(name)`, `execute(McpCaller, tool, args, stop)`.
    `McpCaller` carries `principal`, `channel = "mcp"`, `unattended = true`, `key_id` and the key's `key_models`.
    WP-24 must start test runs unattended with narrowed tools, and must apply the key's limits (round 6 AG-3, AG-8).
  - `feat_mcp::V1Gate` (WP-10): `check(ctx, p)` (the per-key hook) and `record(...)`. Without it a built-in fallback
    applies `apicompat._principal_hook`: revoked or expired key, surface, rpm. `tokens_day` is not checked there.
  - `feat_mcp::McpxExtras` (WP-16): the `interpreter` and `browser` blocks of `/api/mcpx/state`.
- `feat_mcp::store_file(svc, user, src, name, mime, source, data)` stores a tool's file for `/api/mcpx/files/{id}`.
- The client parts are usable alone: `open_http`, `open_sse`, `open_stdio`, `McpClient`, `policy_for_url`,
  `describe`. The JSON-RPC parsing is in `jsonrpc.hpp`, the sanitising and pins in `sanitize.hpp` / `mcp.hpp`.

## Routes served (23)

- `/api/mcp`: GET, POST; `/api/mcp/{name}`: DELETE; `/api/mcp/{name}/reconnect`, `/api/mcp/{name}/enabled`: POST.
- `/api/mcpx/`:
  - `state`, `catalog`;
  - `stdio` (POST), `stdio/{name}` (DELETE), `stdio/{name}/{action}` (POST), `stdio/{name}/log`;
  - `servers/{name}/options` (PUT), `pins/approve`, `admin/settings` (PUT);
  - `resources`, `resources/read`, `prompts`, `prompts/get`;
  - `serve` (GET, PUT), `files/{fid}`.
- `/v1/mcp`: POST, GET (405).

The mcpx POLICY is verbatim. `/api/mcp` is admin through the core's access.POLICY.

## Verified against Python

- **Cross-check** (`crosscheck_with_python_reference`, Python run with ASTRALA_DATA in scratch): 19 cases run through `astrala/mcpx.py`, `mcp_server.py` and
  `mcp_manager.slug`. All results are identical: sanitize_text (hidden characters, comments, pseudo-tags, the
  suspicious-instruction flags, code-point cuts), sanitize_schema, tool_hash, model_description, validate_stdio
  error texts, slug, TOOLS, CATALOG and client_snippets.
- **Data, both directions** (`data_crosscheck_both_directions`):
  - Python reads what C++ wrote: pins (pending hash and description), mcpx_serve, mcpx_audit, kv `mcpx.stdio`.
  - C++ reads what Python wrote: an approved pin, a new pin, serve settings, an audit row, a stdio server, kv
    `mcpx.server_opts`.
- `tools/astrala_mcp_stdio.py` (unchanged) works against `/v1/mcp`: initialize, notification, tools/list, tools/call.
- The Python test `test_astrala_mcp_endpoint_with_sdk_client` passes against the binary. It uses the mcp SDK client
  over streamable HTTP.
- `tests/fake_mcp_stdio.py` (the real mcp SDK server) runs as a stdio server under the C++ manager.

## Tests (`test_feat_mcp`, 32 tests)

| configuration | build folder | result |
|---|---|---|
| debug | `cpp/build-wp11` | 32 passed, 0 failed checks, zero warnings |
| asan + ubsan | `cpp/build-wp11-asan` | 32 passed, no sanitizer reports, zero warnings |
| release | `cpp/build-wp11-rel` | 32 passed, zero warnings |
| tsan | `cpp/build-wp11-tsan` | 32 passed, no ThreadSanitizer warnings |

ASTRALA_ONLY for these runs: `base;http;db;crypto;proc;netclient;textlib;tls;app;server;feat_auth;feat_mcp`.

**Fake servers.** All are under `cpp/tests/feat_mcp/fixtures/` and run with python -I:
- `fake_http.py` (ports 19050 and 19051): streamable HTTP and legacy SSE. Modes: wrong ids, batches, notifications
  as answers, duplicates, SSE noise with a server ping and foreign ids, a 10 MB result, a 600 kB result, an endless
  stream, a silent server, a bad protocol version, HTTP 500, redirects to 10.255.255.1, to 169.254.169.254 and to the
  same origin, an SSE endpoint on another origin, a tool list that changes after the first listing, descriptions
  with injected instructions and hidden characters, and colliding tool names (including a built-in tool's name).
- `fake_stdio.py`: 5 MB on stderr, a forked grandchild, a 10 MB line, junk lines around every answer, a crash
  tool, env and file probes, and a description read from a file (rug pull while running).

**Security behaviour, one test each:**
- Who may add servers:
  - roles: `roles_policy_for_mcp_routes`;
  - stdio servers are off in server mode unless `tools.allow_stdio_mcp`, and admin-only:
    `stdio_servers_admin_only_and_off_in_server_mode`.
- Stdio servers:
  - scrubbed environment (a parent variable is not visible) and the sandbox: the data folder cannot be read or
    written, the server's own folder can (`stdio_env_sandbox_and_crash_restart`);
  - the process group is killed, including a forked grandchild (`stdio_hostile_children`);
  - stderr is capped at 1 MB per start, and a 10 MB stdout line kills the server (`stdio_hostile_children`).
- URL servers:
  - in server mode the guard checks every hop; redirects to private or metadata addresses are blocked
    (`server_mode_guard_on_every_hop`, `url_manager_server_mode_blocks_private_redirect`).
- Secrets:
  - stored as `{{secret:MCPX_<NAME>_<KEY>}}` references and never echoed in add, state or log
    (`stdio_servers_admin_only_and_off_in_server_mode`, `stdio_sdk_server_lifecycle_and_scrubbed_env`).
- Tool results:
  - capped (the max_output cut and its note): `hub_collisions_injection_pins_and_caps`;
  - data, never instructions: the injected result comes back as text and nothing acts on it (same test).
- Pins catch a rug pull: on reconnect (URL) and while running (stdio). The exact withheld text is checked
  (`hub_collisions_injection_pins_and_caps`, `stdio_rug_pull_while_running`).
- `/v1/mcp` (`v1_mcp_auth_limits_and_methods`, with the real feat_auth and real API keys):
  - 401 texts, surface 403, cross-origin 403, off-by-default 403 with an audit row;
  - protocol negotiation, 202 for notifications, batch 400, parse error -32700, -32601, -32602;
  - per-key rpm 429 with Retry-After, the endpoint's own 30 per minute, body cap 413, GET 405 with `Allow: POST`;
  - the management seam with two fake tools: the caller is unattended, channel "mcp", and carries the key id and
    the key's models.
- Hostile input:
  - fixed JSON-RPC cases (`jsonrpc_refuses_malformed_messages`, `pending_calls_*`, `http_hostile_answers`,
    `legacy_sse_transport_and_hostile_endpoints`);
  - a fixed-seed mutation loop: 40 000 JSON-RPC inputs and 10 000 SSE streams fed in random chunks
    (`mutation_loop_jsonrpc_and_sse_fixed_seed`).
- Concurrency: 4 URL servers and 3 stdio servers connect, list, get called, crash, reconnect, restart and are
  removed while 4 threads read the hub (`many_servers_connect_list_call_and_die_concurrently`, run under TSan).

## Python HTTP tests against the binary

The commands are run from the repository root. `cpp/build-wp11-full` is the debug build with
ASTRALA_ONLY = `base;http;db;crypto;proc;netclient;textlib;tls;app;server;feat_auth;feat_mcp;feat_providers;feat_agent;feat_apicompat;feat_actions;media;ws;platform;feat_audio3d;feat_helpers;feat_localmodels`.

```
ASTRALA_SERVER_BIN=$PWD/cpp/build-wp11-full/src/server/astrala-server .venv/bin/python -m pytest tests/integration/test_mcpx_server.py -q -p no:cacheprovider
ASTRALA_SERVER_BIN=$PWD/cpp/build-wp11-full/src/server/astrala-server .venv/bin/python -m pytest tests/ui/test_ui_mcpx.py -q -p no:cacheprovider
```

**test_mcpx_server.py:**
- `test_astrala_mcp_endpoint_with_sdk_client`: passes.
- `test_stdio_server_lifecycle_and_agent_call`: waiting for WP-12. It adds a server with `secret_env`, and
  feat_actions does not provide the `feat_mcp::SecretVault` seam yet. Its `Vault::get` is documented as
  feat_actions-internal.
- `test_interpreter_and_browser_tools_are_wired`: waiting for WP-16 devtools (`python_run`, browser tools).
- `test_server_mode_isolation_and_roles`: waiting for WP-16 (it asserts `python_run` is listed). The mcpx part of
  the role checks is covered by the C++ tests.

**test_ui_mcpx.py** (both widths): waiting for the appx, chatlist, codeenv and retention packages. A probe of the
page shows only these 404s: `/api/appx/{badges,lock,nav,prefs}`, `/api/chatlist/facets`, `/api/codeenv/{recent,tasks}`
and `/api/retention`. No mcpx request fails.

**test_api.py** has no MCP cases.

## Deliberate differences from Python

- **Server-mode guard for URL servers.** In server mode the policy is `public_only` plus exactly the configured
  origin as a trusted origin (and its port). The admin's own server may be private; every other hop and redirect
  must be public. Python had no guard here. In local mode the policy is `local_owner`.
- **Seatbelt for stdio servers.** Each stdio server runs under `sandbox-exec`, with Astrala's data folder denied
  for read and write and its default folder (`runtime/mcpx/<name>`) re-allowed. Python did not sandbox them. A
  server configured with its own `cwd` inside the data folder is denied there.
- **Caps and refusals:**
  - stderr: at most 1 MB per start in the log, then one "[more output from this start was discarded]" line;
  - a stdout line over 8 MiB kills the server;
  - answers over 8 MiB are refused;
  - at most 500 tools per server, URL servers included;
  - JSON-RPC batches from servers are refused.
- **A dead stdio child is noticed at once,** not at the next 10 s ping.
- **Non-text result blocks** become "[<type> result omitted]", where Python used `str(block)`.
- **The ask_agent and chat usage** feeds `replies` (and through its trigger the usage ledger) and `V1Gate::record`.
  The daily quota check is usage.tokens_used: the larger of the replies rows and the ledger (see the follow-up below).

## Stubs

- **Management tools:** none listed until WP-24 provides `ManagementTools`.
- **Vault:** absent until WP-12 provides `SecretVault`.
- **The interpreter and browser state:** reported as unavailable until WP-16 provides `McpxExtras`.
- **V1 per-key hooks:** WP-10 provides `V1Gate`. Without it, the built-in fallback refuses `chat` and `ask_agent` for a key
  with `tokens_day` (nothing could count it) and gives `search_knowledge` keyword search only.
- **Interpreter, browser, screen and clipboard tools:** NOT IMPLEMENTED here. They belong to WP-16. Only
  `mcp_read_resource` is registered.

## Requests for the lead

1. WP-12: provide `feat_mcp::SecretVault` from feat_actions: user-scope `put`, `get` with a purpose (audited as
   secret.use), and `mask` (vault.mask, 15 encodings). Python's mcpx calls `vault.get` and `vault.mask` directly.
2. WP-10: provide `feat_mcp::V1Gate`, so `/v1/mcp` gets the same per-key hook and record path as the rest of /v1
   (`tokens_day` included).
3. Core: the legacy `--token` check of `_v1_principal` ("Send the access token as a Bearer token.") cannot be done
   from a feature, because `Context` does not say whether the server runs with `--token`. Please expose it
   (for example in `request_flags`).
4. WP-24: use `McpCaller.unattended` and `key_models` (see the API above). Round 6 AG-3 and AG-8 depend on it.

## Follow-up (2026-12-09): quota and run identity

**What was wrong.**
- `endpoint.cpp` `quota_ok()` counted only `replies` rows. Python's `_quota_ok` uses `usage.tokens_used`: the larger
  of the rows and the usage ledger (`usage_ledger`, which a trigger on `replies` fills and nothing lowers). An account
  that deleted its reply rows got its quota back. This was the red test
  `test_mcp_quota_survives_deleted_reply_rows` (`chat` was answered after the deletion). `ask_agent` was right only
  because feat_agent's `prepare_for` reads the ledger.
- The CSRF check of `/v1/mcp` was for `Via::session` only, so a `Via::run` principal skipped it (core item 31).

**What changed (endpoint.cpp).**
- `tokens_used()` ports usage.tokens_used: replies sum over 24 h, then `max` with the ledger's whole hours
  (`bucket >= floor((now-86400)/3600)+1`) when the table exists. A database error refuses: "Your daily token quota
  could not be checked. Try again later." (fail closed; Python would answer 500). Same SQL as feat_agent's
  `prepare_for`; no new library dependency.
- Every tool that reaches a model checks before the model is called:
  - `chat`: account quota (text "Your daily token quota is used up."), then the key budget, then the key's models.
  - `ask_agent`: the agent's model against the key's models, then the account quota with `_prepare_run`'s text
    ("Your daily token quota is used up. It resets over the next 24 hours."), then the key budget, then
    `prepare_for` (which checks the quota again) and the run. The used model is checked again after the run, as
    Python.
  - `search_knowledge` (stricter than Python, which checks no quota there): over quota, or with a key budget that
    cannot be counted, it searches by keyword only (bm25, rerank off, rewrite off, multi_query 0), so no embedding,
    rerank or rewrite model runs. A key limited to some models keeps the old per-stage narrowing.
  - `list_models` and `list_agents` reach no model. Management tools (`astrala_*`) get `McpCaller.key_models` and
    run their own checks (WP-24); the key's `tokens_day` is checked for them by `V1Gate::check` at request start.
- The key's `tokens_day` is `V1Gate::check` (WP-10, apicompat `_principal_hook` on `api_requests`), run for every
  `/v1/mcp` request before any tool. Without a `V1Gate` nothing counts a key's tokens, so `key_budget_ok()` refuses
  `chat` / `ask_agent` for a key with a daily limit: "This API key's daily token limit cannot be checked in this
  build." (Python skips the check then.)
- Booking, unchanged and verified: `chat` writes one `replies` row (the ledger trigger adds its tokens) and calls
  `V1Gate::record` once; `ask_agent` leaves the replies rows to the agent loop and calls `V1Gate::record` once.
- `Via::run`: a run principal gets 403 "CSRF token missing or invalid." for every method except GET/HEAD/OPTIONS,
  the same answer as feat_auth `check_csrf_parts`. A run never comes over HTTP (the pipeline drops one); the endpoint
  now says so itself.

**Tests** (`routes_test.cpp`; `AuthApp` gained an `extra` features list and a role):
- `v1_mcp_quota_checked_before_every_model_and_survives_deleted_replies`, with the real feat_auth, a counting model
  manager, an agent loop that checks no quota itself, a counting V1Gate and Python's ledger schema:
  - one chat books one replies row, 12 ledger tokens and one gate record;
  - over quota, `chat` and `ask_agent` are refused with Python's texts, and the model and the agent loop are not
    called; `search_knowledge` gets bm25 with rerank and rewrite off;
  - after `DELETE FROM replies` the same holds;
  - with the ledger dropped, chat is allowed again (a control: the ledger did it);
  - with the quota lifted, `ask_agent` works;
  - a gate refusing the key gives 429 before the model.
- `v1_mcp_key_models_apply_to_every_model_tool`: a key limited to `fake::m1` cannot use `fake::m2` through `chat`, or
  through `ask_agent` by name, and the model is never called; `list_models` shows m1 only; `search_knowledge` is
  keyword-only (the embedding model is not on the list); the management seam gets the list.
- `v1_mcp_key_daily_limit_without_gate_fails_closed`.
- `v1_mcp_refuses_a_run_principal_for_writes`: a test route swaps an in-process run principal into the request's
  context and calls `serve_post` / `serve_get`. A run's POST gets 403 with the CSRF text; a session's POST gets 401 "API
  keys only"; a run's GET gets 401.
- Mutation check (each removed, rebuilt, run, restored): ledger read → 5 failed checks; run refusal → 2; key budget →
  7.
- Counts: `test_feat_mcp` 36 tests, 0 failed checks, in debug (`cpp/build-mcpfix`), ASan+UBSan (`-asan`), Release
  (`-rel`) and TSan (`-tsan`); zero warnings; no sanitizer report. ASTRALA_ONLY for the four:
  `base;http;db;crypto;proc;netclient;textlib;tls;docs;media;ws;platform;license;app;server;feat_auth;feat_authx;feat_appmgmt;feat_apicompat;feat_audio3d;feat_localmodels;feat_agent;feat_mcp;feat_chats;feat_workspace;feat_runs;feat_helpers;feat_providers_parser;feat_providers;feat_dataops;feat_studiotest;feat_devtools`.
- The same follow-up changed `feat_apicompat/gate.cpp` (run refused for writes at the /v1 gate) and
  `feat_devtools/routes.cpp` (run refused on the workbench); see the dated lines in apicompat.md and devtools.md.

**Python against one binary with every package** (`cpp/build-mcpfix-srv`, configured with `-DASTRALA_ONLY=`: 23
features, selftools, imagegen and audio3d included; zero warnings). Each file was run as
`ASTRALA_SERVER_BIN=$PWD/cpp/build-mcpfix-srv/src/server/astrala-server .venv/bin/python -m pytest <file> -q -p no:cacheprovider`.
Each had its own `ASTRALA_DATA=.test-data/cpp-mcpfix/pyrun-N/data` with `{"llama_app_imported": true}` in it, and
`HF_HOME` in the same folder. The servers' own data folders are made by `tests/harness.py`, with lfm=False everywhere.

| file | passed | failed | failure belongs to |
|---|---|---|---|
| tests/security/test_round5_authz.py | 21 | 0 | (was 20/1: the quota defect above) |
| tests/integration/test_mcpx_server.py | 5 | 0 | |
| tests/integration/test_license_server.py | 4 | 0 | |
| tests/integration/test_protect_bundle.py | 11 | 0 | |
| tests/integration/test_selftools_server.py | 5 | 0 | |
| tests/security/test_license.py | 8 | 0 | |
| tests/security/test_round5_exec.py | 39 | 0 | |
| tests/security/test_round5_supply.py | 34 | 1 | feat_imagegen: `test_sup7_image_engine_install_follows_the_update_policy` (setup answers 200 "ships with Astrala", Python 403) |
| tests/security/test_round5_web.py | 32 | 1 | feat_knowledge: `test_web5_1_the_server_process_refuses_it_end_to_end`. A crawl whose link redirects to the server's own `/api/export/sessions?format=md` stored the owner's conversation in the knowledge base. Python refuses fetches of its own listener. Security defect. |
| tests/security/test_round6_agents.py | 26 | 0 | (AG-3 / AG-8 now pass) |
| tests/security/test_server_mode.py | 10 | 1 | feat_imagegen: `test_model_restricted_key_on_every_model_endpoint`. `/v1/images/generations` answers 503 "No image model is set up" before checking the key's model list; Python answers 403 "may not use this model" |
| tests/ui/test_ui_mcpx.py | 2 | 0 | |
| tests/ui/test_ui_selftools.py | 3 | 0 | |

The 20 unit test files that mention mcp (tests/unit/*) run the Python code in-process and never start the binary.
They were not run.

**Requests.** None for feat_mcp. For the lead: route the two feat_imagegen failures to its builder, and the
feat_knowledge crawl defect to that package's builder (or to the core, if the server's own address is to come from
`Services::listen_info()` into the netclient guard).
