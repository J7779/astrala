# WP-15 workspace — status (final report)

Library `astrala_feat_workspace` (`cpp/src/feat_workspace/`), FeatureSet `astrala_features_workspace()` with two
features: **workspace** (order 105, `astrala/features/workspace.py` + `astrala/workspace.py`) and **codeenv**
(order 124, `astrala/features/codeenv.py`). Public headers (new folder, see requests):
`cpp/include/astrala/feat_workspace/{workspace,terminal,codeenv}.hpp`.

## Routes served (37)
- `/api/workspace/*` (31, every route of features/workspace.py, same paths, JSON fields, status codes, texts):
  `status`; `projects` GET/POST; `projects/{pid}` GET/PUT/DELETE; `projects/{pid}/chats` GET;
  `projects/{pid}/chats/{sid}` PUT/DELETE; `chat-projects`; `prefs` GET/PUT; `memory` GET/POST;
  `memory/{mid}` PUT/DELETE; `memory/clear`; `memory/export` (json indent 1 / md, downloads); `skills` GET/POST;
  `skills/import` (2 MB, "Too large: the limit is 2 MB."); `skills/{sid}` PUT/DELETE; `commands` GET/POST;
  `commands/{cid}` PUT/DELETE; `commands/expand`; `hooks` GET/PUT; `hooks/test`.
  POLICY verbatim: `^/api/workspace/hooks(/|$)` admin, `^/api/workspace(/|$)` user. SCHEMA verbatim.
- `/api/codeenv/*` (6): `browse`, `info`, `recent` GET/POST, `mkdir`, `tasks`. POLICY admin + the handler check
  ("The Code page is for administrators.").

## Services for other packages
- `feat_workspace::Runner` (`terminal.hpp`, provided with `svc.provide<Runner>`): astrala/terminal.py's command
  runner for the devtools routes (WP-16): `start` (argv only, never a shell string; scrubbed environment; working
  folder re-checked with `feat_agent::folder_refusal` at start; 4 running per account, 429 text as Python;
  timeout with "[stopped after Ns]"; output cap with the truncation note), `view/output/list/stop` (another
  account's job is "unknown": nothing read, nothing touched), `stop_user` (wired to `auth().on_account_off`),
  `shutdown` (feature shutdown). Every child runs in its own session; stop, timeout, account off and shutdown
  SIGKILL the whole process group, and proc's exit sweep kills what is left of the group.
- `split_command` / `decide` (terminal.py helpers) for devtools.
- Agent seams (through `svc.agent()` / `svc.tools()`, no feat_agent file edited): prompt part (project instructions,
  memory digest, skill list), tools `memory_save` (approval unless auto_memory), `memory_search`, `memory_delete`,
  `load_skill`, `project_knowledge`; hook adapters pre_tool / post_tool / session_start / session_stop. All of it only
  for the owner's own runs: never a published agent's conversation (channel) or an unattended run (no_approval).

## Verified against Python
- Engine ported test-by-test from tests/unit/test_workspace.py and test_workspace_agent.py (projects, validate_cwd,
  secret patterns, memory scopes/limits/dedupe/search, digest budget, prefs, front matter, skills precedence and
  "-folder" renaming, zip import, command templating/storage, hook validation, block/pass/timeout and audit order,
  shell hooks only when chosen), codeenv (browse, info, detect_commands, git hardening, recent/favourites), and
  round-6 AG-1 (hostile `.git/config` filter and fsmonitor never run), AG-2 (case / firmlink / symlink spellings of
  the data folder and protected folders), AG-6 (root and deny list at save, in the picker and at run time).
- Data written by one is read by the other, both directions (scratch data folder, `ASTRALA_DATA` set,
  `.venv/bin/python -I`): projects (unicode, knowledge list), chat links, memory (personal + project, unicode
  search), prefs, skills (allowed_tools, enabled), commands (arguments), hooks (float timeout). See "Commands".

## Tests (cpp/tests/feat_workspace/, 36 tests; 35 + the compat test that runs only with ASTRALA_WS_COMPAT_DB)
| configuration | folder | result | warnings |
|---|---|---|---|
| debug | cpp/build-wp15 | 36 tests, 0 failed checks | 0 |
| ASan+UBSan | cpp/build-wp15-asan | 35 tests, 0 failed checks (configured before compat_test.cpp existed; compat returns early without the env var anyway) | 0 |
| Release | cpp/build-wp15-rel | 36 tests, 0 failed checks; compat run against Python data passes | 0 |
| ThreadSanitizer (once) | cpp/build-wp15-tsan | 36 tests, 0 failed checks, 0 TSan warnings (includes `ws_runner_concurrent_open_write_close`: 6 threads x 8 start/view/list/stop/output, then shutdown) | 0 |

- Files: `engine_test.cpp` (unit ports), `routes_test.cpp` (two accounts over every /api/workspace route that takes an id
  or a project, table-driven: 22 rows + list/export/clear/prefs isolation; hooks + codeenv admin-only including an
  API-key principal; cwd admin-only and the rules; CSRF on writes; Python texts; 2 MB import limit), `runner_test.cpp`
  (ownership, folder rules incl. a symlink into the data folder, scrubbed env, output cap, timeout, 4-per-account
  cap, whole-group kill on stop / shutdown / account off / timeout, account off through the server's
  `on_account_off`), `agent_test.cpp` (seams, prompt part, memory tools, approval, hook adapters, published and
  unattended runs excluded, session hooks only at depth 0, redaction), `security_test.cpp` (AG-1, AG-2/AG-6, hostile
  front matter, hostile zips incl. every truncation, mutation loop), `compat_test.cpp`.
- Mutation loop: fixed seed `0x5eed15`, 20 000 iterations over skill / command / zip seeds (3 600 parse as skills),
  clean under ASan+UBSan.
- Checks proven to fail when the guard is removed (each guard reverted after): runner view/output ownership (2
  failed checks), runner folder rules (5), runner environment scrub (1), process-group kill (4 survivors), hooks
  admin POLICY (4), owner's-runs-only for agent context and hooks (6).

## Commands
- Build: `cmake -S cpp -B cpp/build-wp15 -DASTRALA_ONLY="base;http;db;crypto;proc;netclient;textlib;tls;docs;ws;app;server;feat_auth;feat_chats;feat_agent;feat_workspace;feat_providers"`
  then `cmake --build cpp/build-wp15 -j2 --target test_feat_workspace astrala-server`; same with
  `-DASTRALA_SANITIZE=ON` (-asan), `-DCMAKE_BUILD_TYPE=Release` (-rel), `-DASTRALA_SANITIZE_THREAD=ON` (-tsan).
- Compat (both ways): with `ASTRALA_DATA=$PWD/.test-data/cpp-wp15/compat/data`:
  `.venv/bin/python -I .test-data/cpp-wp15/compat/py_side.py write <db>` (run with the repo on sys.path), then
  `ASTRALA_WS_COMPAT_DB=<db> cpp/build-wp15-rel/src/feat_workspace/test_feat_workspace`, then `py_side.py read <db>`
  (Python lists the C++ project with its knowledge list, chat link, memories, prefs, disabled skill, command
  arguments and hook).
- Python HTTP tests: `ASTRALA_SERVER_BIN=$PWD/cpp/build-wp15/src/server/astrala-server .venv/bin/python -m pytest
  tests/integration/test_workspace.py tests/integration/test_codeenv_server.py tests/ui/test_ui_projects.py
  tests/ui/test_ui_chat_commands.py -q -p no:cacheprovider`

## Python HTTP tests against the binary
- tests/integration/test_codeenv_server.py: all pass.
- tests/integration/test_workspace.py: all pass except 2:
  - `test_hooks_admin_only_and_audited`: the hook test runs and audits; the test then reads `GET /api/audit`
    (astrala/features/rules.py), which no C++ package serves yet: **waiting for the rules/audit package**.
  - `test_memory_tool_in_a_chat_is_per_account`: the fake model calls every tool with `{"path": "."}`. Python checks
    required parameters only for built-in tools (`tools.run_builtin`), so its `memory_search` runs with an empty
    query; C++ `feat_agent::check_arguments` checks them for registered tools too and answers "Missing required
    parameter(s): query". **feat_agent difference** (request below); the workspace side matches Python.
- tests/ui/test_ui_chat_commands.py: passes.
- tests/ui/test_ui_projects.py: 4 fail (both widths of `test_projects_page`, `test_memory_settings`): console 404s
  for routes of packages not in this build, and the chat page sends a new project chat to `#/code/<id>`
  (frontend decision made from other packages' answers). **Waiting for other packages**; the workspace calls the
  page makes (create project, attach chat, chat-projects map) answer as Python.

## Deliberate differences from Python
- No WebSocket terminal: Python has none (terminal.py is a command runner used by the devtools routes, WP-16), so
  no route was invented. The brief's terminal rules were applied to the Runner: who may start (the devtools routes
  keep their POLICY; the Runner takes the account id and never mixes accounts), ownership, working-folder rules, env
  scrubbing, output/idle (timeout) limits, group kill on stop/shutdown/account off. Origin / cookie+CSRF / licence
  gate checks belong to the devtools routes that call it (core pipeline).
- Tighter: `validate_cwd` also applies `folder_refusal` (deny list) and the data-folder identity check at save time;
  a hook's or a run's working folder that breaks the rules is not used (hooks run in the default folder, Runner
  refuses with 403); hook children get `Environment::from_parent` (credential-like names filtered) instead of the
  full parent environment; the zip reader caps declared sizes before reading.
- Memory search lower-cases ASCII only (SQLite LOWER is ASCII-only too, so results match Python's SQL filter;
  ranking can differ for non-ASCII capitals).
- `project_knowledge` numbers sources from 1 in every call (RunContext has no `sources()`; request below).

## Stubs
None. Every route and tool is implemented.

## Requests for the lead
1. New public header folder `cpp/include/astrala/feat_workspace/` (workspace.hpp, terminal.hpp, codeenv.hpp) for
   the Runner (WP-16 devtools) and the engine; please accept it as this package's contract.
2. `RunContext` has no `sources()` (Python ctx["sources"] offset for citation numbers); add it to number
   project-knowledge excerpts after earlier ones in the same run.
3. feat_agent `check_arguments`: Python validates required parameters only for built-in tools; registered tools get
   their arguments unchecked (see test_memory_tool_in_a_chat_is_per_account).
4. `ctx.bytes(limit)` answers 413 with the generic "Request body too large."; routes with Python's
   `_read_body` text must check Content-Length themselves (done here) and a chunked body over the limit still gets
   the generic text.
5. Test ports: `TestApp` and `tests/harness.py` take ephemeral loopback ports, not this package's 19250-19299 range
   (nothing else listens; all bound to 127.0.0.1). The Python harness writes under `.test-data/<name>` rather than
   `.test-data/cpp-wp15/`.

