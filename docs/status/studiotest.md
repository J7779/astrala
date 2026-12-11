# Package `studiotest` — test pane with tracing, test suites, guardrails, templates, environments, insights

> Historical handoff of the Python app (round 5). The Python code it describes was removed on 2026-12-10; the C++
> state of this area is in `cpp/docs/status/` and the README.

Status: items 1–7 built and tested (2026-12-08). One optional `astrala/agent.py` patch (below) upgrades tool-result
injection handling from "flag" to "flag and wrap for the model"; everything else works on the current tree.

## Files
- `astrala/studiotest.py` — pure logic: `Trace` (step trace from the event stream + observed model calls), expectations
  and evaluators, `run_case` (scripted conversations, LLM judge), `diff_runs`, `case_from_transcript`, suites import/export,
  templates loader, solution build/parse (secret masking), environment-variable validation/substitution, `scan_gaps`.
- `astrala/guardrails.py` — pure checks: config `normalize`, blocked phrases/topics/patterns, PII detection/redaction
  (email, phone, Luhn-checked cards, mod-97 IBAN, US SSN / UK NI, custom patterns), max input length, output validators
  (JSON-schema subset, forbidden patterns, citation required), moderation prompt + verdict parsing, prompt-injection
  heuristic + `wrap_untrusted`.
- `astrala/features/studiotest.py` — routes, storage (`st_*` tables), enforcement wiring, traced runs, suite runner.
- `astrala/agent_templates/*.json` — 8 templates (support desk, code reviewer, research assistant, meeting-notes,
  HR policy Q&A, SQL helper, writing coach, onboarding guide), each with instructions, starters, suggested tools,
  some with topics, guardrails, a starter test suite and placeholder environment variables.
- `static/js/pages/studio/testing.js` (Agent Studio tab "Test"; also exports `openTemplateGallery()` and
  `importSolution(A)`), `static/css/studiotest.css`.
- Tests: `tests/unit/test_guardrails.py`, `tests/unit/test_studiotest.py`, `tests/integration/test_studiotest_server.py`,
  `tests/ui/test_ui_studiotest.py`.

## How it works
1. **Test pane** (`POST /api/studiotest/agents/{id}/chat`, SSE): runs the saved draft (or `version:N` / `env:<name>`) with
   `temporary: true` under the agent id `studiotest:<id>`, so no chat is stored and reply/tool/approval rows never count
   in the agent's analytics (a switch per conversation opts in). Events stream as in chat; a final `trace` event holds:
   topic and why it fired, flow events (`flow*` events are consumed when a flows package emits them, else "none"),
   variables (topic state / flow vars), each tool call with arguments, result, duration and approval
   (not required / asked→allowed / denied / refused), knowledge queries and chunks with scores and sources, guardrail
   events, the exact final system prompt (observed at `manager.stream` for traced runs only), tokens, model, timing.
   Approvals are answered in the pane through the existing `/api/permission`. "Save as test case" turns the conversation
   into a case with topic/tool expectations prefilled.
2. **Suites**: cases = user turns + expectations per turn: contains, not contains, regex (topic-pattern safety rules +
   deadline), topic or flow fired, tool called (with argument subset), cites source, JSON-schema match, and a
   **model-judged rubric** (labelled everywhere). Runs are background tasks (one at a time per user) against draft,
   a published version or an environment, with a chosen model; unattended approvals are refused. Results per case/turn,
   diff vs. the previous run (new/fixed/regressed/same, reply changed, checks that flipped), history (30 runs kept),
   export/import JSON.
3. **Guardrails** (per agent, `st_guardrails`), enforced for every channel because `startup()` wraps `svc.agent.run` on
   the instance (input: length, blocked content, PII redact/block, optional moderation model — fail closed; a blocked
   message never reaches the model) and a `session_start` hook wraps `ctx.emit` (top-level reply text is held until the
   generation ends, checked — blocked content, forbidden patterns, JSON schema, citation, PII redaction — then released,
   so the stored transcript and published channels only see checked text; retrieved excerpts that look like injection are
   wrapped in place before the model sees them). A `post_tool` hook flags injection in tool results. Every trigger is a
   row in `st_guardrail_events` (no PII stored: types and counts only; refused questions stored with PII masked) and a
   `guardrail` event in the trace; counts in the Guardrails sub-tab (test sessions excluded by default).
   Trade-off: with reply checks on, replies appear when complete instead of word by word (the UI says so).
4. **Templates**: `GET /api/studiotest/templates`, `POST /api/studiotest/templates/{id}/create` (Ask mode, suggested tools
   that exist here, guardrails, starter suite, placeholder variables). UI: "New agent from a template" in the Test tab.
5. **Solutions and environments**: solution export (agent + topics + custom tools (untrusted on import) + knowledge
   settings, optionally pasted/uploaded KB files + guardrails + suites + variables; secret-looking values masked, vault
   references `{{secret:NAME}}` kept unresolved); preview (counts, conflicts with your agents of the same name, notes)
   and import as new or replace (replace keeps the target's knowledge bases; non-admins never import server file/folder
   sources). Environments dev/test/production label publish versions (reusing `agent_versions`); promote/roll back with
   history; promoting to production calls `Publisher.rollback()` so it becomes the live published version. Per-environment
   variables (plain values; secret-looking values refused with a pointer to the vault) are substituted as `{{env.NAME}}`
   in the instructions at run time (production for published channels, the run's target env for tests, dev otherwise).
6. **Insights**: thumbs up/down from the publish `feedback` table with the question and reply behind each; "unanswered
   questions" from the agent's visible stored conversations (owner's own + published) — fallbacks, retrieved-but-uncited
   answers, hedged answers — plus guardrail refusals; each becomes a test case (into "Unanswered questions" suite).

## Tests (run 2026-12-08)
- `tests/unit/test_guardrails.py`: 68 passed (config refusals incl. ReDoS shapes, PII positives/negatives, hostile inputs
  under 3 s, blocked phrase/topic/pattern, length, PII redact/block, output block/flag/schema/citation/redaction,
  injection positives/negatives, wrap cannot be closed early, verdict parsing, schema subset).
- `tests/unit/test_studiotest.py`: 52 passed + 1 skipped (19 evaluator cases, bad expectations, hostile regex, trace,
  runner + judge, diff, cases from chat, suites, templates valid, solution masking/round trip, env vars, gaps; on the
  real `Agent` with the FakeProvider: input block never reaches the model, redaction reaches the model, moderation
  block + fail closed, reply checks before the transcript, tool injection flag, traced turn with denied approval /
  system prompt / tokens / env substitution and replies recorded only under `studiotest:<id>`, judge, retrieval wrap).
  The skipped test passes against a patched copy: `ASTRALA_ST_AGENT_FILE=<patched agent.py>` → 53 passed.
- `tests/integration/test_studiotest_server.py`: 6 passed (server mode, fake backends): pane trace + no chat stored;
  suite vs draft and published version, history, diff, export/import, case from chat; guardrails on the web-key
  `/api/pub/chat` (block and output withhold) with recorded events and the refusal in insights; environments
  promote/rollback/vars + run against `env:production`; templates + solution export/preview/import/replace;
  isolation (other builder 404 on 12 routes and runs, user/anon refused, admin allowed).
- `tests/ui/test_ui_studiotest.py`: 4 passed (pane + trace + save case + suite run; guardrails try-it, environments,
  insights, template gallery; 390 px light/dark without page overflow; no console errors).
- `tests/unit` whole: all pass except files owned by other workers mid-edit (`test_deploy_artifacts.py`; once
  `test_security_headers.py::test_templates_have_no_inline_script_or_handlers` on an `appx-boot.js` template).

## Not done / known issues
- Moderation checks user messages only (output moderation would need an async post-generation hook).
- Tool results that look like injection are flagged, not wrapped for the model, until the agent.py patch is applied.
- Feedback exists only for published conversations (ordinary chats have no thumbs).
- `/api/analytics` itself does not show guardrail counts (shown in the Test tab); the analytics page is not this package's.
- The enforcement wraps `agent.run` / `manager.stream` on the instances at startup; a cleaner `pre_run` hook would
  be a small agent.py change if the lead prefers.

## Routes (all minimum role **builder**, each checked with `access.can_edit_agent` → 404 otherwise)
`GET /api/studiotest/status`, `GET /api/studiotest/templates`, `POST /api/studiotest/templates/{tid}/create`,
`POST /api/studiotest/solutions/preview`, `POST /api/studiotest/solutions/import`, and under
`/api/studiotest/agents/{aid}/`: `POST chat`, `POST cases/from-chat`, `GET|POST suites`, `POST suites/import`,
`GET|PUT guardrails`, `POST guardrails/check`, `GET guardrails/events`, `GET solution`, `GET environments`,
`POST environments/{env}/promote`, `POST environments/{env}/rollback`, `PUT environments/{env}/vars`, `GET insights`,
`POST gaps/to-case`; `GET|PUT|DELETE /api/studiotest/suites/{sid}`, `GET suites/{sid}/export`, `POST suites/{sid}/run`,
`GET suites/{sid}/runs`, `GET /api/studiotest/runs/{rid}`, `POST /api/studiotest/runs/{rid}/cancel`.
No new dependencies (own JSON-schema subset; `regex` already required).

## agent.py patch (optional; `git apply`)
```diff
--- a/astrala/agent.py
+++ b/astrala/agent.py
@@ -213,6 +213,8 @@
 
 
 class Agent:
+    POST_TOOL_REPLACES = True   # a post_tool hook may return text that replaces the result the model sees
+
     def __init__(self, manager: ModelManager, store: Store, mcp, db=None, studio=None, knowledge=None, presets=None) -> None:
         self.manager, self.store, self.mcp = manager, store, mcp
         self.db, self.studio, self.knowledge, self.presets = db, studio, knowledge, presets
@@ -1131,7 +1133,9 @@
         self._audit(ctx, name, spec.source, args, "allow", how, not is_error, time.perf_counter() - t0, len(result or ""))
         for hook in self.hooks.get("post_tool", ()):
             try:
-                await hook(ctx, name, args, result, is_error)
+                replaced = await hook(ctx, name, args, result, is_error)
+                if isinstance(replaced, str):   # e.g. guardrails wrap a result that looks like prompt injection
+                    result = replaced
             except Exception:
                 log.exception("post_tool hook failed")
         return result, is_error, meta
```
(The workspace `post_tool` hook returns None, so it is unaffected.)
