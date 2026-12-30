# Astrala 3 — status after round 5 (sixteen feature packages, deployment verified, security review)

> **Current code base (2026-12-10).** Astrala is now one C++ program, `astrala-server`, with the engines in
> `astrala-engine` (llama.cpp, whisper.cpp, stable-diffusion.cpp, acestep.cpp from pinned sources) and the helper
> programs in C++; the Python app, its requirements and its pytest suites were removed after their tests were ported
> (`cpp/tests/PORTED_UNIT_UI.md`, `cpp/tests/http_suite/PORTED.md`). Removed with Python: MLX models, MLX conversion,
> text-to-speech and voice cloning, 3-D generation, and the Docker image. The sections below are the history of the
> Python app (its test counts, `tests/run_all.sh`, `pip-audit`); build and test the C++ app as the README says, and
> see `cpp/docs/status/` for the state of each C++ library.

Round 5 was built by parallel subagents in one tree, one package each, integrated by a lead session. Each package has
its own handoff in `docs/status/<package>.md` (what it does, routes and roles, tests, what is not done). This section
is the summary; the earlier phases follow unchanged below.

## Simple and Advanced mode (2026-12-29)

- The interface starts in **Simple mode**; Settings → Advanced mode shows every control and page, per account. It changes
  what is shown, not what is stored. Large pages are split into folders of modules. Rules and layout:
  `docs/ARCHITECTURE.md`, "Web interface".
- **Tests:** the browser suite gives its accounts Advanced mode (`uikit.hpp`, `AccountMode`). New `mode_ui_test.cpp`:
  default mode, the switch and its storage, per account in server mode, every page in both modes at 1440 and 390 px,
  and choosing Medium reasoning. Run on macOS with Chrome 159:
  all 136 browser tests pass, 22 of them on a second run: on a busy machine a Debug build needs over 8 seconds for one
  password check, and tests of one file cannot run at the same time (they share a folder).
  The security, integration and HTTP suites pass, with three skipped (`test_round6_generators`, `test_round6_supply`,
  `test_protect_bundle`), except that in `integration.test_api`, `test_knowledge_base_end_to_end` fails, also from
  before.
  `sched_queue_events_report_position_and_loading` depends on a 40 ms pause and fails now and then on a busy machine.
- **Parallel subagents (2026-12-29):** several `delegate` calls in one reply run at the same time. llama.cpp gets one
  context pool for all conversations (`memfit.cpp` `grow_pool`: up to 524,288 tokens, a quarter of the spare memory and
  at least 4 GiB stay free, nothing with a memory budget, a draft model or the preset's own `parallel`);
  `feat_agent/subagents.cpp` divides it, `StreamOptions::shared_context` lets those requests run side by side in the
  scheduler. Guarded runs keep one subagent at a time. Settings: `subagent_parallel`, `subagent_context`.
- **Not run:** the tests that need a real model, a real model on the new llama.cpp pin, Linux and Windows.

## After round 5 (2026-12-09): where things stand

- **Added:** video, 3-D, speech, voice and music generation; management tools for agents; the Mac menu bar app;
  safe-weights-only model handling; one update check for the app itself; licensing (`docs/LICENSING.md`); HTTPS only
  and short sessions in server mode (`docs/DEPLOYMENT.md`).
- **Security:** review round 6 and a second penetration test, all findings fixed (`docs/SECURITY.md`, "Round 6 review
  and second penetration test").
- **C++ rewrite (in progress, `cpp/`):** twelve foundation libraries and the server core are finished with tests; the
  feature packages are being ported. The Python app remains the shipping application and the specification until the
  whole Python HTTP test suite passes against the C++ binary. State per package: `cpp/docs/status/`.

## Round 5: what was added

| Package (handoff file) | What it adds |
| --- | --- |
| engines | Settings → Engines and open source: every engine and library with its GitHub repo, installed and latest version, version picker (newer or older), change preview, snapshot and automatic rollback, official llama.cpp releases as selectable runtimes, restart from the browser. Admin only; in server mode needs `[updates] allow = true`; off in containers. |
| imagegen | Local image generation and editing with Qwen-Image 2.1 Turbo (GGUF) through stable-diffusion.cpp, kept outside the Python environment (`engines/sdcpp/`); the Create page (`#/create`); `/v1/images/generations`, `/v1/images/edits`, `/v1/rerank`; other model kinds are recognised and labelled "not runnable here" with the reason. |
| lanserve | Settings → Agents on your network: a second listener (default port 8790) that serves only published agents (hosted page, widget, web-key API). `--agents-lan [PORT]`. |
| docker | Dockerfile, compose (default, tls with Caddy, admin, ollama profiles), nginx example, systemd unit and launchd plist all run or validated; `tests/deploy/` repeats the checks (`tests/run_all.sh --deploy`). |
| workspace | Projects, persistent memory with tools, skills, custom slash commands (also in the chat `/` menu), hooks (admin only). |
| dataops | Backup & restore (optional encryption, schedules, validated restore with a safety backup), per-user export and delete, secret redaction in logs and (opt-in) exports. |
| flows | Agent Studio → Flows: visual topic flows that run across turns in chat and in published agents. |
| actions | Connections with a secrets vault, HTTP actions as agent tools, OpenAPI import, agent-to-agent handoff, triggers (schedule, webhook, folder watch). |
| studiotest | Agent Studio → Test: traced test pane, test suites, guardrails on every channel, eight starter templates, environments with promote and roll back, solution export/import. |
| knowledgex | Reranking, query rewriting, parent-section retrieval, filters, more formats (PPTX, EPUB, EML, RTF, JSON, HTML), OCR, crawler, watched folders, chunk editor, citations with positions, retrieval test sets, chat-with-this-file. |
| modelsx | Settings → Memory & performance: will-it-fit estimates and RAM budget, unload on memory pressure, battery mode, benchmark, blind arena, favourites/notes/disk usage, update check, template viewer, routing rules, convert to MLX, LoRA manager. |
| insights | Analytics tabs: Performance (latency breakdown incl. queue wait), Usage, Energy & cost (estimates), System (live), Admin, Alerts and scheduled reports. |
| devtools | Workbench (admin): file browser, Git panel with per-hunk staging, Review mode for an agent run's changes, command runner, one-click tests. |
| runs | Background runs with replayable transcripts and an approvals inbox, batches, schedules, and `./astrala-cli`. |
| mcpx | Local (stdio) MCP servers, tool pinning and description sanitising, Astrala as an MCP server at `/v1/mcp`, `python_run` code interpreter (macOS sandbox), headless `browser_open`, screenshot and clipboard tools. |
| appx | Rail with pin/reorder and a More sheet (bottom bar on phones), installable app with offline page, theme presets and custom accent, eight languages incl. right-to-left, first-run tour, app lock (local mode), `Astrala.app` builder. |

## Round 5: verified by the lead in the running app (real data, port 8080)

- Engines page: Check all, version picker, change preview, a real update (mlx-audio 0.6.9 → 0.6.10), restart from the
  browser, page back with the new version. Speech tests pass on 0.6.10.
- Create page: one 1024×1024 image with Qwen-Image 2.1 Turbo, 8 steps, 76.6 s, matches the prompt including the sign
  text; engine process gone and no model loaded afterwards.
- LAN listener: on at 192.168.1.126:8790, `/healthz` 200, the app shell, `/api/*`, `/v1/*` and app scripts 404, foreign
  Host 403, main port unreachable from the LAN address; port closed again when switched off.
- Real data was backed up first (`.backup/astrala-3.0-data-before-round5-20261208.tgz`); schema went 2 → 3 with the same
  row counts before and after.

## Round 5: security review

Five reviewers (Claude Fable 5.2), then four fixers, then the lead's own fixes. Full account: `docs/SECURITY.md`,
"Round 5 review". Nothing critical; three high findings (trigger runs with host tools, the browser tool without an
address guard, the code-interpreter sandbox starting from "allow"), all fixed; about forty medium and low findings
fixed; what is left open is listed there. Regression tests: `tests/security/test_round5_*.py`.

Behaviour that changed because of the review (worth knowing when something "used to work"):

- A webhook, schedule or folder trigger no longer gets file or command tools unless the local owner or an admin
  pre-approved them for that trigger. Trigger runs, arena battles and API-key runs count against quotas.
- API keys with the "runs" surface cannot create schedules or answer approvals, and their runs never get host tools.
- `POST /api/modelsx/template/render` is admin only. Signed webhooks need a timestamp and refuse replays.
- With deny rules for `run_command` set, a command whose program is computed at run time (`$X -rf`) is refused.
- A user of someone else's shared agent can no longer replace its instructions with a per-chat system prompt.
- While the app lock is on, `/v1/*` and `/ollama/*` answer 423 (published agents with a web key still work).
- Refused requests from nobody are no longer written to the API log.
- Restoring an uploaded backup switches new hooks and local MCP servers off until the owner turns them on.

## Round 5: tests after the fixes (2026-12-09)

`tests/run_all.sh`: unit 1723 passed; security 218 passed; integration 241 passed (5 deselected: real-model tests
that run in their own stages); real model 14 passed; other real models (image generation, conversion, model tools)
4 passed; browser 94 passed. Docker deployment checks (`tests/deploy -m deploy`) passed on the fixed code. The full
run had one outdated assertion and one broken stage definition; both were corrected and those stages rerun. Three
small UI changes made after the full run were covered by rerunning the app-shell and chat-command browser tests.

## Penetration test (2026-12-09)

Attack over HTTP against scratch instances (server mode with five accounts, local mode, LAN listener); table of what
was tried in `docs/SECURITY.md`, "Penetration test". About 55,000 requests. No way in was found: no role bypass, no
access to another account's data, no injection, no file read outside the public folder, no server-side request to an
internal address. Four defects found and fixed (one medium: redacted access-log lines were lost; three low). Done by
the assistant that built the app, not by an independent tester.

## Round 5: not done, not verified

- Audio sent into a chat is not wired (llama.cpp accepts it for LFM3-Omni; checked by hand only).
- No keep-warm for the image model; a chat request arriving during an image job can load a chat model next to it.
- Other image families (FLUX, Z-Image, SDXL) are recognised, not runnable. Fine-tuning from chats: not built.
- Flows: a flow handoff does not return to the caller; the chat UI does not show flow trace events.
- LAN listener: plain HTTP only, no per-agent switch. Restore: the server must be restarted by hand afterwards.
- MCP: no OAuth client flow; MCP prompts and resources have an API but no chat UI.
- Workbench: no push/pull/fetch; the Git panel needs the repository's top folder. Runs: no parallel worktrees.
- Not verified: restart-from-browser under `start.command`/launchd/systemd; `Astrala.app` was built, never launched;
  "Open at login" never loaded into the real launchd; Docker on amd64; a real ACME certificate; a real Entra tenant;
  Ollama in compose (config validated only); PostgreSQL (SQLite only).
- Several features wrap methods on running instances instead of using a seam (`studiotest` guardrails on
  `agent.run`/`manager.stream`, `mcpx` on `agent.mcp`): works and is tested, but couples to private names.


# Earlier: status after phase 4 (authentication review, remaining findings)

Phase 4 added no features. It reviewed the authentication code that phase 3 could not, fixed what was wrong, and
closed the findings phase 3 had left open. Detail: `docs/SECURITY.md`, sections "Findings" and "Authentication
review" (what was wrong, what was checked and found correct, residual risk). This section is the handoff.

## Phase 4: what was done and tested

| Item | What changed | How it was tested |
| --- | --- | --- |
| Authentication review | Read by the lead (not delegated): `astrala/auth/*`, the guard and token code in `server.py`, `security.py`, signing in `publish.py`, auth config, `selfcheck.py`. Ten findings AUTH-1 … AUTH-10, all fixed. | `tests/security/test_auth.py` (23). Run once against the unfixed code: 19 of the then 22 failed there (see SECURITY.md for the three that did not). |
| Phase-1 auth items 2–6 | (2) lockout under parallel attempts: atomic limiter, attempt reserved before the password check (AUTH-1). (3) one public code per outcome class after a failed single sign-on (AUTH-2). (4) provider id escaped in logs (AUTH-3). (5) an unverified address claim is set aside when a provider proves the owner; nothing is merged (AUTH-4). (6) ID-token provider without issuer refused at start and at run time (AUTH-5). | Same file; `tests/unit/test_oidc.py` adjusted (its helper now checks the public code in the redirect and the reason in the log). |
| Other auth fixes | Personal Microsoft accounts not treated as verified (AUTH-6); `--create-admin` vouches for the address, ends sessions, tightens the data folder (AUTH-7); non-ASCII `?token=` no longer a 500 (AUTH-8); scrypt p=3 with rehash at next sign-in (AUTH-9); self-check warning for secret files others can read (AUTH-10). | `test_auth.py`; `test_server_mode.py::test_create_admin_command` (runs the command in a scratch folder); `tests/integration/test_apicompat.py` (the token case, seen failing with 500 on the old `server.py`); `tests/unit/test_passwords_totp.py`. |
| AZ-3, `/v1/models` | A key's model list applies to embeddings, speech, images, transcriptions; `/v1/models` filtered. | `test_server_mode.py::test_model_restricted_key_on_every_model_endpoint` |
| AZ-2 (rest) | Disabling, deleting or setting aside an account unpublishes its agents; deletion also disables their web keys. | `::test_published_agent_is_unpublished_with_its_owner` |
| EXEC-7 | File tools, `@` mentions and the mention picker do not read the data folder. | `test_findings.py::test_read_tools_and_mentions_leave_the_data_folder_alone` |
| NET-3 (rest) | The large body cap needs a credential that checks out. | `::test_large_body_cap_needs_a_real_credential` |
| AZ-4, AZ-5 | A shared agent keeps its owner's mode and tool switch; no server paths or provider addresses for non-admins. | `::test_shared_agent_limits_cannot_be_lifted_per_request`, `::test_server_locations_are_for_administrators` |
| DEP-1 | `requirements*.txt` pinned to the installed versions; `constraints.txt` = the whole tested environment. | `pip install --dry-run` resolves to the installed set; `pip-audit -r requirements.txt`: no known vulnerabilities (2026-12-07). |

The six tests for the phase-3 leftovers were also run once against the code before their fix: all six failed there.

## Phase 4: not done, not verified

- No sign-in against a real identity provider (Microsoft, Google, GitHub, Apple …) in any phase: only the mock
  in `tests/mock_oidc.py`. AUTH-6 rests on reasoning about Entra, not on a token from Microsoft.
- The review was a code read by the authors, not an external penetration test.
- No admin-page control for `email_verified` (API only: `PUT /api/admin/users/{id}` `{"email_verified": true}`); the
  admin page was not opened in a browser in this phase beyond the existing UI tests. A set-aside account shows up
  in the user list as disabled with an address ending in `@set-aside.invalid`.
- EXEC-6 still has no test; EXEC-5 stays accepted; DEP-1 has pins but no hashes; the Linux/Docker install was never run.
- Still open from phase 3: the Admin → Security tab was never opened in a browser.
- No large model was loaded in phase 4. The real-model stage used the small LFM3 GGUF and the speech models only.

## Phase 4: decisions

- **Set aside, never merge** (AUTH-4): a verified provider identity wins the address from an unverified local
  account; that account is disabled and re-addressed, the owner starts empty. Cost: someone who registered with a
  password and later uses single sign-on loses access to the first account until an administrator sorts it out.
  Not applied to administrators, nor when `auto_provision` is off.
- Public sign-on error codes: `failed`, `no_account`, `not_permitted`, `provider_unreachable`, `provider_error`,
  `email_unverified`, `email_required`, `rate_limited`. Internal codes exist only in `AuthError.code` and the log.
- A login attempt occupies a slot while its password is being checked; requests beyond the limit during that time
  get 429 `rate_limited` (retry after 2 s) instead of being checked.
- Re-enabling an account does not republish its agents.
- A request may make a shared agent stricter (Plan, tools off), never looser, unless the caller owns it or is an admin.
- Behaviour change for operators: a `[[auth.oidc]]` entry with `jwks_uri` and no `issuer` no longer starts
  (presets with a built-in issuer excepted). Password hashes are rewritten with p=3 at each user's next sign-in.
- Dependencies are pinned; updating one is: change the pin, run `tests/run_all.sh` and `pip-audit`, commit.

## Test run at the end of phase 4

`tests/run_all.sh` (all stages) on the final tree: unit 900 passed, security 72 passed, integration 140 passed
(2 deselected), real 14 passed, ui 37 passed, no stray processes (log: `.scratch/run_all_phase4_final.log`, not in git).

The suite was run three times in this phase. The first run was green. The second had one failure in the real stage,
`test_memory_real.py::test_llamacpp_is_unloaded_right_after_the_reply_and_memory_is_freed`: the flaky spot phase 3
reported. Cause: the test looked once for the old process id right after the process left the command-line match,
before the server had reaped it. The test now waits up to 10 s for the pid to disappear (test change only; the
llama.cpp provider was not touched). After that the real stage passed twice on its own and the third full run was
green. `test_smoke_real_model.py` was the other test phase 3 saw fail once; it did not fail in phase 4 and was not changed.

---

The sections below are the phase-3 handoff, unchanged except where phase 4 is mentioned.

# Status after phase 3 (security review and hardening)

Phase 3 added no features. It reviewed the code for security problems, fixed what it confirmed, and wrote
`docs/SECURITY.md` (threat model, architecture, every finding with status and test, route/authorization table,
operator duties, checklist). Read that file for the detail; this section is the handoff.

## Phase 3: what was done and tested

| Item | What exists | How it was tested |
| --- | --- | --- |
| Route map | `tools/route_table.py` builds the method / path / role / CSRF / limit table from the running app (186 pairs) and writes it into `docs/SECURITY.md`. All routes are now named in `astrala/access.py` (32 used to rely on the admin-only default). | `tests/security/test_route_policy.py` (5: unnamed route fails, public routes are the documented ones, host routes admin-only, doc table current). |
| Fixes for review findings | AZ-1, EXEC-1, NET-1, NET-2, WEB-1 (high); WEB-2, NET-3 (part), EXEC-3, EXEC-4, AZ-2 (part) (medium); NET-4, EXEC-6, ROUTE-1 (low). See the table in `docs/SECURITY.md`. | `tests/security/test_findings.py` (unit level), `test_server_mode.py` (6, real server-mode instance with accounts of each role), `test_markdown.py` (Node). 42 tests in `tests/security/`, a new stage in `tests/run_all.sh`. |
| Hardening | `security.BodyLimitMiddleware` (request size before parsing), fallback CSP on any HTML without one, `/static/index.html` redirects to `/`, API keys confined to `/v1` and `/ollama`, `astrala/selfcheck.py`: data folder set to 0700/0600 at start, server mode refuses to start on a network address without TLS or a trusted proxy (override `server.allow_insecure_http = true`), with wildcard `trusted_proxies`, or with `cookie_secure = false` on the network; local mode refuses a `--token` shorter than 16 characters. `GET /api/admin/security` and Admin → Security tab list the checks. | Unit tests for the checks and the refusal logic; the route by an integration test. **The Admin → Security tab was not opened in a browser** the refusal was also seen once by hand: `server.py` with `host = "0.0.0.0"`, no TLS, no proxy exits with code 2 before listening. |
| Dependencies | `pip-audit` (installed into `.venv`): no known vulnerabilities in the installed environment on 2026-12-07. `regex` added to `requirements.txt` and `requirements-server.txt` (bounded topic patterns; it was already installed). | Ran it. |

## Phase 3: not done, not verified

- (Phase 4: the authentication review was done and the items that stood here — the auth review, AZ-3, EXEC-7, AZ-4,
  AZ-5, DEP-1, the rest of NET-3 and AZ-2 — are fixed; see the top of this file. EXEC-5 stays accepted.)
- EXEC-4 was tested at unit level only; EXEC-6 has no test. Regression tests were not run against the unfixed code
  (except AZ-1, where an existing test asserted the old behaviour and was changed).
- Reviewers' proof scripts live in `.scratch/review/` (not in git).
- No large model was loaded in phase 3. `.stable/` still does not exist and nothing listens on port 8080; the real
  `data/` folder was not read or written.

## Phase 3: decisions

- A personal API key works on `/v1/*` and `/ollama/*` only (it used to reach the account's own `/api/*`).
  `tests/integration/test_isolation.py` was changed accordingly.
- In server mode knowledge URL sources are fetched through the SSRF guard for every role, admins included: an admin
  can no longer index an intranet page by URL (upload the file instead).
- Topic patterns: repeated groups, back-references, look-around and more than three repeats are refused (the pattern
  is dropped when the agent is saved); matching looks at the first 4000 characters of a message.
- A command containing an unquoted parenthesis never matches an "always allow" rule (it asks every time).
- Five reviewers instead of nine: areas were merged to fit the budget (authn+crypto, authz, code execution+prompt
  injection, web, network+abuse); dependencies and the route map were done by the lead.
- Behaviour change for operators: a server-mode config that binds a network address without TLS and without
  `trusted_proxies` no longer starts. `deploy/astrala.server.example.toml` already lists a proxy.
- Behaviour change for operators (2026-12-09): sessions are short by default: signed out after 30 minutes without
  activity and 12 hours after signing in (`auth.session_idle_minutes`, `auth.session_absolute_hours`; they were 12 hours
  and 14 days). The page's own polling no longer counts as activity; an agent answering in the open tab does
  (`auth.session_active_while_running`). Behind a TLS proxy, a request the proxy reports as plain http is redirected or
  refused. Built-in TLS is 1.2+ only, and `server.http_redirect_port` opens a redirect-only plain-HTTP port. Tested by
  `tests/security/test_https_sessions.py`, `tests/integration/test_tls.py`, `tests/unit/test_tlsredirect.py`,
  `tests/unit/test_sessions.py`, `tests/ui/test_ui_idle.py`.

## Test run at the end of phase 3

`tests/run_all.sh` (all stages): unit 899 passed, security 42 passed, integration 140 passed (2 deselected),
ui 37 passed, no stray processes. The real-model stage had **2 failures in that run**
(`test_smoke_real_model.py::test_real_model_chat_tool_api_and_idle_unload` and
`test_memory_real.py::test_llamacpp_is_unloaded_right_after_the_reply_and_memory_is_freed`: the llama.cpp process
was still exiting when the test looked). Run again on its own, the stage passed twice (12/12 for those two files,
then 14/14 for all four). Treat the unload timing as a known flaky spot under load; phase 3 did not change the
llama.cpp provider.

---

The sections below are the phase-2 handoff, unchanged except where phase 3 is mentioned.

# Status after phase 2

Handoff for the next phase (a fresh session). "Tested" means the named tests were run and passed in this
phase; the full run at the end of the phase is recorded under "Test run at the end of phase 2".

## Read this first

1. **Importing `server` migrates and opens the data folder.** Every ad-hoc command that imports the app must
   set `ASTRALA_DATA=$PWD/.test-data/<name>`; start servers only through `tests/harness.py`. pytest is safe
   (`tests/conftest.py` forces a scratch folder). In phase 1 this rule was broken once and the real `data/`
   was migrated and then restored byte-identical from the automatic backup (archive kept in
   `.test-data/real-data-incident/`).
2. **`.stable/` does not exist and nothing listens on port 8080.** Phase 1 found it missing (cause unknown);
   phase 2 found the same state at its start and did not recreate it or start anything on 8080. To bring the
   old version back: `git archive a20d887 | tar -x -C .stable` (Orrery 2.0 sources and `bin/`), launch command
   in `.claude/launch.json` (`orrery-stable`). The real `data/` folder was not read or written in phase 2.
3. Delegated workers that start their own workers burn the budget; phase 2 forbade it in every brief
   (`.scratch/BRIEF_COMMON.md` is the brief that worked — reuse it).

## How phase 2 is put together

New features live in **feature modules** (`astrala/features/<name>.py`, loaded by `astrala/features/__init__.py`):
each brings its routes, its access-policy entries (`POLICY`, appended with `access.register` so existing rules
win and an unclassified route stays admin-only), its tables (`SCHEMA`, idempotent), optional `startup`,
`shutdown`, `maintenance`. A module that fails to load is skipped and listed in `/api/status` → `features`
(admins). Agent tools from features register with `Agent.register_tool`. In the browser: pages in
`static/js/pages/`, Settings sections in `static/js/settings/<name>.js` (list in `settings.js` `EXT_FILES`),
per-feature CSS loaded with `core.js` `loadCss`.

Loaded modules: `media`, `apicompat`, `chatcore`, `chatx`, `rules`. `workspace` and `dataops` are names reserved in
`MODULES` for backlog items 5 and 6 and do not exist.

## Done and tested in phase 2

| Item | What exists | How it was tested |
| --- | --- | --- |
| Phase-1 leftover: published agents | Publish tab in the Agent Studio (publish/unpublish, "draft differs", versions + rollback, address, web keys with the secret shown once, rotate/revoke, limits, snippets, icon, overview, recent conversations), hosted page `/a/<slug>` (per-agent page key without a secret; signed bootstrap token exchanged same-origin for a visitor session; limits apply), widget `static/widget.js` + `/embed/<slug>` (frame-ancestors = the key's origins), `docs/PUBLISHING.md`. | `tests/integration/test_publish.py` (16, server mode: keys, expiry, rotation, origins/CORS, rate limit and quota, conversation binding, admin-only host tools, SVG sanitising, overview numbers, isolation, a web key confined to the public surface); `tests/ui/test_ui_publish.py` (2, Chrome: publish from the tab, hosted page at 1280/390, widget from an allowed and a refused origin). No backend bug was found. |
| Phase-1 leftover: admin and account UI | `#/admin` (server mode, admins): users (search, role, enable/disable, quotas, unlock, reset link, sign out everywhere, delete, add), invitations (one-time link, list, revoke). Settings → Account: profile (read-only), change password, authenticator enrol/remove (key and `otpauth://` link, no QR), sign out other sessions. | `tests/ui/test_ui_admin.py` (6). |
| A1 model types | `hub.classify()` returns `task` (chat, embedding, reranker, stt, tts, image) and an `audio` flag from config/files/Hub metadata; chips and filter on the Models page and in Hub search. Engines in `astrala/media.py`: speech-to-text (MLX Whisper through `mlx-audio`), text-to-speech (`mlx-audio`: Pocket TTS, Soprano; WAV/PCM), image generation through any configured OpenAI-compatible endpoint; one model per kind, own worker thread, idle unload. Routes `/v1/audio/transcriptions`, `/v1/audio/speech`, `/v1/images/generations`, `/v1/embeddings`, `/api/media/status`, `/api/media/files/{id}` (own files only). Agent tool `generate_image`. Settings → Voice & images. Browser module `static/js/media.js`. | `tests/unit/test_media.py` (26), `tests/integration/test_media.py` (5, server mode, isolation), `tests/integration/test_media_real.py` (1, real models: Pocket TTS speaks a sentence, Whisper tiny transcribes it back), `tests/ui/test_ui_media.py` (2). **Image generation was only tested against a stub endpoint; no real image model was run.** |
| A2 other tools can point at Astrala | Anthropic Messages API `/v1/messages` (+ `count_tokens`, an estimate), Ollama API under `/ollama/…`, OpenAI Responses API `/v1/responses` (no `previous_response_id`), next to the existing `/v1/chat/completions`. Model names: exact id → alias pattern (`api_model_aliases`, admin) → default model. Personal API keys with expiry, requests/minute, tokens/day, allowed models and surfaces, usage counters; `x-api-key` accepted. Request log (`api_requests`: no bodies, no credentials; 28 days). `#/api` page: Keys, Usage, Request log, Connect. | `tests/unit/test_apicompat.py` (18), `tests/integration/test_apicompat.py` (9: the official `anthropic` and `ollama` Python clients against a test server — plain, streaming, tools, thinking; 429/401/403 paths; isolation; nothing secret in the log), `tests/ui/test_ui_api.py` (3). Not tried with Claude Code or Open WebUI themselves, and only with the fake models. |
| A3 chat backend | Chats carry `pinned`, `archived`, `folder`, `tags`, `keep` (schema migration 2, additive); `/api/chatlist` (+ facets), `/api/chats/{id}/meta`. Request options on `/api/chat`: `temporary`, `options` (seed, stop, JSON object / JSON schema, grammar), `prefill`, `continue`, per-chat `cwd`, `files` on user messages. Each backend declares what it supports natively (`Provider.request_features`); anything else is reported in a `notice`, stop strings are always cut in the stream. | `tests/unit/test_chatcore*.py` (23), `tests/integration/test_chatcore.py` (5), `tests/integration/test_chatcore_real.py` (1, LFM3 on llama.cpp: schema output validates, same seed → same reply, native prefill, continue merges into one message). MLX seed/prefill and Ollama native prefill were **not** run against real backends. |
| A3 satellites | Attachment text extraction (PDF, DOCX, XLSX, CSV, text; nothing stored; entity/zip-bomb guards), share a chat as one standalone script-free HTML file, prompt library with `{{variable\|default}}` (shared prompts by builders/admins), preview canvas for HTML/SVG/Mermaid/LaTeX in a sandboxed frame with its own CSP (no network, cookies, storage or parent access; Mermaid 12.4.1 and KaTeX 0.19.1 vendored, loaded only inside the frame), Compare page with council mode, votes and saved runs. | `tests/unit/test_chatx.py` (32, incl. hostile Markdown/transcripts), `tests/integration/test_chatx.py` (6, isolation), `tests/ui/test_ui_chatx.py` (6, incl. the sandbox escape attempts). |
| A3 chat page | Branching (`chat.tree = {forks}`; edit, regenerate and "Branch from here" keep siblings; `‹ n/m ›` switcher; overview dialog, `/branches`; at most 24 stored branches per chat, oldest dropped first), sidebar organisation through `/api/chatlist` (pinned group, folder/tag chips, Archived view, per-chat menu incl. "Keep past retention"), Continue, edit a reply, Advanced dialog (prefill, seed, stop, JSON object / schema / grammar; stored per chat), temporary chat, per-chat working directory (local mode / admins), document attachments as chips, Prompts button and `/prompts`, canvas Preview on code blocks, Share as HTML, mic / Read aloud / `/image` when media models are configured, rule-suggestion buttons on the approval card, optional finish beep + notification, retention select in Settings → Data and privacy, welcome text follows the tools the account has. | `tests/ui/test_ui_chat.py` (10: branch by edit incl. reload, organisation menu and filters, temporary chat leaves no row, stop + Continue is one message, seed/stop reach the fake backend, CSV attachment reaches the prompt, Preview button, Share download, mic / Read aloud / `/image` with fake media models, no console errors at 1440 and 390 px). **Not tested in a browser:** the rule-suggestion buttons, pictures from `generate_image` tool results, the cwd field, the finish beep/notification, dark theme. |
| A4 rules, audit, offline | `astrala/rules.py` engine + `astrala/features/rules.py`: per-account allow/deny rules (deployment-wide rules by admins in server mode; deny beats allow; a deployment deny cannot be overridden). `run_command` allows are checked segment by segment and never apply with substitution, file redirection, `sudo`/env wrappers or broken quoting; folder rules for `write_file`/`edit_file` resolve symlinks and `..`; other tools by name. Deny rules hold in Auto mode too; Plan stays read-only; rules never widen a role or published-agent policy. The approval prompt carries up to three narrow "always allow" suggestions and the server saves only a rule it suggested for that call. Audit log (`audit_log`: every tool action incl. refused ones, secret-looking argument values redacted, retention setting, CSV export). Offline switch (`offline`: no web search, web fetch or non-loopback MCP tools). Settings → Rules and audit. | `tests/unit/test_rules_engine.py` (56, incl. bypass attempts), `tests/unit/test_rules_agent.py` (9: Ask/Auto/Plan, forged rule rejected, offline, audit redaction), `tests/integration/test_rules.py` (3, server mode, isolation), `tests/ui/test_ui_rules.py` (2: add and delete a rule in the Settings section). |
| A6 (part) retention | Setting `retention_days` 7/28/90/0 (0 = forever, default 28, admin-only in server mode), per-agent `retention_days` on the agent object (API only, no control in the Agent Studio), `keep` per chat. `db.purge(days, now, agent_days)`. | `tests/unit/test_chatcore.py`, `tests/unit/test_retention.py`. |
| Security fix | With `--host … --token` (local mode on the network) `/v1/*` used to pass without the access token and ran as the owner. Now `/v1` and `/ollama` need the token (Bearer, `x-api-key` or the cookie); published agents' web keys are unaffected. | `tests/integration/test_apicompat.py::test_local_mode_keys_optional_and_token_still_required`. |

## Not done (backlog items not reached, precisely)

- **A1**: local image generation (no `mflux` adapter: installing it would downgrade `transformers` and pull in
  torch), Kokoro (needs `misaki[en]` → spacy, which does not build on Python 3.14; the adapter recognises Kokoro
  repos but it cannot run here), rerank endpoint (rerankers are classified only), sending audio into a chat with
  audio-input models (only the capability flag), webm/opus uploads without ffmpeg (the browser module converts
  recordings to WAV first), a physical microphone was never tested (the UI test feeds a synthetic tone).
- **A2**: (fixed in phase 4: `/v1/models` is filtered for a model-restricted key.)
- **A3**: "continue in chat with this model" from the Compare page; per-agent retention control in the Agent
  Studio. Sound/notification and the cwd field exist but were not exercised by a test. It was not confirmed that the server-side save during a reply keeps `tree`/`options`/`cwd` (the browser's save after each turn does).
- **A4**: the offline switch does not cover shell commands, custom tool code or feature tools (e.g. `generate_image` through a remote endpoint); command chains get no "always allow" suggestion; analytics does not yet label the new approval decisions `rule`, `deny_rule`, `rule_added`.
- **A5** (projects, persistent memory, skills, custom slash commands, hooks): not started.
- **A6**: full backup/restore and secret redaction in logs and exports: not started (retention is done).
- **B 7–10** (flow editor, connectors/vault, test pane/suites/guardrails/environments, knowledge upgrades): not started.
- **C 11** (git, hunks, file browser, terminal pane, background runs, CLI, schedules, stdio MCP, MCP server,
  browser tool, code interpreter, screenshot): not started.
- **D 12–15** (arena, benchmark, convert/quantize, LoRA, memory pressure, analytics additions, PWA, i18n, app
  lock, launcher …): not started.
- Phase-1 leftovers still open: PostgreSQL (not implemented; no Postgres here), Docker image/compose and the
  Caddy/nginx configs were never run, the two large models were not loaded in phase 2 either, no endpoint for a user to edit their own name/email or to list their sessions, an
  admin cannot change a user's email, no branding editor / host-tool opt-in / version notes in the Publish tab
  (API only).

## Known issues

- (Phase 4: the five auth review findings from phase 1 that stood here are fixed: AUTH-1 … AUTH-5 in `docs/SECURITY.md`.)
- The widget key id and the hosted page's bootstrap token are public by design: allowed origins stop framing,
  not scripted calls; only the limits and quotas bound that (stated in `docs/PUBLISHING.md`).
- A previewed page in the canvas can navigate its own sandboxed frame to an outside URL (the browser makes that
  one request); the canvas closes the frame when it happens. Everything else is blocked by the frame's CSP.
- At 390 px the app shell is about 452 px wide (bottom navigation; present before phase 2, now with three more
  rail entries). Pages are usable but scroll sideways slightly.
- The offline switch does not cover shell commands or custom tool code. Only chats marked "keep" survive retention — pinning alone does not.

## Decisions

- Ollama-compatible API lives under `/ollama` because Astrala's own `/api/chat` already exists.
- Local mode: no API key is needed; a personal key may be sent and is then checked and limited, but never
  replaces the `--token` rule.
- Hosted page authentication: per-agent page key without a secret + signed bootstrap token → visitor session.
- Pocket TTS (`mlx-community/pocket-tts`, 240 MB) and `mlx-community/whisper-tiny-asr-fp16` are the recommended
  and tested local speech models (the older `whisper-tiny` `weights.npz` layout fails in `mlx-audio`).
- Media settings, retention, the offline switch and model aliases are deployment settings (admin-only in server
  mode); generating speech/images and transcribing are user-level and count against the account's quotas.
- The branch tree of a conversation is stored inside the chat JSON (`chat.tree`); `chat.messages` stays the
  active path so exports, the recorder and the API are unchanged.
- Dev-only dependencies added: `anthropic`, `ollama` (clients used by tests). No runtime dependency was added;
  `mlx`, `mlx-lm`, `mlx-vlm`, `fastapi`, `uvicorn` were not touched.

## Test run at the end of phase 2

`tests/run_all.sh` (all stages), last run of the phase:

```
==== summary ====
stage                  result                       time
unit                   passed                       13s
integration            passed                       47s
real                   passed                       76s
ui                     passed                       90s

no stray server.py / llama processes
```

Per stage: 899 passed in 11.77s; 140 passed, 2 deselected in 46.98s; 14 passed in 76.22s (0:01:16); 37 passed in 89.35s (0:01:29).

## For the next phase

- Start with A5 (projects/memory/skills/slash commands/hooks) as `astrala/features/workspace.py`, then A6
  backup/restore + redaction as `astrala/features/dataops.py` (both names are already in `features.MODULES`;
  Settings sections `memory`/`data` need adding to `EXT_FILES` in `static/js/settings.js` — note the built-in
  section id `data` is taken, use another id).
- `tools/make_shell_template.py` regenerates `astrala/templates/app.html` from `static/index.html`.
- Only icons listed in `static/vendor/fonts/icons.txt` exist in the vendored icon font.
- Test models live in `~/.cache/huggingface/hub` (LFM3 GGUF) and `.test-data/hf-cache` (SmolLM2, Whisper tiny,
  Pocket TTS; gitignored — re-download if the folder is cleaned).
- Budget note from phase 2: each delegated work package (one worker, 45–90 tool calls, own files, own tests) cost
  roughly 8 % of the phase budget; eight packages plus integration used about 85 %. Plan the package count from that.
