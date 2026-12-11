# WP-04 providers (feat_providers): status

Status: DONE (see "Final report" at the end). Public headers are stable.

## API for other packages

Headers in `cpp/include/astrala/feat_providers/` (namespace `astrala::feat_providers`, library `astrala_feat_providers`; the parser alone is `astrala_feat_providers_parser`):

- `parser.hpp` — `StreamParser`, `TagParser(tools, starts_in_think)` (`feed`/`flush` → `app::ProviderEvent`s),
  `StopCutter(stops)`, `parse_tool_call(raw, schemas)`, `tool_schemas(tools)`. WP-25: the MLX helper sends raw text
  deltas; run them through `TagParser`.
- `openai_compat.hpp` — `chat_stream(config, url, headers, payload, tools, sink, stop)` (WP-05 llama.cpp uses it with
  `build_payload("llamacpp", …)`), `ollama_stream`, `build_payload`, `request_options`, `reduced_payload`,
  `ollama_payload`, `to_openai_messages`, `normalize_base`, `file_to_data_url`, `endpoint_policy` / `endpoint_client`
  (the SSRF rule for configured endpoints), `OpenAICompatProvider`. Optional provider capabilities a provider may
  also derive from: `PublicInfo` (`public_json()` for `/api/providers`), `RemoteMeta`, `UsageTracking`.
- Audio input (`openai_compat.hpp`): `audio_part(item, media_root)` ports `audioin.openai_part`;
  `to_openai_messages` sends a user message's `"audio"` items as `input_audio` parts (after images, before the text).
  WP-22 (audio input) decides which models hear audio and sets `"audio"` only for them (others get the transcript in
  the text, which passes through unchanged). The media root is set at install (`set_media_root(<data>/media)`); WP-05
  llama.cpp gets audio parts too by calling `to_openai_messages`. No interface from WP-22 is needed.
- **`feat_chats::ModelContext` (for PUT /api/chats/{id}/context)**: provided by this package at install
  (`svc.provide<feat_chats::ModelContext>`). `context_arg(model, value)` = server._context_arg (nullopt for
  null/""/0/"0"; 400 "context must be a number of tokens"; clamp problems as "<problem>. Nothing was changed.");
  `info_payload(ctx, model, chat_id)` = server._model_info_payload (404 "No such model" for an unknown provider;
  reads the chat's own context override for ctx.uid()).
- `pool.hpp` — `PoolProvider` (`[[backends]]`), `pool_retryable`.
- `manager.hpp` — `ProviderManager` (implements `app::ModelManager`; plugged with `svc.set_models`, also
  `svc.provide<ProviderManager>` and `svc.provide<ModelStatusQuery>`), `ModelMeta` (`svc.provide<ModelMeta>`),
  `PresetStore` (WP-05 provides the real models.ini store with `svc.provide<PresetStore>` in its install, order 25;
  until then the manager uses `ini_presets(<data>/models.ini)`), `ModelInfoSource` (WP-05 / WP-25 providers derive
  from it to give GGUF / folder / `/props` info), `Hold`, `split_id`, `section_for`.
  Providers are registered with `svc.models().add_provider(std::shared_ptr<app::Provider>)` (WP-05 llamacpp, WP-25 mlx).
  Hooks for other packages (call during install/startup): `set_estimator` (bytes a model needs), `set_admission`
  (may this load happen), `add_sweeper` (idle memory freeing, e.g. embedders), `add_loaded_reporter` (fills
  `llama_processes` / `mlx_bytes` / `embedders` of GET /api/models/loaded), and `svc.provide<ModelLibrary>`
  (WP-05: model file deletion for POST /api/models/delete; 503 "NOT IMPLEMENTED" until provided).
- **`/api/status?model=` (core request)**: `svc.find<feat_providers::ModelStatusQuery>()->status_of(model)` returns
  exactly Python's `manager.status(manager.resolve(model) if model else None)` (header-only interface: the core
  includes `astrala/feat_providers/manager.hpp`, no link dependency).
- `modelinfo.hpp` — `ModelInfo`, `Reasoning`, `detect_from_template`, `read_gguf_metadata`, `from_gguf`,
  `from_mlx_dir`, `from_ollama_show`, `from_llamacpp_props`, `from_lmstudio_model`, `from_openai_model`, `observe`,
  `reasoning_params`, `estimate_context_memory`, `clamp_context`, `fingerprint_path`, `InfoCache`.
- `usage.hpp` — the usage ledger: `usage_add`, `usage_tokens_used`, `usage_images_used`, `usage_prune`,
  `usage_ensure`, `usage_schema_sql`.
- `gpu_jobs.hpp` — `heavy(kind, label, stop)` → `HeavyJob` (RAII, FIFO, cancellable), `gpu_status()`.

### Stream / tag parser (for WP-05 llama.cpp and WP-25 MLX)

Header `astrala/feat_providers/parser.hpp`, link target **`astrala_feat_providers_parser`** (DEPS app only: no
netclient, no HTTP providers, no database). Ports `astrala/parser.py` and `providers/base.py` `TagParser`.

- `TagParser parser(tools, starts_in_think);` — one per generation. `tools` is the request's OpenAI tool array
  (`ChatRequest::tools`, or null); argument values in XML-style calls are typed from these schemas.
  `starts_in_think` = the chat template already opened `<think>` (text before `</think>` is reasoning).
- `parser.feed(chunk)` → `std::vector<app::ProviderEvent>` (reasoning / text / tool_call, already normalized:
  call id `call_<12 hex>`, arguments always an object via `parse_arguments`); any chunking works, even inside a tag.
  `parser.flush()` at the end of the model's output; `parser.calls()` / `parser.tool_calls()` = tool calls so far.
- No per-model tool-call format setting exists (as in Python): one parser recognises `<tool_call>{"name",
  "arguments"}</tool_call>` (Hermes/Qwen JSON) and `<tool_call><function=NAME><parameter=K>V</parameter>
  </function></tool_call>` (Qwen3-Coder XML), plus `<think>…</think>`. An unclosed tag holds back at most
  `kMaxTagBuffer` (4 MiB) before it is released as text.
- Also there: `StreamParser` (raw pieces), `parse_tool_call(raw, tool_schemas(tools))`, `StopCutter(stops)`
  (stop strings across chunk boundaries).

Wiring for feat_helpers (`MlxProviderOptions::parser`, a `TagEventsFactory`), done by its owner:

```cpp
struct RealTagEvents final : feat_helpers::TagEvents {
    feat_providers::TagParser p;
    RealTagEvents(const Json& tools, bool think) : p(tools, think) {}
    std::vector<app::ProviderEvent> feed(std::string_view t) override { return p.feed(t); }
    std::vector<app::ProviderEvent> flush() override { return p.flush(); }
    std::size_t tool_calls() const noexcept override { return p.tool_calls(); }
};
opts.parser = [](const Json& tools, bool think) -> std::unique_ptr<feat_helpers::TagEvents> {
    return std::make_unique<RealTagEvents>(tools, think);
};
```

## Final report

**Implemented** (library `astrala_feat_providers` + `astrala_feat_providers_parser`, feature "providers", order 20):
- `parser.hpp/.cpp` — StreamParser, TagParser, StopCutter, parse_tool_call, tool_schemas; the contract free functions
  of provider.hpp (parse_model_id, format_model_id, parse_arguments, new_call_id, GenerationStats/ProviderEvent::to_json).
- `openai_compat.hpp/.cpp` — chat_stream, ollama_stream, payload builders, OpenAICompatProvider (ollama, lmstudio,
  custom), endpoint_policy / endpoint_client.
- `pool.hpp/.cpp` — PoolProvider (least busy healthy backend, cooldown, failover).
- `manager.hpp/.cpp` — ProviderManager (scheduler: arrival-order queue, time slices, memory budget, per-model and
  per-user limits, queue_max, idle reap, holds, sweep, polite preload, llama.cpp context restart, status, provider
  CRUD), ini_presets, section_for, split_id, ModelStatusQuery.
- `modelmeta.cpp` — ModelMeta. `modelinfo.hpp/.cpp` — all of modelinfo.py incl. a bounds-checked mmap GGUF reader
  and InfoCache. `usage.hpp/.cpp`, `gpu_jobs.hpp/.cpp`. `routes.cpp`, `register.cpp`.

**Python modules matched:** astrala/parser.py, providers/base.py (TagParser, parse_arguments), providers/manager.py,
providers/openai_compat.py, providers/pool.py, modelinfo.py, modelmeta.py, gpu_jobs.py, usage.py, server.py
"models and providers" routes (+ _no_locations, _wanted_model, _context_arg, _model_info_payload).

**Routes served (12):** GET /api/models; POST /api/models/load, /unload, /sleep, /delete; GET /api/models/loaded,
/api/models/info; PUT /api/models/context; GET/POST /api/providers; PUT/DELETE /api/providers/{pid}.

**Tests** (`cpp/tests/feat_providers/`, 71 cases): scheduler (all 23 of test_scheduler.py + 3 more, with a C++
FakeProvider), parser (test_parser.py + chunking, stop strings, hostile, mutation), modelinfo (differential against
golden data written by `golden_modelinfo.py` from the Python module: all fixture templates, 40 synthetic templates,
server fixtures, 5 GGUF files at two array limits, 7 corrupt GGUF files, 105 reasoning_params cases, clamp, estimate;
plus MLX folders, InfoCache, merge/observe), stream (the Python fakes via `fake_upstream.py` which serves BODIES;
tool-call deltas, tag-style tools, reasoning, Ollama native + think retry, stop → cancelled, consumer gone, pool
failover), hostile raw servers (never-ending, 6.4 MiB line, invalid UTF-8, wrong content type, slow drip, early close,
redirect, 503 body cut, refused), SSRF (only the configured origin; own listener refused), gpu_jobs, usage, payloads,
routes through TestApp.
- debug `build-wp04`: 71 tests, 0 failed (3 runs); ASan+UBSan `build-wp04-asan`: 71/0; Release `build-wp04-rel`:
  71/0; zero compiler warnings in all.
- Mutation loops (fixed seeds, under ASan): GGUF reader 20 000 iterations, TagParser 20 000 iterations.
- ThreadSanitizer (`build-wp04-tsan`, one run): sched_ (26), stream_ (9), hostile_ (10), gpu_jobs (2): 0 reports.

**Python HTTP tests** (`ASTRALA_SERVER_BIN=cpp/build-wp04/src/server/astrala-server .venv/bin/python -m pytest
tests/integration/test_api.py tests/integration/test_chatcore.py tests/integration/test_apicompat.py -q -p no:cacheprovider`):
5 passed, 18 failed, 13 errors. Every failure is a route or service of another package missing from this build
(404 on /api/agents ×7, /api/chat ×4, /api/compact, /api/presets, /api/analytics, /v1/models, /v1/chat/completions;
13 setup errors "the accounts package is not part of this build"). None comes from a models/providers route.

**Limits / constants:** kMaxTagBuffer 4 MiB; kConnectTimeout 10 s; kStreamStallWindow 300 s with
kStreamStallMinBytes 64; kMaxStreamBytes 512 MiB; netclient line cap 4 MiB; kMaxErrorBody 64 KiB; kMaxJsonBody
32 MiB; kMaxEmbeddingBody 256 MiB; kMaxImageBytes 64 MiB; GGUF: string 64 MiB, array 2^28, kv 2^20, nesting 64,
dims array 4096; model config files 32 MiB; kPoolCooldown 30 s; kHoldPauseGrace 60 s; kHoldStale 900 s; kModelsTtl
4 s; kDetectTtl 8 s; event log 200; SchedulerLimits defaults as Python (budget 0, per model 1, remote 4, queue 64,
slice 45 s, load timeout 900 s).

**Deliberate differences:** a stop / client leaving ends a stream with done{cancelled:true} (no exception);
redirects are never followed (3xx → error "... redirects are not followed."); configured endpoints use the netclient
trusted-origin policy (only that origin may be private; the app's own listeners refused); byte / line / stall caps
above (Python unbounded); tag buffer bound; queue notices go to StreamOptions::on_wait and the "ready" notice too;
\w approximated (bytes ≥ 0x80 are word characters) in template heuristics; exception class names mapped for error
texts; usage schema/prune left to feature "dataops" (Python does the same).

**Not implemented / stubs:** POST /api/models/delete answers 503 "NOT IMPLEMENTED" until WP-05 provides
`ModelLibrary`; `llama_processes` / `mlx_bytes` / `embedders` in /api/models/loaded are [] / 0 / [] until WP-05 /
WP-25 / WP-08 add a loaded reporter; llama.cpp stray-process sweep and MLX download are WP-05/WP-25 (sweeper hook);
ModelMeta has no disk
cache of its own (static info comes from providers through ModelInfoSource).

**Requests for the lead:** (1) WP-05 should provide `PresetStore` before order 20 or the manager keeps its own
ini_presets store over the same models.ini (two writers); alternatively WP-05 uses `mgr->presets()`. (2) wire
`MlxProviderOptions::parser` as shown above. (3) the "ignoring duplicate libraries: libastrala_app.a" linker warning
comes from the server target's link line (core).

**Files:** `cpp/include/astrala/feat_providers/{parser,openai_compat,pool,manager,modelinfo,usage,gpu_jobs}.hpp`;
`cpp/src/feat_providers/{CMakeLists.txt,parser,openai_compat,pool,manager,modelmeta,modelinfo,usage,gpu_jobs,routes,
register}.cpp, internal.hpp, routes.hpp, schema.sql.inc`; `cpp/tests/feat_providers/{main,scheduler_test,parser_test,
modelinfo_test,stream_test,misc_test,routes_test}.cpp, fake.hpp, fake_upstream.py, golden_modelinfo.py, golden/`.
No Python file changed (no patch needed). Nothing left running; ports 18450–18499 free.

## Changes since the first report (2026-12-09)

1. **Audio input for OpenAI-compatible endpoints** (was "dropped"; now as Python). `to_openai_messages` turns a
   user message's `"audio"` items into `{"type":"input_audio","input_audio":{"data","format"}}` parts placed after
   the image parts and before the text part, also when vision is off. New in `openai_compat.hpp` (additive):
   `audio_part(item, media_root)` (port of `audioin.openai_part`: `data:audio/(wav|x-wav|mpeg|mp3);base64,` URLs,
   or `.wav`/`.mp3` files that resolve inside `<data>/media`, symlinks followed; anything else dropped),
   `to_openai_messages(messages, vision, keep_reasoning, media_root)` overload, `set_media_root` / `media_root`,
   `kMaxAudioPartBytes` = 64 MiB per clip (Python reads any size; larger clips are dropped). Which models hear
   audio, and the per-message / per-request clip limits (`MAX_CLIPS_PER_MESSAGE` 4, `MAX_CLIPS_PER_REQUEST` 8), are
   the audio-input package's (WP-22) decisions before the provider is called, as in Python; a model that does not
   hear gets no `"audio"` key and its transcript text passes through unchanged. No WP-22 interface was needed.
   Tests: `audio_part_shapes_and_refusals`, `audio_to_openai_messages_order_and_models_that_do_not_hear`, and
   `stream_audio_parts_reach_the_endpoint` (the Python fake's `_audio_parts` = 2 for a message with two valid items
   and one outside the media folder; 0 and the `<audio_transcript` text for a model that does not hear, as
   tests/integration/test_audioin_server.py checks).
2. **`feat_chats::ModelContext` provided** (install, `svc.provide<feat_chats::ModelContext>`): `context_arg` =
   server._context_arg, `info_payload` = server._model_info_payload for the caller (chat override read with
   ctx.uid()). Test: `routes_model_context_for_chats`.
3. Counts now: debug 75 tests / 0 failed; ASan+UBSan 75 / 0; Release 75 / 0; TSan (sched_ 26, stream_ 10,
   audio 3, routes_ 4): 0 reports. Zero warnings, `-j2`. Python HTTP results unchanged from the first report (the
   follow-ups add no route of those files). No Python file changed. Nothing left running; ports 18450–18499 free.

## Changes since the second report (2026-12-09)

All additive; existing signatures unchanged (`SchedulerLimits` moved from manager.hpp to scheduler.hpp, which
manager.hpp includes, so every existing include still sees it).

1. **Read-only scheduler getters — `astrala/feat_providers/scheduler.hpp`, header-only for callers.** Provided at
   install: `svc.find<astrala::feat_providers::SchedulerView>()` (the ProviderManager). No link to
   astrala_feat_providers is needed.
   ```cpp
   struct SlotInfo { std::string model, provider, state; int generating = 0; int queued = 0;
                     std::optional<double> loaded_at; double last_used = 0; std::optional<std::int64_t> context;
                     std::optional<std::int64_t> context_size; std::int64_t est_bytes = 0; };
   class SchedulerView {
       virtual std::vector<SlotInfo> slots() const = 0;          // load order; queued = waiting requests for it
       virtual SchedulerLimits limits() const = 0;               // memory_budget_gb = settings value if set, else config
       virtual int generating() const = 0;                       // generations in flight (a count)
       virtual int queued() const = 0;                           // waiting requests, preloads not counted
       virtual Json events() const = 0;
       virtual void log_event(std::string_view action, std::string_view model, const Json& extra) = 0;
       virtual void add_sweeper(std::function<void(double)> fn) = 0;
       virtual Result<std::vector<double>> rerank(std::string_view model_id, std::string_view query,
                                                  const std::vector<std::string>& texts, std::stop_token stop) = 0;
   };
   ```
   `SchedulerLimits { double memory_budget_gb; int max_concurrent_per_model, remote_concurrency,
   per_user_concurrent, queue_max; double slice_seconds, load_timeout; }` (manager.DEFAULT_LIMITS). `/api/status`
   keeps Python's `"generating": bool`; the count Python's insights reads (`manager.generating`) is
   `SchedulerView::generating()`.
2. **Event list.** `events()` = manager.events: `{"t", "action", "model", ...}` oldest first, capped at
   `kEventLog` = 200: load {seconds, context}, unload {reason, verified, freed_bytes, note}, load_failed /
   load_refused {error}. `log_event("fit_warning", model, {"need_bytes": n, "limit_bytes": l})` appends exactly
   what Python's modelsx appends (`t` = now). Pressure unloads can see queued requests: `SlotInfo::queued`
   (and `generating`) — a slot with `queued > 0` is not idle (the scheduler's own reaper already skips it).
3. **Sweeper hook, header-only:** `SchedulerView::add_sweeper(fn)` (the knowledge package's embedder sweep). `fn`
   gets the idle seconds, 0 when forced (manager.sweepers); it runs on the reaper thread after each sweep (about
   every 5 s) and on unload-all; it must not call back into the scheduler.
4. **Rerank without exposing the endpoint.** `SchedulerView::rerank(model_id, query, texts, stop)` = rerank.py
   `model_scores`: routes to the provider's `Reranking` capability (scheduler.hpp):
   ```cpp
   class Reranking { virtual Result<std::vector<double>> rerank(std::string_view name, std::string_view query,
                                                                const std::vector<std::string>& texts, std::stop_token stop) = 0; };
   ```
   Implemented by `OpenAICompatProvider` (custom, LM Studio, Ollama — every kind Python reaches through
   `base_url`): POST `{"model", "query"[:2000], "documents"[:100] each [:4000], "top_n"}` to `<base>/v1/rerank`,
   then `/rerank` on 404 or a transport error, with the provider's own `Authorization: Bearer` header, through its
   guarded client (configured origin only, no redirects, 60 s). `parse_rerank(payload, n)` = rerank._parse.
   Errors (Python's texts): "Unknown rerank model 'X'." (400); "This provider has no HTTP endpoint for reranking
   (add the rerank server as a custom provider)." (pool, MLX, llama.cpp unless they implement `Reranking`); "the
   rerank endpoint answered HTTP N"; "reranking is not available from this provider (<ExceptionClass> | no rerank
   endpoint (404))"; "the rerank answer has no results" / "does not score every document" / "is not JSON". The
   caller falls back as rerank.rerank does. Only scores or those fixed texts come back: no URL, header or key.
   Tests: `rerank_errors_never_carry_key_headers_or_address` (the upstream echoes the key in error and junk bodies;
   no error message contains the key, "Bearer" or the address), `rerank_through_the_provider_with_its_key_and_
   fallback_path`, `rerank_parse_like_python`, `view_rerank_unknown_or_unsupported_provider`.
5. **Contract free functions for feat_agent:** `app::new_call_id`, `parse_model_id`, `format_model_id`,
   `parse_arguments`, `GenerationStats::to_json`, `ProviderEvent::to_json` are defined in
   `src/feat_providers/parser.cpp`, which is the library **`astrala_feat_providers_parser`** (DEPS app only: no
   netclient use, no HTTP providers, no database). feat_agent can drop its private copies and add
   `DEPS feat_providers_parser`. New test target `test_feat_providers_parser` links that library alone and checks
   these functions and the parser tests.

Counts after these changes: see "Counts (third round)" below.

### Counts (third round)

Full rebuild of `build-wp04` (all targets, after the core's changes) with zero warnings. `test_feat_providers`:
83 tests, 0 failed in debug, ASan+UBSan and Release; `test_feat_providers_parser`: 7 tests, 0 failed in all
three. ThreadSanitizer (`build-wp04-tsan`): sched_ 26, view_ 5, stream_ 10, rerank 4, audio 3, routes_ 4 —
0 reports. `-j2`, one build at a time. No Python file changed; nothing left running; ports 18450–18499 free.
