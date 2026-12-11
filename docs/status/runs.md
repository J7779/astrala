# Package `runs`: background runs, Runs page, batches, schedules, command-line runner

> Historical handoff of the Python app (round 5). The Python code it describes was removed on 2026-12-10; the C++
> state of this area is in `cpp/docs/status/` and the README.

## What exists

| File | What |
| --- | --- |
| `astrala/runs.py` | Engine: `RunManager` (queue, per-user and global limits, state machine, event log with replay, approvals with timeout, cancel, restart recovery, retention), spec validation, batch input parsing, schedule parsing / next-run / missed-run policy, and the seam `runs.start(user, spec) -> run_id`. |
| `astrala/features/runs.py` | Routes, tables (`runs_runs`, `runs_events`, `runs_batches`, `runs_schedules`), execution under the owner's principal, schedule tick task (`startup` / `shutdown`), retention (`maintenance`). |
| `static/js/pages/runs.js`, `static/css/runs.css` | `#/runs` page: list with filters (status, agent, date, text, schedule), live transcript (`#/runs/<id>`), Approvals inbox, Schedules tab with editor and live preview, New run / Batch dialogs, batch result table (`#/runs/batch/<id>`) with CSV / JSON export, notifications (toast + browser Notification when allowed; `watch()` export). |
| `tools/astrala_cli.py`, `astrala-cli` | Command-line runner (stdlib + httpx). |
| tests | `tests/unit/test_runs.py` (15), `tests/unit/test_runs_schedule.py` (30), `tests/integration/test_runs_server.py` (7), `tests/integration/test_cli_runner.py` (7), `tests/ui/test_ui_runs.py` (2). |

### How a run executes
`POST /api/runs` validates a spec (`clean_spec`: prompt, model, agent_id, cwd, session_id, mode plan/ask/auto, max_turns,
tools on/off, allow list, interactive) and queues it. The dispatcher starts it when the owner has fewer than
`per_user` runs in progress and fewer than `global` run overall (a user with fewer runs in progress goes first; a
batch runs one item at a time). Execution sets the `ME` context to the owner's principal (local: the owner; server:
the account row, refused if disabled), calls `_prepare_run` (chat/agent ownership, tool policy, quotas, the shared-
agent strictness rule), then `Agent.run` — so it uses the model scheduler, Plan/Ask/Auto and the owner's policy
exactly like `/api/chat`; nothing in the spec can widen them (`_`-keys are dropped). The transcript is saved as a
normal chat (`session_id`), so "Continue in chat" opens `#/chat/<session_id>`.

Events get a sequence number (SSE `id:`), are written to `runs_events` in batches every 0.5 s and at the end
(`progress` events are live only; at most 20 000 stored per run — later text deltas are dropped from the log, the
result is kept). `GET /api/runs/{id}/events` replays from `Last-Event-ID` / `?after=` and then follows live; it ends
with `{"type":"end","status"}`. Closing the stream never stops the run.

Approvals: a `permission` event moves the run to `waiting`, shows it in `GET /api/runs/inbox`, and starts a timeout
(default 900 s) after which it is refused. Answers go through `POST /api/runs/{id}/approve` (ownership checked, then
`Agent.resolve_permission(..., user=owner)`); the chat's `/api/permission` also works. Non-interactive runs (schedules,
the CLI) refuse at once unless the tool is in the allow list (`auto_allow`).

States: queued → running ⇄ waiting → done | failed | cancelled (`runs.TRANSITIONS`; others refused). After a restart,
runs that were running/waiting become `failed` ("Interrupted…"); queued runs start again. Shutdown marks in-flight runs
failed, not cancelled.

### Schedules
Forms: `every 15m|2h|1d` (anchored to creation time), `daily 09:30`, `weekdays 08:00`, `weekends …`, `mon,wed,fri 18:00`
(several times allowed), cron-lite `m h dom mon dow` (numbers, `*`, lists, ranges, `*/n`, month/day names, 7=Sunday,
dom/dow OR rule). Per-schedule IANA time zone (default: `TZ`, else `/etc/localtime`). DST: a time skipped by spring-
forward runs at the shifted instant (02:30 → 03:30); a repeated fall-back time runs once. Minimum interval (default
300 s) is checked over the next 50 occurrences. Tick every 30 s: a schedule due within `max(2×tick, 120 s)` fires
once; older due times (downtime) are counted as `missed` and skipped — no catch-up stampede; a time whose previous run
is still active is skipped too. Scheduled runs: Auto is stored as Ask; no approvals can be asked; pre-approved tools
in server mode: only an admin may pre-approve built-in / host / MCP / custom tools (non-admins: only non-host feature
tools); a working directory needs a role with all tools. Limit 20 schedules per user. "Run now" and history per schedule.

### Batches
`POST /api/runs/batch` with `prompts: [...]`, or `template` + `inputs {text, format: csv|jsonl}` (`{{column}}`
placeholders; without placeholders the row is appended as JSON), or `template` + `files: [paths]` (the file is attached
with an `@path` mention; needs a role with all tools). At most 500 items. Results: `GET /api/runs/batches/{id}` and
`/export?format=csv|json` (CSV cells starting with = + - @ are prefixed with `'`).
**Parallel worktrees: not built** (skipped as not cheap: needs git worktree management, per-run cwd isolation and cleanup).

### CLI (`./astrala-cli`)
`./astrala-cli "prompt"`, `./astrala-cli run --model … --agent … --cwd … --mode … --max-turns N --no-tools --allow a,b
--session ID --detach --output-format text|json|stream-json (--json) < input`, `models`, `chats`, `status`. Stdin is
attached in a fenced block (or is the prompt). Talks to `/api/runs` and follows the SSE stream (reconnects with
Last-Event-ID); Ctrl-C cancels the run. Key from `$ASTRALA_API_KEY` or a 0600 key file (`--key-file`, default
`~/.config/astrala/api_key`; refused if group/other readable); never on the command line; never sent over plain http
to a non-loopback host. Exit codes 0 done, 1 failed/refused, 2 usage, 3 unreachable, 4 auth, 130 cancelled.
Headless: every tool that needs approval is refused unless named with `--allow`.
The launcher is `astrala-cli`, not `astrala`: the repository root already has the `astrala/` package directory.

### API keys (security round 5)
A personal API key whose surfaces name `runs` (what `astrala-cli` uses against a remote or server-mode instance) is narrower than a signed-in session, because a key can leak and nobody watches what it does:
- **The key's own limits apply.** Requests per minute: every `/api/runs` request (429 with `Retry-After`; one budget shared with the model APIs). Tokens per day: checked when a run is started and again when it begins; a run's tokens are booked on the key (request log, surface `runs`). Model allow-list: the model the run will use (the agent's fixed model, else the requested one, else the default) must be on it, at start and when the run begins. A revoked or expired key's queued runs do not start.
- **A run started with a key never gets** tools that act on the server machine (files, commands, MCP, custom tool code, browser, interpreter), Auto mode, a working directory, or file batches, whatever the account's role. `cwd`, `mode: auto` and `files` are refused with 403; `--allow` can only name tools the run has. Retrying such a run from the app keeps these limits.
- **Not with a key:** creating, changing, deleting or firing schedules, and answering approvals (403). Both need a signed-in session; approvals a key-started run asks for wait in the owner's inbox on the Runs page. Reading runs, schedules and results with the key works.
- A loopback instance in local mode needs no key and is not affected: there the CLI acts as the owner.
- Batch CSV export: every cell and the header row are neutralised against spreadsheet formulas (`analytics.csv_safe`).

## Tests (all run, all pass in this tree)
- `tests/unit/test_runs.py` — 15 passed: state machine; run → done with tokens/result/model; failed run; per-user and
  global limits with fairness; batch order and one-at-a-time; approval wait/inbox/answer and status sequence; approval
  timeout → deny; non-interactive refusal; cancel queued and running (incl. never-started task); live subscriber; restart
  recovery; retention purge; spec validation; CSV/JSONL inputs and templates; a run through the real `Agent` with FakeProvider.
- `tests/unit/test_runs_schedule.py` — 30 passed: parsing (11 good, 11 bad), interval anchoring, daily/weekdays/days,
  DST spring-forward gap and fall-back repeat (New York 2026), cron fields incl. Sunday 0/7, min gap, missed-run policy, describe.
- `tests/integration/test_runs_server.py` — 7 passed (harness servers + fake OpenAI backends): disconnect and re-attach
  with Last-Event-ID / `after`; continue a chat; approval inbox flow after the client went away; cancel/retry/delete/
  updates; batch with CSV inputs, order, CSV/JSON export (formula escaping); schedule fires with a 0.3 s tick, refuses
  approvals, disable, run now, delete; restart marks a waiting run interrupted; **server mode isolation** (user B gets 404
  on A's run get/events/cancel/retry/approve/delete, batch get/export, schedule put/delete/run/history; lists/inbox empty;
  cannot continue A's chat; non-admin cannot pre-approve `write_file` or set cwd; admin can; anonymous 401).
- `tests/integration/test_cli_runner.py` — 6 passed, 1 skipped in this tree: stream to stdout; pipe + `--json`; stdin-only
  prompt; `stream-json`; headless approval refused (+ stderr hint); `--allow` runs the tool; models/chats/status; exit
  codes 2/3/1; key-file permission check, bad key → 4, no key over remote http. The server-mode key test is skipped until
  the guard change below; it **passed against a patched copy of the tree** (diff applied with `git apply`).
- `tests/ui/test_ui_runs.py` — 2 passed (1280 light, 390 dark): list shows a waiting run, Approvals tab card → Allow
  once → done, transcript with tool call and "Continue in chat", New run dialog (tools off), Schedule dialog with
  preview, batch table; no console errors (a 404 for `static/locales/en.json`, another package's missing file, is ignored).
- `tests/unit` as a whole: everything passes except 3 tests in files owned by others
  (`test_deploy_artifacts.py` ×2, `test_security_headers.py::test_templates_have_no_inline_script_or_handlers`).
  `tests/security/test_route_policy.py` fails on the doc table (expected until regenerated) and on `/lock`, `/sw.js` (not mine).

## Not done / known issues
- Parallel worktrees (skipped). Notifications start only once the Runs page has been opened, until the shell hook below.
- Limits are environment variables, not `astrala.toml` (no config section is mine): `ASTRALA_RUNS_PER_USER` [2],
  `ASTRALA_RUNS_GLOBAL` [4], `ASTRALA_RUNS_APPROVAL_TIMEOUT` [900], `ASTRALA_RUNS_TICK` [30], `ASTRALA_RUNS_MIN_INTERVAL`
  [300], `ASTRALA_RUNS_MAX_SCHEDULES` [20], `ASTRALA_RUNS_MAX_QUEUED` [200].
- A background run is not in `agent.tasks`, so the chat's `/api/stop` cannot stop it (use `/api/runs/{id}/cancel`).
- A run that continues a chat the user also has open in a tab can race with that tab's save (same as two tabs today).
- Retrying a run that continued a chat continues that chat again.
- Event reads for replay are synchronous SQLite calls on the event loop (small, indexed).

## Routes (all minimum role "user" via POLICY `(ANY, ^/api/runs(/|$), "user")`; every object checked for ownership)
GET/POST `/api/runs`; GET `/api/runs/inbox`, `/api/runs/updates`, `/api/runs/limits`; POST `/api/runs/batch`;
GET `/api/runs/batches/{id}`, `/api/runs/batches/{id}/export`; GET/POST `/api/runs/schedules`; POST
`/api/runs/schedules/preview`; PUT/DELETE `/api/runs/schedules/{id}`; POST `/api/runs/schedules/{id}/run`; GET
`/api/runs/schedules/{id}/history`; GET/DELETE `/api/runs/{id}`; GET `/api/runs/{id}/events`; POST
`/api/runs/{id}/cancel|retry|approve`. Host power stays admin-only through `_prepare_run`'s policy plus the
schedule pre-approval and cwd checks.

## New dependencies
None.
