# Astrala security

> **Current code base (2026-12-10).** Astrala is now the C++ server `astrala-server` plus `astrala-engine`; the Python
> app (`server.py`, `astrala/`, the pytest suites) was removed. The review sections below were written against the
> Python app and name its modules and tests; each finding was carried into the C++ port, and the security tests were
> ported to C++ (`cpp/tests/security_suite/`, run by `ctest -L http_suite`; mapping in
> `cpp/tests/http_suite/PORTED.md`). Dependency notes about `requirements*.txt` and `pip-audit` are historical: the
> server has no third-party libraries, and the engines are pinned in `engines/MANIFEST.md`. Request paths with
> control characters are escaped in every log line and never echoed into headers or error pages
> (`cpp/tests/app/path_controls_test.cpp`).

Written at the end of phase 3 (security review and hardening, 2026-12-07) and extended in phase 4 (the
authentication review and the findings phase 3 left open, same date). Read the limits first.

## What cannot be guaranteed

- **No software is unhackable.** This review found and fixed real problems; it did not prove there are none left.
- **The authentication area was reviewed in phase 4 by reading the code**, by the same team that wrote it, with
  tests against a mock identity provider. That is not an external penetration test, and no sign-in against a real
  Microsoft, Google, GitHub or Apple tenant was ever run. See "Authentication review" below for what was checked,
  what was wrong and what remains.
- **Host tools and custom tools are code execution by design** for the roles allowed to use them. An admin (and
  the owner in local mode) who lets an agent run `run_command`, write files or run custom Python is letting it act
  as the server's operating-system account. Approvals, rules and Plan mode reduce accidents; they are not a sandbox.
- **Local models can be manipulated by prompt injection.** Any text the model reads (web pages, files, knowledge
  bases, MCP results) can steer it. Astrala limits what a steered model can do (below); it cannot stop the model
  from being steered, from giving wrong answers, or from repeating what it read.
- Permission rules match command text. Allow rules refuse anything they cannot reason about; **deny rules are
  best-effort** (a command can be respelled, see EXEC-5).

## Threat model

Deployment assumed: server mode on the internet behind HTTPS. Attackers considered: anonymous visitors; signed-in
accounts with role `user` or `builder`; a hostile web page open in a victim's browser (CSRF, DNS rebinding,
framing, cross-origin reads); hostile content reaching the model; integrators or strangers holding a published
agent's web key. Local mode: other web pages and other devices on the network. Out of scope: an attacker with a
shell as the server's account or with admin rights, physical access, the model weights themselves, the upstream
llama.cpp / MLX / Python dependencies beyond a known-vulnerability scan.

## Security architecture

| Layer | Where | What it does |
| --- | --- | --- |
| Request size | `security.BodyLimitMiddleware`, `server._body_limit` | Refuses bodies over 1 MB unless the request carries a session, API key or web key that checks out (looked up from the headers, before the body), over `server.max_body_mb` otherwise (512 MB in local mode), before a handler buffers or parses them; counts chunked bodies too. |
| Host / Origin | `guard` in `server.py`, `security.host_allowed`, `origin_allowed` | Unexpected `Host` refused (DNS rebinding); cross-origin unsafe methods refused except on the keyed public API; forwarded headers believed only from `server.trusted_proxies`. |
| Who is asking | `auth.authenticate` | Session cookie (HttpOnly, SameSite, `__Host-` when Secure) or personal API key; local mode = the single owner. |
| One authorization table | `astrala/access.py` `POLICY` | Minimum role per route; unknown routes are admin-only; **every route is named explicitly** (`tests/security/test_route_policy.py` fails otherwise). API keys are refused outside `/v1/` and `/ollama/`. |
| CSRF | `auth.check_csrf` | `X-CSRF-Token` bound to the session for every cookie-authenticated unsafe request; login/register/invite forms use a form token. |
| Object ownership | handlers: `_my_chat`, `_agent`, `_kb`, per-row `user_id` | Every per-user object is checked against the caller. |
| Tool policy | `access.tool_policy`, `access.shared_policy`, `policy_for` | Host tools, MCP, Auto mode and custom code by role; an agent somebody else owns gets the intersection of its owner's and its user's policy; published agents get a fixed safe set plus what an admin listed. |
| Approvals and rules | `Agent._approve`, `astrala/rules.py` | Ask by default; deny beats allow; allow rules never cover substitution, redirection, wrappers or any parenthesised shell form. |
| One URL-fetch guard | `astrala/netguard.py` `safe_fetch` | Public addresses only, every redirect re-checked, connection pinned to the checked address, no proxy from the environment, size and time caps, uncompressed bodies. Used by `web_fetch` for non-admins and published agents and by knowledge URL sources in server mode. |
| Output | `static/js/md.js`, `h()` text nodes, Jinja autoescape, `sharehtml.py` | Everything is escaped before a tag is produced; generated tags are never re-scanned. |
| Headers | `security.apply_headers`, `security.csp`, `STATIC_HTML_CSP` | Nonce CSP on rendered pages, a strict fallback CSP on any other HTML, `frame-ancestors 'none'` (widget: the key's origins), nosniff, HSTS on https. |
| Startup self-check | `astrala/selfcheck.py` | Tightens data-folder permissions; refuses unsafe server-mode starts; the list is shown in Admin → Security (`GET /api/admin/security`). |
| Model runtime | `providers/llamacpp.py` | `llama serve` bound to 127.0.0.1 on a free port, per-launch API key in a 0600 file, `--no-ui`, `--offline`, argv list (no shell). |

## Findings

Five reviewers were started in parallel (one each for authentication/crypto, authorization, code execution and
prompt injection, web, network/abuse); four reported. Dependencies and the route map were done by the lead.
"Checked" below means: the lead read the cited code and agreed with the report before fixing; the reviewer had run
a proof where the report said so (their scripts are in `.scratch/review/`, not in git). The regression tests were
written with the fix; except for AZ-1 (an existing test asserted the vulnerable behaviour) they were **not** run
against the unfixed code. All fixes are in commit `b5f4c07` unless noted.

| Id | Severity | Finding | Status | Test |
| --- | --- | --- | --- | --- |
| AZ-1 | high | A personal API key worked on every `/api/*` route, so its limits (surfaces, models, rate, tokens) did not apply there; a scoped-down admin key could change settings to Auto mode and reach host tools, MCP and provider routes. | **Fixed**: keys are refused outside `/v1/` and `/ollama/` in `guard`. | `tests/security/test_server_mode.py::test_api_key_cannot_drive_the_app_api` |
| EXEC-1 | high | `POST /api/agents/import` with `agent` as a list of pairs skipped the non-admin stripping: a builder could add server folder/file/URL knowledge sources and a working directory, then read the content back through the knowledge base. | **Fixed**: `agent` must be an object (route and `Studio.import_`), stripping no longer depends on its shape. | `test_findings.py::test_import_refuses_agent_that_is_not_an_object`, `test_server_mode.py::test_builder_import_cannot_smuggle_sources_or_cwd` |
| NET-1 (= EXEC-2) | high | Knowledge URL sources were fetched with a plain client that followed redirects: a builder could read loopback, LAN or metadata addresses through a redirect or DNS change. | **Fixed**: in server mode every knowledge URL goes through `netguard.safe_fetch` (all roles, size-capped). | `test_findings.py::test_knowledge_url_source_is_guarded`, `::test_knowledge_url_redirect_to_loopback_is_refused` |
| NET-2 | high | Topic trigger patterns ran with `re` on the event loop: one builder request with `(a+)+$` froze the whole server. | **Fixed**: `studio.regex_problem` refuses repeated groups, more than three repeats, back-references and look-around; text capped at 4000 characters; 50 ms deadline through the `regex` engine. Some legitimate patterns such as `(ab)+` are now refused. | `test_findings.py::test_runaway_topic_patterns_are_refused`, `::test_ordinary_topic_patterns_still_match_and_are_time_bounded` |
| WEB-1 | high | `/static/index.html` served the whole app without a Content-Security-Policy, which turned WEB-2 into script execution and let Markdown images leak chat content. | **Fixed**: that path redirects to `/`; any HTML response without its own policy gets `STATIC_HTML_CSP`. | `test_server_mode.py::test_static_shell_redirects_and_every_html_has_a_policy` |
| WEB-2 | medium | `md.js` re-scanned tags it had generated, so text the model repeated could put an attribute of its choosing on an `<img>` or link. | **Fixed**: generated tags are stashed behind placeholders. | `tests/security/test_markdown.py` (Node) |
| NET-3 | medium | Bodies were read and parsed before authentication and `server.max_body_mb` was never enforced. | **Fixed**: `BodyLimitMiddleware` (phase 3); since phase 4 the large cap needs a live session, personal key or web key, checked from the headers before the body is read (`server._credential_checks_out`); any other header gets the 1 MB cap. | `test_findings.py::test_body_limit_declared_and_streamed`, `test_server_mode.py::test_anonymous_large_body_is_refused_before_parsing`, `::test_large_body_cap_needs_a_real_credential` |
| EXEC-3 | medium | A saved "always allow" command rule also covered zsh forms that run other commands (`=(cmd)`, glob qualifiers). | **Fixed**: any unquoted parenthesis makes a command ineligible for allow rules. Commands still run with the account's shell. | `test_findings.py::test_allow_rule_does_not_cover_shell_code_forms` |
| EXEC-4 | medium | A builder's shared agent ran scripted-topic tool steps with the *viewer's* tools: an admin using it had `read_file` run unprompted and the result templated into builder-chosen text. | **Fixed**: `access.shared_policy` (intersection with the owner's role). Tested at unit level; the end-to-end scripted-topic proof was not re-run after the fix. | `test_findings.py::test_shared_agent_policy_is_the_intersection` |
| AZ-2 | medium | A published agent kept answering after its owner was disabled or deleted. | **Fixed**: chat turns answer 404 (phase 3); since phase 4 disabling, deleting or setting aside an account unpublishes every agent it owns (hosted page, widget, metadata, visitor sessions and web keys all need a live version) and a deletion also switches the web keys off (`Publisher.owner_gone`). Re-enabling does not republish. The deleted account's agents and chats stay in the database, owned by nobody. | `test_server_mode.py::test_published_agent_stops_when_owner_is_disabled`, `::test_published_agent_is_unpublished_with_its_owner` |
| AZ-3 | medium | A key's model restriction is not applied on `/v1/embeddings`, `/v1/audio/speech`, `/v1/images/generations` (and `/v1/audio/transcriptions`); `/v1/models` listed every model to a restricted key. | **Fixed** (phase 4): the model a media or embedding request will really use is checked against the key; `/v1/models` is filtered. | `test_server_mode.py::test_model_restricted_key_on_every_model_endpoint` |
| NET-4 | low | The fetch size cap applied after decompression (memory spike from a small gzip body). | **Fixed**: `accept-encoding: identity`, not overridable. | `test_findings.py::test_safe_fetch_asks_for_uncompressed_bodies` |
| EXEC-6 | low | `generate_image` was available to every published agent. | **Fixed**: feature tools on published agents need an admin grant. No dedicated test. | - |
| ROUTE-1 | low | 32 routes (providers, presets, MCP, Hub, model memory, files, checkpoints, tool test) were admin-only only because no rule named them. | **Fixed**: explicit rules; a test fails for any unnamed route. | `tests/security/test_route_policy.py` |
| EXEC-5 | low | Deny rules on commands can be respelled (`/bin/rm`, `\rm`). | **Accepted**, documented above as best-effort. | - |
| EXEC-7 | low | The data folder is protected from the write tools only; a role granted read-only host tools, or an admin's `@/path` mention, can read `data/` (settings with provider keys, the database). | **Fixed for the file tools** (phase 4): `read_file`, `list_directory`, `glob_files`, `grep_files`, `@` mentions and the mention picker refuse or skip the data folder, symlinks resolved. `run_command` is a shell and can still read it: that tool is the server account (see "What cannot be guaranteed"). | `test_findings.py::test_read_tools_and_mentions_leave_the_data_folder_alone` |
| AZ-4 | low | A `user` can lift a shared agent's Plan mode / tools-off per request (within the user's own safe tools). | **Fixed** (phase 4): for an agent someone else owns, a request may only be stricter than the agent (admins and the owner excepted). | `test_server_mode.py::test_shared_agent_limits_cannot_be_lifted_per_request` |
| AZ-5 | low | `/api/models` and the chat `context` event show server paths and provider URLs to role `user`. | **Fixed** (phase 4): non-admins get the model list without paths, addresses or process details, and no working directory in `context` unless they have host tools. A model whose *id* is a local folder still shows that id. | `test_server_mode.py::test_server_locations_are_for_administrators` |
| DEP-1 | low | `requirements*.txt` carry no version pins or hashes. | **Fixed in part** (phase 4): direct dependencies pinned to the tested versions; `constraints.txt` is the full tested environment (`pip install -r requirements.txt -c constraints.txt`). No hashes. `pip-audit` on the pinned set: no known vulnerabilities (2026-12-07). The Linux install was never run. | - |

Counts after phase 4: high 5 (5 fixed); medium 6 (6 fixed); low 8 (6 fixed, DEP-1 in part, EXEC-5 accepted). The five
items carried over from phase 1 are AUTH-1 to AUTH-5 in "Authentication review" below, all fixed. The phase-4 tests
for AZ-2, AZ-3, AZ-4, AZ-5, EXEC-7 and NET-3 were run once against the code before the fix and failed there.

Reported as defence in depth and not changed: `run_command` and the llama.cpp child inherit the server's
environment (keep secrets out of it); the models.ini filter for llama.cpp options is a blocklist (admin-only route);
`/readyz` shows the version to anyone; some error events carry `Type: message` text of the underlying exception;
a cross-site POST without an `Origin` header reaches the handler (browsers send one; the CSRF token still applies);
early refusals from the guard and responses with their own CSP lack HSTS/Referrer-Policy; `PUT /api/chats/{id}` and
`PUT /api/me/settings` store unknown keys; the daily token quota is checked before a run, so one run can overshoot.

Checked and found sound by the reviewers (details in their reports): SSRF guard against 26 alternate address
encodings, redirects, pinning; role sweep and path tricks; web keys confined to their agent and published version;
conversation binding; CORS never with credentials; `safe_next` redirects; Jinja autoescape; share-as-HTML; widget
and canvas messaging; custom tools need `author_code`, run in a child with a scrubbed environment; no `pickle`,
`torch.load`, `yaml.load`, `trust_remote_code` or `extractall` in the code base.

Not reviewed: `hub.py` download internals and
`HF_ENDPOINT`; media file ids by running; the SVG sanitiser internals; vendored Mermaid 12.4.1 / KaTeX 0.19.1 beyond
their presence and version files; PDF/zip bombs in attachment extraction; log injection; Docker and proxy configs
(never run in any phase).

## Round 5 review (new feature packages)

Five reviewers (Claude Fable 5.2), one area each, read the code added in round 5 and tried each defect against a
throwaway server: web surface and app lock; backup/restore, engines and model files; code execution, sandbox, Git and
triggers; outbound requests, connectors and vault; access control and quotas. Fixers then changed the code and added a
regression test per finding (`tests/security/test_round5_{web,supply,exec,authz,lead}.py`, about 145 tests). The
web, supply and access-control tests were also run against the code from before the fixes, where those that describe
a defect fail; the execution tests were not checked that way.

Nothing critical. No cross-account read, write or delete on the new routes (about 330 attempts as another builder, a
user and anonymous), and no way to make the server reach private addresses or send a stored credential to another host
in server mode. Three high findings, all fixed:

| Id | What was wrong | Now |
| --- | --- | --- |
| EXEC-1 | A webhook, schedule or folder trigger ran its agent with the owner's full tool policy, so text from outside could make it read files on the machine. | Trigger runs get a published-style policy: no host tools, no MCP, only safe tools plus what the owner pre-approved; host tools only from the local owner or an admin. |
| EXEC-2 | The optional `browser_open` tool had no address guard and no approval in local mode: a page could be pointed at the app's own API or at services on the machine. | Every navigation, sub-request and redirect is checked; this app's own listeners and link-local addresses are refused in both modes; approval is asked; Chromium keeps its sandbox; in server mode it needs the admin switch. |
| EXEC-3 | The `python_run` sandbox profile started from "allow everything". | Starts from "deny everything": no network, no other processes, no reading of the home folder, the data folder or the configuration; writes only in its scratch folder. |

Medium and low findings, fixed unless listed under "left open":

- **Web**: fetch tools and the crawler could read this app's own API in local mode; app-lock back-off could be reset;
  refused anonymous requests filled the API log; formula injection in CSV exports; `/static//index.html`; `/v1` and
  `/ollama` open while the app lock was on.
- **Backup, engines, models**: restore name checks ignored letter case (a crafted archive could delete backups or the
  engine folder); a user could hang the server with a chat template; quotas were counted from rows the user can
  delete (now a separate ledger, `astrala/usage.py`); restore preview did not show executable content and
  "no secrets" backups still held some; "delete my data" left vault secrets.
- **Execution**: Git hardening could be bypassed through a filter name or a nested repository's config; an agent
  hand-off took the callee's wider tool policy; an API key with the "runs" surface could create schedules that outlive
  it, ignore the key's limits and answer approvals; deny rules for `run_command` missed `/bin/rm`, `\rm`, variables.
- **Connectors**: a builder could add a no-approval action to an admin's deployment connection; webhook rate limit
  used the proxy's address and could lock out a valid sender; signed webhooks could be replayed; secret masking missed
  encoded echoes; response size cap applied after decompression; webhook tokens appeared in `server.log`.
- **Access control**: quotas were skipped for trigger runs, arena battles and key-started runs; input guardrails
  checked only the newest message; solution import skipped the vetting that agent import has; an unowned knowledge
  base could be adopted by id; `/v1/mcp` ignored guardrails and had no key surface of its own; a demoted builder's
  triggers kept running; a user of a shared agent could replace its instructions with a per-chat system prompt.

Left open (known, accepted or needing design work):

- Deny rules for commands stop mistakes, not a hostile model: a command whose program is computed at run time is
  refused when deny rules exist, but the real controls remain Ask mode and narrow allow rules.
- Guardrails do not cover `/api/compact` or client-supplied tool-role messages.
- A deleted account's agents stay in the database without an owner (their published pages go offline; the rows
  are not removed).
- The LAN listener for published agents is plain HTTP: anyone on the network can read that traffic.
- The round-5 review was done by reading and local testing. There has been no external penetration test and no test
  against a real identity provider.

## Penetration test (2026-12-09)

An attack over HTTP against throwaway instances on scratch data (never the real `data/` folder): one server-mode
instance with an admin, two builders and two users, one local-mode instance, and the LAN listener for published
agents. Done by the same assistant that wrote the code, with hand-written probe scripts
(`.test-data/pentest/`, not committed); it is not an independent external test. Regression tests:
`tests/security/test_pentest.py`.

What was tried, and held:

| Area | What was sent | Result |
| --- | --- | --- |
| Roles | every route, called by everyone below its minimum role (770 requests) | all refused |
| Guard | 28 path spellings (`//`, `..`, encoded slashes and dots, case, null bytes, public prefix + `..`), odd methods, override headers (`X-Original-URL`, `X-Forwarded-*`, `X-Remote-User`), foreign and look-alike Host headers, request-smuggling shapes | no bypass |
| Sign-in | session fixation, logout and reuse of the old cookie, 13 forged-request variants (no token, another user's token, token in the query, `text/plain` and form bodies, foreign and `null` Origin), CORS reads, role fields in profile updates, wrong-typed and 2 MB credentials, unknown versus known account (same answer, timing within a few milliseconds over four tries), forwarded-address spoofing against the lockout | held |
| Other accounts | one builder made one of everything; another builder, a user and nobody then used those ids on every route with parameters (about 39,700 requests) | nothing read, changed or deleted |
| Injection | 28 hostile strings (SQL, template, shell, traversal, header) in every path parameter, query parameter and JSON body of every non-admin route (about 12,400 requests) | no injection; see PT-2 |
| Files | 580 traversal requests against every file-serving route; source, config, database and dot files | nothing outside the public folder |
| Server-side requests | 31 spellings of loopback, private and metadata addresses (decimal, hex, octal, IPv6-mapped, userinfo, Unicode digits, other schemes) through knowledge sources, the crawler, connections and imports, with a listener on loopback to catch any hit | 0 hits |
| Uploads | traversal and absolute file names, null bytes, HTML, oversized and malformed archives; icons as scripted SVG, HTML, mismatched types, entity bombs | contained or refused; see PT-3 |
| Published agents | script and style injection through every branding field, visitor reading or continuing another visitor's conversation, keys and tokens used on the wrong agent or surface, injected system message, tools and settings on `/v1`, disabled key and unpublished agent, webhook token guessing | held (limiter after 20 failures) |
| Local mode | 15 cross-site request shapes a malicious web page could send, 10 rebinding Host values | state-changing requests refused; see PT-4 |
| LAN listener | app shell, API, static files, path tricks, foreign Host; main port from the LAN address | only the published-agent surface answers |
| Secrets | passwords, session cookies, CSRF tokens and keys searched in the server log; `pip-audit` on the environment | none in the log; no known vulnerable package |

Found and fixed:

| Id | Severity | What was wrong | Now |
| --- | --- | --- | --- |
| PT-1 | medium | When a request line needed redaction (a webhook token, a key in the query), the access-log formatter crashed: the line was lost and a traceback of about 60 lines written instead. A caller could keep requests out of the access log and inflate the log (5,189 such blocks, about half of a 33 MB log, during the test). Introduced by the round-5 token redaction. | The path is redacted in place; one line per request. |
| PT-2 | low | 19 routes answered 500 to wrongly typed JSON fields or numbers too large for the database (no data exposed, no error text returned, but a traceback per request in the log). | Refused with 400 or handled; a rerun of the 12,400 requests gives no 500 and no traceback. |
| PT-3 | low | Builders saw the absolute path of uploaded knowledge files on the server (folder layout, account name). | Non-admins get the file name only. |
| PT-4 | low | Another website, or another web app on the same machine or domain, could send GET requests to the app's own API (it could not read the answers, and state-changing requests were already refused). A cross-site POST without an Origin header reached the handler. | Requests marked cross-site or same-site by the browser, or naming a foreign Origin, are refused on `/api/*` and `/ollama/*` for every method; the published-agent surface keeps its own rules. |

Noted, not changed:

- Five wrong passwords lock an account for 15 minutes, also for its owner with the right password. Anyone who knows
  an email address can keep that account locked. This is the usual trade-off; lower `lockout_minutes` or use single
  sign-on if it matters.
- The limiters work per client address. Behind a reverse proxy, `trusted_proxies` must be set, or every visitor shares
  the proxy's address and one of them can lock out the published agents for all.
- The built-in server accepts very large and very many request headers and tolerates bare line feeds. For exposure to
  the internet put the documented reverse proxy in front; it applies its own limits.

Not covered by this test: TLS and the proxy layer of a real deployment, a real identity provider, load and
denial-of-service resistance, a real model being talked into misusing its tools, script injection in the chat
renderer beyond the existing browser tests, attacks by another user account on the same Mac, and escapes from the
macOS sandbox of the code interpreter.

## Round 6 review and second penetration test (2026-12-09)

**Review.** Four defect-finding reviews by code reading and local proof scripts, after the model-kind, generation,
agent-tool and licensing work: supply chain (model files, engines, updates), generators (image, video, 3-D, audio),
agents and tools, and a cross-cutting pass over every route. They were done by the same assistant that wrote the
code; this is not an independent review. Findings and what was done:

| Area | Findings | Worst | State |
| --- | --- | --- | --- |
| Supply chain | 1 critical, 1 medium, 7 low | a model folder made only of data files could run commands through its chat template | fixed; `tests/security/test_round6_supply.py` (21 tests) |
| Generators | 1 high, 3 medium, 7 low | an audio upload was decoded in full before its length was checked (a small file could use gigabytes of memory) | fixed; `tests/security/test_round6_generators.py` (27 tests) |
| Agents and tools | 3 high, 2 medium, 3 low | `git status` on a hostile folder could run a command; folder checks compared path spellings; a test run started through a management tool kept the caller's full tool policy | fixed; `tests/security/test_round6_agents.py` (26 tests) |
| Cross-cutting | 4 medium, 4 low | generated media had no per-account storage limit | fixed in the three files above |

Found while doing the HTTPS-only work: the web server believed `X-Forwarded-*` headers from any local client when no
proxy was configured (`tests/security/test_https_sessions.py`). Found by the C++ port: a bare line feed in the request
line or Host header could reach the `Location` header of the redirect-only port (`tests/unit/test_tlsredirect.py`).

Found by the C++ port of the conversations code: in server mode the agent and model pickers of the analytics page
listed the agents and models every account had used (names only, no content); they are now limited to the caller's
account (`tests/unit/test_analytics_scope.py`).

A test-suite run is held to the account's requests-per-minute limit by waiting for the window before each turn (at
most ten minutes in all), and to the daily token quota by stopping. One turn can make more than one model call, as a
chat turn can; the token quota is what bounds that.

**Second penetration test.** The first test's probes were run again against fresh throwaway instances, plus new
probes for what changed since (`.test-data/pentest/p9_round2.py`, not committed):

- Role sweep: 875 requests, every route called by everyone below its minimum role; none answered.
- Cross-account access: about 101,000 requests with another account's ids on every route; one combination flagged and
  it is intended (built-in agent templates are shared, the copy belongs to the caller).
- Injection and robustness fuzz: about 14,000 requests; no server error and no leaked error text.
- Request guard, sign-in, CSRF, CORS, Host and DNS-rebinding checks, the LAN listener, published agents and web keys,
  outbound-request rules for knowledge sources and connections, uploads and path traversal: held as in the first test.
- New: password change (current password required, weak passwords refused, other sessions signed out, old password
  dead), redirect after sign-in with 16 hostile `next` values, the idle header, forged forwarded headers, licence
  routes with 17 hostile licence texts, generation admin routes, and the new limits as settings: 91 checks, none failed.
- One defect found and fixed: an `X-Astrala-Idle` header holding a non-ASCII digit (for example a superscript two)
  caused a server error on the caller's own request (`tests/unit/test_auth_routes.py`).

Two checks of the first test were not effective and are now: its password-change probe used the wrong field names, and
its redirect probe had locked its own account out before the redirect was tried.

Not covered, as before: a real TLS proxy deployment, a real identity provider, load and denial of service, a real
model being talked into misusing its tools, another user account on the same Mac, sandbox escapes. The C++ port has
not been attacked yet; it gets its own review when its packages are assembled.

## Authentication review

Phase 4. Method: the lead read all of `astrala/auth/` (3000 lines), the guard and the token handling in `server.py`,
`security.py`, the signing code in `publish.py`, the auth part of `config.py` and `selfcheck.py`, and compared each
with the behaviour listed below; defects were fixed and given a test in `tests/security/test_auth.py` (23 tests).
That file was run once against the code before the fixes: 19 of its then 22 tests failed there. The three that
passed are a no-regression check and two tests whose race did not show on the old code (the same authenticator
code used in parallel; re-authentication one request at a time): those two fixes hold by construction (one atomic
statement), not by a demonstrated failure.

### What was wrong

| Id | Severity | Finding | Fix | Test (`tests/security/test_auth.py`) |
| --- | --- | --- | --- | --- |
| AUTH-1 | medium | The sign-in lockout could be exceeded by sending attempts together: the limiter checked and inserted in separate statements, and a failure was recorded only after the slow password check (phase-1 item 2). The same pattern was in re-authentication, the one-time use of an authenticator code and every other limit built on `RateLimiter` (API key and chat requests per minute, web keys). | `RateLimiter.reserve` tests and inserts in one statement; sign-in and re-authentication take their slot before the check and return it on success. With a limit of 3, 24 parallel wrong guesses now test 3 passwords (all 24 before). | `test_parallel_attempts_cannot_exceed_the_lockout`, `test_rate_limiter_is_atomic_and_releasable`, `test_one_authenticator_code_signs_in_once_even_in_parallel`, `test_reauthentication_attempts_are_bounded_in_parallel`, `test_a_successful_sign_in_gives_its_slot_back` |
| AUTH-2 | low | After a failed single sign-on the address bar carried the internal reason (`/login?error=link_refused`, `not_provisioned`, `account_disabled`, `bad_nonce`, `bad_id_token` …): it told apart "no account", "an account exists but was not linked" and "disabled", and named the token check that failed (phase-1 item 3). | A closed set of eight public codes (`routes.public_sso_code`); the three account outcomes are one code and one message; every protocol failure is `failed`. The reason is in the server log. | `test_sso_redirect_does_not_reveal_account_state`, `test_sso_redirect_does_not_say_which_check_failed`, `test_public_sso_codes_are_a_closed_set` |
| AUTH-3 | low | The provider id from the URL was written to the log unescaped: a line break in it forged a log line (phase-1 item 4). | Quoted, bounded and escaped (`routes._loggable`). | `test_provider_id_cannot_forge_log_lines`, `test_loggable_escapes_everything_unprintable` |
| AUTH-4 | medium | With open registration (or an invitation without a fixed address) anyone could take an address first; its real owner was then refused at single sign-on for good (phase-1 item 5). Merging was rightly refused, but the owner stayed locked out. | When a provider proves the address and auto-provisioning is on, the unverified account is **set aside**: disabled, password, authenticator, sessions and keys removed, address changed to `…@set-aside.invalid`, its agents unpublished; the owner gets a new, empty account. Nothing is merged. Never applied to an administrator; without auto-provisioning the sign-in is refused as before. An admin can vouch for an address instead (`PUT /api/admin/users/{id}` `{"email_verified": true}`), which lets the sign-in link. | `test_squatted_address_goes_to_the_proven_owner_without_a_merge`, `test_an_unverified_administrator_is_never_set_aside`, `test_an_administrator_can_vouch_for_an_address`, `test_set_aside_frees_the_address_and_keeps_it_readable` |
| AUTH-5 | low | Manual endpoints with a `jwks_uri` but no `issuer` were accepted by the configuration; ID tokens were then compared with an empty issuer (failed closed for any real provider; phase-1 item 6). | `config.py` refuses the combination; `OIDC.endpoints` refuses it at run time; the token check requires a non-empty exact issuer. | `test_jwks_without_issuer_is_a_config_error`, `test_issuerless_id_token_provider_never_starts_a_sign_in` |
| AUTH-6 | low | Entra multi-tenant sign-in treated the address as verified for every tenant in `allowed_tenants`, including the consumer tenant (personal Microsoft accounts), where no tenant admin stands behind an address. A verified address links to an existing account and is promoted through `auth.admin_emails`. Whether Microsoft issues such a token with an address the user does not control was not established; the rule was wrong either way. | For the consumer tenant the address counts only with `email_verified`, `xms_edov` or `trust_email`. | `test_personal_microsoft_account_address_is_not_trusted` |
| AUTH-7 | low | `--create-admin` for a second administrator created the account unverified; promoting an existing account kept its sessions; the command left a freshly created database with default permissions until the first start. | The operator's address counts as verified, sessions end, the data folder is tightened by the command. | `tests/security/test_server_mode.py::test_create_admin_command` (runs the command) |
| AUTH-8 | low | Local mode with `--token`: a `?token=` value with non-ASCII characters raised an exception (HTTP 500) instead of a refusal. No bypass. | Compared as bytes. | `tests/integration/test_apicompat.py::test_local_mode_keys_optional_and_token_still_required` |
| AUTH-9 | low | scrypt ran with N=2^15, r=8, p=1, below the current OWASP minimum. | p=3 (the recommended equivalent of N=2^17 at 32 MB); existing hashes are upgraded at the next sign-in. About 0.11 s per check on this machine. | `tests/unit/test_passwords_totp.py` |
| AUTH-10 | low | Nothing looked at the permissions of `client_secret_file` or the TLS key. | Self-check warning `secret_files` (permissions only, never content). | `test_selfcheck_flags_secret_files_others_can_read` |

### What was checked and found correct

Each line names the code and, where one exists, the test file that already covered it (all in `tests/unit/`).

- **Passwords** (`passwords.py`; `test_passwords_totp.py`): scrypt with a 128-bit random salt per hash, parameters stored
  with the hash and bounded on verification, constant-time comparison, the same work for an unknown account or an
  account without a password, 1024-character input cap, policy by length plus a small deny list. No password is logged.
- **Sign-in** (`service.password_login`; `test_auth_routes.py`): one answer for unknown address, wrong password,
  disabled account and SSO-only account; throttling keyed on the submitted address and on the client address; the
  client address comes from `X-Forwarded-For` only behind `server.trusted_proxies` (right-most untrusted hop).
- **Chat templates are programs** (`providers/mlx.py` `_render_sandboxed`; `tests/security/test_round6_supply.py`): a chat
  template is supplied by the model and is rendered only in a sandbox (the transformers renderer or the one in
  `modelsx.py`). A processor's own `apply_chat_template` is never called; a model that cannot be rendered this way is
  refused. Before round 6 a model folder made only of data files could run commands through its template.
- **HTTPS only and short sessions** (`security.plain_http_via_proxy`, `tlsredirect.py`, `sessions.get(touch=)`;
  `tests/security/test_https_sessions.py`, `tests/integration/test_tls.py`, `tests/unit/test_tlsredirect.py`): server mode
  does not start on a network address without TLS or a trusted TLS proxy; a request the proxy reports as plain http is
  redirected (page loads) or refused; built-in TLS is 1.2+ with forward-secret AEAD suites; an optional plain-HTTP port
  only redirects. Defaults: 30 minutes idle, 12 hours absolute. Requests the page sends while nobody has typed or
  clicked for a minute (`X-Astrala-Idle`) are answered but do not extend the session; the header can only shorten a
  session, a client that omits it is treated as before. The web server never interprets forwarded headers itself
  (`proxy_headers=False` always): before this, with no proxy configured, a program on the same machine could claim
  another client address (and so dodge the per-address sign-in throttle) or claim https.
- **Sessions and cookies** (`sessions.py`, `service.py`; `test_sessions.py`, `test_auth_routes.py`): 256-bit random token,
  only its SHA-256 stored; a new session at every sign-in and the old one revoked (no fixation); idle and absolute
  limits; ended on disable, password change (other sessions), reset, delete; cookie HttpOnly, SameSite=Lax, Secure
  and `__Host-` on https, never domain-wide. Sessions are opaque: there is no cookie-signing secret to steal or forge with.
- **CSRF** (`check_csrf`, `security.origin_allowed`): per-session token in `X-CSRF-Token`, compared in constant
  time, on every cookie-authenticated unsafe request, plus the Origin check; the pre-login forms use a double-submit
  token in a `SameSite=Strict` cookie; only the login/register/invite forms and the provider callback are exempt.
  API keys cannot change credentials, mint keys or manage users (session required; keys are confined to `/v1`, `/ollama`).
- **First administrator** (`users.claim_owner`, `server._create_admin`): only from the command line; the password
  comes from the terminal or `ASTRALA_ADMIN_PASSWORD` and is not echoed or logged. No web path makes a first user
  an administrator; `auth.admin_emails` promotes verified addresses only; the last administrator cannot be removed.
- **Invitations and reset links** (`users.py`; `test_users.py`): 256-bit token, hash stored, single use by one atomic
  update, expiry, revocable, a new reset voids the previous one, no automatic sign-in after a reset (a second factor
  still applies), dead when the account is disabled; `Referrer-Policy: same-origin` keeps the link out of referrers.
- **Authenticator codes** (`totp.py`; `test_passwords_totp.py`): RFC 6238, 160-bit secret, ±1 step, constant-time
  comparison of every candidate, one use per code, counted against the lockout; enrolment and removal need the
  password again; enabling ends other sessions.
- **Single sign-on** (`oidc.py`; `test_oidc.py`, 48 tests against `tests/mock_oidc.py`): `state` (256 bit, hash stored,
  single use, 10 minutes, bound to the provider and to the browser by an HttpOnly cookie), `nonce` required and
  compared, PKCE S256, discovery issuer must equal the configured one, endpoints https only, no redirects followed
  to the provider, signature by JWKS with RS256/ES256/PS256 only (`none` and HS* refused before any key is chosen,
  key type must match the algorithm, RSA at least 2048 bit, private JWKs refused), `iss`, `aud`, `azp`, `exp`, `iat`,
  `sub` required and checked, userinfo must carry the same `sub`, the redirect URI is built from `server.public_url`
  only, `next` is a same-site path (`safe_next`), provider error text is never reflected.
- **Linking and roles** (`oidc.resolve_user`): identities are keyed by provider and subject; linking by address needs
  an address verified on both sides; addresses are ASCII, lower-cased, unique; allowed domains need a verified
  address (Google: also `hd`); Entra: single tenant pinned by issuer, multi-tenant issuer checked per token against
  `tid` and `allowed_tenants` (required by the configuration); a `role_map` is applied at every sign-in (removal from
  a group demotes), missing groups give the default role; `admin_emails` only for verified addresses.
- **Keys** (`users.py`, `publish.py`): personal keys `ak_` + 256 random bits and web keys `wk_<id>_` + 256 bits,
  SHA-256 stored, shown once, expiry and revocation honoured, owner must be enabled; web keys compared in constant
  time; personal keys found by hash (index lookup of a value the caller cannot choose without the key).
- **Signing secret** (`publish.Publisher.secret`): 256 random bits created on first use, kept in the database
  (`kv`, file mode 0600), never logged; HMAC-SHA256 over purpose, payload, key id and the key's current hash, so a
  token cannot be used for another purpose or key and rotating a key voids its tokens; tokens last at most 12 hours.
- **File permissions** (`selfcheck.harden_data_dir`): data folder 0700, database, settings and presets 0600 at every
  start (now also after `--create-admin`); the llama.cpp per-launch key file is 0600.

### Residual risk in this area

- The lockout is keyed on the address: someone who knows an address can keep its password sign-in locked (15 minutes
  at a time). Single sign-on is not affected and an administrator can unlock. Accepted.
- With `registration = "open"` the register form says when an address is taken, and accounts exist with addresses
  nobody verified (Astrala sends no mail). A person who registered with a password and later uses single sign-on
  for the same address gets a new empty account and the old one is disabled (AUTH-4): an administrator has to
  vouch for the address beforehand or sort it out afterwards. Keep registration on invite.
- Accounts are linked by verified address across providers. Removing someone at one provider does not stop a sign-in
  through another one that still vouches for the address: disable the Astrala account.
- Single sign-on does not ask for Astrala's own authenticator code; the provider's second factor is relied on.
  Entra single-tenant addresses are believed because the tenant's administrators control them.
- Authenticator secrets and CSRF tokens are stored readable in the database; there are no recovery codes (an
  administrator resets with `clear_totp`). API keys and web keys outlive a password change or reset: revoke them.
- The publish signing secret has no rotation command (stop the server and delete the `publish_secret` row of `kv`;
  every visitor session ends). Invitation and reset links are in the URL path and therefore in access logs until used.
- The authorization response `iss` parameter (RFC 9207) and `at_hash` are not checked; mix-up is prevented by one
  redirect URI and one state row per provider.
- Local mode with `--token`: the token is in the first URL and then in a cookie without `Secure` on plain http. That
  mode is for a trusted network; use server mode for anything else.
- No sign-in was run against a real identity provider, in any phase.

## What an operator must do

1. **TLS.** Terminate HTTPS at Astrala (`server.tls_cert`/`tls_key`) or at a reverse proxy listed in
   `server.trusted_proxies` (only the proxy's own address). Server mode now refuses to start on a network address
   without one of the two; `server.allow_insecure_http = true` overrides this for an isolated test network.
2. **`server.public_url`** set to the https address; never `auth.cookie_secure = false`.
3. **Accounts.** `auth.registration = "invite"` (or closed); admins use an authenticator; create the first admin
   with `--create-admin`. Disable accounts when people leave: their sessions, keys and published agents stop, and
   it is the only thing that stops a sign-in through a second identity provider linked to the same address.
4. **Host tools.** Leave `tools.user` / `tools.builder` without host tools, `builders_can_author_code = false`,
   `allow_auto_mode = ["admin"]`, `allow_mcp = ["admin"]`. Run the server as an unprivileged account with nothing
   secret in its environment; give it a working directory that holds only what agents may touch.
5. **Secrets and data.** `data/` holds conversations, provider API keys (`config.json`, not encrypted at rest) and
   password hashes. It is set to 0700/0600 at start; keep it on an encrypted disk and out of shared backups.
6. **Backups.** Settings → Data makes backups (manual and scheduled; without secrets unless asked, optionally
   password-encrypted) and restores them after validating the archive and showing a preview. **A backup is as
   trusted as an administrator**: restoring replaces the database and settings, so it brings accounts (including
   administrators), hook commands, stdio MCP servers and custom tool code. The preview lists these; restore only
   archives you trust, and keep backups that include secrets as carefully as `data/` itself. `backups/`,
   `runtime/`, `logs/`, the database files, the config and `*.toml` are never written from an archive's files.
7. **Updates.** Install Astrala updates (one signed update feed, `docs/UPDATES.md`); the four engines are pinned by
   commit in `engines/MANIFEST.md` and change only with an app update. The server links only macOS system libraries,
   so keep macOS current.
8. **Published agents.** List the embedding sites per widget key (no `*`), set rate and quota per key, grant host
   tools to a published agent only if every visitor may be treated as an admin (they should not be).
9. Look at **Admin → Security** after every configuration change.

## Deployment hardening checklist

- [ ] HTTPS only; HSTS visible in responses; port 8080 (or yours) not reachable except through the proxy
- [ ] `server.trusted_proxies` lists only the proxy; `server.public_url` is https
- [ ] Admin → Security shows no critical or warning items
- [ ] Registration is invite-only; at least one admin with a second factor; no shared accounts
- [ ] Non-admin roles have no host tools, no Auto mode, no custom code
- [ ] Server runs as its own unprivileged account; no cloud credentials or tokens in its environment
- [ ] `data/` on an encrypted volume, backed up, not world-readable
- [ ] Widget keys list exact origins; every web key has a rate and a daily quota
- [ ] Astrala and macOS up to date; the engines are the pinned commits of `engines/MANIFEST.md`
- [ ] An external review or penetration test of the authentication code (phase 4 was a code review by the authors)
- [ ] One real sign-in per configured identity provider was tried, including a wrong tenant / unverified address

## Appendix: route and authorization table

Generated from the code by `tools/route_table.py --write` (server mode); `tests/security/test_route_policy.py`
fails when it is stale or when a route has no explicit rule.

<!-- route-table:begin (generated by tools/route_table.py) -->
| Method | Path | Minimum role (server mode) | Who / how authenticated | CSRF (unsafe methods) | Rate limit / quota |
| --- | --- | --- | --- | --- | --- |
| GET | `/` | user | any signed-in account | - | - |
| GET | `/a/{slug}` | public | anyone with the address of a published agent | - | per key + per address |
| GET | `/api/actions/agents/{agent_id}` | user | any signed-in account | - | - |
| POST | `/api/actions/agents/{agent_id}/actions` | user | any signed-in account | X-CSRF-Token + Origin | - |
| PUT | `/api/actions/agents/{agent_id}/handoffs` | user | any signed-in account | X-CSRF-Token + Origin | - |
| POST | `/api/actions/agents/{agent_id}/import` | user | any signed-in account | X-CSRF-Token + Origin | - |
| POST | `/api/actions/agents/{agent_id}/triggers` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/actions/audit` | user | any signed-in account | - | - |
| GET | `/api/actions/connections` | user | any signed-in account | - | - |
| POST | `/api/actions/connections` | user | any signed-in account | X-CSRF-Token + Origin | - |
| DELETE | `/api/actions/connections/{cid}` | user | any signed-in account | X-CSRF-Token + Origin | - |
| PUT | `/api/actions/connections/{cid}` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/actions/deployment/secrets` | admin | admin only | - | - |
| DELETE | `/api/actions/deployment/secrets/{name}` | admin | admin only | X-CSRF-Token + Origin | - |
| PUT | `/api/actions/deployment/secrets/{name}` | admin | admin only | X-CSRF-Token + Origin | - |
| DELETE | `/api/actions/items/{aid}` | user | any signed-in account | X-CSRF-Token + Origin | - |
| PUT | `/api/actions/items/{aid}` | user | any signed-in account | X-CSRF-Token + Origin | - |
| POST | `/api/actions/items/{aid}/test` | user | any signed-in account | X-CSRF-Token + Origin | - |
| POST | `/api/actions/openapi/parse` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/actions/secrets` | user | any signed-in account | - | - |
| DELETE | `/api/actions/secrets/{name}` | user | any signed-in account | X-CSRF-Token + Origin | - |
| PUT | `/api/actions/secrets/{name}` | user | any signed-in account | X-CSRF-Token + Origin | - |
| DELETE | `/api/actions/triggers/{tid}` | user | any signed-in account | X-CSRF-Token + Origin | - |
| PUT | `/api/actions/triggers/{tid}` | user | any signed-in account | X-CSRF-Token + Origin | - |
| POST | `/api/actions/triggers/{tid}/run` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/actions/triggers/{tid}/runs` | user | any signed-in account | - | - |
| POST | `/api/actions/triggers/{tid}/token` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/admin/generation/jobs` | admin | admin only | - | - |
| POST | `/api/admin/generation/jobs/{kind}/{jid}/cancel` | admin | admin only | X-CSRF-Token + Origin | - |
| DELETE | `/api/admin/invitations` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/admin/invitations` | admin | admin only | - | - |
| POST | `/api/admin/invitations` | admin | admin only | X-CSRF-Token + Origin | - |
| DELETE | `/api/admin/invitations/{invitation_id}` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/admin/security` | admin | admin only | - | - |
| GET | `/api/admin/users` | admin | admin only | - | - |
| POST | `/api/admin/users` | admin | admin only | X-CSRF-Token + Origin | - |
| DELETE | `/api/admin/users/{user_id}` | admin | admin only | X-CSRF-Token + Origin | - |
| PUT | `/api/admin/users/{user_id}` | admin | admin only | X-CSRF-Token + Origin | - |
| POST | `/api/admin/users/{user_id}/logout` | admin | admin only | X-CSRF-Token + Origin | - |
| POST | `/api/admin/users/{user_id}/reset-password` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/agents` | user | any signed-in account | - | - |
| POST | `/api/agents` | builder | builder or admin | X-CSRF-Token + Origin | - |
| POST | `/api/agents/import` | builder | builder or admin | X-CSRF-Token + Origin | - |
| DELETE | `/api/agents/{agent_id}` | builder | builder or admin | X-CSRF-Token + Origin | - |
| GET | `/api/agents/{agent_id}` | user | any signed-in account | - | - |
| PUT | `/api/agents/{agent_id}` | builder | builder or admin | X-CSRF-Token + Origin | - |
| POST | `/api/agents/{agent_id}/duplicate` | builder | builder or admin | X-CSRF-Token + Origin | - |
| GET | `/api/agents/{agent_id}/export` | builder | builder or admin | - | - |
| GET | `/api/analytics` | user | any signed-in account | - | - |
| GET | `/api/apikeys` | user | any signed-in account | - | - |
| POST | `/api/apikeys` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/apikeys/aliases` | user | any signed-in account | - | - |
| PUT | `/api/apikeys/aliases` | user | any signed-in account | X-CSRF-Token + Origin | - |
| DELETE | `/api/apikeys/{key_id}` | user | any signed-in account | X-CSRF-Token + Origin | - |
| PATCH | `/api/apikeys/{key_id}` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/apilog` | user | any signed-in account | - | - |
| GET | `/api/apilog/usage` | user | any signed-in account | - | - |
| GET | `/api/appupdate` | user | any signed-in account | - | - |
| POST | `/api/appupdate/check` | admin | admin only | X-CSRF-Token + Origin | - |
| POST | `/api/appupdate/remind` | admin | admin only | X-CSRF-Token + Origin | - |
| POST | `/api/appupdate/settings` | admin | admin only | X-CSRF-Token + Origin | - |
| POST | `/api/appupdate/skip` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/appx/badges` | user | any signed-in account | - | - |
| GET | `/api/appx/launcher` | admin | admin only | - | - |
| POST | `/api/appx/launcher` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/appx/lock` | user | any signed-in account | - | - |
| PUT | `/api/appx/lock` | admin | admin only | X-CSRF-Token + Origin | - |
| POST | `/api/appx/lock/activity` | user | any signed-in account | X-CSRF-Token + Origin | - |
| POST | `/api/appx/lock/lock` | user | any signed-in account | X-CSRF-Token + Origin | - |
| POST | `/api/appx/lock/unlock` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/appx/nav` | user | any signed-in account | - | - |
| GET | `/api/appx/palette` | user | any signed-in account | - | - |
| GET | `/api/appx/prefs` | user | any signed-in account | - | - |
| PUT | `/api/appx/prefs` | user | any signed-in account | X-CSRF-Token + Origin | - |
| POST | `/api/attachments/extract` | user | any signed-in account | X-CSRF-Token + Origin | - |
| POST | `/api/attachments/pictures` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/audiogen/items` | user | any signed-in account | - | - |
| DELETE | `/api/audiogen/items/{iid}` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/audiogen/items/{iid}` | user | any signed-in account | - | - |
| GET | `/api/audiogen/items/{iid}/audio` | user | any signed-in account | - | - |
| GET | `/api/audiogen/jobs` | user | any signed-in account | - | - |
| POST | `/api/audiogen/jobs` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/audiogen/jobs/{jid}` | user | any signed-in account | - | - |
| POST | `/api/audiogen/jobs/{jid}/cancel` | user | any signed-in account | X-CSRF-Token + Origin | - |
| POST | `/api/audiogen/setup` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/audiogen/status` | user | any signed-in account | - | - |
| DELETE | `/api/audiogen/voices` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/audiogen/voices` | user | any signed-in account | - | - |
| PATCH | `/api/audiogen/voices` | user | any signed-in account | X-CSRF-Token + Origin | - |
| POST | `/api/audiogen/voices` | user | any signed-in account | X-CSRF-Token + Origin | - |
| DELETE | `/api/audiogen/voices/{vid}` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/audiogen/voices/{vid}` | user | any signed-in account | - | - |
| PATCH | `/api/audiogen/voices/{vid}` | user | any signed-in account | X-CSRF-Token + Origin | - |
| POST | `/api/audiogen/voices/{vid}` | user | any signed-in account | X-CSRF-Token + Origin | - |
| DELETE | `/api/audiogen/voices/{vid}/audio` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/audiogen/voices/{vid}/audio` | user | any signed-in account | - | - |
| PATCH | `/api/audiogen/voices/{vid}/audio` | user | any signed-in account | X-CSRF-Token + Origin | - |
| POST | `/api/audiogen/voices/{vid}/audio` | user | any signed-in account | X-CSRF-Token + Origin | - |
| POST | `/api/audioin/clips` | user | any signed-in account | X-CSRF-Token + Origin | - |
| DELETE | `/api/audioin/clips/{cid}` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/audioin/clips/{cid}` | user | any signed-in account | - | - |
| GET | `/api/audioin/clips/{cid}/audio` | user | any signed-in account | - | - |
| GET | `/api/audioin/status` | user | any signed-in account | - | - |
| GET | `/api/audit` | user | any signed-in account | - | - |
| GET | `/api/audit/export` | user | any signed-in account | - | - |
| POST | `/api/chat` | user | any signed-in account | X-CSRF-Token + Origin | account quotas where it generates |
| GET | `/api/chatlist` | user | any signed-in account | - | - |
| GET | `/api/chatlist/facets` | user | any signed-in account | - | - |
| GET | `/api/chats` | user | any signed-in account | - | - |
| DELETE | `/api/chats/{chat_id}` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/chats/{chat_id}` | user | any signed-in account | - | - |
| PUT | `/api/chats/{chat_id}` | user | any signed-in account | X-CSRF-Token + Origin | - |
| PUT | `/api/chats/{chat_id}/context` | user | any signed-in account | X-CSRF-Token + Origin | - |
| POST | `/api/chats/{chat_id}/meta` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/chats/{chat_id}/share` | user | any signed-in account | - | - |
| POST | `/api/checkpoints/{checkpoint_id}/undo` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/codeenv/browse` | admin | admin only | - | - |
| GET | `/api/codeenv/info` | admin | admin only | - | - |
| POST | `/api/codeenv/mkdir` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/codeenv/recent` | admin | admin only | - | - |
| POST | `/api/codeenv/recent` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/codeenv/tasks` | admin | admin only | - | - |
| POST | `/api/compact` | user | any signed-in account | X-CSRF-Token + Origin | account quotas where it generates |
| GET | `/api/compare/runs` | user | any signed-in account | - | account quotas where it generates |
| POST | `/api/compare/runs` | user | any signed-in account | X-CSRF-Token + Origin | account quotas where it generates |
| DELETE | `/api/compare/runs/{rid}` | user | any signed-in account | X-CSRF-Token + Origin | account quotas where it generates |
| GET | `/api/compare/runs/{rid}` | user | any signed-in account | - | account quotas where it generates |
| PUT | `/api/compare/runs/{rid}` | user | any signed-in account | X-CSRF-Token + Origin | account quotas where it generates |
| POST | `/api/data/clear` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/dataops/backups` | admin | admin only | - | - |
| POST | `/api/dataops/backups` | admin | admin only | X-CSRF-Token + Origin | - |
| DELETE | `/api/dataops/backups/{name}` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/dataops/backups/{name}` | admin | admin only | - | - |
| GET | `/api/dataops/job` | admin | admin only | - | - |
| POST | `/api/dataops/me/delete` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/dataops/me/export` | user | any signed-in account | - | - |
| POST | `/api/dataops/restore/apply` | admin | admin only | X-CSRF-Token + Origin | - |
| POST | `/api/dataops/restore/cancel` | admin | admin only | X-CSRF-Token + Origin | - |
| POST | `/api/dataops/restore/inspect` | admin | admin only | X-CSRF-Token + Origin | - |
| POST | `/api/dataops/restore/upload` | admin | admin only | X-CSRF-Token + Origin | - |
| PUT | `/api/dataops/schedule` | admin | admin only | X-CSRF-Token + Origin | - |
| POST | `/api/devtools/ask` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/devtools/file` | admin | admin only | - | - |
| POST | `/api/devtools/git/branch` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/devtools/git/branches` | admin | admin only | - | - |
| POST | `/api/devtools/git/commit` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/devtools/git/diff` | admin | admin only | - | - |
| POST | `/api/devtools/git/file` | admin | admin only | X-CSRF-Token + Origin | - |
| POST | `/api/devtools/git/hunk` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/devtools/git/log` | admin | admin only | - | - |
| GET | `/api/devtools/git/show` | admin | admin only | - | - |
| GET | `/api/devtools/git/stash` | admin | admin only | - | - |
| POST | `/api/devtools/git/stash` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/devtools/git/status` | admin | admin only | - | - |
| GET | `/api/devtools/outline` | admin | admin only | - | - |
| GET | `/api/devtools/project` | admin | admin only | - | - |
| POST | `/api/devtools/project/run` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/devtools/review` | admin | admin only | - | - |
| POST | `/api/devtools/review` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/devtools/review/sessions` | admin | admin only | - | - |
| GET | `/api/devtools/roots` | admin | admin only | - | - |
| POST | `/api/devtools/roots` | admin | admin only | X-CSRF-Token + Origin | - |
| DELETE | `/api/devtools/roots/{rid}` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/devtools/search` | admin | admin only | - | - |
| GET | `/api/devtools/settings` | admin | admin only | - | - |
| PUT | `/api/devtools/settings` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/devtools/term` | admin | admin only | - | - |
| POST | `/api/devtools/term` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/devtools/term/{job_id}` | admin | admin only | - | - |
| POST | `/api/devtools/term/{job_id}/stop` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/devtools/todos` | admin | admin only | - | - |
| GET | `/api/devtools/tree` | admin | admin only | - | - |
| GET | `/api/embeddings` | builder | builder or admin | - | - |
| GET | `/api/engines` | admin | admin only | - | - |
| GET | `/api/engines/boot` | admin | admin only | - | - |
| POST | `/api/engines/check` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/engines/hf-import` | admin | admin only | - | - |
| POST | `/api/engines/hf-import` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/engines/history` | admin | admin only | - | - |
| POST | `/api/engines/install` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/engines/job` | admin | admin only | - | - |
| GET | `/api/engines/job/events` | admin | admin only | - | - |
| POST | `/api/engines/preview` | admin | admin only | X-CSRF-Token + Origin | - |
| POST | `/api/engines/restart` | admin | admin only | X-CSRF-Token + Origin | - |
| POST | `/api/engines/runtime` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/engines/setup-llama` | admin | admin only | - | - |
| POST | `/api/engines/setup-llama` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/export/metrics` | user | any signed-in account | - | - |
| GET | `/api/export/sessions` | user | any signed-in account | - | - |
| GET | `/api/files` | admin | admin only | - | - |
| GET | `/api/flows/{agent_id}` | builder | builder or admin | - | - |
| PUT | `/api/flows/{agent_id}` | builder | builder or admin | X-CSRF-Token + Origin | - |
| POST | `/api/flows/{agent_id}/match` | builder | builder or admin | X-CSRF-Token + Origin | - |
| POST | `/api/flows/{agent_id}/validate` | builder | builder or admin | X-CSRF-Token + Origin | - |
| POST | `/api/hub/download` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/hub/downloads` | admin | admin only | - | - |
| DELETE | `/api/hub/downloads/{job_id}` | admin | admin only | X-CSRF-Token + Origin | - |
| POST | `/api/hub/downloads/{job_id}/cancel` | admin | admin only | X-CSRF-Token + Origin | - |
| POST | `/api/hub/downloads/{job_id}/resume` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/hub/local` | admin | admin only | - | - |
| GET | `/api/hub/repo` | admin | admin only | - | - |
| GET | `/api/hub/search` | admin | admin only | - | - |
| GET | `/api/imagegen/images` | user | any signed-in account | - | - |
| DELETE | `/api/imagegen/images/{iid}` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/imagegen/images/{iid}` | user | any signed-in account | - | - |
| GET | `/api/imagegen/jobs` | user | any signed-in account | - | - |
| POST | `/api/imagegen/jobs` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/imagegen/jobs/{jid}` | user | any signed-in account | - | - |
| POST | `/api/imagegen/jobs/{jid}/cancel` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/imagegen/jobs/{jid}/preview` | user | any signed-in account | - | - |
| POST | `/api/imagegen/setup` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/imagegen/status` | user | any signed-in account | - | - |
| GET | `/api/insights/admin/usage` | admin | admin only | - | - |
| GET | `/api/insights/alerts` | user | any signed-in account | - | - |
| POST | `/api/insights/alerts` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/insights/alerts/active` | user | any signed-in account | - | - |
| POST | `/api/insights/alerts/check` | user | any signed-in account | X-CSRF-Token + Origin | - |
| DELETE | `/api/insights/alerts/{aid}` | user | any signed-in account | X-CSRF-Token + Origin | - |
| PUT | `/api/insights/alerts/{aid}` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/insights/context` | user | any signed-in account | - | - |
| GET | `/api/insights/energy` | user | any signed-in account | - | - |
| GET | `/api/insights/heatmap` | user | any signed-in account | - | - |
| GET | `/api/insights/latency` | user | any signed-in account | - | - |
| GET | `/api/insights/live` | admin | admin only | - | - |
| GET | `/api/insights/memory` | admin | admin only | - | - |
| GET | `/api/insights/prefs` | user | any signed-in account | - | - |
| PUT | `/api/insights/prefs` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/insights/quantization` | user | any signed-in account | - | - |
| GET | `/api/insights/ratings` | user | any signed-in account | - | - |
| GET | `/api/insights/reports` | admin | admin only | - | - |
| POST | `/api/insights/reports` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/insights/reports/schedule` | admin | admin only | - | - |
| PUT | `/api/insights/reports/schedule` | admin | admin only | X-CSRF-Token + Origin | - |
| DELETE | `/api/insights/reports/{name}` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/insights/reports/{name}` | admin | admin only | - | - |
| GET | `/api/insights/tokens` | user | any signed-in account | - | - |
| POST | `/api/kb/new` | builder | builder or admin | X-CSRF-Token + Origin | account quotas where it generates |
| GET | `/api/kb/{kb_id}` | builder | builder or admin | - | account quotas where it generates |
| POST | `/api/kb/{kb_id}/index` | builder | builder or admin | X-CSRF-Token + Origin | account quotas where it generates |
| POST | `/api/kb/{kb_id}/query` | builder | builder or admin | X-CSRF-Token + Origin | account quotas where it generates |
| POST | `/api/kb/{kb_id}/sources` | builder | builder or admin | X-CSRF-Token + Origin | account quotas where it generates |
| DELETE | `/api/kb/{kb_id}/sources/{source_id}` | builder | builder or admin | X-CSRF-Token + Origin | account quotas where it generates |
| POST | `/api/kb/{kb_id}/upload` | builder | builder or admin | X-CSRF-Token + Origin | account quotas where it generates |
| GET | `/api/kbx/chatfile` | user | any signed-in account | - | - |
| POST | `/api/kbx/chatfile` | user | any signed-in account | X-CSRF-Token + Origin | - |
| POST | `/api/kbx/chatfile/query` | user | any signed-in account | X-CSRF-Token + Origin | - |
| DELETE | `/api/kbx/chatfile/{kb_id}` | user | any signed-in account | X-CSRF-Token + Origin | - |
| POST | `/api/kbx/{kb_id}/cancel` | builder | builder or admin | X-CSRF-Token + Origin | - |
| GET | `/api/kbx/{kb_id}/chunks/{chunk_id}` | builder | builder or admin | - | - |
| PATCH | `/api/kbx/{kb_id}/chunks/{chunk_id}` | builder | builder or admin | X-CSRF-Token + Origin | - |
| POST | `/api/kbx/{kb_id}/crawl` | builder | builder or admin | X-CSRF-Token + Origin | - |
| GET | `/api/kbx/{kb_id}/info` | builder | builder or admin | - | - |
| POST | `/api/kbx/{kb_id}/query` | builder | builder or admin | X-CSRF-Token + Origin | - |
| PATCH | `/api/kbx/{kb_id}/sources/{source_id}` | builder | builder or admin | X-CSRF-Token + Origin | - |
| GET | `/api/kbx/{kb_id}/sources/{source_id}/chunks` | builder | builder or admin | - | - |
| GET | `/api/kbx/{kb_id}/testset` | builder | builder or admin | - | - |
| PUT | `/api/kbx/{kb_id}/testset` | builder | builder or admin | X-CSRF-Token + Origin | - |
| POST | `/api/kbx/{kb_id}/testset/run` | builder | builder or admin | X-CSRF-Token + Origin | - |
| DELETE | `/api/license` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/license` | user | any signed-in account | - | - |
| POST | `/api/license` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/license/machine` | admin | admin only | - | - |
| GET | `/api/mcp` | admin | admin only | - | - |
| POST | `/api/mcp` | admin | admin only | X-CSRF-Token + Origin | - |
| DELETE | `/api/mcp/{name}` | admin | admin only | X-CSRF-Token + Origin | - |
| POST | `/api/mcp/{name}/enabled` | admin | admin only | X-CSRF-Token + Origin | - |
| POST | `/api/mcp/{name}/reconnect` | admin | admin only | X-CSRF-Token + Origin | - |
| PUT | `/api/mcpx/admin/settings` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/mcpx/catalog` | user | any signed-in account | - | - |
| GET | `/api/mcpx/files/{fid}` | user | any signed-in account | - | - |
| POST | `/api/mcpx/pins/approve` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/mcpx/prompts` | user | any signed-in account | - | - |
| POST | `/api/mcpx/prompts/get` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/mcpx/resources` | user | any signed-in account | - | - |
| POST | `/api/mcpx/resources/read` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/mcpx/serve` | user | any signed-in account | - | - |
| PUT | `/api/mcpx/serve` | user | any signed-in account | X-CSRF-Token + Origin | - |
| PUT | `/api/mcpx/servers/{name}/options` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/mcpx/state` | user | any signed-in account | - | - |
| POST | `/api/mcpx/stdio` | admin | admin only | X-CSRF-Token + Origin | - |
| DELETE | `/api/mcpx/stdio/{name}` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/mcpx/stdio/{name}/log` | admin | admin only | - | - |
| POST | `/api/mcpx/stdio/{name}/{action}` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/me` | user | any signed-in account | - | - |
| DELETE | `/api/me/keys` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/me/keys` | user | any signed-in account | - | - |
| POST | `/api/me/keys` | user | any signed-in account | X-CSRF-Token + Origin | - |
| DELETE | `/api/me/keys/{key_id}` | user | any signed-in account | X-CSRF-Token + Origin | - |
| PUT | `/api/me/password` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/me/settings` | user | any signed-in account | - | - |
| PUT | `/api/me/settings` | user | any signed-in account | X-CSRF-Token + Origin | - |
| DELETE | `/api/me/totp` | user | any signed-in account | X-CSRF-Token + Origin | - |
| POST | `/api/me/totp` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/media/files/{fid}` | user | any signed-in account | - | account quotas where it generates |
| GET | `/api/media/status` | user | any signed-in account | - | account quotas where it generates |
| GET | `/api/migrate/llama` | admin | admin only | - | - |
| POST | `/api/migrate/llama` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/models` | user | any signed-in account | - | - |
| PUT | `/api/models/context` | admin | admin only | X-CSRF-Token + Origin | - |
| POST | `/api/models/delete` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/models/info` | user | any signed-in account | - | - |
| POST | `/api/models/load` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/models/loaded` | admin | admin only | - | - |
| POST | `/api/models/sleep` | admin | admin only | X-CSRF-Token + Origin | - |
| POST | `/api/models/unload` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/modelsx/arena/battles` | user | any signed-in account | - | - |
| POST | `/api/modelsx/arena/battles` | user | any signed-in account | X-CSRF-Token + Origin | - |
| DELETE | `/api/modelsx/arena/battles/{bid}` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/modelsx/arena/battles/{bid}` | user | any signed-in account | - | - |
| POST | `/api/modelsx/arena/battles/{bid}/vote` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/modelsx/arena/leaderboard` | user | any signed-in account | - | - |
| GET | `/api/modelsx/arena/pool` | user | any signed-in account | - | - |
| PUT | `/api/modelsx/arena/pool` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/modelsx/autocontext` | user | any signed-in account | - | - |
| GET | `/api/modelsx/bench` | admin | admin only | - | - |
| POST | `/api/modelsx/bench` | admin | admin only | X-CSRF-Token + Origin | - |
| POST | `/api/modelsx/bench/cancel` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/modelsx/disk` | admin | admin only | - | - |
| GET | `/api/modelsx/events` | admin | admin only | - | - |
| POST | `/api/modelsx/fallback/load` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/modelsx/fit` | user | any signed-in account | - | - |
| GET | `/api/modelsx/fit/pair` | user | any signed-in account | - | - |
| POST | `/api/modelsx/fit/sizes` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/modelsx/import` | admin | admin only | - | - |
| POST | `/api/modelsx/import` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/modelsx/lora` | admin | admin only | - | - |
| PUT | `/api/modelsx/lora` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/modelsx/notes` | user | any signed-in account | - | - |
| PUT | `/api/modelsx/notes` | user | any signed-in account | X-CSRF-Token + Origin | - |
| POST | `/api/modelsx/route` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/modelsx/settings` | admin | admin only | - | - |
| PUT | `/api/modelsx/settings` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/modelsx/status` | user | any signed-in account | - | - |
| GET | `/api/modelsx/template` | user | any signed-in account | - | - |
| PUT | `/api/modelsx/template/override` | admin | admin only | X-CSRF-Token + Origin | - |
| POST | `/api/modelsx/template/render` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/modelsx/updates` | admin | admin only | - | - |
| POST | `/api/permission` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/preset` | admin | admin only | - | - |
| PUT | `/api/preset` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/presets` | admin | admin only | - | - |
| PUT | `/api/presets` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/prompts` | user | any signed-in account | - | - |
| POST | `/api/prompts` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/prompts/export` | user | any signed-in account | - | - |
| POST | `/api/prompts/import` | user | any signed-in account | X-CSRF-Token + Origin | - |
| DELETE | `/api/prompts/{pid}` | user | any signed-in account | X-CSRF-Token + Origin | - |
| PUT | `/api/prompts/{pid}` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/providers` | admin | admin only | - | - |
| POST | `/api/providers` | admin | admin only | X-CSRF-Token + Origin | - |
| DELETE | `/api/providers/{pid}` | admin | admin only | X-CSRF-Token + Origin | - |
| PUT | `/api/providers/{pid}` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/pub/agent` | public | web key of a published agent (or visitor session) | - | per key rate, quota, per-address failures |
| POST | `/api/pub/chat` | public | web key of a published agent (or visitor session) | no cookie: key in header | per key rate, quota, per-address failures |
| GET | `/api/pub/conversations/{cid}` | public | web key of a published agent (or visitor session) | - | per key rate, quota, per-address failures |
| POST | `/api/pub/feedback` | public | web key of a published agent (or visitor session) | no cookie: key in header | per key rate, quota, per-address failures |
| POST | `/api/pub/hooks/{tid}/{token}` | public | web key of a published agent (or visitor session) | no cookie: key in header | per key rate, quota, per-address failures |
| POST | `/api/pub/session` | public | web key of a published agent (or visitor session) | no cookie: key in header | per key rate, quota, per-address failures |
| GET | `/api/publish/{agent_id}` | builder | builder or admin | - | - |
| PUT | `/api/publish/{agent_id}/host-tools` | builder | builder or admin | X-CSRF-Token + Origin | - |
| DELETE | `/api/publish/{agent_id}/icon` | builder | builder or admin | X-CSRF-Token + Origin | - |
| POST | `/api/publish/{agent_id}/icon` | builder | builder or admin | X-CSRF-Token + Origin | - |
| GET | `/api/publish/{agent_id}/keys` | builder | builder or admin | - | - |
| POST | `/api/publish/{agent_id}/keys` | builder | builder or admin | X-CSRF-Token + Origin | - |
| DELETE | `/api/publish/{agent_id}/keys/{key_id}` | builder | builder or admin | X-CSRF-Token + Origin | - |
| PUT | `/api/publish/{agent_id}/keys/{key_id}` | builder | builder or admin | X-CSRF-Token + Origin | - |
| POST | `/api/publish/{agent_id}/keys/{key_id}/rotate` | builder | builder or admin | X-CSRF-Token + Origin | - |
| GET | `/api/publish/{agent_id}/overview` | builder | builder or admin | - | - |
| POST | `/api/publish/{agent_id}/publish` | builder | builder or admin | X-CSRF-Token + Origin | - |
| POST | `/api/publish/{agent_id}/rollback` | builder | builder or admin | X-CSRF-Token + Origin | - |
| DELETE | `/api/publish/{agent_id}/sessions` | builder | builder or admin | X-CSRF-Token + Origin | - |
| GET | `/api/publish/{agent_id}/sessions/{sid}` | builder | builder or admin | - | - |
| PUT | `/api/publish/{agent_id}/settings` | builder | builder or admin | X-CSRF-Token + Origin | - |
| POST | `/api/publish/{agent_id}/unpublish` | builder | builder or admin | X-CSRF-Token + Origin | - |
| GET | `/api/retention` | user | any signed-in account | - | - |
| GET | `/api/rules` | user | any signed-in account | - | - |
| POST | `/api/rules` | user | any signed-in account | X-CSRF-Token + Origin | - |
| DELETE | `/api/rules/{rule_id}` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/runs` | user | any signed-in account | - | - |
| POST | `/api/runs` | user | any signed-in account | X-CSRF-Token + Origin | - |
| POST | `/api/runs/batch` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/runs/batches/{bid}` | user | any signed-in account | - | - |
| GET | `/api/runs/batches/{bid}/export` | user | any signed-in account | - | - |
| GET | `/api/runs/inbox` | user | any signed-in account | - | - |
| GET | `/api/runs/limits` | user | any signed-in account | - | - |
| GET | `/api/runs/schedules` | user | any signed-in account | - | - |
| POST | `/api/runs/schedules` | user | any signed-in account | X-CSRF-Token + Origin | - |
| POST | `/api/runs/schedules/preview` | user | any signed-in account | X-CSRF-Token + Origin | - |
| DELETE | `/api/runs/schedules/{sid}` | user | any signed-in account | X-CSRF-Token + Origin | - |
| PUT | `/api/runs/schedules/{sid}` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/runs/schedules/{sid}/history` | user | any signed-in account | - | - |
| POST | `/api/runs/schedules/{sid}/run` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/runs/updates` | user | any signed-in account | - | - |
| DELETE | `/api/runs/{rid}` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/runs/{rid}` | user | any signed-in account | - | - |
| POST | `/api/runs/{rid}/approve` | user | any signed-in account | X-CSRF-Token + Origin | - |
| POST | `/api/runs/{rid}/cancel` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/runs/{rid}/events` | user | any signed-in account | - | - |
| POST | `/api/runs/{rid}/retry` | user | any signed-in account | X-CSRF-Token + Origin | - |
| PUT | `/api/selftools/admin` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/selftools/audit` | user | any signed-in account | - | - |
| PUT | `/api/selftools/prefs` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/selftools/state` | user | any signed-in account | - | - |
| POST | `/api/selftools/try` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/sessions` | user | any signed-in account | - | - |
| GET | `/api/sessions/{sid}/export` | user | any signed-in account | - | - |
| GET | `/api/settings` | user | any signed-in account | - | - |
| PUT | `/api/settings` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/status` | user | any signed-in account | - | - |
| POST | `/api/stop` | user | any signed-in account | X-CSRF-Token + Origin | - |
| POST | `/api/studiotest/agents/{aid}/cases/from-chat` | builder | builder or admin | X-CSRF-Token + Origin | - |
| POST | `/api/studiotest/agents/{aid}/chat` | builder | builder or admin | X-CSRF-Token + Origin | - |
| GET | `/api/studiotest/agents/{aid}/environments` | builder | builder or admin | - | - |
| POST | `/api/studiotest/agents/{aid}/environments/{env}/promote` | builder | builder or admin | X-CSRF-Token + Origin | - |
| POST | `/api/studiotest/agents/{aid}/environments/{env}/rollback` | builder | builder or admin | X-CSRF-Token + Origin | - |
| PUT | `/api/studiotest/agents/{aid}/environments/{env}/vars` | builder | builder or admin | X-CSRF-Token + Origin | - |
| POST | `/api/studiotest/agents/{aid}/gaps/to-case` | builder | builder or admin | X-CSRF-Token + Origin | - |
| GET | `/api/studiotest/agents/{aid}/guardrails` | builder | builder or admin | - | - |
| PUT | `/api/studiotest/agents/{aid}/guardrails` | builder | builder or admin | X-CSRF-Token + Origin | - |
| POST | `/api/studiotest/agents/{aid}/guardrails/check` | builder | builder or admin | X-CSRF-Token + Origin | - |
| GET | `/api/studiotest/agents/{aid}/guardrails/events` | builder | builder or admin | - | - |
| GET | `/api/studiotest/agents/{aid}/insights` | builder | builder or admin | - | - |
| GET | `/api/studiotest/agents/{aid}/solution` | builder | builder or admin | - | - |
| GET | `/api/studiotest/agents/{aid}/suites` | builder | builder or admin | - | - |
| POST | `/api/studiotest/agents/{aid}/suites` | builder | builder or admin | X-CSRF-Token + Origin | - |
| POST | `/api/studiotest/agents/{aid}/suites/import` | builder | builder or admin | X-CSRF-Token + Origin | - |
| GET | `/api/studiotest/runs/{rid}` | builder | builder or admin | - | - |
| POST | `/api/studiotest/runs/{rid}/cancel` | builder | builder or admin | X-CSRF-Token + Origin | - |
| POST | `/api/studiotest/solutions/import` | builder | builder or admin | X-CSRF-Token + Origin | - |
| POST | `/api/studiotest/solutions/preview` | builder | builder or admin | X-CSRF-Token + Origin | - |
| GET | `/api/studiotest/status` | builder | builder or admin | - | - |
| DELETE | `/api/studiotest/suites/{sid}` | builder | builder or admin | X-CSRF-Token + Origin | - |
| GET | `/api/studiotest/suites/{sid}` | builder | builder or admin | - | - |
| PUT | `/api/studiotest/suites/{sid}` | builder | builder or admin | X-CSRF-Token + Origin | - |
| GET | `/api/studiotest/suites/{sid}/export` | builder | builder or admin | - | - |
| POST | `/api/studiotest/suites/{sid}/run` | builder | builder or admin | X-CSRF-Token + Origin | - |
| GET | `/api/studiotest/suites/{sid}/runs` | builder | builder or admin | - | - |
| GET | `/api/studiotest/templates` | builder | builder or admin | - | - |
| POST | `/api/studiotest/templates/{tid}/create` | builder | builder or admin | X-CSRF-Token + Origin | - |
| GET | `/api/subagents` | user | any signed-in account | - | - |
| PUT | `/api/subagents` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/tools` | user | any signed-in account | - | - |
| POST | `/api/tools/test` | admin | admin only | X-CSRF-Token + Origin | - |
| POST | `/api/topics/match` | builder | builder or admin | X-CSRF-Token + Origin | - |
| GET | `/api/videogen/jobs` | user | any signed-in account | - | - |
| POST | `/api/videogen/jobs` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/videogen/jobs/{jid}` | user | any signed-in account | - | - |
| POST | `/api/videogen/jobs/{jid}/cancel` | user | any signed-in account | X-CSRF-Token + Origin | - |
| POST | `/api/videogen/setup` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/videogen/status` | user | any signed-in account | - | - |
| GET | `/api/videogen/videos` | user | any signed-in account | - | - |
| DELETE | `/api/videogen/videos/{vid}` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/videogen/videos/{vid}` | user | any signed-in account | - | - |
| GET | `/api/workspace/chat-projects` | user | any signed-in account | - | - |
| GET | `/api/workspace/commands` | user | any signed-in account | - | - |
| POST | `/api/workspace/commands` | user | any signed-in account | X-CSRF-Token + Origin | - |
| POST | `/api/workspace/commands/expand` | user | any signed-in account | X-CSRF-Token + Origin | - |
| DELETE | `/api/workspace/commands/{cid}` | user | any signed-in account | X-CSRF-Token + Origin | - |
| PUT | `/api/workspace/commands/{cid}` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/workspace/hooks` | admin | admin only | - | - |
| PUT | `/api/workspace/hooks` | admin | admin only | X-CSRF-Token + Origin | - |
| POST | `/api/workspace/hooks/test` | admin | admin only | X-CSRF-Token + Origin | - |
| GET | `/api/workspace/memory` | user | any signed-in account | - | - |
| POST | `/api/workspace/memory` | user | any signed-in account | X-CSRF-Token + Origin | - |
| POST | `/api/workspace/memory/clear` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/workspace/memory/export` | user | any signed-in account | - | - |
| DELETE | `/api/workspace/memory/{mid}` | user | any signed-in account | X-CSRF-Token + Origin | - |
| PUT | `/api/workspace/memory/{mid}` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/workspace/prefs` | user | any signed-in account | - | - |
| PUT | `/api/workspace/prefs` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/workspace/projects` | user | any signed-in account | - | - |
| POST | `/api/workspace/projects` | user | any signed-in account | X-CSRF-Token + Origin | - |
| DELETE | `/api/workspace/projects/{pid}` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/workspace/projects/{pid}` | user | any signed-in account | - | - |
| PUT | `/api/workspace/projects/{pid}` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/workspace/projects/{pid}/chats` | user | any signed-in account | - | - |
| DELETE | `/api/workspace/projects/{pid}/chats/{sid}` | user | any signed-in account | X-CSRF-Token + Origin | - |
| PUT | `/api/workspace/projects/{pid}/chats/{sid}` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/workspace/skills` | user | any signed-in account | - | - |
| POST | `/api/workspace/skills` | user | any signed-in account | X-CSRF-Token + Origin | - |
| POST | `/api/workspace/skills/import` | user | any signed-in account | X-CSRF-Token + Origin | - |
| DELETE | `/api/workspace/skills/{sid}` | user | any signed-in account | X-CSRF-Token + Origin | - |
| PUT | `/api/workspace/skills/{sid}` | user | any signed-in account | X-CSRF-Token + Origin | - |
| GET | `/api/workspace/status` | user | any signed-in account | - | - |
| GET | `/auth/invite/{token}` | public | holder of a one-time invitation link | - | per address |
| POST | `/auth/invite/{token}` | public | holder of a one-time invitation link | form token + Origin | per address |
| POST | `/auth/login` | public | anyone | form token (double submit) + Origin | per address + per account lockout |
| POST | `/auth/logout` | public | signed-in session (checked in the handler) | X-CSRF-Token + Origin (handler) | per address where a secret is checked |
| POST | `/auth/logout-all` | public | signed-in session (checked in the handler) | X-CSRF-Token + Origin (handler) | per address where a secret is checked |
| GET | `/auth/oidc/{provider_id}/callback` | public | identity provider redirect | - | per address |
| POST | `/auth/oidc/{provider_id}/callback` | public | identity provider redirect | state + nonce + PKCE, bound to the browser by cookie | per address |
| GET | `/auth/oidc/{provider_id}/start` | public | anyone | - | per address |
| GET | `/auth/register` | public | anyone | - | per address + per account lockout |
| POST | `/auth/register` | public | anyone | form token (double submit) + Origin | per address + per account lockout |
| GET | `/canvas/frame` | user | any signed-in account | - | - |
| GET | `/canvas/katex.css` | public | anyone (static stylesheet for the sandboxed preview frame) | - | - |
| GET | `/embed/{slug}` | public | anyone; framing limited to the key's origins | - | per key + per address |
| GET | `/favicon.ico` | public | anyone | - | - |
| GET | `/healthz` | public | anyone | - | - |
| GET | `/icons/{name}` | public | anyone (random ids, raster images only) | - | - |
| GET | `/lock` | public | anyone (local mode: the app-lock page; unlocking needs the passphrase) | - | per address |
| GET | `/login` | public | anyone | - | - |
| GET | `/ollama` | public | anyone (fixed banner text) | - | - |
| GET | `/ollama/` | public | anyone (fixed banner text) | - | - |
| POST | `/ollama/api/chat` | public | personal API key or session | X-CSRF-Token for sessions | per key rate + token quota; account quota |
| POST | `/ollama/api/embed` | public | personal API key or session | X-CSRF-Token for sessions | per key rate + token quota; account quota |
| POST | `/ollama/api/embeddings` | public | personal API key or session | X-CSRF-Token for sessions | per key rate + token quota; account quota |
| POST | `/ollama/api/generate` | public | personal API key or session | X-CSRF-Token for sessions | per key rate + token quota; account quota |
| GET | `/ollama/api/ps` | public | personal API key or session | - | per key rate + token quota; account quota |
| POST | `/ollama/api/show` | public | personal API key or session | X-CSRF-Token for sessions | per key rate + token quota; account quota |
| GET | `/ollama/api/tags` | public | personal API key or session | - | per key rate + token quota; account quota |
| GET | `/ollama/api/version` | public | personal API key or session | - | per key rate + token quota; account quota |
| GET | `/readyz` | public | anyone | - | - |
| GET | `/static/*` | public | anyone (static files) | - | - |
| GET | `/sw.js` | public | anyone (service worker script: caches static shell files only) | - | - |
| POST | `/v1/audio/speech` | public | personal API key, web key, or session | X-CSRF-Token for sessions; keys carry no ambient credential | per key rate + token quota; account quota |
| POST | `/v1/audio/transcriptions` | public | personal API key, web key, or session | X-CSRF-Token for sessions; keys carry no ambient credential | per key rate + token quota; account quota |
| POST | `/v1/chat/completions` | public | personal API key, web key, or session | X-CSRF-Token for sessions; keys carry no ambient credential | per key rate + token quota; account quota |
| POST | `/v1/embeddings` | public | personal API key, web key, or session | X-CSRF-Token for sessions; keys carry no ambient credential | per key rate + token quota; account quota |
| POST | `/v1/images/edits` | public | personal API key, web key, or session | X-CSRF-Token for sessions; keys carry no ambient credential | per key rate + token quota; account quota |
| POST | `/v1/images/generations` | public | personal API key, web key, or session | X-CSRF-Token for sessions; keys carry no ambient credential | per key rate + token quota; account quota |
| GET | `/v1/mcp` | public | personal API key, web key, or session | - | per key rate + token quota; account quota |
| POST | `/v1/mcp` | public | personal API key, web key, or session | X-CSRF-Token for sessions; keys carry no ambient credential | per key rate + token quota; account quota |
| POST | `/v1/messages` | public | personal API key, web key, or session | X-CSRF-Token for sessions; keys carry no ambient credential | per key rate + token quota; account quota |
| POST | `/v1/messages/count_tokens` | public | personal API key, web key, or session | X-CSRF-Token for sessions; keys carry no ambient credential | per key rate + token quota; account quota |
| GET | `/v1/models` | public | personal API key, web key, or session | - | per key rate + token quota; account quota |
| POST | `/v1/rerank` | public | personal API key, web key, or session | X-CSRF-Token for sessions; keys carry no ambient credential | per key rate + token quota; account quota |
| POST | `/v1/responses` | public | personal API key, web key, or session | X-CSRF-Token for sessions; keys carry no ambient credential | per key rate + token quota; account quota |

528 route/method pairs: 50 public, 247 user, 75 builder, 156 admin; 0 without an explicit rule. Local mode: every route is the single owner's (loopback only, Host and Origin checked; with `--host` a shared access token).
<!-- route-table:end -->
