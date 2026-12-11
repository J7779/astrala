# WP-19 modelsx — status

Feature library `feat_modelsx` (feature "modelsx", order 117). Python sources: `astrala/modelsx.py`,
`astrala/features/modelsx.py`, `astrala/bench.py`, `astrala/convert.py` (unchanged during the port: `git status` shows
none of the four modified).

## Files

- `cpp/include/astrala/feat_modelsx/logic.hpp`, `cpp/src/feat_modelsx/logic.cpp` — the pure parts of modelsx.py and
  convert.py: settings validation, estimates / limits / verdicts / auto context / fit for size, calibration,
  pmset / sysctl / memory_pressure parsers, preload schedule (`due_preloads`), Elo, routing, fallback order, disk
  report, Ollama / LM Studio scans, bench prompts, conversion spec / estimate / output folder / progress lines.
- `cpp/include/astrala/feat_modelsx/tools.hpp` — `Tools` (ST + estimate_model / fit_payload / admit / hooks /
  measurements / pressure / preloads / events), `Bench`, `Converter`, `render_template`, `ModelsxOptions`,
  `ModelsxState`.
- `cpp/src/feat_modelsx/service.cpp` (Tools), `bench.cpp`, `convert.cpp`, `template.cpp`, `routes.cpp` (36 routes),
  `register.cpp` (feature, POLICY verbatim, schema, startup hooks + 5 s monitor, shutdown, 90-day maintenance),
  `schema.sql.inc` (bench SCHEMA + modelsx SCHEMA verbatim), `routes.hpp`, `CMakeLists.txt`.
- Tests: `cpp/tests/feat_modelsx/` — `golden_test.cpp` (+ `golden_modelsx.py`, `fixtures/golden.json`),
  `template_test.cpp` (+ `golden_templates.py`, `fixtures/templates.json`), `convert_test.cpp`
  (+ `fixtures/fake_mlx_convert.py`), `service_test.cpp`, `routes_test.cpp` (+ `compat.py`), `fuzz_test.cpp`,
  `support.hpp`, `main.cpp`.

## Routes served (36, all of astrala/features/modelsx.py)

GET fit, POST fit/sizes, GET fit/pair, GET autocontext, GET status, GET/PUT settings, GET events, POST route,
POST fallback/load, POST/GET bench, POST bench/cancel, GET/PUT arena/pool, POST/GET arena/battles,
GET/DELETE arena/battles/{bid}, POST arena/battles/{bid}/vote, GET arena/leaderboard, GET/PUT notes, GET disk,
GET updates, GET/POST import, GET template, POST template/render, PUT template/override, GET/PUT lora,
GET convert/estimate, GET/POST convert, POST convert/cancel — all under /api/modelsx.

Policy (verbatim): `^/api/modelsx/(settings|bench|disk|updates|import|convert|lora|template/override|template/render|events)(/|$)`
admin, then `^/api/modelsx(/|$)` user. template/render additionally refuses non-admins in server mode (403
"Only an administrator can render templates.").


## Tests (cpp/tests/feat_modelsx, 32 tests)

| config | folder | result |
|---|---|---|
| debug | cpp/build-wp19 | 32 tests, 0 failed checks, 0 warnings |
| ASan/UBSan (`-DASTRALA_SANITIZE=ON`) | cpp/build-wp19-asan | 32 tests, 0 failed checks, 0 warnings |
| Release | cpp/build-wp19-rel | 32 tests, 0 failed checks, 0 warnings (astrala-server too) |
| TSan (once, `-DASTRALA_SANITIZE_THREAD=ON`) | cpp/build-wp19-tsan | 32 tests, 0 failed checks, no TSan reports |

- Golden differential (fixtures written by `.venv/bin/python -I golden_modelsx.py` from the Python modules):
  600 estimate cases (estimate, limit_bytes, verdict, auto_context, fit_for_size, calibration), 120 Elo vote
  sequences, 60 preload schedules x 200 clock steps (due_preloads incl. fired-today), 40 settings bodies, 300
  routing cases + fallback, 40 disk reports, pmset / sysctl / memory_pressure parsers, gguf parts, LoRA paths,
  bench prompts, import names, 20 conversion bodies + output folders + estimates + progress lines. All identical.
- Template preview: 22 templates (golden_templates.py) through the real ProcessHelperHost with sandbox-exec and the
  `template` helper: attribute walks to builtins/globals, open/include/import, huge range, big power / repeat /
  format width, doubling concatenation, 10 MB output, nested 10^12 loop, infinite recursion, env dicts. Every refusal
  text equals Python's; a normal render works afterwards; limits before any process (too long, messages too long).
- Conversion: real helper host + fake mlx_convert (real helper protocol): success into the cache and into a folder,
  conflicts, not downloaded, unsafe source (pickle), unsafe outputs (code file, pickle, symlink, no weights) never
  become visible, failure line, cancel and time limit kill the helper group, staging always removed, before_start.
- Service: admission refuse / warn through the real scheduler, estimator hook, measurements, pressure unload of idle
  models (once per 20 s), preload schedule with check_before_start refusal then success, settings in kv.
- Routes (real HTTP, server mode, header-switched auth): role table over all 36 routes x anon/alice/bob/carol/root;
  arena per account (pool, battles, votes, leaderboard, another account's battle = 404 "No such battle" on GET,
  vote, DELETE), notes per account, settings / fit / texts, body limits (413, "Expected a JSON object.").
- Data compatibility both ways (compat.py, Python's own DB class): Python-written arena battles + votes of two
  accounts, bench results, settings with preload schedule / routing / fallback, pool, notes -> C++ routes answer the
  same leaderboards, bench history / table, settings, pool, notes; C++-written data (battles + votes, a fake bench
  run, settings, pool, notes) -> Python reads the same. Conversion jobs are in memory in Python (Converter.job):
  nothing persisted, nothing to compare.
- Hostile input: fixed-seed mutation loops (3000 rounds each) over text parsers and JSON bodies, 300 hostile Ollama
  manifests (paths never leave the Ollama folder); run under ASan/UBSan.

## Python HTTP tests

Command (HOME / HF_HOME at scratch so nothing reads the real Hugging Face cache; a scratch pytest plugin
`.test-data/cpp-wp19/pyplug/wp19_ports.py` makes the harness pick ports 19410-19449):

    HOME=$PWD/.test-data/cpp-wp19/pyhome HF_HOME=$PWD/.test-data/cpp-wp19/pyhome/hf \
    PYTHONPATH=$PWD/.test-data/cpp-wp19/pyplug ASTRALA_SERVER_BIN=$PWD/cpp/build-wp19/src/server/astrala-server \
    .venv/bin/python -m pytest tests/integration/test_modelsx_server.py tests/ui/test_ui_modelsx.py -q -p no:cacheprovider -p wp19_ports

- tests/integration/test_modelsx_server.py: 6 passed, 1 skipped (the real-model benchmark: no model, by rule).
- tests/ui/test_ui_modelsx.py: 6 failed, all only on the final `assert not errors`: every UI step passed; the
  console errors are 404s of other packages' routes not in this build: /api/agents, /api/subagents, /api/tools,
  /api/appx/{badges,lock,nav,prefs}, /api/chatlist/facets, /api/codeenv/{recent,tasks}, /api/retention ->
  waiting for those packages (appx, chatlist, codeenv, retention, agents/tools). No /api/modelsx 404.

## Deliberate differences

- Anchored matches are strict (no trailing newline accepted by `$`) for model ids, HH:MM, repo and name rules;
  `\d` / `\w` are ASCII (Python accepts other Unicode digits/letters).
- The scheduler hooks (estimator, admission) read cached inputs refreshed by the monitor and the fit routes, never
  the manager (it holds its lock while calling them). A fit_warning is written to mx_events only (not to the
  scheduler's event list, which is read-only here).
- mx_loads.loaded_at is the first monitor tick that saw the slot ready (the manager has no getter for load time).
- Pressure unloads judge "busy" from loaded_public (generating > 0); queued requests are not visible.
- Conversion uses the local Hugging Face cache copy only (no download, no hub token), safety-checks the source
  (require_safe_dir non-strict) and the staged output (strict, safetensors only, no links / code / pickles) before
  moving it into place; 6 h time limit; check_before_start kind "convert". Python downloaded inside mlx_lm.
- fallback/load for non-admins: "polite" is approximated by refusing when another managed model is generating
  ("Another model is in use; nothing was changed."); loads use acquire with a 900 s limit.
- Non-object Ollama manifests / layers are skipped instead of raising.
- Arena stream: own RunHandle so the first event is {"type":"battle"} as in Python (the core's run registry adds a
  "start" event).
- When the scheduler / library / presets are missing from a build the routes answer 503 with a plain text instead
  of crashing (cannot happen in the full server).

## Stubs

None presented as working. `/api/modelsx/updates` and `convert/estimate` use feat_localmodels' HubClient; they were
exercised only for their refusal paths (no network in tests).

## Requests for the lead

- ProviderManager: a read-only getter for each slot's loaded_at, context and queued requests, and a way to append to
  the scheduler's event list (fit_warning parity); a getter for the scheduler limits (memory_budget_gb is read from
  settings today).
- No change to tests/ was needed (no patch file).
