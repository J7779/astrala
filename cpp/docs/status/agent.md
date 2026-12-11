# WP-06 agent (feat_agent): status

Status: DONE for the agent loop, tools, approvals, studio and the chat routes (green in debug, ASan+UBSan, Release,
TSan). Stubs and items waiting for other packages are listed below.

## API for other packages

Library `astrala_feat_agent`, headers in `cpp/include/astrala/feat_agent/` (namespace `astrala::feat_agent`).
The feature `agent` (order 30) plugs `svc.set_agent`, `svc.set_tools` and `svc.set_studio`, and also offers
`svc.find<feat_agent::StudioStore>()`.

**Registering a tool with its policy** (no link dependency; contract `astrala/app/tool.hpp`):

```cpp
app::ToolDef t;
t.schema = feat_agent::function_schema("my_tool", "What it does.", Json::object({{"path", Json::object({{"type","string"}})}}), {"path"});
t.label = "My tool";
t.read_only = false;          // hidden in Plan mode
t.needs_approval = true;      // Ask mode shows an approval card; Auto runs it; published agents need it in "preapproved"
t.host = true;                // acts on the server machine: in server mode only roles granted it by name get it
t.handler = [](const Json& args, app::RunContext& run) -> Result<app::ToolResult> { ... };
(void)svc.tools().add(std::move(t));      // during install or startup
```

As in Python, a registered (package), MCP or custom tool gets the arguments object exactly as the model sent it:
missing, extra and wrongly typed keys included (only the 4 MiB cap and "is an object" apply). The handler validates
its own input. Built-in tools keep the strict `check_arguments` (schema types, required keys, enums, NUL in paths,
size caps). `run.stop_token()` must be honoured; `run.send(event)` adds events (they get `parent` inside subagents).

**Citation numbering across tools of one run** (`app::RunContext`, additive): `run.sources()` returns the
knowledge excerpts already shown in this run, in order; `run.add_sources(items)` appends yours and returns the offset
(number yours `[offset + 1]`, ...), as Python's `offset = len(ctx.sources); ctx.sources = ctx.sources + merged`.
knowledge_search uses the same list.

**Knowledge package: the agents table goes through the Studio store** (`astrala/feat_agent/studio.hpp`,
`svc.find<feat_agent::StudioStore>()`):

```cpp
// studio.owner_of_kb: the agent (with owner_id, visibility) whose "knowledge" lists kb_id; nullopt when none.
std::optional<Json> StudioStore::owner_of_kb(std::string_view kb_id) const;
// studio.set_kb_embedded: knowledge[i].embedded_with = model (nullopt = null), stored without owner_id/visibility.
Status StudioStore::set_kb_embedded(std::string_view agent_id, std::string_view kb_id, const std::optional<std::string>& model);
// studio.get: the agent with owner_id and visibility, or nullopt ("default", unknown or invalid id).
std::optional<Json> StudioStore::find(std::string_view agent_id) const;
```

Knowledge tools: register them with `svc.tools().add(app::ToolDef{...})` during install or startup (see above). The
agent's own `knowledge_search` stays in feat_agent and calls `svc.knowledge()`.

**Starting a run for a stored agent on behalf of a principal** (`agent.hpp`):

```cpp
feat_agent::RunOptions o;
o.kind = "run";                         // RunSpec.kind
o.unattended = true;                    // nobody to ask: host tools off, Ask forced, only preapproved tools
o.policy_override = some_policy_json;   // optional; always narrowed with the principal's own (never widened)
o.agent_snapshot = published_agent;     // optional ("_agent"); else body.agent_id is loaded and checked
o.policy_as_given = true;               // publish only (implied by kind "pub"): run_policy IS the run's policy
auto handle = feat_agent::start_run(svc, principal, Json::object({{"agent_id", id}, {"messages", msgs}}), std::move(o));
// handle: std::expected<std::unique_ptr<app::RunHandle>, app::HttpError> (404 "No such agent", 429 quotas, ...)
```

**Observing or recording events**: `RunOptions::observer` sees every event before it is queued.
`feat_agent::Recorder rec(base_messages); rec.feed(ev); rec.result();` rebuilds the transcript exactly as
`agent.Recorder` (subagent events nest under their delegate call).

**Asking for an approval from a tool handler**: `run.ask_permission(call, suggestions)` returns "allow" | "always" |
"deny" | "rule". The answer is bound to the run, the call id, the account and a digest of the arguments; a second
pending call with the same id is denied; the card times out after 6 hours (deny). Answers come from
`POST /api/permission` (`AgentLoop::resolve_permission`), only from the account that owns the run.

**Policies**: `policy_for(svc, principal, agent)` (server.py `policy_for`, JSON or null in local mode),
`unattended_policy(base, extra_host_tools)`, `narrow_policy(parent, child)` (a nested run never gets more than its
parent).

**Seams another package fills with `svc.provide<T>()`** (absent = documented fallback):
- `feat_providers::ProviderManager`: present = each run holds its model (manager.Hold; paused while an approval
  waits; released at the end of the run, subagent or compact). Absent = nothing to hold.
- `PermissionRules` (WP-14 rules): absent = no allow/deny rules, no rule suggestions. `audit_log` rows are written by
  the agent itself through `svc.audit().write` (rules.summarize_args redaction, 2000-character cap).
- `SessionSink` (chats): absent = `feat_chats::ChatStore` when that library is linked and provided; else not saved.
- `CustomToolRunner`: absent = the `custom_tool` helper through `svc.helpers().once(...)`, for runs and for the
  syntax check at save (compile only, in the helper process; fails closed when the helper cannot answer).
- `AgentNormalizers` (knowledge, flows): absent = `feat_knowledge::KnowledgeStore` + `normalize_kb` when that library
  is linked (integrations.cpp); else knowledge entries keep id/name/top_k; flows kept as objects.
- `ModelPresets` (presets): absent = `feat_providers::PresetStore` (or `ProviderManager::presets()`) when linked; else
  no per-model sampling or system prompt.
- `feat_audio3d::AudioInput`: looked up per request (header only, no link dependency); absent = audio references
  in user messages are ignored.
- `ToolNetwork` (service.hpp, private): test seam for web_search / web_fetch.

**Guardrails on every run: `RunGuard`** (`astrala/feat_agent/run_seams.hpp`, header only, no link dependency). The
guardrails package provides one with `svc.provide<feat_agent::RunGuard>(impl)` (at most one; a second is
"conflict"). The agent looks it up per run, for every kind and channel: chat, published, web key and `/v1`
(through feat_publish / start_run), flows and schedules (start_run unattended), MCP, actions triggers and devtools
(direct `AgentLoop::run`), test runs and compaction (no input check, as Python). The calls come in Python's order:

```cpp
class RunGuard {
    virtual Result<std::unique_ptr<RunFilter>> begin(const Json& prepared) = 0;   // nullptr = not guarded; Error/throw = refused
    virtual std::chrono::milliseconds input_timeout() const;                     // default 150 s, at most 600 s
};
class RunFilter {   // one per run; the agent serializes every call (one at a time, under its lock)
    virtual Result<InputVerdict> check_input(const Json& prepared, std::stop_token stop);        // 1. guarded_run
    virtual Status on_session_start(Json& agent, const app::RunContext& run);                     // 2. env substitution
    virtual void on_generate(std::string_view model, const Json& messages, const Json& tools, const Json& params);  // 3.
    virtual void on_search(const Json& knowledge, std::string_view query, const Result<Json>& result, double seconds);
    virtual Result<Json> rewrite_sources(const Json& excerpts);                                    // the sources step
    virtual Result<std::vector<Json>> filter(Json event);                                          // every event
    virtual Result<std::vector<Json>> finish();                                                    // end of run
};
struct InputVerdict { std::optional<std::string> refusal; std::vector<Json> events;
                      std::optional<Json> messages; std::optional<std::string> system_prompt; };
```

Rules the agent enforces (each has a test that fails when the check is removed):
- `check_input` runs before any model call. A refusal sends `assistant_start`, `text` (the refusal), `done`; nothing
  is recorded or stored. An Error, an exception, or a return after `input_timeout()` refuses with
  `kGuardRefusedText` (fails closed); `stop` is triggered at the deadline. `begin` failing refuses the same way.
- Only `messages` and `system_prompt` of the request can be replaced. The policy, account, principal, channel, agent
  snapshot and `auto_allow` stay as prepared. Verdict events always go out with `"type": "guardrail"`.
- `filter` sees every event of the run before it is recorded, stored or sent, including subagent and nested events
  (they carry `parent`). It returns the events to pass on; returning none holds or drops. Returned events must be of
  the input's type, `guardrail`, `text`, `notice` or `error`; others (a forged `auto_allow`, `done`, `permission`)
  are dropped; at most `kMaxGuardEvents` per call. A failing or throwing filter drops the event, sends
  `{"type":"error","message":kGuardFailedText}` and stops the run. Nothing unfiltered is released afterwards.
- `finish` runs at the end of every run (also when it was stopped), before the session is saved and before `done`.
  It releases held-back text. If it fails, the held text is dropped and the error is sent.
- Stored transcripts are built from the filtered events, so they hold the masked text. Audit rows keep the raw tool
  arguments, as in Python, where only `ctx.emit` is wrapped.
- `on_session_start` receives this run's own copy of the agent (a JSON value copy; null when the run has no agent).
  Only `instructions` is taken back. Other changes, such as tools or permission_mode, are ignored. It is called for
  the top-level run only.
- `on_generate` and `on_search` are observers: exceptions are swallowed. `on_generate` sees the exact request of
  every model call: the system prompt first, then subagent and nested runs. It composes with the single `set_models`
  slot because it sits in the agent loop, not in the model manager.
- `rewrite_sources` runs on the knowledge excerpts before the model and the client see them, both for automatic
  retrieval and for `knowledge_search`. An Error, an exception or a changed count drops every excerpt and sends a
  notice.

Streaming hold-back helper (header only): `PhraseStream(PhraseFinder finder, std::size_t window)`. `push(chunk)`
returns `{text, blocked}` with the masked text that is safe to release; `finish()` releases the rest. It holds back
at most `window - 1` bytes plus a match that straddles the cut, never releases part of a match, and cuts only at
UTF-8 boundaries. `PhraseFinder` returns `PhraseHit{begin, end, replacement, block}` for the whole buffer. `window`
must be at least the longest phrase in bytes.

```cpp
// guardrails package, install():
class Guard final : public feat_agent::RunGuard {
    Result<std::unique_ptr<feat_agent::RunFilter>> begin(const Json& req) override {
        auto cfg = load_guardrails(db, base_agent_id(req));           // nullptr when the agent has none
        if (!cfg) return std::unique_ptr<feat_agent::RunFilter>();
        return std::unique_ptr<feat_agent::RunFilter>(std::make_unique<Filter>(*cfg, req));
    }
};
(void)svc.provide<feat_agent::RunGuard>(std::make_shared<Guard>());
// Filter::filter: top-level "text" deltas through a PhraseStream (mask or block); other events flush it first.
//   auto r = stream_.push(ev["text"].str()); if (!r) return std::unexpected(r.error());
//   return r->blocked ? std::vector<Json>{guardrail_event} : std::vector<Json>{text_event(r->text)};
```

Once the guardrails package provides `RunGuard`, its own wrapper around `svc.agent().run` (test pane, suites) should
call `svc.agent().run` directly. Otherwise test runs are guarded twice.

**What package tools get from the run: `RunBridge`** (`run_seams.hpp`, provided by feat_agent: `svc.find<feat_agent::RunBridge>()`).

```cpp
std::string current_call_id(const app::RunContext& run) const;            // "" outside a tool handler
Approval approve(app::RunContext& run, std::string_view name, const Json& arguments, bool every_time);   // {allowed, how}
Result<NestedResult> run_nested(app::RunContext& run, const NestedRun& spec);   // NestedRun{agent_id, question, label}
```

- `approve` is Agent._approve for a package action, on the card of the running call. The card id is the call id.
  - `name` must contain ':' (e.g. "action:create_order"). A package cannot borrow a tool's name, so the chat's
    "always" for `write_file` never answers it. A bare name gets `{false, "invalid"}`.
  - The order is: deny rule, Auto, the chat's "always" names, an allow rule, then the card. This is Python's order.
  - "always" is remembered for this name in this chat only (`auto_allow`, stored with the chat). With `every_time`
    it is not remembered, and the card carries `"every_time": true`.
  - An unattended or published run (`no_approval`) is never asked. Only the admin's `preapproved` names count there.
    A request's `auto_allow` does not (C++ is stricter than Python here). A deny rule still refuses.
  - The package never sees the lists, and the answer can only come from the account that owns the run, through
    `POST /api/permission`.
- `run.ask_permission` (RunContext) is unchanged for callers. Inside a tool handler, the card always goes on the running call:
  its `id` is replaced by the current call id (one mechanism for built-in and package tools). `call["every_time"]`
  and `call["summary"]` (2000 characters at most) are shown on the card. This path never remembers "always".
- `subagent_start` / `subagent_end` events that a package handler sends with `run.send` get `parent` = the current
  call id, as Python's `sub.send`. This covers packages that run their own nested run.
- `run_nested` is actions.tool_ask_agent as an in-loop sub-agent.
  - The target must be visible to the calling account (server mode). The run uses the same account and principal.
  - The policy is the parent's, narrowed by `policy_for(target)` in server mode. The permission mode is the stricter
    of the parent's and the target's (Auto only where the policy allows it).
  - The tools are the target's, minus `delegate`, minus every tool the parent's run lacks. No "always" names are
    carried over.
  - At most 15 steps. Depth: refused at `kMaxNestedDepth` = 2 (`"limit"`). The chain of agents holds at most
    `kMaxNestedChain`; an agent already in the chain is refused (`"loop"`, Python's text).
  - Events are forwarded with `parent` = the call id; `subagent_start` lists the tools. The guard filter and the
    model observer apply.

```cpp
// actions package, call_action:
auto bridge = svc.find<feat_agent::RunBridge>();
auto a = bridge->approve(run, "action:" + name, params, false);
if (!a.allowed) return text_result(std::format("The call to '{}' was not approved ({}). ...", name, a.how));
// ask_agent:
auto r = bridge->run_nested(run, {.agent_id = target_id, .question = question});
if (!r) return text_result(r.error().message);           // depth / loop / model texts are Python's
return text_result(r->text.empty() ? "[The other agent finished without an answer.]" : r->text, {{"handoff", r->agent_name}});
// devtools (self-asking tools): the card goes on the running call already; mark it every_time:
auto how = run.ask_permission(Json::object({{"id", "ignored"}, {"name", name}, {"arguments", args}, {"every_time", true}}), suggest);
```

**What the flows package gets: `feat_flows::FlowAgentBridge`** (`cpp/include/astrala/feat_flows/bridge.hpp`, header
only; provided by feat_agent's install unless a test harness installed one first). Every member uses the loop's own
member for the same step, so a flow step is never a second path around a check:
- `tool_names` = `build_tools(run)` (mode, roles, policy, `tools_enabled`, the hand-off ceiling below).
- `run_call` = the model-call path `run_call`: the id must be usable and unique in the run (it becomes the card id),
  arguments are capped as a model's are; then offline, approval (card on that id, "always", deny rules, unattended /
  published pre-approval only), pre-tool hooks, `tool_running`, audit, `tool_events`, post-tool hooks.
- `generate` = the loop's `generate` with no tools: the run's model, account and context; the model-call observer;
  every event through the emit filter; `replies` row (so the daily quota counts it). When the run is guarded, the
  assistant content handed back to the flow is the text the filter let out, not what the model wrote: a flow
  variable, its `flow` trace event and a later message using it never carry what the guard masked or blocked.
- `knowledge` = `retrieve` (knowledge observer, excerpt rewrite), then the run's sources.
- `quiet` = one `models().stream` with the run's model, account and context, `{"temperature": 0, "max_tokens": 60}`,
  the model-call observer; nothing reaches the client; 2000 characters at most; "" on an error.
- `switch_agent` re-checks what it is given instead of taking it: the target must exist in the studio and be
  visible to the run's principal (server mode; in a published conversation also owned by the run's account), so
  another account's agent reads as missing; the policy only narrows the run's; the mode is the strictest of the run's,
  the requested and the target's (Auto only where the policy allows); tools stay off once off; "always" answers are
  dropped; and the tools the run had before become a ceiling (name + kind, + the code for a custom tool) that every
  later `build_tools` of the run, its subagents and nested runs applies. Refused at depth > 0.
- `forget_topic_state` makes the topic engine ignore `req["topic_state"]` for the rest of the run.

**Guards for other packages** (`tools.hpp`): `inside_any`, `deny_list`, `is_root`, `folder_refusal`
(codeenv.refusal texts), `resolve_path`, `check_arguments`, `run_builtin`.

## Final report

### Implemented (Python reference)
- `agent.py`: RunContext, build_messages (mentions, files, images, audio via `AudioInput::attach` / `turn_event`),
  `_apply_options`, `_ensure_model`, `_generate`, `_loop` (step limit, repeat guard, calls per turn), `_approve`,
  `_audit`, delegate (subagents), todo, knowledge tool, topics and scripts, compact, resolve_permission, session save.
- `tools.py`: built-in file, shell, search and web tools with `check_arguments` schema validation (loop.cpp, tools.cpp,
  guard.cpp). `codeenv.refusal` texts, `inside_any`, links resolved like Python, checkpoints and undo.
- `studio.py`, `customtools.py`, `flows.narrow_policy`, `runs.key_policy` (unattended), `server.policy_for`,
  `rules.summarize_args`/`redact` and `rules.py` SCHEMA (feature schema; idempotent).
- Licence gates before anything starts: `add_before_run` hooks, then `svc.check_before_start("run",
  {model, user, agent})` (refusal = error event + done, no model touched).

### Routes served (19)
`POST /api/chat`, `POST /api/compact`, `POST /api/stop`, `POST /api/permission`, `GET /api/tools`,
`POST /api/tools/test`, `GET /api/files`, `POST /api/checkpoints/{checkpoint_id}/undo`, `POST /api/topics/match`,
`GET|PUT /api/subagents`, `GET|POST /api/agents`, `GET|PUT|DELETE /api/agents/{agent_id}`,
`POST /api/agents/{agent_id}/duplicate`, `GET /api/agents/{agent_id}/export`, `POST /api/agents/import`.

### Tests (`cpp/tests/feat_agent/`, executable `test_feat_agent`): 58 tests
- tools 12, studio 7, approvals 8, loop 19, routes 9, hostile 3.
- Results: 58/58 passing in debug (build-wp06), ASan+UBSan (build-wp06-asan), Release (build-wp06-rel) and
  ThreadSanitizer (build-wp06-tsan, whole suite, including `concurrent_runs_with_stops`). Zero warnings in all four
  and in a full `ASTRALA_ONLY=""` build of feat_agent (build-wp06-full).
- Mutation loops with fixed seeds:
  - 3000 iterations of check_arguments plus the read-only built-ins (seed 0xA6E17);
  - 3000 iterations of studio and recorder (seed 0x5EED);
  - 120 hostile-model loop iterations in Plan mode (seed 0xBAD5EED).
- Source-mutation check: 25 mutations of the security checks were applied, rebuilt and tested, one at a time.
  - 24 were killed (one by a test timeout).
  - 1 survived: `Environment::command()` swapped for `scrubbed_parent()`. This mutant is equivalent for this property,
    because both remove secrets; the scrubbing itself is proc's and is tested there.
  - The two new gates (`licence_gates_refuse_before_anything_starts`, `audio_input_is_attached_when_the_package_is_present`)
    were added after that run and were not mutation-checked.

### Python HTTP tests against the binary
Binary: build-wp06-srv with
`ASTRALA_ONLY="base;http;db;crypto;proc;netclient;textlib;tls;media;license;platform;ws;docs;app;server;feat_auth;feat_authx;feat_localmodels;feat_providers;feat_chats;feat_helpers;feat_knowledge;feat_agent"`.
Command, per file:
`PYTHONPATH=<scratchpad>/wp06plug ASTRALA_SERVER_BIN=$PWD/cpp/build-wp06-srv/src/server/astrala-server .venv/bin/python -m pytest tests/integration/<file> -q -p no:cacheprovider -p wp06_ports`.
The plugin remaps the harness's free ports to 18810–18849; the tests themselves were not changed.

| File | Passed | Failed | Failures waiting for |
|---|---|---|---|
| test_chatcore.py | 5 | 0 | — |
| test_api.py | 20 | 2 | feat_apicompat: `test_v1_models_and_completions`, `test_cross_origin_and_host` (`/v1/*` 404) |
| test_isolation.py | 48 | 5 | feat_apicompat: the two `test_anonymous_is_refused` `/v1` cases, `test_api_keys_are_per_user`, `test_v1_needs_credentials_and_attributes_usage`, `test_csrf_and_origin` (all on `/v1/*`) |

- Unrun: tests/security/test_round5_exec.py and test_findings.py, and tests/ui/test_ui_chat.py and test_ui_code.py
  (tool-call budget).
- With only auth, chats, providers and agent (no helpers, knowledge or localmodels), test_api.py gave 8 passed and
  6 failed. The extra failures were the custom-tool tests (need feat_helpers), the knowledge test and the presets test.

### Verified against Python
- The Python HTTP suites above drive the C++ binary over the wire. This covers agents created, edited, shared and
  imported through the routes, chats saved by a run and read back, approvals, and stop.
- Not done: a direct cross-check of stored data in both directions (Python writes a data folder, C++ reads it, and the
  reverse). The agents, checkpoints, tool_events, approvals and replies tables are core schema.

### Deliberate differences from Python
- Shell commands run in a Seatbelt profile that protects the data folder.
- `O_NOFOLLOW` is used only as race hardening; paths are resolved like Python.
- `read_file` has a 64 MiB cap.
- An empty `old_string` is refused.
- ASCII casefolding.
- Web search uses the DuckDuckGo HTML endpoint.
- Only UTF-8 and Latin-1 charsets are decoded.
- Directory walks are sorted.
- Argument type validation, including null for a required string.
- Undo refuses the data folder.
- Attaching a knowledge base fails closed without the knowledge package.
- When offline, every MCP tool is treated as remote.
- At most 64 subagents.
- The custom-tool syntax check happens at run, not at save.
- Custom tools run in the helper's temp folder, not the working folder.
- Approvals time out after 6 h.
- No model hold or lease; `memory_gb` is null.
- Invalid or duplicate tool-call ids are replaced.
- Tool arguments over 4 MiB are refused.
- The `kind=="mcp"` filter of `/api/tools` is a no-op, as in Python.
- `hears_audio` uses the same approximation as feat_audio3d's `Clips::native`: provider kind plus request feature "audio".

### Stubs / NOT IMPLEMENTED
- Custom-tool syntax check at save: NOT IMPLEMENTED. Checked at run by the helper.
- `PermissionRules` provider: absent until WP-14. There are no allow/deny rules, and a "rule" answer is refused.
- Model lease/hold during runs: NOT IMPLEMENTED (feat_providers / feat_localmodels).

### Full build (`ASTRALA_ONLY=""`, build-wp06-full)
- feat_agent and test_feat_agent build with zero warnings; 58/58 tests pass.
- `integrations.cpp` was fixed: the `ModelPresets` overrides lacked `const`. That was the reported "override of a
  non-virtual" error.
- astrala-server does not link yet, for reasons outside this package:
  - `feat_runs/manager.cpp` does not compile (`std::inserter`, `uuid4_hex`);
  - undefined symbols `astrala_features_runs()`, `astrala_feature_actions()`,
    `feat_audio3d::Setups::start`.
- No undefined symbol belongs to feat_agent.

### Requests for the lead
1. WP-14: provide `feat_agent::PermissionRules` (rules, suggestions). Audit rows no longer need it.
2. `app::new_call_id`, `parse_model_id`, `parse_arguments` and `GenerationStats::to_json` are defined in
   feat_providers, so feat_agent keeps private copies in `detail::`. Moving them to the core would remove the copies.
3. Knowledge tools can now be registered by WP-08 through `svc.tools().add`.
4. feat_apicompat: the remaining Python failures (7 in all) are `/v1/*` routes.

## Changes since the first report (2026-12-09)

**Done**
- **Model hold:**
  - Each run holds its model through `feat_providers::ProviderManager::hold` (found at request time; compiled when feat_providers is in the build).
  - The hold is paused while an approval waits and released at the end of the run, subagent or compact.
  - Tests against the real scheduler with its test fakes (`hold_test.cpp`):
    - the idle unloader and another account's polite load cannot take a held model mid-run; after the run the unloader can;
    - a second run for another model waits until the held one is released.
- **Custom-tool syntax check at save:**
  - Done through the `custom_tool` helper (compile only, never run, never in the server). The error text matches Python: `<name>: syntax error on line N: <msg>`.
  - Fails closed: when the helper cannot answer, the tool is refused and nothing is stored.
  - `StudioStore` now falls back to the helper runner when no `CustomToolRunner` is provided. Before this change, no check ran at save.
- **Argument check parity (as Python):** package, MCP and custom tools get the model's arguments unchecked; built-ins keep the strict check. Test: `package_tools_get_arguments_unchecked_and_share_run_sources`.
- **`RunContext::sources()` / `add_sources()`:** additive, with defaults, in the contract header `app/tool.hpp`, as the lead asked.
- **Publish policy as given:**
  - `RunOptions::policy_as_given`, implied by kind "pub". `publish.run_policy` is used unchanged, so an admin's host-tool opt-in survives for a builder's agent.
  - Every other caller is still narrowed with the principal's policy. That is equivalent to Python, because each of those callers builds its `_policy` from `policy_for`.
  - Test `published_runs_use_the_publish_policy_as_given` covers four cases:
    - no opt-in means no host tool for an admin or a builder owner;
    - an opt-in gives exactly the opted-in tool;
    - no approval card, and package tools see `channel` and `no_approval`;
    - a request's `_policy`, `_agent`, `_channel` and `_user` are dropped.
- **`StudioStore::set_kb_embedded`:** added next to `owner_of_kb`; signatures are in "API for other packages".
- **Drift test:** `drift_test.cpp` compares the private copies with feat_providers' `parse_arguments`, `new_call_id`, `GenerationStats::to_json` and `parse_model_id` on a fixture.

**Test counts:** 65 tests in `test_feat_agent`, 65/65 in debug (build-wp06), ASan+UBSan, Release and TSan, zero warnings. All four now include feat_providers, so the drift and hold tests run.

**Mutation checks of the new checks:** 13 mutations, 11 caught by a failing test, 2 survived.
- Caught:
  - the before_run hooks;
  - `check_before_start`;
  - audit redaction;
  - the syntax check at save;
  - package arguments left unchecked;
  - creating the hold;
  - the publish policy being narrowed, and the override being ignored;
  - `no_approval` asking instead of refusing;
  - the stripping of request `_` keys (caught only after test 4 was strengthened);
  - with the 4 earlier compile variants (data folder read and write, call-id dedupe; env scrub survived as equivalent).
- Survived: "hold kept past the end of the run". This mutant is equivalent: RunCtx's destructor also unholds, so the explicit reset only orders the unhold before the session save.
- Not mutation-checked: `pause_hold` while an approval waits.

**Stored data, both directions:**
- Script: `.venv/bin/python -I <scratchpad>/crosscheck.py <binary>`. It starts Python `server.py` and the C++ binary on the same scratch data folder (`.test-data/cpp-wp06/cross-*`, ports 18820–18849) with the harness's fake model.
- Each side writes an agent with a custom tool, a chat with an "always" approval, and an agent with `todo_write` plus its chat. The other side then:
  - reads the agents and both chats and compares them field by field (volatile fields excluded);
  - continues the chat, and the remembered approval is honoured;
  - lists the agent.
- The first `approvals`, `tool_events`, `audit_log` and `replies` rows written by each implementation are compared column by column.
- Result: no differences. The only reported field is `replies.agent_name`, which the scenario sets differently on purpose ("Cross python" / "Cross cpp").

**Python suites** (binary build-wp06-srv2: auth, authx, localmodels, providers, chats, helpers, knowledge, agent):

| File | Passed | Failed | Cause of failures |
|---|---|---|---|
| test_findings.py | 30 | 1 | `test_read_tools_and_mentions_leave_the_data_folder_alone`: **open defect in feat_agent**. The search tool hit its time limit ("[search timed out; narrow the path]") where Python finds `notes.txt`. Not fixed (budget). |
| test_round5_exec.py | 31 | 8 | The ones read are 404 on `/api/actions/...`, so waiting for feat_actions and feat_runs (webhooks, triggers, run keys). Not triaged one by one. |
| test_round6_agents.py | 19 | 7 | MCP, schedules, suites, KB source route and management tools: waiting for feat_mcp, feat_studiotest, feat_runs and feat_knowledge routes. Not triaged one by one. |

- **Not run:**
  - `test_audioin_server.py`, `test_workspace.py`, `test_publish.py`, `test_actions_server.py`. The binary that includes feat_audio3d, feat_workspace and feat_publish (build-wp06-srv) crashes at startup with SIGSEGV in `app::Application::startup()` (src/app/app.cpp:363, the feature-startup loop, address 0x10).
  - The crash reproduces on a fresh data folder, 3 starts out of 3; the same build without those three packages starts 3 out of 3. feat_agent has no startup hook. Owner: core (WP-01) or one of audio3d, workspace, publish. Not bisected further.

**Not started (tool-call budget used up)**
- Item 11, actions seams on `RunContext`: the current call id; an approval request that honours the run's preapproved list and "always allow" and refuses unattended or published runs; in-loop nested `ask_agent` runs.
- Item 12, guardrail seams: input check, emit filter across chunk boundaries, model-call observer, knowledge observer and excerpt rewrite, per-run agent copy. **This is the release blocker, and it is not done.**

## Changes since the second report (2026-12-09)

**Done**
- **Task A, guardrails on every run (release blocker):**
  - `RunGuard` / `RunFilter` seams in `run_seams.hpp`, looked up per run through `svc.find<RunGuard>()`, with no link
    dependency. The calls follow Python's order: input check, then session start (per-run agent copy), then the model
    observer, the knowledge observer and excerpt rewrite, the emit filter, and `finish`.
  - Every channel passes through `AgentService::run` / `compact`: chat, published, web key and `/v1` (via
    feat_publish), flows and schedules, MCP, actions triggers, devtools and test runs.
  - The guard fails closed: a refusal if `begin` or the input check fails, throws or passes its deadline; an error
    and a stop if the filter fails.
  - What is stored is what was sent: the filter sits before the Recorder.
  - The `PhraseStream` helper does bounded hold-back across chunk boundaries.
  - Details and examples are in "API for other packages".
- **Task B, what package tools need:**
  - `RunBridge`: `current_call_id`, `approve` (Agent._approve on the call's own card; `every_time`), `run_nested`
    (in-loop hand-off with depth, chain and loop limits; narrowed policy, stricter mode, tools ⊆ parent's).
  - `RunContext::ask_permission` inside a tool handler now puts the card on the running call's id and forwards
    `every_time` and `summary`. Coordinator request: devtools' self-asking tools; actions' `act-…` ids.
  - A package handler's own `subagent_start` / `subagent_end` events get `parent` = call id.
  - With no change in feat_actions, the card of `test_non_get_action_asks_and_deny_blocks` and the `parent` of
    `test_handoff_nested` now come out right. Using `approve` / `run_nested` is still needed for "always" and for
    forwarded nested events (see Requests).
- **Task C, `test_read_tools_and_mentions_leave_the_data_folder_alone`:**
  - Cause: this test imports `astrala.tools` in process and never talks to the C++ binary. Its grep root is
    `paths.DATA.parent`.
  - With the conftest default `ASTRALA_DATA=.test-data/pytest-*`, that root is the shared `.test-data` folder, which
    holds every builder's scratch (31 GB, 2332 entries at the time of writing). Python's own 20-second grep deadline
    then depends on load and on scandir order, and returns "[search timed out; narrow the path]" before it reaches
    `exec7-work`.
  - The walk rules are the same in both implementations: `SKIP_DIRS`, data-folder pruning, links to directories not
    followed, the deadline checked after each file. The C++ walk is sorted.
  - Fix: run the suite with `ASTRALA_DATA` in a private scratch folder (`.test-data/cpp-wp06/<run>/data`). It then
    passes in 0.7 s.
  - New C++ test `search_from_above_the_data_folder_finds_ordinary_files_only` runs the same scenario on the C++ grep,
    glob and read tools, with skipped `node_modules` / `.venv`.

**Tests**
- `test_feat_agent` has 80 tests, 15 of them new: `seams_test.cpp` has 14 and `tools_test.cpp` has 1.
- 80/80 pass in debug (build-wp06), ASan+UBSan (build-wp06-asan), Release (build-wp06-rel) and ThreadSanitizer
  (build-wp06-tsan, no reports). Zero warnings.
- The fake guard blocks "FORBIDDEN", masks "SECRET123" in input and output (PhraseStream), wraps injected excerpts,
  substitutes `{{env.CITY}}`, and tries to forge `auto_allow` / `done` events.
- Guard tests:
  - A blocked message never reaches the model on chat, published / web key, unattended (flows, schedules), test runs,
    direct `AgentLoop::run` (MCP / triggers), or with the phrase in an earlier history message.
  - A masked value appears in no event, stored chat or model-call trace.
  - Every split position (2 and 3 chunks) is caught by `PhraseStream` and through the loop.
  - Every failure mode refuses or stops: `begin` error or throw, input error, throw or timeout, filter throw, finish
    error, and excerpt rewrite error or changed count.
  - Knowledge observer and rewrite; per-run agent copy (instructions only, stored agent untouched).
  - With no guarding, the output bytes are identical.
  - A guard cannot forge events around an approval card.
- Bridge tests:
  - The card id equals the call id, for `approve` and for the raw `ask_permission` (with `every_time` and `summary`).
  - "Always" applies per action and per chat; `every_time` always asks.
  - Unattended and published runs get no card. A request's `auto_allow` does not count there; the pre-approved name
    does. A bare name is refused.
  - A package's own `subagent_start` / `end` events get `parent`.
  - Nested runs: events carry `parent`; `subagent_start` lists the tools; no tool the parent lacks; loop refused;
    depth limit; stricter mode (a nested Auto agent under an Ask run still asks).
- **Mutation check:** 25 source mutations of the new checks (A1–A15 with A4b; B1–B8 and B10). All 25 were caught by a
  failing test.
  - A first batch was run while the core's headers were changing under the same build folder. In that batch, 9
    mutants either did not compile or passed their test while the binary was out of step with the source.
  - Those 9 were rerun once the tree was consistent, each with a verified rebuild. A1, A9 and A14 were rewritten into
    variants that compile. All 9 were then caught.
  - Not mutation-checked: the policy narrowing of `run_nested` in server mode (`narrow_policy` + `policy_for`, both
    tested on their own), and the chain-length cap (`kMaxNestedChain`; the depth limit is hit first).

**Python suites against one server**
- Binary: build-wp06-srv3, with `ASTRALA_ONLY="base;http;db;crypto;proc;netclient;textlib;tls;platform;docs;media;ws;license;app;server;feat_auth;feat_authx;feat_chats;feat_dataops;feat_appmgmt;feat_providers_parser;feat_providers;feat_helpers;feat_localmodels;feat_knowledge;feat_agent;feat_mcp;feat_actions;feat_studiotest;feat_publish;feat_apicompat;feat_audio3d;feat_workspace;feat_modelsx;feat_devtools"`.
- It started normally. The earlier start-up SIGSEGV with audio3d, workspace and publish did not reproduce, so no
  package was left out.
- Command (scratch runner): `ASTRALA_DATA=.test-data/cpp-wp06/pyrun-N/data HF_HOME=… PYTHONPATH=<scratchpad>/wp06plug ASTRALA_SERVER_BIN=…/astrala-server .venv/bin/python -m pytest <files> -q -p no:cacheprovider -p wp06_ports`.
  The plugin replaces `harness.free_port` with ports 18810–18849.

| File | Result |
|---|---|
| tests/integration/test_chatcore.py | 5/5 |
| tests/integration/test_actions_server.py | 7/7 (incl. `test_non_get_action_asks_and_deny_blocks`, `test_handoff_nested`) |
| tests/integration/test_mcpx_server.py | 5/5 (incl. `test_interpreter_and_browser_tools_are_wired`) |
| tests/security/test_findings.py | 31/31 |

**Deliberate differences from Python (new)**
- `RunBridge::approve` in a `no_approval` run ignores the request's `auto_allow`. Only the pre-approved names count.
- Approval names of packages must contain ':'.
- The emit filter also sees subagent and nested events. Python's OutputFilter passes events with `parent` through
  unchanged.
- Compaction runs the emit filter and the model observer; Python does not guard compaction at all.
- Nested runs never get a tool the parent's run lacks. Python's ask_agent gives the target's tools under the
  narrowed policy.

**Requests**
1. Guardrails package (WP-14):
   - provide `feat_agent::RunGuard` (example above) and move the input check, OutputFilter, env substitution, trace
     observers and excerpt wrapping onto it;
   - then call `svc.agent().run` directly in the test pane and suites;
   - `post_tool` stays an `AgentLoop` hook.
2. Actions package (WP-12):
   - use `RunBridge::approve` for `call_action`, so the chat's "always" counts and published runs see the pre-approved
     list;
   - use `RunBridge::run_nested` for `ask_agent`: in-loop, events forwarded, tools listed. Its `prepare_for` + `run`
     hand-off and own approval logic can then go.
3. Devtools (WP-16): `ask_permission` already puts the card on the call. Pass `"every_time": !rules_ok` (already
   done). The `mcpx-…` id can stay; it is replaced.
4. Tests (lead): `tests/conftest.py` defaults `ASTRALA_DATA` to `.test-data/pytest-*`. A test that searches
   `paths.DATA.parent` (test_findings EXEC-7) then walks the shared `.test-data` folder (31 GB). A two-level default
   (`.test-data/pytest-*/data`) would make that parent private. Until then, run the suites with a private
   `ASTRALA_DATA`.

**Since the seams report (same day)**
- **`Via::run` (core item 31), security fix.**
  - The stored principal of a prepared request (`_principal`, written by `prepare_for`, read when the run starts and
    by compaction) now round-trips every kind 0..4. Before, a run principal (4) came back as `session`, which is more
    privileged (CSRF token, session-only actions).
  - A missing, non-integer, boolean or out-of-range `via` now reads as `Via::run`. **Choice: the least privileged
    kind, not a refusal.** A run principal still names the account, so ownership, quotas and policy stay that
    account's. It cannot do anything a session can't. Refusing would turn a damaged row into a silent "no principal",
    which the loop treats as a system run. Session is never the fallback.
  - Every other place in feat_agent that copies a principal (subagents via `delegate`, nested runs via `run_nested`,
    compaction via `context`) copies the whole value, so a run principal stays a run principal. The recorder, routes
    and guard keep no `via`. No feat_agent code compares `via`.
  - Functions moved to `detail::` (`principal_json`, `principal_from`, `via_from` in `internal.hpp`) for the tests.
  - Tests (`via_test.cpp`): `via_round_trips_and_fails_closed_to_run` (0..4 round-trip; 5, -1, 255, 2^40, null,
    strings, bool, double, array, object and a missing key all give `run`);
    `run_principal_stays_a_run_principal_in_runs_subagents_and_nested_runs` (a tool's `available` sees `via` 4 in the
    main run, the nested run and the subagent, never another);
    `stored_principal_with_a_bad_kind_runs_as_a_run_principal` (a prepared request with `via` 9, missing or "session"
    runs as 4).
  - Mutation check: 4 mutants (out-of-range → session, missing → session, the old 0..3 range, nested principal
    upgraded to session), all 4 caught.
- **Flows bridge (flows.md "Requests" 1 and 2).**
  - `FlowAgentBridge` as described in "API for other packages".
  - `default_normalizers` now also sets `clean_flows` = `feat_flows::clean_flows` when the flows library is in the
    build (`ASTRALA_HAVE_FLOWS`, link by `$<TARGET_NAME_IF_EXISTS>`, a two-library static cycle). Knowledge's hooks
    are unchanged. A shape where Python raises TypeError gives 500 and stores nothing (`normalize_agent` fails when
    the normalizer returns null).
  - Hardening found by the tests: a run with a channel (published conversations) ignores the request's `auto_allow`.
    Before, a request carrying `auto_allow: ["run_command"]` on the pub path would have run a built-in tool the admin
    never pre-approved. feat_publish builds its body itself, so this was not reachable from its routes, and Python's
    publish route never sends it either.
  - Tests (`flows_test.cpp`, with the real flows package; each under `Via::local`/`session` and `Via::run`):
    - `flow_tool_step_card_is_on_the_call_id_and_a_deny_blocks_it`: the card id is the step's call id; deny gives no
      `tool_running`, the decline text, and an approvals row; allow runs it.
    - `flow_tool_step_in_unattended_and_published_runs_runs_only_preapproved_tools`: no card; the request's
      `auto_allow` does not count; the pre-approved name runs; a tool outside the published policy is not offered.
    - `flow_generate_step_is_counted_against_the_daily_quota_and_refused_over_it`: the reply row books 15 tokens to
      the account; the next turn is 429 with no model call.
    - `flow_generate_step_output_passes_the_guard_filter`: SECRET123 split across three chunks at 1, 4, 7, … never
      appears in any event (the `flow` var trace included) or the stored chat; the observer saw the call.
    - `flow_hand_off_never_gains_a_tool_a_mode_or_a_policy`: Ask → Auto stays Ask; B's extra tools are not offered.
    - `flow_bridge_switch_reads_another_accounts_agent_as_missing_and_never_widens`: a direct `switch_agent` to
      another account's private agent is refused; to one's own with `{"all": true}` and "auto" keeps Ask and the
      narrower policy.
    - `agent_put_and_import_store_flows_cleaned`: PUT and import of a hostile list store `clean_flows`' output; a
      TypeError shape gives 500 and nothing is stored.
  - Mutation check: 9 mutants (no visibility check on switch, policy or mode taken as given, no tool ceiling, raw
    model text handed to the flow, a channel's `auto_allow` counted, no `clean_flows` normalizer, a TypeError shape
    stored, the bridge's tool call forced to Auto). All 9 caught.
- **Test counts:** `test_feat_agent` has 90 tests (3 in `via_test.cpp`, 7 in `flows_test.cpp`). 90/90 pass in debug,
  ASan+UBSan, Release and TSan (no reports). All four build folders now list `feat_flows`. The only `ld` note is
  "ignoring duplicate libraries" (the agent/flows cycle).
- **Python:** `tests/integration/test_flows_server.py` 5/5 against `cpp/build-wp06-fl/src/server/astrala-server`.
  - Build list: the flows builder's list
    (`base;http;db;crypto;proc;netclient;textlib;tls;media;ws;platform;docs;license;app;server;feat_auth;feat_authx;feat_providers;feat_helpers;feat_audio3d;feat_chats;feat_agent;feat_localmodels;feat_publish;feat_apicompat;feat_flows`).
  - `ASTRALA_DATA` = `.test-data/cpp-wp06/pyrun-N/data` (two levels deep), ports 18810–18849.
- **Deliberate differences from Python (new):**
  - A hand-off never gains a tool the run had before, and never widens the mode or policy, even if the flows
    package asked for it. Python's `_switch_agent` gives the target's tools under the intersected policy.
  - In a guarded run, a flow's generate step stores the text the guard released (Python stores the model's text).
  - A published conversation ignores a request's `auto_allow`.
  - The intent call (`quiet`) books no reply row, as in Python's `manager.stream`. The quota still applies at the
    start of each turn.
- **Requests:**
  - None for feat_flows: the interface was enough.
  - Note for the flows owner: `switch_agent` may return false where `resolve_handoff` accepted the target. Examples:
    a target whose visibility changed between the two calls, or a run at depth > 0. The flow then takes its "not
    available" path.
