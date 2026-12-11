# Package `actions` — connectors for agents (handoff)

> Historical handoff of the Python app (round 5). The Python code it describes was removed on 2026-12-10; the C++
> state of this area is in `cpp/docs/status/` and the README.

## What exists
| File | Purpose |
|---|---|
| `astrala/vault.py` | Secrets vault: AES-256-GCM (`cryptography`), random nonce per value, AAD binds scope/owner/name; key = 32 random bytes in `<data>/vault.key` created 0600 (re-tightened if loosened). Values are write-only: listings give name, scope, last 4 (only for values ≥12 chars), created/updated/used. `Secret` wrapper masks repr/str/format, refuses pickling. Audit table `act_audit` (create/rotate/delete/use, never the value). |
| `astrala/actions.py` | Connections (base URL + auth: none, API key header/query, bearer, basic, OAuth2 client credentials with in-memory token cache), `guarded_request` (SSRF guard), action validation/templating, JSONPath-like extraction, execution with masking, OpenAPI 3 import. |
| `astrala/triggers.py` | Schedule parsing (5-field cron, `@hourly/@daily/@weekly/@monthly`, `every N minutes/hours`, min 5 min), webhook tokens + HMAC, rate limiter, folder snapshots, trigger/run storage. |
| `astrala/features/actions.py` | Routes, agent tools `call_action` and `ask_agent`, prompt part, pre_tool hook, background trigger loop and runner, daily maintenance (drops actions/handoffs/triggers of deleted agents). |
| `static/js/settings/connectors.js` | Settings → Connections & secrets (your secrets, deployment secrets for admins in server mode, connections editor, recent activity). Exports `connectionDialog`. |
| `static/js/pages/studio/actions.js` | Agent Studio → Actions tab: actions list/editor, test runner (request with secrets masked, what the agent sees, raw response), OpenAPI import wizard (paste or file ≤1 MB → pick operations → actions), handoff target chips, triggers (create, enable, run now, history, new webhook URL; URL + signing secret shown once). |
| `static/css/actions.css` | Styles (tokens only; light/dark; 390 px). |

## Security decisions
- Credentials only by reference `{{secret:NAME}}` in a connection's auth fields and headers (plain credential values, and credential-looking headers with plain values, are refused). Action paths/params cannot contain references; model-supplied values are never searched for references.
- User connections resolve the user's secrets only; deployment connections (admin) resolve deployment secrets only. A user cannot point a connection at an admin secret.
- Every resolved value and its URL-encoded and base64 forms (incl. the Basic header and OAuth tokens) are masked (`****`) in the model-visible result, the test runner output, error messages and audit details.
- `guarded_request`: pinned origin (scheme, host, port) per connection; path re-checked after templating (`quote(safe="")` for path params, no `..`/`//`); netguard host parsing + every resolved address public + connect to the literal IP with Host/SNI (no rebinding); TLS verification always on; proxies ignored; response cap (1 MB default, ≤5 MB), whole-operation timeout (≤60 s); redirects followed only within the same origin (max 3) — a cross-origin redirect is returned as-is, never followed (so no credential goes to another host). Server mode: ports 80/443/8080/8443 and private/loopback/metadata refused for everyone. Local mode: `allow_local` permits only the connection's own IP literal.
- Approvals: `call_action` itself needs no approval; each action does (default yes for non-GET) and the handler calls `Agent._approve` with name `action:<name>` on the real tool card. Deny rules, Auto, "always allow" (per action), published agents and triggers (pre-approved names only) behave as for any tool. Plan mode refuses non-GET actions.
- Actions of a shared agent run only for the action's owner (or when the connection is a deployment connection).
- Handoff: targets must be agents the caller may view (own or shared); callee runs with its own instructions/tools/permission mode, never looser than the caller's run (Plan stays Plan, Auto only if the caller is Auto and the policy allows), server-mode policy recomputed with `policy_for(principal, callee)`; depth ≤2, loops refused, nested display via `subagent_start/end` with `parent` = call id.
- Triggers: runs saved as sessions of the agent with channel `trigger` (`sessions.channel='trigger'`); policy `no_approval` + `auto_mode=False` ⇒ only tools needing no approval plus pre-approved actions. Limits: 20 triggers/user, 10 schedules/user, schedule ≥5 min, webhook body ≤64 KB, 60 webhook calls/min/IP + 20/min/trigger, ≤3 queued runs per trigger, 2 runs at once, 10-minute run timeout, 50 runs kept per trigger. Webhook token: 256-bit, only SHA-256 stored, shown once (regenerate available); HMAC secret encrypted with the vault key, shown once; payload wrapped in `<trigger_data>` and labelled untrusted. Folder triggers admin-only (create, update, run; re-checked at run time); non-recursive poll every 20 s, names/sizes only.
- OpenAPI: ≤1 MB, JSON or YAML via a SafeLoader subclass that refuses aliases (no billion laughs) and custom tags; nesting depth ≤64; only local `#/` refs, cycle-safe, ≤2000 expansions; ≤300 operations; Authorization/Cookie/hop headers dropped from imported parameters.

## Security round 5 (what changed; this section replaces the older text where they differ)
- **What a trigger run may do** (webhook, schedule, folder watch, "run now"; local and server mode, admin owners too): it gets the safe tools only (`web_search`, `todo_write`, knowledge search, the agent's actions and hand-offs). No file tools (not even read / list / grep / glob), no commands, no MCP, no custom tool code, no browser or interpreter, no Auto mode, and private addresses stay blocked. Anything more must be pre-approved **for that trigger**, by name ("Pre-approve tools" in the trigger editor). A tool that acts on the machine can be pre-approved only by the owner in local mode and by an admin (on a trigger of their own agent) in server mode; a stored grant is checked again every time the trigger fires. A run handed to another agent (`ask_agent`) keeps these limits.
- **Quota**: a trigger run goes through its owner's request limit and daily token quota like a chat and its tokens are booked on the owner. Over the limit, the run is recorded as `error` with "Skipped: …" and nothing runs.
- **Owner's role**: a trigger works only while its owner is enabled, may still edit the agent, and still has the role the trigger needs (admin for folder watch and for host pre-approvals). Checked when it fires, is run by hand and is edited. Otherwise it is switched off with a reason shown in the list ("Paused: …") and stays off until someone who may turns it on again. Disabling or deleting an account pauses its triggers at once; deleting it also removes its secrets (`Vault.delete_owner`), personal connections, actions, hand-offs and trigger runs.
- **Signed webhooks**: `X-Astrala-Timestamp: <unix seconds>` and `X-Astrala-Signature: sha256=<hex>` where the HMAC-SHA256 (key: the signing secret) is over `<timestamp>.<raw body>`. Accepted within 300 s of the server's clock; the same signed delivery is accepted once (409 after that). The old body-only signature is refused (401). Webhooks without a signing secret work as before (the token in the URL is the credential).
- **Webhook limits**: the caller is the real client address (`security.client_ip`, so behind a trusted proxy the forwarded address counts). Only failed calls count against an address (30/min, then 429); a correctly authenticated call is never refused because of junk. 1200/min for everything together, 20/min per trigger for authenticated calls.
- **Shared (deployment) connections**: only an admin can define, change or test an action on one. Others use the actions an admin defined. An older action on a shared connection that an admin did not write asks for approval every time.
- **Masking**: a credential is also masked when the service echoes it URL-encoded, base64, JSON-escaped or HTML-escaped. A value shorter than 8 characters cannot be masked: saving it works, with a warning shown, and the secrets list marks it. Not caught: a service that splits the value across fields or transforms it some other way. Secret references are refused in the query string of an action's path.
- **Responses** are read with the size cap applied while they are decompressed (gzip / deflate; other encodings are refused), so a compression bomb costs at most the cap.
- **Vault key**: created once, atomically (temporary file 0600 + hard link under a lock); two processes starting together get the same key; an empty key file left by a crash is replaced; a damaged one is reported, never overwritten.

## How it was tested (all run, all passing)
- `tests/unit/test_vault.py` — 13 tests: round trip, ciphertext at rest (DB file has no plaintext), key file 0600, wrong key, row moved to another owner fails (AAD), damaged key file, no value in repr/str/format/listing/audit/log, pickling refused, rotate/delete/isolation, bad names/values, refs + mask.
- `tests/unit/test_actions.py` — 22 tests: bad base URLs (loopback, metadata, decimal IP, credentials, query), local allow only in local mode with an IP literal, plain credentials refused, action validation, templating (encoding, unknown args dropped, CRLF refused, model-sent `{{secret:…}}` not resolved), extraction, bearer/API-key-in-query/basic masking, other user's secret not resolvable, OAuth2 token cached (1 token request for 2 calls), mixed public/private DNS refused, loopback/metadata refused, local allow honoured only in local mode, same-origin redirect followed, cross-host and metadata redirects not followed, size cap, OpenAPI → actions, YAML safe + hostile documents (alias bomb, python tags, swagger 2, >1 MB, deep nesting, remote/missing refs, ref fan-out cap).
- `tests/unit/test_actions_triggers.py` — 26 tests: valid/too-frequent/invalid schedules, next-fire maths, signature verification, rate limiter, payload text, folder snapshot/changes/validation, trigger validation.
- `tests/integration/test_actions_server.py` — 7 tests on harness servers (fake model backends + a local fake HTTP API): secret write-only and connection validation; FakeProvider agent calls a GET action (no approval, token sent, echoed token masked in the tool result/events/test runner/log); POST action asks on the real tool card, deny blocks the request, allow sends it; handoff nested under the call; webhook trigger end to end (401 without signature, 404 wrong token, 202, run recorded ok with session channel `trigger`, non-pre-approved POST refused without asking, pre-approved one runs, 413 over 64 KB); schedule validation and local folder trigger; server mode: secret/connection isolation between users, loopback/metadata refused even with allow_local, deployment secrets/connections admin-only, agent actions/triggers hidden from non-editors (404), builder cannot create folder trigger (403) but admin can, anonymous webhook 202 / wrong token 404, anonymous API 401.
- `tests/ui/test_ui_actions.py` — 2 tests (1280 light, 390 dark): add secret (value never in the page), connection by reference, new action, test runner (authorization `****`, HTTP 200), OpenAPI import (needs_approval set from method), handoff chip saved, webhook trigger shown once; no console errors, no horizontal overflow. Screenshots in `tests/artifacts/ui/actions-*.png`.
- `pytest tests/unit -q`: everything passes except 3 tests in files owned by others (`test_deploy_artifacts.py` ×2 — Dockerfile/compose; `test_security_headers.py::test_templates_have_no_inline_script_or_handlers` — appx-boot.js script tag).

## Not done / known issues
- The handler gets the tool-call id through a pre_tool hook that wraps `ctx.emit` and captures the next `tool_running` id (no seam passes the call id). Works for sequential calls; very unusual concurrent hook timing could mismatch. See request 1.
- A handoff callee runs at depth ≥1, where `Agent.build_tools` leaves out custom tools and `knowledge_search` (agent.py only adds them at depth 0).
- `netguard.safe_fetch` allows only GET/HEAD/POST and drops (rather than refuses) credentials on cross-origin redirects, so `actions.guarded_request` re-implements the fetch on netguard's primitives (`_check_url`, `_normalize_host`, `resolve_public`, `_host_header`). See request 2.
- Trigger runs do not pass through `_prepare_run` quotas (requests/min, tokens/day); they have their own limits above.
- Rate limiters and the OAuth token cache are in memory (reset on restart). Schedule times are server-local time.
- Not verified: real third-party APIs, a real OAuth server, the LAN listener (lanserve) with webhooks, very large connection counts.

## Routes (all with explicit POLICY entries)
| Route | Min role | Handler check |
|---|---|---|
| GET `/api/actions/secrets`, PUT/DELETE `/api/actions/secrets/{name}` | user | own scope |
| GET `/api/actions/deployment/secrets`, PUT/DELETE `/api/actions/deployment/secrets/{name}` | admin | — |
| GET `/api/actions/audit` | user | own rows |
| GET/POST `/api/actions/connections`, PUT/DELETE `/api/actions/connections/{cid}` | user | owner; deployment scope admin |
| GET `/api/actions/agents/{agent_id}` | user | can_edit_agent (404 otherwise) |
| POST `/api/actions/agents/{agent_id}/actions`, `/import`, `/triggers`; PUT `/handoffs` | user | can_edit_agent; folder triggers admin |
| PUT/DELETE `/api/actions/items/{aid}`, POST `/api/actions/items/{aid}/test` | user | owner + can_edit_agent |
| POST `/api/actions/openapi/parse` | user | 1.5 MB body cap |
| PUT/DELETE `/api/actions/triggers/{tid}`, POST `/token`, POST `/run`, GET `/runs` | user | owner (admin may manage any); folder admin |
| POST `/api/pub/hooks/{tid}/{token}` | public | token hash + optional HMAC, rate limits, 64 KB |

## Dependencies
None new (`cryptography` and `PyYAML` were already installed).
