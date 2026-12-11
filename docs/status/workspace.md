# Package `workspace` — projects, memory, skills, custom commands, hooks

> Historical handoff of the Python app (round 5). The Python code it describes was removed on 2026-12-10; the C++
> state of this area is in `cpp/docs/status/` and the README.

Status: built and tested on the backend and in the UI; the agent-loop half (system prompt, auto-memory approval, hooks in
chats) needs the small `astrala/agent.py` patch below, which was validated against a patched copy of agent.py
(4 tests pass) but is **not applied** (agent.py is not this package's file). Until then: memory/skill/knowledge tools work
in chats (they use the existing `register_tool`), but the memory digest, project instructions and the skill list are not
in the system prompt, `memory_save` always asks in Ask mode, and hooks are saved and testable but do not run in chats
(the Hooks tab says so, from `GET /api/workspace/hooks` → `active`).

## Files
- `astrala/workspace.py` (engine: schema, validation, projects, memory + secret detection + digest, front matter, skills,
  command templating, hooks runner + audit)
- `astrala/features/workspace.py` (routes, agent tools, system-prompt contributor, hook adapters)
- `static/js/pages/projects.js`, `static/js/settings/memory.js` (Settings → "Memory and skills": Memory, Skills,
  Commands, Hooks tabs, personal or per-project scope), `static/css/projects.css`
- `tests/unit/test_workspace.py`, `tests/unit/test_workspace_agent.py`, `tests/integration/test_workspace.py`,
  `tests/ui/test_ui_projects.py`

## What exists
1. **Projects** (per account): name, description, icon, colour, working directory (admins only in server mode; must be an
   existing absolute folder, not `/`, not in or under the data folder, symlinks resolved), instructions, default
   model / agent / permission mode, knowledge bases (`{agent_id, kb_id}` checked with the server's `_kb` ownership
   guard, re-checked at run time; searched by the `project_knowledge` tool). Chats are filed in `ws_project_chats`
   (a chat is attached only by its owner; listing joins on the owner's sessions). Deleting a project deletes its
   memories, skills and commands and detaches its chats (the chats are kept). Page `#/projects`: list, create, edit,
   delete, open → facts, instructions, chats (open / remove from project), "New chat" (creates the chat with the
   project's defaults incl. `cwd` and files it under the project, then opens `#/chat/<id>`), "Memory and skills".
   Non-admins never see a project's server path. AGENTS.md / CLAUDE.md come from the chat's working directory as before
   (the project's `cwd` is the chat's `cwd`); project instructions are added in addition.
2. **Memory** (per account, personal or per project): tools `memory_save` (needs approval; not when the account turned
   on auto-memory — via `needs_approval_fn`), `memory_search` (read-only), `memory_delete` (needs approval, only the
   personal scope or the chat's project). Digest in the system prompt: project facts first, then personal, newest first,
   within a token budget (default 600, 100–4000; says how many were left out). 1000 characters per memory, 500 per scope,
   duplicates merged. Key-like strings are refused (OpenAI/Anthropic/GitHub/AWS/Slack/HF/Google/GitLab keys, private
   keys, JWTs, `password: …`-style assignments, credentials in URLs, high-entropy mixed-case tokens); basic, stated as
   such. Settings → Memory: list, search, add, edit, delete, export (Markdown / JSON), clear scope, on/off, auto-memory,
   budget; the UI states memory is not subject to the 28-day retention (no `maintenance` hook touches it).
3. **Skills**: Markdown with front matter (`name`, `description`, optional `allowed-tools`), per account and per project,
   also `.astrala/skills/<name>.md` and `.astrala/skills/<name>/SKILL.md` in the working directory (read only when the
   run may touch server files). Four built-in examples (code-review, write-tests, summarize-document, commit-message),
   each can be turned off. The model sees names + descriptions; `load_skill` returns the body. Import a `.md` or a
   `.zip` folder (SKILL.md + other .md/.txt appended; size/count limits; no path traversal). `allowed-tools` is advisory
   (shown to the model), not enforced.
4. **Custom slash commands**: Markdown templates, per account and per project, plus `.astrala/commands/*.md` in the
   working directory. `$ARGUMENTS`, `$1`…`$9` (shell-style word splitting), declared names as `$name`/`${name}` from
   `name=value` or positional words; single pass (argument text is never re-expanded). Built-in command names are
   reserved. API lists them and expands them; **the chat page's `/` menu does not use them yet** (request below).
5. **Hooks** (admin-only routes; never for published-agent conversations): events `pre_tool`, `post_tool`,
   `session_start`, `session_stop`; tool-name glob matcher; argument list (absolute executable path, no shell) unless the
   admin explicitly picks shell (`/bin/sh -c`, with a confirmation in the UI); JSON payload on stdin (tool arguments
   redacted like the audit log); minimal environment (PATH, HOME, LANG, … — no API keys/tokens from Astrala's
   environment); timeout 0.1–120 s, process group killed; pre_tool: non-zero exit or timeout blocks the call and the
   output is the reason. Every execution writes an `audit_log` row (`tool = hook:<event>`, `source = hook`). They apply to
   every account's chats (admin-managed, like managed hooks). "Test" runs a hook once with a sample payload.

## Tests (run on 2026-12-08)
- `tests/unit/test_workspace.py`: 31 passed (projects + isolation, cwd guard incl. symlink into data, 11 secret
  patterns refused, ordinary facts accepted, memory scopes/limits/search/dedupe, digest budget, prefs, front matter,
  skill precedence + folder skills + data-folder refusal, zip import, command templating + validation + folder
  commands, hook validation, blocking/pass/timeout/no-env-leak/audit rows, shell only when chosen, feature tools +
  prompt contributor + published-run exclusion + isolation, hooks skip published runs, startup without seams).
- `tests/unit/test_workspace_agent.py`: 4 tests through the real `Agent` (system prompt, auto-memory approval, pre/post
  tool hooks + audit, session hooks around `Agent.run`). **Skipped now** (no seams); with
  `ASTRALA_WS_AGENT_FILE=<patched copy of agent.py>` all 4 passed.
- `tests/integration/test_workspace.py`: 7 passed on a server-mode harness with the fake provider (projects isolation,
  non-admin 403 on working directory, admin cwd validation, chat attach only by owner, memory isolation + secret 400 +
  export, memory tool in a real chat sees only the caller's memories, skills/commands isolation + zip import + expand,
  hooks 403 for user and builder, admin save/test + audit row, delete keeps chats).
- `tests/ui/test_ui_projects.py`: 4 passed (Projects page create/open/new chat/edit/delete and Memory settings
  add/refuse secret/search/delete, Skills and Commands tabs, Hooks tab; at 1280 and 390 px; no console errors other
  than the deliberate 400 of the refused secret).
- `tests/unit` whole: 1200 passed, 3 failed in `test_deploy_artifacts.py` (Dockerfile/compose files being edited by
  another worker), 4 skipped (above). `tests/security/test_route_policy.py`: every route classified; only
  `test_security_doc_table_is_current` fails (route table to be regenerated by the lead).

## Not done / known issues
- Agent-loop integration waits for the agent.py patch (above). Chat page: no `/` menu entries for custom commands and no
  project filter in the sidebar yet (requests below). The `#/projects` rail entry is still hidden.
- Folder skills/commands are re-read on each run/listing (small, capped at 100 files; no cache).
- Secret detection is heuristic. Skill `allowed-tools` is advisory.
- Hooks run with Astrala's OS user; an admin who configures a shell hook owns what it does.

## Routes (minimum role)
`/api/workspace/hooks`, `/api/workspace/hooks/test` — **admin** (GET/PUT, POST).
Everything else under `/api/workspace/` — **user**, each object checked against `svc.me().id`:
`GET status`; `GET|POST projects`; `GET|PUT|DELETE projects/{pid}`; `GET projects/{pid}/chats`;
`PUT|DELETE projects/{pid}/chats/{sid}`; `GET chat-projects`; `GET|PUT prefs`; `GET|POST memory`;
`PUT|DELETE memory/{mid}`; `POST memory/clear`; `GET memory/export`; `GET|POST skills`; `POST skills/import`;
`PUT|DELETE skills/{sid}`; `GET|POST commands`; `PUT|DELETE commands/{cid}`; `POST commands/expand`.
Setting a project's working directory: admin only in server mode (403 otherwise).

## Decisions
- Tables `ws_projects`, `ws_project_chats`, `ws_memory`, `ws_skills`, `ws_commands`; prefs in `kv` (`ws_prefs:<user>`),
  hooks in `kv` (`ws_hooks`). No new dependency (own front-matter parser).
- The chat→project link is a table, so it works without chat.js sending anything; the run also accepts
  `project_id` / `chat.project_id` in the request (and then files the chat) once the prompt seam exists.
- Published-agent runs (`ctx.channel` or `policy.no_approval`) get no memory, skills, project data or hooks.

## Security round 5
- A working directory's own files (`.astrala/commands`, `.astrala/skills`) no longer outrank the user's: commands resolve project > personal > folder, skills project > personal > built-in > folder. A folder skill whose name is taken is offered as `<name>-folder`; it never replaces a personal or built-in skill (also not one the user switched off). In the system prompt, folder skills are listed under their own heading as supplied by the working directory, not by the user.
- Not done here (chat UI): showing the source of a command in the `/` menu and asking before a folder command's text is sent. The API already returns `source: "folder"`.

## Requests for the lead
1. `astrala/agent.py` (validated; `tests/unit/test_workspace_agent.py` turns on by itself once applied):

```diff
@@ -224,12 +224,17 @@
         # "read_only", "host" (acts on the server machine: admin-only in server mode), "available" (optional
         # callable(ctx) -> bool)}. handler is `async (args, ctx: RunContext) -> str | (str, meta dict)`.
         self.extra_tools: dict[str, dict] = {}
+        # Feature seams. prompt_parts: `(ctx, req) -> str | None`, appended to the system prompt. hooks: pre_tool
+        # `async (ctx, name, args) -> reason | None` (a reason blocks the call), post_tool `async (ctx, name, args, result,
+        # is_error)`, session_start / session_stop `async (ctx)`.
+        self.prompt_parts: list = []
+        self.hooks: dict[str, list] = {"pre_tool": [], "post_tool": [], "session_start": [], "session_stop": []}
 
     def register_tool(self, schema: dict, handler, *, label: str = "", needs_approval: bool = False, read_only: bool = True,
-                      host: bool = False, available=None) -> None:
+                      host: bool = False, available=None, needs_approval_fn=None) -> None:
         name = schema["function"]["name"]
         self.extra_tools[name] = {"schema": schema, "label": label or name, "handler": handler, "needs_approval": needs_approval,
-                                  "read_only": read_only, "host": host, "available": available}
+                                  "read_only": read_only, "host": host, "available": available, "needs_approval_fn": needs_approval_fn}
 
     # ------------------------------------------------------------ tools
     def _internal_specs(self) -> dict[str, ToolSpec]:
@@ -282,7 +287,8 @@
                 specs[name] = spec
         for name, t in self.extra_tools.items():
             if permitted(name) and (t["available"] is None or t["available"](ctx)):
-                specs[name] = ToolSpec(t["schema"], "astrala", t["needs_approval"], t["read_only"], "extra", t["label"], t)
+                needs = bool(t["needs_approval_fn"](ctx)) if t.get("needs_approval_fn") else t["needs_approval"]
+                specs[name] = ToolSpec(t["schema"], "astrala", needs, t["read_only"], "extra", t["label"], t)
         for schema in self.mcp.tool_schemas():
             name = schema["function"]["name"]
             if permitted(name):
@@ -416,6 +422,14 @@
             if rules:
                 system += f"\n\n# Project rules (from {rules[0]} in the working directory)\n{rules[1].strip()}"
                 info["rules"] = rules[0]
+        for part in self.prompt_parts:
+            try:
+                extra = part(ctx, req)
+            except Exception:
+                log.exception("system-prompt contributor failed")
+                extra = None
+            if extra:
+                system += "\n\n" + extra.strip()
         if with_tools:
             system += (
                 "\n\n# Environment\n"
@@ -617,12 +631,21 @@
             emit({"type": "done"})
             return
         try:
+            await self._lifecycle("session_start", ctx)
             await self._run(ctx, req, client_messages)
         finally:
             self.manager.unhold(ctx.hold)
             self._save_session(ctx, req, recorder)
+            await self._lifecycle("session_stop", ctx)
         emit({"type": "done"})
 
+    async def _lifecycle(self, event: str, ctx: RunContext) -> None:
+        for hook in self.hooks.get(event, ()):
+            try:
+                await hook(ctx)
+            except Exception:
+                log.exception("%s hook failed", event)
+
     def _save_session(self, ctx: RunContext, req: dict, recorder: Recorder) -> None:
         if ctx.temporary or not (self.db and ctx.session_id and re.match(r"^[A-Za-z0-9_-]{1,64}$", ctx.session_id)):
             return
@@ -1057,6 +1080,15 @@
                 return (f"Refused by a permission rule: '{name}' with these arguments is denied in this workspace. "
                         "Do not retry it or work around it; tell the user what you wanted to do."), True, None
             return "The user declined this tool call. Do not retry it; ask what they would like instead.", True, None
+        for hook in self.hooks.get("pre_tool", ()):
+            try:
+                reason = await hook(ctx, name, args)
+            except Exception as e:
+                log.exception("pre_tool hook failed")
+                reason = f"the hook failed ({type(e).__name__})"
+            if reason:
+                self._audit(ctx, name, spec.source, args, "deny", "hook", False)
+                return f"Blocked by a hook: {reason}\nDo not retry it or work around it; tell the user.", True, None
         ctx.send({"type": "tool_running", "id": call["id"]})
         t0 = time.perf_counter()
         meta = None
@@ -1097,6 +1129,11 @@
             except Exception:
                 pass
         self._audit(ctx, name, spec.source, args, "allow", how, not is_error, time.perf_counter() - t0, len(result or ""))
+        for hook in self.hooks.get("post_tool", ()):
+            try:
+                await hook(ctx, name, args, result, is_error)
+            except Exception:
+                log.exception("post_tool hook failed")
         return result, is_error, meta
 
     def _todo(self, ctx: RunContext, args: dict) -> str:
```

2. `static/js/pages/chat.js` — custom commands in the `/` menu (API: `GET /api/workspace/commands?project=&cwd=` →
   `commands: [{name, description, argument_hint, arguments, body}]`; `POST /api/workspace/commands/expand
   {name, arguments, project_id?, cwd?}` → `{text}`):
   - add `let wsCommands = [], wsKey = null;` and
     `async function loadWsCommands() { const p = new URLSearchParams(); if (C.chat.project_id) p.set('project', C.chat.project_id); if (C.chat.cwd) p.set('cwd', C.chat.cwd); try { wsCommands = (await api('/api/workspace/commands?' + p)).commands; } catch { wsCommands = []; } }`
   - `updateSuggest()`: regex `/^\/([a-z]*)$/` → `/^\/([a-z0-9_-]*)$/`; inside that branch first
     `if (wsKey !== C.chat.id) { wsKey = C.chat.id; loadWsCommands().then(updateSuggest); }` and append
     `...wsCommands.filter((c) => c.name.startsWith(slash[1]) && !COMMANDS.some((b) => b.name === c.name)).map((c) => ({ label: '/' + c.name + (c.argument_hint ? ' ' + c.argument_hint : ''), sub: c.description || 'Custom command', value: { name: c.name, arg: c.argument_hint || (/\$/.test(c.body) ? 'arguments' : '') }, icon: 'terminal' }))`
     to `sugItems`.
   - `submit()`: after the `COMMANDS.some(...)` line add
     `if (wsCommands.some((c) => c.name === name)) { els.input.value = ''; autosize(); els.suggest.hidden = true; updateSend(); return runWsCommand(name, rest.join(' ')); }`
   - `runCommand` `default:` → `if (wsCommands.some((c) => c.name === name)) return runWsCommand(name, arg); toast(...)`.
   - `async function runWsCommand(name, arg) { try { const r = await api('/api/workspace/commands/expand', 'POST', { name, arguments: arg, project_id: C.chat.project_id || undefined, cwd: C.chat.cwd || undefined }); const msg = { id: uid(), role: 'user', content: r.text }; if (C.streaming) { C.queue.push(msg); renderQueue(); updateSend(); } else await sendMessage(msg); } catch (e) { toastError(e); } }`
3. Chat sidebar project filter (chat page's job): `GET /api/workspace/projects` (names) + `GET /api/workspace/chat-projects`
   (`{map: {session_id: project_id}}`) → a "Project" select over the chat list filtering `C.chats` client-side.
   Optional: send `project_id: chat.project_id` in the `/api/chat` body (already honoured once the prompt seam exists).
4. Unhide the `#/projects` rail entry.
5. `docs/SECURITY.md` route table: regenerate (routes above). No pip dependencies.
