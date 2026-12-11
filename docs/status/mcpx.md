# Package `mcpx` - more MCP, Astrala as an MCP server, richer agent tools

> Historical handoff of the Python app (round 5). The Python code it describes was removed on 2026-12-10; the C++
> state of this area is in `cpp/docs/status/` and the README.

## What exists

| Item | Where | State |
| --- | --- | --- |
| 1. Local (stdio) MCP servers | `astrala/mcpx.py` (`StdioManager`, `StdioServer`, `CATALOG`), `astrala/features/mcpx.py` | done |
| 2. MCP extras (resources, prompts, sanitising, pinning, collisions, per-server limits) | `astrala/mcpx.py` (`Hub`, `Pins`, `sanitize_*`) | done except OAuth and the chat UI hooks (see below) |
| 3. Astrala as an MCP server | `astrala/mcp_server.py`, `POST /v1/mcp`, `tools/astrala_mcp_stdio.py` | done |
| 4. Code interpreter `python_run` | `astrala/interpreter.py` | done (macOS only; fails closed elsewhere) |
| 5. Browser tool `browser_open` | `astrala/browser_tool.py` | done without click/type actions |
| 6. Screenshot / clipboard | `screen_capture`, `clipboard_read`, `clipboard_write` in `astrala/features/mcpx.py` | done; real capture not exercised by tests |
| Settings section | `static/js/settings/mcpx.js`, `static/css/mcpx.css` (`'mcpx'` is already in `EXT_FILES`) | done |

### How it hooks in
- `startup()` wraps the URL `MCPManager` in `mcpx.Hub` and sets `svc.agent.mcp = hub`. The agent loop keeps calling
  `tool_schemas()` / `call()` / `servers`, so stdio tools appear next to URL tools with the same per-tool switches,
  the same "every MCP tool needs approval in Ask mode" rule, the same server-mode `allow_mcp` policy and offline rule
  (stdio servers have no URL, so offline mode leaves them out - conservative). `server.py`'s own `/api/mcp` routes
  keep using the unwrapped manager.
- For both transports the hub: sanitises descriptions (hidden/bidi/control characters, HTML comments, pseudo-tags
  like `<IMPORTANT>` removed, 1024-char cap, nested schema descriptions capped at 300, prefix "untrusted text from
  server X", flags `hidden_chars / markup / instruction_like / truncated` shown in Settings); pins every tool's
  SHA-256 of (name, description, schema) on first sight in `mcpx_pins`; a later different definition is withheld from
  the model and refused on call until an admin approves it (also detected while running: the stdio health check
  re-lists tools every 10 s); builds collision-free names `mcp__<server>__<tool>` <= 64 chars (unchanged names keep
  existing switches); applies per-server timeout (default 120 s) and output cap (default 50 000 chars).
- stdio: argument list only (a command containing spaces is refused), env names validated, `LD_*`, `DYLD_*`,
  `PYTHONPATH`, `NODE_OPTIONS`... refused, values may be `{{secret:NAME}}` (vault, user scope of the admin who added
  it; "secret environment" entries in the form are stored in the vault as `MCPX_<SERVER>_<VAR>` and never returned);
  stderr to `logs/mcpx-<name>.log` (0600, rotated at 1 MB, secrets masked when shown); health = re-list every 10 s;
  restart with backoff 1, 2, 4 ... 60 s, gives up after 8 consecutive failures ("failed", press Restart); stopped
  with the app (`shutdown` hook). Not sandboxed: runs with Astrala's permissions.
- `/v1/mcp`: stateless Streamable HTTP, JSON responses, GET = 405. Personal API key required in both modes (a browser
  session or no credentials = 401); off per account until enabled in Settings; per-account tool list; 30 requests /
  minute per account plus the key's own limits (via `_v1_principal`); foreign Origin refused; local mode loopback
  only, never the LAN listener; audit in `mcpx_audit` (method, tool, ok, ms; never arguments/results). Tools:
  `list_models`, `chat`, `list_agents`, `ask_agent` (instructions + model, no tools), `search_knowledge` (agents the
  account can see). Key model patterns and the daily token quota apply; usage recorded via `_v1_record`.
- `python_run`: `sandbox-exec` profile (no network, no fork/exec, writes only in a fresh temp dir, no reads of
  `/Users`, home, `/Volumes`, `/private/var/folders` except the Python install, site-packages and the temp dir),
  rlimits (CPU, file size 20 MB, 64 fds, no core), wall-clock timeout (default 30, max 120 s), memory watchdog
  (`ps` RSS every 0.2 s, 1 GB; macOS does not enforce RLIMIT_AS, so a very fast spike can briefly exceed it), output
  cap 64 000 chars, minimal environment. Input only via the `files` argument (name -> text). Returned files
  (png/jpg/svg/csv/json/txt/md/html, <= 8, <= 5 MB) are stored in `<data>/mcpx-files/` (table `mcpx_files`, owner
  checked, 28-day retention) and shown via tool-result `meta.images` / `meta.files`. Needs approval, `host=True`; in
  server mode only when an admin turns it on (and the role is granted `python_run`). Not guaranteed: kernel/Seatbelt
  bugs; reading world-readable system files outside home; it is not a hostile multi-tenant boundary.
- `browser_open`: fresh Playwright context per call, no downloads, service workers blocked, WebSockets closed.
  Guarded (server mode or SSRF-guarded roles): every request is fulfilled by Astrala through `netguard.safe_fetch`
  (public only, DNS pinned, redirects checked), the browser gets an unreachable proxy as a backstop; local mode lets
  http(s) through and aborts other schemes. Off by default: on for an agent that lists `browser_open`, or for every
  chat by the admin switch. No click/type/scroll actions.
- `screen_capture` (`screencapture -x`), `clipboard_read` (`pbpaste`), `clipboard_write` (`pbcopy`): local mode only,
  `host=True`, approval required, left out in Auto mode and for published agents; missing Screen Recording permission
  is explained in the result.

## Tests (all run, all passing)
- `tests/unit/test_mcpx.py` - 7: validation (shell strings, bad env), sanitising, pinning, collisions + withheld tool,
  stdio lifecycle (call, secret env, resources, prompts, output cap, crash -> auto restart, log, stop/start,
  shutdown), missing command backoff/give-up, definition change after restart withheld then approved.
- `tests/unit/test_interpreter.py` - 8: pandas analysis + returned files; network blocked (loopback listener and
  internet); `~/.ssh`, data folder and project files unreadable; writes outside temp dir blocked; subprocess and fork
  bomb blocked; timeout, memory watchdog, output cap; no environment secrets; bad file names.
- `tests/unit/test_mcpx_browser.py` - 5: local render (text + PNG); guarded refuses 127.0.0.1; non-http schemes
  refused; guarded interception of img/iframe/fetch/file: sub-requests (local server sees no request); downloads.
- `tests/integration/test_mcpx_server.py` - 5: stdio lifecycle over the API + agent tool call through the fake
  model with Ask approval (allow and deny), resources/prompts API, options; interpreter/browser wiring through the
  agent; `/v1/mcp` with the real MCP SDK client + API key (off by default, no key / wrong key / foreign Origin
  refused, GET 405, audit has no arguments) and the stdio shim; server mode (per-user enablement, B's private agent
  invisible to A, session and wrong key refused, API key cannot reach `/api/mcpx`, role checks, stdio refused without
  config); the stdio child stops with the app.
- `tests/ui/test_ui_mcpx.py` - 2 (1280 / 390 px): MCP server switch + snippets, changed definition approved,
  flags, add a stdio server through the form, log dialog; no console errors.
- Full `tests/unit` once: only `test_deploy_artifacts.py::test_dockerfile_references_existing_files_and_runs_unprivileged`
  fails (Dockerfile is another package's file). `tests/security/test_route_policy.py` fails on `/lock`, `/sw.js`
  and the stale SECURITY.md table (not mine; my routes need the table regenerated).

## Security round 5
- **`browser_open`** asks before every page in every permission mode (Auto too); the only thing that answers for the person is an explicit allow rule for the tool. It is not offered in Plan mode, in published or triggered runs, and in server mode only when the admin switch is on (an agent's own tool list is not enough). Every request the page makes (navigation, redirect hops, frames, scripts, fetches, workers) is fetched by the server and checked first: never this app's own listeners (`netguard.check_not_own_listener`, by name, address form or redirect, plus the address actually connected to), never link-local / cloud metadata addresses, only http(s). Local mode still allows other private addresses (your own dev server). Chromium keeps its sandbox; `--no-sandbox` is used only as root or in a Linux container where the sandbox cannot start, and the tool status says so.
- **Screenshot and clipboard tools** ask every time: "always allow", allow rules and Auto mode do not answer for them, and a run with nobody to ask is refused.
- **`python_run`** runs under a deny-by-default sandbox profile: no network, no other programs, no signals to other processes, no system services (no "open", keychain, pasteboard, window server), no reading other processes' command lines; reads limited to the Python installation and its packages, system libraries and the job's own folder (not the home folder, the data folder, `/private/tmp`, other volumes or terminals); writes only in the job's folder, whose total size is capped (200 MB) next to the existing CPU, memory, time and output limits. numpy and pandas work inside it (tested); matplotlib is not installed here, so plotting was not exercised.

## Not done / not verified
- OAuth client flow for remote servers (SDK has `mcp.client.auth`, but it needs a redirect/callback UI): not built.
  Header secrets for URL servers: resolver installed (`mcp_manager.HEADER_RESOLVER`, deployment-scope vault refs),
  inactive until the lead applies the diff; not tested end to end.
- Prompts as chat slash commands and "attach a resource to a chat" in the composer: API exists
  (`/api/mcpx/prompts`, `/api/mcpx/prompts/get`, `/api/mcpx/resources/read`) plus the agent tool
  `mcp_read_resource`; the chat UI hook is not built (chat files are not mine).
- Tool-result images (screenshots, plots) are shown in the chat but not sent to vision models: the agent loop passes
  tool results as text only.
- Browser click/type/scroll actions: not built. Real `screencapture` / clipboard: not exercised by tests.
- Vault key location `<data>/vault.key` assumed to be the one the actions package uses.

## Routes (minimum role)
| Route | Role |
| --- | --- |
| `GET /api/mcpx/state`, `GET /api/mcpx/catalog` | user (admin parts only for admins) |
| `GET/PUT /api/mcpx/serve` | user (own settings and audit) |
| `GET /api/mcpx/resources`, `POST /api/mcpx/resources/read`, `GET /api/mcpx/prompts`, `POST /api/mcpx/prompts/get` | user + `tools.allow_mcp` |
| `GET /api/mcpx/files/{id}` | user (owner only, else 404) |
| `POST /api/mcpx/stdio`, `DELETE /api/mcpx/stdio/{name}`, `POST /api/mcpx/stdio/{name}/{start,stop,restart}`, `GET /api/mcpx/stdio/{name}/log` | admin (+ local mode or `tools.allow_stdio_mcp`) |
| `PUT /api/mcpx/servers/{name}/options`, `POST /api/mcpx/pins/approve`, `PUT /api/mcpx/admin/settings` | admin |
| `POST /v1/mcp`, `GET /v1/mcp` (405) | public route (existing `/v1/` rule); handler requires a personal API key |

Tables: `mcpx_pins`, `mcpx_serve`, `mcpx_audit`, `mcpx_files` (+ `act_secrets`/`act_audit` via `vault.SCHEMA`).
KV: `mcpx.stdio`, `mcpx.server_opts`, `mcpx.settings`. New dependencies: none.

## Client configuration
Create a personal API key, turn on Settings > MCP extras > "Answer MCP clients", then:
- Claude Code: `claude mcp add --transport http astrala http://127.0.0.1:8080/v1/mcp --header "Authorization: Bearer ak_..."`
- Cursor: `{"mcpServers": {"astrala": {"url": "http://127.0.0.1:8080/v1/mcp", "headers": {"Authorization": "Bearer ak_..."}}}}`
- VS Code: `{"servers": {"astrala": {"type": "http", "url": "http://127.0.0.1:8080/v1/mcp", "headers": {"Authorization": "Bearer ${input:astrala-key}"}}}}`
- Claude Desktop (stdio): command `python3`, args `["/path/to/astrala/tools/astrala_mcp_stdio.py"]`, env `ASTRALA_URL`, `ASTRALA_API_KEY`.
The settings section shows these with the real address.
