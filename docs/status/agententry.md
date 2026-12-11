# Package `agententry` — talk to an agent inside its entry, with an activity map

> Historical handoff of the Python app (round 5). The Python code it describes was removed on 2026-12-10; the C++
> state of this area is in `cpp/docs/status/` and the README.

Status: items 1–6 built and tested (2026-12-09), including the optional item 5. One request for the lead (role "user"
cannot see the Agents rail item yet: a one-line change in `static/js/core.js`).

## What it does
1. **Agent entry** (`#/agents/<id>`): the settings tabs on the left, a docked **"Test your agent"** panel on the right.
   Open by default on wide screens (remembered), "Test" button in the header toggles it (`aria-pressed`), close button
   in the panel, width remembered (`localStorage astrala.ae.width`), resizable by dragging the separator or with the
   keyboard (separator role, ←/→ 16 px, Shift 64 px, Home/End), the settings keep at least 400 px. Under 900 px the panel
   is a full-height sheet opened by "Test" (Esc or × closes it). The panel is the traced test pane moved out of the
   Test tab: it runs the **saved draft**; with unsaved edits it says "Testing the saved draft — save to include your
   changes." with a Save button (no silent save). "Run options": run against draft / a published version / an
   environment, model, count in analytics. New conversation, starters (on the empty conversation), approvals answered
   in the panel, "Save as test case". **Attachments are not supported** by the traced route (last message must be text);
   the panel says "Text only here: attachments and audio work in “Open conversation”." The Test tab keeps Suites,
   Guardrails, Environments, Insights (and a button that opens the panel).
2. **Activity map** (`static/js/pages/studio/activity.js`, default export `{ create(host, opts) → { reset, push, done,
   begin, highlight, setView, element, turns } }`, seam 3). Per user message, top to bottom: message received → topic
   (name, trigger phrase; match score shown as "not recorded" because topic matching has none) or "No topic: general
   answer" → topic/scripted steps → each knowledge base searched (query, method, results with scores) → excerpts
   (score, base, title/locator/page/URL/document, cited or not — from `[n]` markers in the reply) → model calls (model,
   tokens in/out, time, finish reason; the exact system prompt on the last call from the trace) → tool calls (arguments,
   approval not required / asked / allowed / denied, result, duration, error; file tools show the path or pattern and
   the paths named in a glob/grep result; MCP tools show the server) → guardrails → notices/errors → reply (length,
   citations, whole-turn tokens and time). Nodes appear live (running, waiting for approval, done, failed, flagged); a
   node opens a details drawer (full values, long ones collapsed, Copy, Esc closes); Map / List (List = the existing
   step trace when a trace exists, else a timed step list); filters Knowledge / Tools / Files / Model. The final `trace`
   event fills in durations, approvals, base per excerpt, per-base searches, system prompt, tokens. Anything not in the
   events/trace reads "not recorded". The pure reducer (`newTurn / reduce / finish / visibleNodes`) has no DOM or app
   imports and is unit-tested in node.
3. **Panel views**: "Conversation" / "Activity"; when the panel is ≥ 760 px wide a "side by side" toggle (on by default)
   shows both (container query). Each reply has an "Activity" button that highlights its turn in the map; clicking a
   turn header in the map highlights the reply. "Variables" (topic/flow variables from `topic_state` events and the
   trace) appear under each turn when present.
4. **Stored conversations** (seam 2): "Open conversation" → `#/agents/<id>/chat[/<chat id>]`; `agents.js show()` calls
   `chat.js embedAgentChat(host, {agentId, chatId})` (guarded; if missing, editors get the docked panel, others the old
   `chatWith`), and `releaseAgentChat()` when leaving the route or the page. Agents list: every card has **Talk**;
   **Edit** and the ⋮ menu only for accounts that may edit it (admin, or a builder who owns it; everyone in local mode).
   Role "user" (server mode): cards of the agents `GET /api/agents` returns, Talk only; no New agent / Import /
   Subagents; `#/agents/<id>` goes to the conversation route (never the editor, panel or a trace). The default
   "Astrala" card ("Code") shows only where Code is available (local mode, admins).
5. **Activity for a stored conversation**: an "Activity" toggle in the conversation header draws the same map from the
   `run-start` / `run-event` / `run-end` bus events of that agent's runs (no trace-only details: no system prompt, no
   per-base searches — the map shows what the events carry).

## Backend changes (within the package's files)
- `astrala/studiotest.py` `Trace`: tool `kind` (file / mcp / knowledge / subagent / tool) and MCP `server`; `on_search()`
  records each knowledge base searched (base, query, method, note, error, duration, results with chunk id/score/dense/
  bm25); `files` (from file-tool arguments + paths named in successful glob/grep results); `knowledge.searches`,
  `knowledge.chunks[].kb` (None when not observed), `.cited`, `knowledge.cited`; excerpts keep chunk_id/source_id/doc/
  url/page. Helpers `tool_kind`, `files_touched`, `cited_numbers`.
- `astrala/features/studiotest.py`: `install_search_observer()` wraps the agent's knowledge service `search` (with
  `functools.wraps`, so the agent's keyword-argument check still works) for traced runs only (context variable), and the
  traced route streams a live `kb_search` event per base searched. No new routes, no new tables.

## Routes and roles
No new routes. `POST /api/studiotest/agents/{id}/chat` (builder + `access.can_edit_agent`, else 404) now also streams
`kb_search` events and returns the extended trace. Traces stay owner/admin-only: a user gets 403 (policy), another
builder 404, on an org-visible agent too.

## Tests (run 2026-12-09)
- `tests/unit/test_activity_map.py`: 6 passed (node: full sequence topic + kb search + excerpts + model + read_file +
  MCP tool with approval + denied write_file + guardrail + reply: nodes, order, states, details, filters, cited flags;
  live running/waiting states; no topic + error; trace fill-in incl. base per excerpt, files, system prompt, variables;
  "not recorded").
- `tests/unit/test_studiotest.py`: 52 passed, 1 skipped (unchanged; skip = optional agent.py patch).
- `tests/integration/test_studiotest_server.py`: 8 passed (6 existing + `test_trace_records_knowledge_bases_files_and_citations`
  (admin agent with a BM25 knowledge base and list_directory: live kb_search, searches, base per excerpt, cited list,
  tool kind, files) + `test_role_rules_for_talking_and_traces` (org-visible agent: user lists, gets read-only data
  without instructions, talks through `/api/chat`, 403 on the traced route; other builder 404; owner sees the system
  prompt; private agent not listed for the user)).
- `tests/ui/test_ui_agent_entry.py`: 4 passed (1280 light: panel open by default, dirty banner + save, starter, map nodes
  and order, details drawer for file / knowledge / model (system prompt), Esc, filters, Map/List, message↔map
  highlight, keyboard and drag resize + remembered width, side by side, toggle, new conversation; 390 dark: sheet fills
  the screen, send, map, no overflow, close; server mode role "user": Talk only, no Edit/⋮/New agent/Subagents, private
  agent hidden, `#/agents/<id>` shows no editor or panel; stored conversation: chat embedded in the entry, Activity map
  from run events, back to the list releases the chat UI). No console errors.
- `tests/ui/test_ui_studiotest.py`: 4 passed (updated for the docked panel: trace via Activity → List).
- `tests/unit` whole: 1869 passed, 1 failed (`test_imagegen.py::test_classify[Wan-AI/Wan2.2-T2V-A14B…]`, round 6 file, not this package).

## Not done / known limits
- Attachments in the test panel (the traced route accepts text only); use Open conversation.
- Topic match scores: the agent's matcher has none, so "not recorded".
- Per-base searches and the system prompt exist only for traced runs (panel); the stored-conversation map shows what
  the chat events carry.
- The chat page now has its own Activity side panel (codetab) as well as this header toggle in the agent conversation;
  the lead may want to keep only one there.

## README / STATUS lines
- README: "Open an agent to edit it with a docked **Test your agent** panel: chat with the saved draft and watch the
  **activity map** — topic, knowledge bases searched and excerpts cited, tool and file calls with approvals, guardrails,
  model calls — live. Accounts with the user role see shared agents with Talk only."
- STATUS: "agententry: agent entry with docked test panel + activity map (live, details drawer, Map/List, filters),
  stored conversations inside the entry, Talk-only list for role user; trace records knowledge bases, files and
  citations. Tests: unit 6 + 53, integration 8, UI 4 + 4."

## Requests for the lead
1. `static/js/core.js` line ~63 (server-mode `ready()`): delete `if (!me.is_builder) hide('agents');` so accounts with
   role "user" see the Agents rail item (they land there instead of Code). Details: `.scratch/agententry-nav-request.md`.
