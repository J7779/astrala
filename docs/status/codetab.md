# codetab: the Code tab replaces the Chat tab

> Historical handoff of the Python app (round 5). The Python code it describes was removed on 2026-12-10; the C++
> state of this area is in `cpp/docs/status/` and the README.

## What works (and how it was checked)

- **Navigation.** The rail's first item is **Code** (icon `code`, `#/code`); there is no "Chat" item in the rail, the
  More sheet, the command palette, the shortcut sheet, the tour, What's new or the English strings (locales: `nav.chat`
  is now "Code"/"Código"/"コード"…, "New chat" became "New task" in all eight). Internal names stay (`PAGES.chat`,
  `#page-chat`, `data-page="chat"`, `S.page === 'chat'`). `#/chat…` is rewritten to `#/code…` (router and `go()`).
  In server mode an account that is not an admin has no Code item, starts on **Agents** (`#/agents`, whose rail item
  is shown to every role now), `#/code` redirects there, and a `#/code/<chat id>` / `#/chat/<chat id>` link of a
  conversation with a custom agent goes to `#/agents/<agent>/chat/<chat id>`. `chatWith(id)` (palette, agents page)
  opens `#/agents/<id>/chat`; `chatWith('default')`, the rail's + button and Cmd/Ctrl+Shift+O start a new task on Code
  (or open Agents without access). Ctrl/Cmd+1–5 and `g <key>` go to the rail's pages through `pageHref()`.
  Old links elsewhere (`go('/chat/<id>')` in sessions, projects, runs, studio actions, workbench, Create's "Use in chat")
  land on Code through the redirect; a custom agent's conversation then reopens in its entry.
- **Code page** (`static/js/pages/chat.js`): the list is **Tasks**, grouped by folder (pinned first, then each folder by
  most recent use; "Default folder" for tasks without one), from `GET /api/codeenv/tasks` (only the built-in agent's
  conversations, each with its `cwd`). Header: task title, model picker, live stats, Workbench link
  (`#/workbench/review/<task id>` once stored), export, side panel. No agent picker (the Code page always runs the
  built-in agent; `/agent` and the title menu open an agent's entry instead). Empty state: the task's folder (or
  "Choose a folder") and starters for code work. Everything the chat did is kept: attachments, audio, slash commands
  (new `/folder`), todos, context meter, approvals, tool cards, branches, export, temporary tasks, advanced options.
  A stored task gets its address (`#/code/<id>`) after its first reply.
- **Environment bar** (`static/js/code-env.js`, `static/css/code-env.css`) under the message box: folder chip (name,
  full path in the tooltip), git chip (branch, ● count of changed files; the enclosing repository when the folder is
  inside one), the existing Ask / Auto / Plan control (moved here), and the model. The folder chip opens the **picker**:
  favourites and recent folders (per account, on the server), breadcrumbs, a type-to-filter directory list (git
  repositories marked, symlinks marked, hidden folders off until "Hidden" is pressed), "New folder", a path field
  (Enter / Go), a star to favourite, "Use <folder>". Choosing sets `chat.cwd` (the existing mechanism, sent as
  `body.cwd`) and remembers the folder; a new task starts in the last folder used. Changing the folder of a task that
  has messages asks for confirmation and adds a visible note ("Working folder changed from … to …") to the
  conversation. `@` file mentions and workspace commands use the task's folder.
- **Side panel** (the inspector, now with tabs): **Changes** (files this task changed, `+/-` counts, per-hunk and
  per-file accept/reject, accept all / reject all, link to the Workbench review — the Workbench review API, not a
  copy of its page), **Todos**, **Activity** (agententry's `studio/activity.js` map via a guarded dynamic import; the tab
  only exists when the module loads), **Context** (metrics, context window, system prompt, working folder, as before).
- **embedAgentChat / releaseAgentChat** (seam 2): one chat UI instance (its own root element, `display: contents`)
  moved into the host and back. In agent mode: fixed agent (its chip opens the agent's entry), list "Conversations
  with <agent>" (`/api/chatlist?agent_id=`), new conversation button, URLs `#/agents/<id>/chat/<chat id>`, no folder
  chip unless the agent has host tools and the account may use them (the full agent is read with
  `GET /api/agents/<id>`; an agent with its own `cwd` never shows it). Works for role "user". Showing the Code page
  takes the UI back automatically.
- **Run events** (seam 3): `run-start {chatId, agentId, text}`, `run-event {chatId, agentId, ev}` for every stream
  event, `run-end {chatId, agentId}` on the core bus.
- **Backend** `astrala/features/codeenv.py` (module `codeenv`, registered in `MODULES`): browse (directories only,
  never file contents; 500-entry cap; hidden off by default; the git probe is an `lstat` of `.git` and never follows a
  symlinked folder), recent/favourites (kv `codeenv:<user>`; 20 recent, 30 favourites), mkdir (one name, no slashes,
  not `.`/`..`), info (git branch + dirty count through `gitops`, project type from marker files, project commands via
  `devtools.detect_commands`), tasks. Paths are resolved on the server (`~` expanded, symlinks and `..` resolved,
  must exist and be a directory); a deny list (`~/.ssh`, `~/.gnupg`, `~/.aws`, `~/.kube`, `~/.docker`,
  `~/.password-store`, `~/Library/Keychains`, `/etc`, `/private/etc`, `/System`, `/bin`, `/sbin`, `/usr`, `/dev`,
  `/var/root`, `/var/db`, `/Library/Keychains`, … and Astrala's data folder) can be neither browsed nor chosen; the
  file-system root can be browsed but not chosen. Every route is admin-only (POLICY plus a check in each handler);
  POSTs go through the app's CSRF check.

### Tests (all run, all passing at the time of writing)
- `tests/unit/test_codeenv.py` — 9 tests: browse (dirs only, hidden toggle, symlink not probed, no contents), refusals
  (relative, missing, file, `/etc`, data folder, root not choosable), entry cap, recent/favourites/forget per account,
  mkdir (traversal names refused, exists 409, protected 403), info (branch, dirty count, project type), tasks list
  (only the built-in agent, with `cwd`), non-admin 403 on every route, POLICY.
- `tests/integration/test_codeenv_server.py` — 5 tests on server mode (`ServerMode`): user / builder 403 and anonymous
  401/403 on every route; admin browse / mkdir / info / recent, per-account recent; protected paths; CSRF required on
  POST; a run with `cwd` is listed under that folder.
- `tests/ui/test_ui_code.py` — 4 tests (Chrome, fake models): at 1280 light and 390 dark: `#/chat` → `#/code`, no
  "Chat" in the rail, empty state → picker (path field, filter, enter a folder, use it), git chip shows the branch,
  the next `/api/chat` request carries that `cwd`, folder change mid-task asks and leaves a note and the next request
  carries the new `cwd`, a new task starts in the last folder, tasks grouped by folder after reload, side-panel tabs;
  embedAgentChat into a test host (sends with the fake model, `run-start`/`run-event`/`run-end` seen with the agent id,
  stored under the agent, no folder chip for an agent without host tools), release, Code page still sends with the
  built-in agent; server mode role user: no Code item, `#/code` and `#/chat/<id>` land on Agents, `/api/codeenv/recent`
  403, embedAgentChat with an org-shared agent sends and gets the reply (390 dark). No console errors.
- Updated for the new navigation and still passing: `tests/ui/test_ui_smoke.py` (6; the server-mode test now checks
  admin lands on `#/code`, user on `#/agents` without the Code item), `test_ui_chat.py`, `test_ui_chatx.py`,
  `test_ui_chat_audio.py`, `test_ui_chat_commands.py` (20 together; one selector: "Export this task").
  `tests/ui_common.py` `goto('#/code')` waits for `#page-chat`.

## Routes and roles
| Route | Min role |
|---|---|
| `GET /api/codeenv/browse?path=&hidden=` | admin |
| `GET /api/codeenv/info?path=` | admin |
| `GET /api/codeenv/recent`, `POST /api/codeenv/recent {path, action: use/favourite/unfavourite/forget}` | admin |
| `POST /api/codeenv/mkdir {parent, name}` | admin |
| `GET /api/codeenv/tasks?q=&archived=&folder=&tag=&limit=&offset=` | admin |

## Not done / not verified
- The deny list is enforced by the picker routes only. The agent loop (`astrala/agent.py`, not this package) still
  accepts any existing directory as `body.cwd` for an admin, as before.
- The Changes tab lists and acts on hunks but has no side-by-side view or "Explain" (those stay in the Workbench).
- Strings on the Code page itself are English (the chat page was not translated before either); only navigation
  strings are in the locales.
- No real model was used (fake model servers only, as the round required).

## Requests for the lead
- `astrala/features/__init__.py`: `"codeenv"` was added to `MODULES` (pre-approved).
- `astrala/templates/app.html` is generated from `static/index.html`; it was regenerated with
  `tools/make_shell_template.py` (3 lines change: logo link, + button tooltip, the Code rail item).
- Locale files (`static/locales/*.json`): `nav.chat`, `shell.new_chat_tip`, `shortcuts.new_chat`,
  `shortcuts.first_five` in all eight, four tour strings in English; `static/whatsnew.json`: "g c Code".
- `static/js/core.js` hides the Agents rail item for non-builders; `app.js` now shows it again for every account
  without Code (they talk to shared agents there). If agententry prefers to do this in core.js, drop the line in
  `initShell()`.
- Optional hardening: apply `codeenv.denied()` to `body.cwd` in `astrala/agent.py` near line 548.

## README / STATUS lines
- README: "**Code** (first in the rail) is the local coding agent: one task = one folder, chosen at the bottom of the
  message box (recent and favourite folders, a folder browser, git branch and changes at a glance), with a side panel
  for the task's changes, todos, activity and context. Conversations with your own agents live in each agent's entry."
- STATUS: "codetab: Code tab replaces Chat (`#/chat` redirects), environment bar + folder picker
  (`/api/codeenv/*`, admin-only, deny list), tasks grouped by folder, side panel Changes/Todos/Activity/Context,
  `embedAgentChat`/`releaseAgentChat` and run events for agent entries. Tests: unit 9, integration 5, UI 4 + 26 updated."
