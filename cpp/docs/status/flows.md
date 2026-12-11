# WP-13 flows (feat_flows): status

Status: DONE for the Python flows package as it exists (`astrala/flows.py`, `astrala/features/flows.py`), with the
lead requests below. Two seams are needed from WP-06. Until they land, a flow turn fails closed. The flows
editor routes, validation, matching and every message, question, condition, set, goto_flow and end node work fully.

## Scope note: the brief and the Python differ

The brief describes "flow runs" with fan-out, parallel branches and HTTP steps. The Python has none of these.
Topic flows are an interpreter inside the agent loop's turn:
- node types: message, question, condition, set, tool, generate, goto_flow, goto_agent, end;
- state lives in the `flow_state` table, or in the client's `topic_state` for temporary chats.

I ported the Python as it is and mapped each requested security property onto its real limits:
- 50 steps per turn, which also stops goto_flow cycles across flows and a flow that calls itself;
- at most 50 flows, 100 nodes per flow and 10 branches per node;
- expressions: 500 characters, nesting depth 32, 2000 evaluation operations;
- text cut at 8000 characters; a rendered template is capped at 16000;
- templates are single-pass;
- `narrow_policy` on every hand-off;
- a foreign id answers as a missing one (X5).

**Triggers are owned by WP-12.** `triggers.py`, the webhook route and the trigger loop are already ported in
`cpp/src/feat_actions/triggers.cpp`, `state.cpp` and `routes.cpp`:
- constant-time token comparison, guess throttling, running as the owner with the current role, stopping when the
  account goes away, and `check_before_start("run", {kind: "trigger"})`.

I did not duplicate them. The Python flows package has no trigger of its own.

## Files

- `cpp/include/astrala/feat_flows/`. **New directory, created by WP-13, for the lead to note.**
  - `flows.hpp`: limits, expressions, templates, entities, model, validation, intent, state, `FlowHost`, `FlowRun`.
  - `bridge.hpp`: `FlowAgentBridge`, the seam WP-06 is asked to provide.
  - `service.hpp`: `handle_turn`, `resolve_handoff`, `maintenance`.
- `cpp/src/feat_flows/`:
  - `pytext.cpp`: Python str helpers, repr and round.
  - `expr.cpp`: tokenizer, parser and evaluator.
  - `model.cpp`: templates, entities, clean, validate, state.
  - `runtime.cpp`: the FlowRun interpreter and the intent LRU cache.
  - `register.cpp`: routes, the turn handler, the agent hand-off resolver and maintenance.
  - `CMakeLists.txt`.
- `cpp/tests/feat_flows/`:
  - test files: `model`, `pycompat`, `runtime`, `routes`, `compat`, `fuzz`, plus `main.cpp`;
  - `gen_fixtures.py` and `fixtures/fixtures.json`;
  - `state_interop.py`.

## Routes

These match `features/flows.py`. Policy: `(ANY, ^/api/flows(/|$), builder)`.

| Route | Behaviour |
|---|---|
| `GET /api/flows/{agent_id}` | `{flows, errors, defaults, meta}` |
| `PUT /api/flows/{agent_id}` | Cleans the flows and saves the agent through `StudioStore::save(editor, agent)`. Errors: 400 `Send {"flows": [...]}.`, 400 `At most 50 flows per agent.`, 422 for a body that is not an object. |
| `POST /api/flows/{agent_id}/validate` | Returns the validation errors. |
| `POST /api/flows/{agent_id}/match` | Matches `text[:4000]` and returns `{flow, name, trigger}`. |

On every route, an id the caller cannot edit (another account's agent, including an org-shared one, or a malformed
id) answers 404 `No such agent`, byte-identical to a missing id.

## Turn handler, storage and maintenance

- **Turn handler** (registered with `svc.agent().add_turn_handler`).
  - It runs at depth 0, not for `continue` or prefill turns, and only when the agent has an enabled flow.
  - The agent loop calls `check_before_start("run")` (`loop.cpp:1257`) and `ensure_model` before any turn handler,
    so a flow never starts before the before-start hooks.
- **Storage.** The `flow_state` table uses Python's SCHEMA verbatim. `svc.find<feat_flows::StateStore>()` is provided.
- **Maintenance.** It purges `flow_state` rows older than 30 days and returns `{"flow_states": n}`.

## Verified against Python

All of these pass in every configuration:

- **Generated definitions** (fixed seed, `gen_fixtures.py` run with `.venv/bin/python -I` and a scratch
  `ASTRALA_DATA`):
  - 245 flow lists: `clean_flows` + `validate_flows` give byte-identical `json.dumps`, or the same refusal where
    Python raises TypeError or KeyError; the `runnable` sets match;
  - 462 expressions: parse error texts, variables, values (`json.dumps`) and evaluation error texts match;
  - 476 entity extractions, 19 templates (`render`, `template_vars`, `render_value`) and 10 intent replies match;
  - the default system flows match.
- **`flow_state` data, both ways** (`state_interop.py`, which uses Python's own `StateStore`):
  - Python writes and C++ reads, and C++ writes the same bytes (`ensure_ascii=False`, non-ASCII text);
  - C++ writes and Python reads, and Python's `clean_state` gives the same result as C++'s;
  - a conversation Python left waiting at a question is continued by C++, and Python reads the row C++ leaves.
- **Behaviour tests ported** from `tests/unit/test_flows_model.py` and `test_flows_runtime.py`:
  - multi-turn question, condition and tool;
  - retries and fail_next;
  - temporary chats and a tampered `topic_state`;
  - the 50-step limit;
  - the custom error flow, and an error flow that loops gets 10 steps;
  - intent with cache and the fallback when unsure;
  - greeting and escalate, interrupt, skip-known, end of conversation;
  - agent hand-off;
  - flows with errors never run.

## Security tests

Each of these fails when its check is removed. I checked by hand that removing `narrow_policy` in a hand-off, and
removing the route's ownership check, each fail the suite (17 failed checks).

- **A hand-off never gains power** (AG-3 shape). An unattended or `no_approval` caller with a narrow names list hands
  off to an agent whose own policy is wider. The test checks that:
  - the narrowed policy keeps all false, the caller's names, no mcp, custom or auto_mode, ssrf_guard on and
    no_approval on;
  - the mode becomes the stricter one, and `tools_enabled` is AND-ed;
  - a target the resolver refuses fails closed, and so does a run that cannot switch agents.
- **Ownership table** (alice and bob as builders, carol as a plain user, root as admin, anonymous; every route):
  - foreign answers equal missing answers;
  - an org-shared agent cannot be edited;
  - user and anonymous are refused, admin is allowed;
  - nothing a refused caller sent was stored.
- **Hostile definitions:**
  - goto_flow cycles across flows and a flow that calls itself both stop at 50 steps;
  - a cycle of 150 conditions is cut to 100 nodes and reported as a loop;
  - 40 branches are cut to 10, and 600-character expressions are cut to 500;
  - missing nodes and a missing start are handled;
  - nesting of 40 and expressions of 300 terms are refused with Python's texts;
  - integer overflow becomes "The number is too large.";
  - text growth stops at 8000 characters;
  - the evaluation budget holds;
  - the catastrophic regex `^(a+)+$` gives up within the step budget.
- **Data only:**
  - expressions only read variables: no attributes, calls only to the 13 named functions;
  - templates are single-pass, so a value of `{b}` or `{sys.user_id}` is inserted as text and never expanded;
  - a user's message containing `{global.secret}` reaches a tool's arguments literally;
  - `{v}{v}{v}` with a 20000-character value is capped.
- **Model calls and tools go only through the agent's bridge**, which is where the per-minute limit, the daily
  token quota (X3), approvals and the policy apply.
  - With a bridge: tool calls, intent (`quiet`), `generate` and the agent switch each go through it once, with the
    rendered arguments.
  - Without a bridge, it fails closed: no tool, no model call, no hand-off.
  - feat_flows itself makes no model call and holds no secret. HTTP and action steps do not exist in Python flows:
    a tool node calls a tool through the agent (`Agent._run_call`), and actions are masked by feat_actions.
- **Mutation fuzzing** with fixed seeds, under ASan and UBSan:
  - 20000 expression mutants;
  - 5000 template and entity mutants;
  - 3000 random flow lists; cleaning is idempotent on every one that validates.
- **ThreadSanitizer:** 6 threads × 15 two-turn conversations share one `StateStore` and the intent cache. Each
  conversation keeps its own globals; no race reports.
- **Restart:** state survives a new `FlowRun` and `StateStore`, and conversations are kept separate.

## Test counts

`test_feat_flows`: 43 tests, 0 failed checks in each configuration:

| Configuration | Build folder | Result |
|---|---|---|
| default (RelWithDebInfo) | `cpp/build-wp13` | 43 tests, 0 failed; zero warnings for the whole build list |
| ASan + UBSan | `cpp/build-wp13-asan` | 43 tests, 0 failed; no sanitizer reports |
| Release | `cpp/build-wp13-rel` | 43 tests, 0 failed; zero warnings |
| TSan | `cpp/build-wp13-tsan` | 43 tests, 0 failed; no reports |

Build list for these: `base;http;db;crypto;proc;netclient;textlib;tls;app;server;feat_agent;feat_flows`.

## Python HTTP tests

**Binary.** `cpp/build-wp13-full/src/server/astrala-server`.
- Build list: `base;http;db;crypto;proc;netclient;textlib;tls;media;ws;platform;docs;license;app;server;feat_auth;feat_authx;feat_providers;feat_helpers;feat_audio3d;feat_chats;feat_agent;feat_localmodels;feat_publish;feat_apicompat;feat_flows`.
- Zero compiler warnings. The only `ld` note is "duplicate libraries" on the app package's own `test_app`.
- `test_feat_flows` passes in this build too.

**Port plugin.** Lives in scratch, not in `tests/`: `.test-data/cpp-wp13/plug/wp13_ports.py` (ports 19160–19199).
`wp13_404.py` is a debug plugin that prints the URLs of failed requests.

```
S=$PWD/.test-data/cpp-wp13
ASTRALA_SERVER_BIN=$PWD/cpp/build-wp13-full/src/server/astrala-server HF_HOME=$S/hf PYTHONPATH=$S/plug:tests \
  .venv/bin/python -m pytest tests/integration/test_flows_server.py -q -p no:cacheprovider -p wp13_ports
ASTRALA_SERVER_BIN=... (same) .venv/bin/python -m pytest tests/ui/test_ui_flows.py -q -p no:cacheprovider -p wp13_ports
```

**`tests/integration/test_flows_server.py`: 5 of 5 pass.** This covers:
- the routes;
- a multi-turn flow through `/api/chat`;
- the published snapshot through `/api/pub/chat` and `/v1/chat/completions`;
- export and import;
- ownership and roles in server mode.

Before feat_apicompat was in the build list, `/v1/chat/completions` answered 405.

**`tests/ui/test_ui_flows.py`: 0 of 3 pass against the binary. None of the causes is in feat_flows.**

| Test | Against the C++ binary | Against the Python server | Owner |
|---|---|---|---|
| `test_build_save_reload_and_run_a_flow` | Fails at the drag step: the node's `style.left` stays `630px` after a mouse drag. | Fails the same way, on this machine, under the same load. | The flows editor UI or the test (Python static/UI), not the port. |
| `test_phone_width_uses_list_and_form[light]` | Fails only the console-error check. | Passes. | See the 404s below. |
| `test_phone_width_uses_list_and_form[dark]` | Fails only the console-error check. | Passes. | See the 404s below. |

The console 404s come from routes of packages that are not in this build list:

| Route | Owner | Status |
|---|---|---|
| `/api/appx/nav`, `/api/appx/badges`, `/api/appx/lock`, `/api/appx/prefs` | feat_appmgmt | not in the list |
| `/api/embeddings` | feat_knowledge (WP-08) | not in the list |
| `/api/studiotest/agents/{id}/environments` | feat_studiotest | Not built on purpose: its files and feat_dataops' files are being edited in the working tree. |

No `/api/flows` request failed. No `tests/` changes were needed, so there is no `cpp/docs/patches/wp13-tests.patch`.

## Deliberate differences from Python

- **Digits:** expression numbers and entity numbers accept ASCII digits only. Python's `\d` also accepts other
  Unicode digits.
- **Case mapping** (`lower`, `upper`, casefold) covers ASCII, Latin-1, Latin Extended-A, Greek and Cyrillic. Other
  scripts are left unchanged.
- **Large integers:** an integer literal beyond int64 gives "The number is too large." Python would accept it and
  then hit the 1e15 cap with the same text.
- **TypeError shapes:** where Python raises TypeError or KeyError on a hostile shape (for example `"nodes": 5`,
  `"variables": 3`, or `branches` set to a number), the route answers 500 `Internal Server Error` as Python's
  server does. At run time, a stored hostile flow list gives an `error` event.
- **`repr`:** for values shown in text (a dict stored in a variable), printability is approximated for non-ASCII
  characters.
- **Regex entity limit:** it uses a step budget of 5,000,000 instead of Python's 0.05 s timeout, so the result does
  not depend on machine load.
- **Hand-off order:** for a goto_agent node, the agent switch is applied before the hand-off text is sent. A run that
  cannot switch therefore fails before saying "passing you to ...". In Python the switch cannot fail.

## Stubs

NOT IMPLEMENTED until WP-06 provides `FlowAgentBridge`. In a real server, these node types fail closed:
- tool nodes find no tool;
- generate nodes give "The model could not answer.";
- goto_agent gives "The agent to hand off to is not available here.";
- intent recognition makes no model call, so the fallback flow answers when there is one.

Messages, questions, conditions, set, goto_flow, end, the system flows, phrase and regex triggers, and state all work.

## Requests for the lead

1. **WP-06 (agent):** provide `feat_flows::FlowAgentBridge` (`cpp/include/astrala/feat_flows/bridge.hpp`,
   header-only) with `svc.provide`. It wraps:
   - `build_tools`, `_run_call`, `_generate`, `_retrieve`, and the quiet `manager.stream` for intent;
   - the `RunCtx` writes of `_switch_agent` (policy, mode, `tools_enabled`, `auto_allow`, agent);
   - `forget_topic_state`, which sets `req.topic_state` to None.

   The bridge is where X3 (rate limit and quota) applies to the flow's model calls.
2. **WP-06 (agent):** in `integrations.cpp` `default_normalizers`, set
   `n.clean_flows = feat_flows::clean_flows(...).value_or(...)` when flows is linked.
   - Today an agent PUT or import stores flows uncleaned: objects are kept as they are.
   - The flows route, and every turn, still clean them.
   - Python's `studio.normalize` calls `flows.clean_flows` (`studio.py:100`), so the hostile shapes noted above give
     500 there.
   - Note that this composition sits next to the knowledge one, so this package cannot `svc.provide` it without
     replacing knowledge's hooks.
3. **Headers:** new directory `cpp/include/astrala/feat_flows/` (`flows.hpp`, `bridge.hpp`, `service.hpp`).
4. **Triggers:** owned and ported by WP-12 (see the scope note). WP-13 adds no trigger code.
5. **Optional neighbour:** in builds that link feat_publish, a hand-off inside a published conversation uses the
   publisher's live snapshot and `run_policy` (`ASTRALA_FLOWS_HAVE_PUBLISH`, set by `$<TARGET_EXISTS>`).
