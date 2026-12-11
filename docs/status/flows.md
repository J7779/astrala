# Package `flows` — topic flows with a visual editor (round 5)

> Historical handoff of the Python app (round 5). The Python code it describes was removed on 2026-12-10; the C++
> state of this area is in `cpp/docs/status/` and the README.

## What exists
- `astrala/flows.py` — model, validation, safe expression language, entity extraction, triggers, interpreter, state store.
- `astrala/features/flows.py` — routes, `flow_state` table, wiring into the agent loop, daily purge (states idle > 30 days).
- `static/js/pages/studio/flows.js` + `static/css/flows.css` — the Agent Studio **Flows** tab.
- Tests: `tests/unit/test_flows_model.py`, `tests/unit/test_flows_runtime.py`, `tests/integration/test_flows_server.py`, `tests/ui/test_ui_flows.py`.

### Model
Flows live in the agent (`agent["flows"]`, list, max 50 flows × 100 nodes), so they are part of agent export/import and of
the published snapshot (`publish.snapshot_of` copies every key but ownership/presentation; no publish.py change needed).
A flow: `id, name, description, enabled, system ("" | greeting | fallback | escalate | error), trigger {phrases, regex,
intent, threshold}, start, nodes[], variables[] {name, scope flow|global, default}`.
Node types: `message` (text, `{var}` interpolation), `question` (var, entity text|number|yesno|choice|date|email|regex,
options, pattern, retry_text, max_retries 0–5, skip_if_known, next, fail_next), `condition` (≤10 branches `{expr, next}`
+ else_next), `set` (var, expr), `tool` (tool, args with `{var}` — a value that is exactly `{var}` keeps its type —, var,
next, error_next), `generate` (instructions, knowledge, var), `goto_flow`, `goto_agent` (agent, text), `end` (scope flow |
conversation, text). Variables: `name` flow-local, `global.name` conversation-wide, read-only `sys.user_message,
sys.channel, sys.date, sys.time, sys.user_id, sys.agent, sys.conversation_id`.
`clean_flows` normalizes (never drops an incomplete flow, so the editor can show its errors); runtime skips any flow
with validation errors.

### Validation (`validate_flows`)
Missing start / missing connection targets, unreachable nodes, loops that never pass a question that always waits
(“cycles without a wait”), variables used but never set/declared (with a hint when `global.` is missing), bad
expressions, empty texts, invalid var names, choice with < 2 options, refused regex shapes (studio.regex_problem), missing
handoff targets, intent without description, two enabled system flows of one kind; warnings: no trigger, unconnected
question. Hard limit at runtime: 50 nodes per user message (`MAX_STEPS_PER_TURN`), then the error flow runs.

### Expression language
Hand-written tokenizer + recursive-descent parser to a tuple tree, evaluated by a small interpreter (never `eval`):
`== != < <= > >= and or not contains in + - * / %`, literals, lists, variables, functions
`lower upper trim len number text empty startswith endswith round abs min max`. Bounds: 500 chars, depth 32, 2000
evaluation ops, |numbers| ≤ 1e15, text ≤ 8000 chars, no string repetition, no attribute/index access, division by
zero is an error. `==` on text is case-insensitive; numeric text compares as numbers; ISO dates compare as text.

### Triggers and system flows
Phrases and regular expressions reuse `studio.match_topic` / `studio.safe_search` (bounded patterns, 50 ms deadline).
Model-based intent: when no phrase/pattern matches, flows with `trigger.intent` and a description are offered to the
model in one quiet call (`temperature 0, max_tokens 60`, output not shown), reply `{"flow": n|0, "confidence": x}`;
below the flow's threshold (default 0.6) = unsure. Cached per (agent, model, message, candidates), LRU 256.
System flows (only for agents that have at least one enabled flow): greeting = first turn with no match (default off);
fallback = nothing matched or intent unsure (default off: the model answers); escalate = default phrases (“talk to a
human”, …) → message + `escalate` trace event; error = default “Sorry, something went wrong…”. A flow with the same
`system` kind overrides the default; a disabled override turns it off.

### Interpreter
`FlowRun(agent, ctx, req, store).turn(messages)` → True when a flow answered. A waiting question resumes with the next
user message (re-prompt on invalid input, `fail_next` or a short apology after max retries); another flow's trigger
interrupts it. State per conversation in table `flow_state (user_id, session_id, agent_id)`; temporary chats keep it in
the client's `topic_state` as `{"flows": …}` and it is re-checked on the way back (unknown flow/node, non-question
waiting node, oversized vars are dropped). Tool nodes go through `Agent._run_call` (permission mode, approvals, roles
and published-agent policy apply). Generative nodes use `Agent._generate` (+ `_retrieve` when knowledge is on).
Handoff to another agent swaps `ctx.agent` for the rest of the turn and remembers it for the conversation; allowed
targets: never itself; local mode any agent; server mode own or org-shared agents; published conversations only an
agent of the same owner that is published (its live snapshot). End conversation clears globals.
Trace events: `{"type":"flow","event": started|node|waiting|invalid|var|branch|handoff|interrupted|escalate|choices|error|ended|conversation_end, …}`.
Published-agent streams drop them (turn_events forwards only known types); the chat UI ignores them today.
**Old topics keep working, both engines run**: flows get the turn first; if no flow handles it, the existing topic code
runs unchanged. No migration.

Works in the normal chat (`/api/chat`), the published web-key API (`/api/pub/chat`, conversation state server-side) and
the OpenAI-compatible `/v1/chat/completions` of a published agent (stateless per request unless a conversation id is
used), and anything else that calls `Agent.run` with the agent (test pane). The hosted page uses the same pub-chat path
but was not tested separately.

### Editor (Flows tab)
Flow list (enable switch, duplicate, delete, new flow), canvas (DOM nodes + one SVG layer, drag to arrange, drag a port
onto a node to connect / into empty space to disconnect, wheel pan, Ctrl/⌘-wheel zoom, zoom buttons, fit), side panel
(Node / Flow / Variables), validation chip + problem list (click selects the node) + error marks on nodes (debounced
server validation), undo/redo (buttons, Ctrl+Z / Ctrl+Shift+Z / Ctrl+Y; one step per text edit), Ctrl+S saves.
Keyboard: every node is focusable (focus selects it and scrolls the canvas to it), arrows move it (Shift = 100 px),
Delete removes it, Enter jumps to its form; connections are selects in the form; “Add node…” connects the new node to
the selected node’s first free output. List view (and at ≤ 760 px always) shows an outline + form instead of the
canvas. Save = save pending agent edits first if any, PUT /api/flows, then reload the editor.

## How it was tested (all run, all passing)
- `tests/unit/test_flows_model.py` — 77 tests: expressions (25 cases), 17 refused expressions, hostile input (nesting,
  length, number/text size, division by zero, repetition, cost), templates, 30 entity cases, normalization, validation
  (good flow, every error kind, loop through a question, globals hint, duplicate system flows), intent parsing, state checks.
- `tests/unit/test_flows_runtime.py` — 11 tests in the real agent loop with FakeProvider: question+condition+tool over
  three turns with retries, state across an Agent restart and per conversation, temporary-chat state + tampering, step
  limit → error flow, generative node + custom error flow, intent + cache + unsure→fallback, greeting/escalate
  default/override, interrupt + goto_flow + skip-if-known + choice + end conversation, handoff to agent (+ refused in
  server mode for another owner's private agent), old topics and plain agents unaffected, flows with errors never run.
  Run both ways: as is (feature wraps `Agent._run`) and with `ASTRALA_FLOWS_AGENT_FILE=<patched agent.py>` (seam): 11/11 each.
- `tests/integration/test_flows_server.py` — 5 tests on harness servers: routes + agent PUT keeps flows; multi-turn
  flow through `/api/chat` incl. saved transcript; published agent from its snapshot (draft edit not live) via
  `/api/pub/chat` and `/v1/chat/completions`; export/import carry flows; server mode: other builder 404 on all four
  routes, user/anon refused, admin allowed, owner's chat runs the flow.
- `tests/ui/test_ui_flows.py` — 3 tests (Chrome): build a flow with clicks/selects, drag + undo, arrow key move, save,
  reload, run it in the chat (question → answer → interpolated reply), no console errors; 390 px light + dark: list +
  form, no horizontal overflow, no console errors.
- `tests/unit` full run: only failures are in files I do not own (`test_deploy_artifacts.py` ×2,
  `test_security_headers.py::test_templates_have_no_inline_script_or_handlers`).

## Not done / known issues
- Handoff to a flow does not return to the calling flow (it transfers).
- Handoff to an agent keeps the first agent's model, permission mode and run policy; the target's instructions,
  tools list and knowledge apply. It lasts until the conversation ends (no "hand back").
- The chat UI does not display flow trace events yet (chat.js is not mine).
- Until the studio.py request is applied, `features/flows.py` wraps `studio.normalize` at install so agent saves keep
  flows (steps aside automatically once studio does it). Until the agent.py request is applied it wraps the agent
  instance's `_run` (calls `_ensure_model` itself, only for agents with enabled flows).
- The hosted page was not exercised separately (same `/api/pub/chat` path as the tested API).

## Routes (all `POLICY (ANY, ^/api/flows(/|$), builder)`; each also checks edit rights on the agent → 404)
- `GET /api/flows/{agent_id}` — builder
- `PUT /api/flows/{agent_id}` — builder
- `POST /api/flows/{agent_id}/validate` — builder
- `POST /api/flows/{agent_id}/match` — builder

## New dependencies
None.

## Requests for the lead
1. `astrala/agent.py` — turn-handler seam (checked with `git apply --check`; `tests/unit/test_flows_runtime.py` passes
   with it via `ASTRALA_FLOWS_AGENT_FILE`; `features/flows.py` uses it automatically when present):

```diff
--- a/astrala/agent.py
+++ b/astrala/agent.py
@@ -229,6 +229,8 @@
         # is_error)`, session_start / session_stop `async (ctx)`.
         self.prompt_parts: list = []
         self.hooks: dict[str, list] = {"pre_tool": [], "post_tool": [], "session_start": [], "session_stop": []}
+        # turn_handlers: `async (ctx, req, client_messages) -> bool`; True = the handler answered the turn (topic flows).
+        self.turn_handlers: list = []
 
     def register_tool(self, schema: dict, handler, *, label: str = "", needs_approval: bool = False, read_only: bool = True,
                       host: bool = False, available=None, needs_approval_fn=None) -> None:
@@ -677,6 +679,9 @@
             return
         last_user = next((m for m in reversed(client_messages) if m.get("role") == "user"), None)
         user_text = (last_user or {}).get("content") or ""
+        for handler in self.turn_handlers:
+            if await handler(ctx, req, client_messages):
+                return
 
         # Topics (studio agents): a scripted topic takes the turn over completely.
         topic_instructions = ""
```

2. `astrala/studio.py` — keep flows in `normalize` (checked with `git apply --check`; the feature's shim detects it and steps aside):

```diff
--- a/astrala/studio.py
+++ b/astrala/studio.py
@@ -66,6 +66,11 @@
         "kind": "script" if t.get("kind") == "script" else "instructions",
         "instructions": str(t.get("instructions") or "")[:20000], "steps": steps,
     }
+
+
+def _clean_flows(raw) -> list:
+    from .flows import clean_flows   # astrala/flows.py imports this module
+    return clean_flows(raw)
 
 
 def normalize(agent: dict, *, keep_id: bool = True) -> dict:
@@ -91,6 +96,7 @@
         "subagents": [str(x) for x in agent["subagents"]] if isinstance(agent.get("subagents"), list) else None,
         "custom_tools": tools,
         "topics": [_clean_topic(t) for t in agent.get("topics") or []],
+        "flows": _clean_flows(agent.get("flows")),
         "knowledge": [normalize_kb(k) for k in agent.get("knowledge") or []],
         "kb_mode": agent.get("kb_mode") if agent.get("kb_mode") in ("auto", "tool", "both") else "auto",
         "starters": [str(s).strip()[:300] for s in (agent.get("starters") or []) if str(s).strip()][:8],
```

3. `static/js/pages/chat.js` (optional): show `{"type":"flow"}` trace events (e.g. a small chip “Flow: Order status” on
   `started`, and choice chips from `event: "choices"`). Ignored today, no errors.
4. `docs/SECURITY.md` route table: regenerate for the four routes above.
