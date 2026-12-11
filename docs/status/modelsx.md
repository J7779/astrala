# modelsx: model tools and memory management (round 5)

> Historical handoff of the Python app (round 5). The Python code it describes was removed on 2026-12-10; the C++
> state of this area is in `cpp/docs/status/` and the README.

## Files

New: `astrala/modelsx.py` (estimators, pressure/power parsing, preload schedule, Elo, routing, disk analysis, Ollama/LM Studio detection, sandboxed template rendering), `astrala/bench.py`, `astrala/convert.py`, `astrala/features/modelsx.py` (routes, scheduler hooks, monitor loop), `static/js/settings/modelsx.js` (replaces the placeholder: Settings → "Memory & performance"), `static/js/pages/arena.js`, `static/css/modelsx.css`, `tests/unit/test_modelsx.py`, `tests/unit/test_bench.py`, `tests/unit/test_modelsx_convert.py`, `tests/integration/test_modelsx_server.py`, `tests/ui/test_ui_modelsx.py`, this file.
Tables (own `SCHEMA`): `mx_bench`, `mx_loads` (measured loads used for calibration), `mx_events`, `mx_arena`, `mx_notes`. Settings: db kv `modelsx.settings` (the existing `memory_budget_gb` setting is reused for the budget).

## What works and how it was tested

1. **Will it fit / RAM budget.** The estimate is weights (all GGUF split parts) + KV cache (`modelinfo.estimate_context_memory`, MLX kv-bits respected) + projector + draft + LoRA + overhead, multiplied by a calibration factor (median measured/estimated over past loads in `mx_loads`, clamped 0.7–1.6). The limit is the budget, else a share of RAM (default 75%), and lower on battery when battery mode is on. Fit mode is `warn` (default), `refuse` or `off`. A refused load fails with a readable reason and nothing gets unloaded. The scheduler also uses this estimate for its budget decisions, so main + helper models stay loaded together when the budget allows; a pair check suggests the budget. There is a rough fit for Hugging Face repos (`/fit/sizes`). Tests: `test_admission_refuses_and_warns`, `test_estimator_drives_the_budget_two_models_fit`, `test_measurements_calibrate`, plus estimator, limit and auto-context unit tests. Real run with harness.LFM: the estimate was 2.26 GB and the measured load 2.07 GB, so the calibration factor became 0.917 (`test_real_benchmark_template_lora_and_calibration`).
2. **Memory pressure / battery / preload / auto-context.** A monitor runs every 5 s. Pressure comes from `sysctl kern.memorystatus_vm_pressure_level`, with `memory_pressure -Q` as the fallback. Power comes from `pmset -g batt` every 60 s. On warn/critical, idle models are unloaded through `manager.unload(id, "memory_pressure")`, which shows in the load/unload history, and an `mx_events` row is added. Preload is off by default and loads politely. Auto-context finds the largest context that fits the free memory, and the UI saves it through the existing `/api/models/context`. Tests: fixture parsers, `test_pressure_unloads_only_idle_models`, `test_preload_step_loads_politely`, `test_due_preloads_once_per_day_and_weekday`.
3. **Benchmark.** Runs through the scheduler, with a cold load and fixed 128/1536-token prompts. Tests: `test_bench.py` (2 tests, FakeProvider, never two models). Real LFM run: load 0.76 s, TTFT 0.06 s, prompt processing 5071 t/s on the long prompt, generation 173 t/s, peak 2.07 GB.
4. **Arena.** The server picks the pair, the two answers run one after the other, and the SSE carries no model ids until the vote. The Elo board is per user and replayed from that user's votes. Tests: `test_arena_blind_vote_and_isolation` (user B cannot read, vote on or delete A's battles) and the UI test `test_arena_battle_and_vote`.
5. **Library.** Favourites, tags, notes and aliases are stored per user (`test_notes_per_user`). Disk usage shows per model, per repo, duplicates and unused-for-N-days; delete asks first and uses `/api/models/delete` (`test_disk_report_duplicates_and_unused`). The update check compares the local snapshot commit with HF `/api/models/<repo>/revision/main` through `netguard.safe_fetch`; a live probe checked 6 repos and found 1 newer. Ollama/LM Studio import is detection-only reading; import adds a llama.cpp preset by reference, and only for paths the scan found (`test_scan_ollama_and_lmstudio_fake_tree`; this Mac has none).
6. **Templates / routing / fallback.** Templates are rendered in an `ImmutableSandboxedEnvironment` that supports HF `{% generation %}`. The llama.cpp override is saved as `chat-template-file` (stored in `data/templates/`) or the built-in `chat-template`. `/route` gives an Auto pick: vision, long, battery, short, default. `/fallback/load` tries the chain. Tests: unit tests plus the real LFM template render.
7. **Convert / LoRA.** `mlx_lm convert` runs as a child process with a fixed argv. Output goes into the HF-cache layout as `local/<name>` or into `models/mlx/<name>`, with progress and cancel (partial output removed). Real test: SmolLM2-135M (260 MB download into `.test-data/modelsx-hfcache`) converted to 4-bit, scanned as `local/smol-test`, and generated text with mlx_lm; the cancel path was also tested. LoRA attaches `.gguf` files from `data/lora/` by name with a scale (`lora-scaled`); verified on the real LFM preset.

Counts: unit 25 + 2 + 3 (1 real), integration 6 + 1 real, UI 6 (4 widths/schemes + fit/notes + arena). All pass.

## Not done / known issues

- MLX template override: the MLX provider has no template key. View and render work for MLX.
- Fine-tuning from chats: not built.
- Not run in a browser: the "Auto" model choice in the chat page, the HF search fit chips and the Compare arena link. These need the patches below. Until then the arena opens from Settings → Memory & performance → Arena.
- Without the manager patch, `install_hooks` wraps `manager._estimate` / `_start_load` on the instance. With the patch it uses `estimator` / `admission`. Both paths were tested.
- The battery limit applies to admission and Auto routing. It does not rewrite the user's default model.

## Routes (minimum role)

admin: `/api/modelsx/settings` (GET, PUT), `/bench` (GET, POST), `/bench/cancel`, `/disk`, `/updates`, `/import` (GET, POST), `/convert` (GET, POST), `/convert/estimate`, `/convert/cancel`, `/lora` (GET, PUT), `/template/override` (PUT), `/events`.
user: `/api/modelsx/fit`, `/fit/sizes` (POST), `/fit/pair`, `/autocontext`, `/status` (settings only for admins), `/route` (POST), `/fallback/load` (POST; polite for non-admins), `/arena/pool` (GET, PUT), `/arena/battles` (GET, POST SSE), `/arena/battles/{id}` (GET, DELETE), `/arena/battles/{id}/vote` (POST), `/arena/leaderboard`, `/notes` (GET, PUT), `/template` (GET), `/template/render` (POST).

## Requests for the lead

1. `astrala/providers/manager.py`, official hooks (checked with `git apply` on a scratch copy; `test_modelsx`, `test_scheduler` and `test_bench` pass with it):

```diff
--- a/astrala/providers/manager.py
+++ b/astrala/providers/manager.py
@@ -143,6 +143,8 @@
         self.events: collections.deque = collections.deque(maxlen=200)  # load / unload log
         self.sweepers: list[Callable[[float], None]] = []                # other things that free memory when idle (embedders)
         self.info_for: Callable[[str], dict] | None = None               # capability/context lookup, set by the server
+        self.estimator: Callable[[str], int] | None = None               # bytes a model needs (features/modelsx); 0 = unknown
+        self.admission: Callable[[str, int | None], str | None] | None = None  # None = may load, else why it may not
         self._seq = itertools.count(1)
         self._models: list[dict] = []
         self._models_at = 0.0
@@ -296,6 +298,13 @@
         return v * 1e9
 
     def _estimate(self, model_id: str) -> int:
+        if self.estimator:
+            try:
+                v = int(self.estimator(model_id) or 0)
+                if v > 0:
+                    return v
+            except Exception:
+                pass
         m = self.model_entry(model_id)
         size = (m or {}).get("size") or 0
         return int(size * 1.12 + 6e8) if size else 0
@@ -467,6 +476,17 @@
         self.events.append({"t": time.time(), "action": action, "model": model_id, **extra})
 
     def _start_load(self, model_id: str, context: int | None, victims: list[Slot]) -> None:
+        reason = None
+        if self.admission:
+            try:
+                reason = self.admission(model_id, context)
+            except Exception:
+                reason = None
+        if reason:   # refused before anything is unloaded: the waiters get the reason as their error
+            self.errors[model_id] = reason
+            self._log("load_refused", model_id, error=reason[:300])
+            self._fail(model_id, reason)
+            return
         pid, name = split_id(model_id)
         for v in victims:
             v.state = "unloading"
```

2. UI links (`git apply --check` passes; not run in a browser): fit chips in HF search results, and an Arena button on Compare.

```diff
--- a/static/js/pages/compare.js
+++ b/static/js/pages/compare.js
@@ -31,7 +31,8 @@
     h('header.page-head', h('div.grow', h('h1.headline', 'Compare'),
       h('p.body-m.muted', 'Run one prompt on several models, one after another, and compare the answers. Council mode lets a chair model weigh them.')),
     h('button.btn.tonal', { type: 'button', onclick: () => openPromptLibrary({ onInsert: (t) => { els.prompt.value = t; els.prompt.focus(); } }) }, icon('library_books'), 'Prompts'),
-    h('button.btn.tonal', { type: 'button', onclick: () => history() }, icon('history'), 'Saved runs')),
+    h('button.btn.tonal', { type: 'button', onclick: () => history() }, icon('history'), 'Saved runs'),
+    h('button.btn.tonal', { type: 'button', onclick: () => import('../settings/modelsx.js').then((m) => m.openArena()) }, icon('swap_horiz'), 'Blind arena')),
     h('section.card.outlined.cx-form-card',
       h('details.cx-sys', h('summary', 'System prompt'), els.system),
       els.prompt,
--- a/static/js/pages/models.js
+++ b/static/js/pages/models.js
@@ -349,8 +349,19 @@
               m.context ? h('span', `${compact(m.context)} ctx`) : null,
               m.updated ? h('span', ago(new Date(m.updated).getTime() / 1000)) : null)),
           icon('chevron_right'));
+        row.dataset.fitId = m.id;
         put(results, row);
       }
+      // modelsx: will it fit (weights + KV cache estimate against the RAM limit)
+      api('/api/modelsx/fit/sizes', 'POST', { items: r.results.filter((m) => m.size_min).map((m) => ({ id: m.id, size: m.size_min, params: m.params, context: m.context })) })
+        .then((f) => {
+          if (my !== seq) return;
+          const label = { ok: ['ok', 'fits'], tight: ['warn', 'tight fit'], 'too-large': ['err', 'too large'] };
+          for (const it of f.items) {
+            const meta = [...results.children].find((c) => c.dataset.fitId === it.id)?.querySelector('.hub-meta');
+            if (meta && label[it.verdict]) put(meta, h('span.chip.small.static.' + label[it.verdict][0], { title: `about ${bytes(it.total)} with ${compact(it.context)} tokens of context` }, label[it.verdict][1]));
+          }
+        }).catch(() => {});
     } catch (e) { if (my === seq) { results.textContent = ''; put(results, emptyState('cloud_off', 'Search failed', e.message)); } }
   };
   const showRepo = async (id) => {
```

3. Chat page (owner of the chat composer): add an "Auto" model entry. On send, call `POST /api/modelsx/route {text, has_image}` and use the returned `model` (and `context` when it is set). When a load error is shown, offer `POST /api/modelsx/fallback/load {model}`. Before a manual load, optionally show `GET /api/modelsx/fit?model=&context=`.
4. MLX provider: an `astrala-chat-template-file` preset key would make MLX template overrides possible.
5. `docs/SECURITY.md` route table: add the routes above (each has an explicit POLICY entry).
6. No new pip dependencies (uses jinja2 and mlx_lm, which are already installed).

## STATUS / README lines

- Memory & performance: will-it-fit estimates calibrated from measured loads, RAM budget with refuse/warn, unload on macOS memory pressure, battery limits, preload schedule, auto-sized context.
- Model tools: one-click benchmark, blind arena with a personal Elo leaderboard, favourites/tags/notes, disk usage and update check, Ollama/LM Studio import by reference, chat-template tester/override, Auto routing and fallback chain, HF → MLX conversion, LoRA adapters for llama.cpp.
