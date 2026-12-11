# Astrala C++ port map

Generated 2026-12-09 from the working tree by scripts (AST walk of every module for imports, route decorators and
`CREATE TABLE` statements; `wc -l` for sizes; test files mapped to modules by their imports and by matching their URL
string literals against the route templates). The scripts are `.scratch/cpp/tools/portmap.py`, `testmap.py`,
`genmap.py`; re-run them after the Python tree changes:

    S=.scratch/cpp/tools; python3 -I $S/portmap.py $PWD $S/portmap.json
    python3 -I $S/testmap.py $PWD $S/portmap.json $S/tests.json $S/bymod.json
    python3 -I $S/genmap.py $PWD $S        # writes $S/map_rows.md (the table below) and package sums

## Totals (measured)

| Item | Count |
| --- | ---: |
| Python modules in scope (`server.py`, `astrala/`, `astrala/features/`, `astrala/providers/`, `astrala/auth/`, `tools/`) | **134** |
| Lines in those modules (`wc -l`) | **60,247** |
| Route decorators (`@app.get/post/put/delete/patch/api_route`, `@r.*`) | **525** |
| Rows in the generated route table at the time of reading (`docs/SECURITY.md`, server mode; `api_route` expands to several methods, loops add 3) | **527** |
| Test files (`tests/*/test_*.py`) / test functions | **165 / 1,489** |
| — `tests/unit` (in-process, import Python) | 73 files / 918 tests |
| — `tests/integration` | 45 files / 296 tests |
| — `tests/security` | 14 files / 192 tests |
| — `tests/ui` (Playwright, all through `tests/harness.py`) | 32 files / 81 tests |
| SQLite tables (core `db.py` 11 incl. `agents`, `kv`; auth 7; features ~75) | see table |

The brief named 108 modules / 55,600 lines; the tree has grown since (appupdate, protect, threed, audio, and — while this map was made — `license.py`, `features/license.py`, `tools/dev_license.py`). The route-table row count (527) predates the licence routes; re-run `tools/route_table.py`.

## Third-party Python packages and their C++ replacement

| Python package | Imported by (modules) | C++ replacement | Kind |
| --- | --- | --- | --- |
| `fastapi`, `starlette` | 37 modules (every route file) | `astrala::http` router + middleware; FastAPI error/validation shapes reproduced in `app` (ARCHITECTURE §Errors) | foundation + hand-written |
| `uvicorn` | `server.py`, `engines.py`, `lanserve.py`, `redact.py` | `astrala::http` server; TLS listener see ARCHITECTURE §TLS | foundation |
| `httpx` | 15 (providers, hub, actions, oidc, netguard, engines, media, imagegen, crawler, rerank, appupdate, browser_tool, cli) | `astrala::netclient` (libcurl), SSRF guard = `netguard.py` port | foundation |
| `cryptography` | `vault.py` (AES-256-GCM), `dataops.py` (scrypt + AES-GCM), `appupdate.py` + `tools/sign_update_feed.py` (Ed25519) | `astrala::crypto` | foundation |
| `jwt` (PyJWT) | `auth/oidc.py` | `astrala::crypto` JWT (RS256/ES256 verify via Security.framework) | foundation |
| `jinja2` | `web.py` (7 page templates), `modelsx.py` (sandboxed chat-template preview) | pages: hand-written template subset in WP-03 `textlib` (the 7 templates use only `extends/block/include/if/else/for`, `{{ x }}`, `or`, filters `urlencode`, `tojson`); chat-template preview: Python helper `template` (full Jinja semantics needed) | hand-written + helper |
| `numpy` | `embeddings.py`, `knowledge.py`, `knowledgex.py` (vectors, IVF), `media.py`, `features/media.py`, `audiogen.py` (wav), `modelsafety.py`, workers | Accelerate (`cblas_sgemm`, vDSP) + plain loops; workers stay Python | system library |
| `safetensors` | `embeddings.py` | hand-written reader (u64 header length, JSON header, little-endian tensors; F32/F16/BF16 → float) | hand-written |
| `tokenizers` | `embeddings.py` | hand-written BERT WordPiece from `tokenizer.json` (BertNormalizer, BertPreTokenizer, WordPiece, `[CLS] … [SEP]` template, truncation) — the built-in encoder refuses non-BERT models already | hand-written |
| `huggingface_hub` | `hub.py` (scan_cache_dir, hf_hub_download + resumable patch), `providers/mlx.py`, `audiogen.py`, `threed.py` (snapshot / single-file downloads) | `hfhub` module in WP-05 on `netclient`: cache layout `models--o--n/{blobs,snapshots/<rev>,refs/main}`, `GET /api/models/<repo>[/revision/<rev>]`, `GET /api/models?search=`, `/<repo>/resolve/<rev>/<file>` with Range resume and redirect to the CDN/Xet bridge, `.incomplete` blobs, symlinks snapshot→blob, `HF_HOME`/`HF_HUB_CACHE`, token header | hand-written |
| `pypdf` | `extract.py`, `knowledge.py` | `astrala::docs` PDF text (PDFKit) | foundation |
| `regex` | `guardrails.py`, `studio.py` (user patterns with a deadline) | WP-03 `textlib` linear-time regex (Pike VM, Python `re` syntax subset, no back-references / look-around — `studio.regex_problem` already refuses those) | hand-written |
| `yaml` | `actions.py` (OpenAPI documents) | hand-written YAML subset parser (block maps/lists, flow `{}`/`[]`, plain/quoted/block scalars, anchors refused) in WP-12 | hand-written |
| `mcp` | `mcp_manager.py`, `mcpx.py` | hand-written MCP client (JSON-RPC 2.0 over streamable HTTP, legacy SSE, stdio child) and server (`mcp_server.py`) in WP-11 | hand-written |
| `ddgs` | `tools.py` (`web_search`) | hand-written DuckDuckGo HTML endpoint search on `netclient` in WP-06 | hand-written |
| `playwright` | `browser_tool.py` | **stays in a Python helper** `browser` (see below) | helper |
| `PIL` | `icons.py` (agent icons), `threed.py` (preview), `tools/threed_worker.py` | `astrala::media` (ImageIO) for icons/threed previews; worker stays Python | foundation |
| `packaging` | `engines.py`, `tools/build_macapp.py` | hand-written version / specifier compare (PEP 440 subset: release, pre/post/dev, `==,>=,<=,<,>,!=,~=`) in WP-23 | hand-written |
| `mlx`, `mlx_lm`, `mlx_vlm`, `mlx_audio` | `providers/mlx.py`, `media.py`, `audiogen.py`, `tools/audiogen_worker.py` | **stay in Python helpers** | helper |
| `torch`, `hy3dgen`, `pymeshlab`, `scipy` | `tools/threed_worker.py` | **stay in Python helper** (`threed`) | helper |
| `protect_build` | `tools/build_macapp.py` | obsolete: the C++ binary replaces the protected Python build (WP-25 removes the step) | — |

Standard-library pieces with no one-line equivalent that the port must hand-write (all small): `email.utils`/`http.cookies`
parsing (cookies are in `http`), `difflib` unified diffs (checkpoints, devtools review) → `textlib`, `fnmatch`/`glob`
(file tools, permission rules) → `textlib`, `shlex` (permission rules, command parsing) → `textlib`, `zipfile` writing
(exports, backups: `docs` reads zip; writing with zlib is added in WP-20), `tarfile` (engines download: `.tar.gz` via
zlib, WP-23), `sqlite3` FTS (not used), `ipaddress` (in `netclient`), `csv` writer (analytics exports, WP-07),
`html.parser` (`docs`), `wave` (`media`), `secrets`/`hmac` (`crypto`), `zoneinfo` (cron schedules in runs/triggers:
`localtime_r` with `TZ`, WP-17), `uuid` (base ids), `statistics` (insights), `json` with `ensure_ascii=False` and
Python's float formatting (`Json::dump`; see ARCHITECTURE §JSON compatibility).

## What cannot be C++ and stays in Python helper processes

Rule: a helper exists only where the work needs a Python-only library. Every helper speaks the one protocol of the `proc`
foundation library (`cpp/include/astrala/proc/helper.hpp`, Python side `cpp/helpers/astrala_helper.py`, stdlib only);
`cpp/include/astrala/app/helper.hpp` only picks programs, interpreter and environment.
The C++ side never imports, evaluates or generates Python. Helpers are started with the helper Python (ARCHITECTURE
§Helper Python) with `-I -B` (isolated: no user site, no `PYTHON*` env, no `.pyc`), a scrubbed environment
(`modelsafety.harden_env`: `HF_HUB_OFFLINE=1`, no telemetry, no pickle), cwd = a private temp folder.

| Helper (program in `cpp/helpers/`) | Replaces (Python today) | Exact boundary: what moves behind the protocol | Stays in C++ |
| --- | --- | --- | --- |
| `mlx_chat.py` — long-lived, one model at a time | `astrala/providers/mlx.py` `Engine` (`_worker`, `_free`, `_download`→no, `_load_weights`, `_load`, `_context_from_config`, `render_prompt`, `_generate`) | methods `load {path, options:{astrala-mlx-backend, astrala-mlx-adapter, context}}` → `{context, vision, memory_bytes}`; `unload`; `generate {messages, tools, params, reasoning}` streaming events `text`/`reasoning`/`tool_call` (the helper runs `TagParser` in Python today; in the port the helper emits **raw text deltas** and the C++ `TagParser` (WP-04 `parser`) produces events, so tag parsing has one implementation); `render {messages, tools}` → prompt text (chat template through the tokenizer); `memory` → bytes; `cancel {id}` | `MLXProvider` (list_models from the library scan, status, context_size, supports_vision, request_features, scheduling, stats, stop strings) = `HelperProvider` in WP-25; model files are found/downloaded by C++ `hfhub` (the helper never downloads: `snapshot_download` calls move to C++) |
| `mlx_speech.py` — long-lived, ≤1 STT + ≤1 TTS model | `astrala/media.py` `Media._load_stt`, `_load_tts`, `transcribe.work`, `speech.work` (mlx_audio) | `stt.load {path}`, `stt.run {audio_path, language, prompt}` → `{text, segments, language}`; `tts.load {path}`, `tts.run {text, voice, speed, out_path}` → `{out_path, sample_rate}`; `unload {kind}` | resolve(), status, idle unload timer, `split_sentences`, file storage, format conversion (AudioToolbox via `media`), WAV writing, `/v1/audio/*` routes |
| `audiogen` (= `tools/audiogen_worker.py`, moved to `cpp/helpers/audiogen_worker.py`) — **one job per process** (memory returned on exit) | worker unchanged in substance | job JSON as the `run` request; events `phase`, `progress`, `done {outputs, sample_rate, seconds, peak_memory_gb}`, `error` become protocol events | everything in `astrala/audiogen.py` (catalogue, voices, queue, ledger, files) |
| `threed` (= `tools/threed_worker.py` → `cpp/helpers/threed_worker.py`) — one job per process, its own venv (`ASTRALA_THREED_PYTHON`) | worker unchanged in substance | same as audiogen (image path in, `.glb` + preview path out) | everything in `astrala/threed.py` except the venv bootstrap command (C++ runs `python -m venv`/`pip` as argv) |
| `mlx_convert.py` — one job | `convert.Converter._run` argv `python -m mlx_lm convert --hf-path … --mlx-path … [-q --q-bits --q-group-size]` | the helper wraps `mlx_lm.convert` and reports `progress`/`log` lines as events; the hf token is passed in the request, never on argv | validation, estimate, output_dir, job state, cancel (kill process group), `refs/main` writing, the watcher that sums the output size |
| `custom_tool.py` — one call per process | `astrala/tool_runner.py` + `customtools.run_tool` spawn | `run {code, args}` → `{ok, result | error, traceback}`; stdout captured as a side file; timeout and kill by C++ | `customtools.validate`, `schema_for`, `result_text`, approvals |
| `interpreter.py` — one job per process, inside `sandbox-exec` | `astrala/interpreter.py` child (`python -I` under a Seatbelt profile) | the Python child itself (user code needs a Python interpreter by nature) | profile generation, rlimits, watchdog, folder caps, output caps: all C++ (WP-16) |
| `template.py` — one render per process (killable) | `modelsx._render_child` / `render_template` (Jinja `ImmutableSandboxedEnvironment` with size bounds) | `render {template, messages, add_generation_prompt, extra}` → `{text}`; same bounds; C++ kills after `RENDER_SECONDS` | everything else in modelsx |
| `browser.py` — long-lived, one Chromium | `astrala/browser_tool.py` `render()` and `available()` (Playwright) | `render {url, guarded, timeout, screenshot}` → `{title, text, links, screenshot_path}`; every request the page makes is sent back to C++ as a `route` event and answered `allow`/`refuse` (so the SSRF decision is C++ `netguard`, as `on_route` is in Python today) | `check_url`, `local_refusal`, `url_refusal`, sandbox status |

Not helpers, decided:
- **Embeddings** (`astrala/embeddings.py`): **C++**, not a helper and not llama.cpp. The built-in encoder accepts
  only `model_type == "bert"`; it is ~200 lines of numpy (embedding lookup, N× (attention, GELU-erf FFN, LayerNorm),
  mean or CLS pooling, L2 norm) and becomes `cblas_sgemm` + loops in C++ with the hand-written safetensors reader and
  WordPiece tokenizer (WP-08). It must stay this exact computation because existing knowledge bases store float32
  vectors from it in `kb_chunks.emb` / `kbx_chunks`: a different engine (llama.cpp `--embedding` with a GGUF
  conversion) gives different vectors and would silently degrade retrieval on every existing data folder. Acceptance:
  cosine ≥ 0.9999 against vectors produced by the Python encoder for a fixed sentence set (generated once by the
  builder with the Python app, stored as a test fixture). Provider embeddings (`/v1/embeddings` of Ollama, LM Studio,
  llama.cpp) stay as they are (C++ `netclient`).
- **Tokenizers for MLX models / chat templates**: inside the `mlx_chat` helper (transformers tokenizer). llama.cpp
  applies GGUF templates itself. No C++ Jinja.
- **Document parsing** (`extract.py`, `knowledge.py`: DOCX/XLSX/PPTX/PDF/HTML/CSV): `astrala::docs` (zip + libxml2 +
  PDFKit). No helper.
- **Hugging Face Hub**: C++ (`hfhub` in WP-05). What it takes: (1) cache scan = walk `HF_HUB_CACHE/models--*/snapshots/*`
  resolving symlinks into `blobs/`, sizes from blobs, revisions from `refs/*` (replaces `scan_cache_dir`); (2)
  repo info/search = `GET https://huggingface.co/api/models/{repo}?blobs=true` / `/api/models?search=…&limit=…&full=true`
  (JSON); (3) file download = `GET /{repo}/resolve/{revision}/{path}` with `Authorization: Bearer <hf_token>`, follow
  redirects (CDN or Xet bridge; the bridge serves the whole file over HTTP, no Xet client is needed), write
  `blobs/<etag>.incomplete`, resume with `Range`, verify size (and sha256 for LFS files: `X-Linked-Etag`), rename to
  `blobs/<etag>`, symlink `snapshots/<commit>/<path>` (relative), write `refs/main`; (4) file lock per blob
  (`blobs/<etag>.lock`, `flock`) so the Python app and the C++ app can share one cache. Pinned revisions
  (`modelsafety.py`: commit hashes) are honoured by asking for `/resolve/<commit>/`.
- **`tools/sign_update_feed.py`** (maintainer tool, Ed25519 signing with `cryptography`) stays a Python **build tool**,
  not part of the product. `tools/protect_build.py` is retired with the C++ binary. `tools/route_table.py` stays Python
  and reads the route list from `astrala-server --routes` (WP-26). `tools/astrala_cli.py` and
  `tools/astrala_mcp_stdio.py` are HTTP clients the user runs; they stay Python scripts (they use only `httpx`) unless
  the lead wants C++ clients (open decision).
- `astrala/modelsafety.py` is used on both sides today: its checks (safetensors/GGUF only, no pickle, no `*.py` in model
  folders, pinned revisions) are ported to C++ (WP-05); the stdlib-only part the workers call before loading
  weights is reached through `astrala_helper.py`'s `model_guard` option (proc builder) — WP-25 checks it covers
  `modelsafety.harden_env` and the folder checks.

## Module table

`WP` = the work package in `cpp/docs/WORK_PACKAGES.md` that ports it; `server.py`, `db.py` and `auth/routes.py` are
split by section (the section names follow the `# ------` markers in `server.py`). Test files are listed when they
import the module or call one of its routes (the core routes `/api/chat`, `/api/models`… are hit by almost every HTTP
test, so core rows list many). "Files on disk" lists `paths.*` constants and literal file names the module uses.

| Module | Lines | Responsibility (module docstring, first line) | Third-party imports → C++ replacement | SQLite tables created | Files on disk (paths.* / named files) | Routes (decorators): count and prefixes | Tests that specify it (by import or by route hit) | WP |
| --- | ---: | --- | --- | --- | --- | --- | --- | --- |
| `server.py` | 1933 | Astrala: local models, charted by starlight. Web UI, agent harness and OpenAI-compatible server | fastapi → `http` (hand-written router/middleware) + `app` (error shapes, validation bodies); uvicorn → `http` server (TLS: see ARCHITECTURE §TLS) | - | models, presets_path | 79: `/api/models` 8, `/api/hub` 8, `/api/agents` 8, `/api/kb` 7, `/api/chats` 5, `/api/mcp` 5 … | integration/test_actions_server, integration/test_api, integration/test_apicompat, integration/test_appx_server, integration/test_audiogen_server, integration/test_audioin_real, integration/test_audioin_server (+54) | 01 (setup,security,UI+status,settings,publish-hook,features,main); 04 (models,providers); 05 (presets,hub); 06 (chat-stream,tools,subagents,studio,topics,checkpoints,files); 07 (chats,sessions,analytics,export,clear); 08 (kb,embeddings); 10 (v1); 11 (mcp) |
| `astrala/__init__.py` | 5 | Astrala: local models, charted by starlight. | - | - | - | 0 | - | 01 |
| `astrala/access.py` | 161 | Who may call what. One table for every route, checked in the server's middleware before a | - | - | - | 0 | integration/test_isolation, security/test_findings, security/test_round5_exec, security/test_route_policy, security/test_selftools_policy, unit/test_access_policy, unit/test_codeenv (+1) | 01 |
| `astrala/actions.py` | 1005 | Connectors for agents: connections (base URL + auth by vault reference), HTTP actions, OpenAPI import. | httpx → `netclient` (libcurl); yaml → hand-written YAML 1.2 subset (WP-12) | act_actions, act_connections | - | 0 | security/test_round5_exec, security/test_round5_supply, unit/test_actions | 12 |
| `astrala/agent.py` | 1354 | The agent loop: generate, run requested tools, feed results back, repeat. | - | - | - | 0 | security/test_findings, security/test_round5_exec, security/test_selftools_policy, unit/test_audioin, unit/test_chatcore_agent, unit/test_flows_runtime, unit/test_rules_agent (+4) | 06 |
| `astrala/analytics.py` | 359 | Aggregations for the Analytics page and exports of sessions and metrics. | - | - | - | 0 | security/test_round5_web, unit/test_analytics_scope | 07 |
| `astrala/api_anthropic.py` | 302 | Anthropic Messages API <-> Astrala's internal chat format (pure functions, no server state). | - | - | - | 0 | unit/test_apicompat | 10 |
| `astrala/api_ollama.py` | 189 | Ollama API (/api/chat, /api/generate, ...) <-> Astrala's internal chat format (pure functions). | - | - | - | 0 | unit/test_apicompat | 10 |
| `astrala/api_responses.py` | 220 | OpenAI Responses API (POST /v1/responses): text and function tools, non-streaming and streaming. | fastapi → `http` (hand-written router/middleware) + `app` (error shapes, validation bodies) | - | - | 1: `/v1/responses` 1 | integration/test_apicompat, security/test_round5_web, unit/test_apicompat | 10 |
| `astrala/appupdate.py` | 474 | One update check for Astrala itself (Settings → Updates). | cryptography → `crypto` (CommonCrypto / Security.framework / hand-written Ed25519); httpx → `netclient` (libcurl) | - | astrala.toml, update_feed.json | 0 | integration/test_appupdate_server, security/test_appupdate, unit/test_appupdate | 25 |
| `astrala/audiogen.py` | 960 | Audio generation: speech with several MLX Audio models, custom (cloned) voices, music and songs. | huggingface_hub → `hfhub` in WP-05 on `netclient` (cache layout + REST API); mlx_audio → stays in Python helper; numpy → hand-written + Accelerate (vDSP/BLAS) | audiogen_items, audiogen_voices | config.json, data, model.safetensors.index.json | 0 | integration/test_audiogen_real, unit/test_audiogen | 22 |
| `astrala/audioin.py` | 400 | Audio as input to a chat: voice messages and attached audio files. | fastapi → `http` (hand-written router/middleware) + `app` (error shapes, validation bodies) | audioin_clips, audioin_ledger | - | 0 | integration/test_media_cleanup, unit/test_audioin | 22 |
| `astrala/bench.py` | 132 | One-click model benchmark (package `modelsx`). | - | mx_bench | - | 0 | unit/test_bench | 19 |
| `astrala/browser_tool.py` | 322 | Headless browser tool: open a page, return its readable text and a screenshot (for vision models). | httpx → `netclient` (libcurl); playwright → stays in Python helper `browser` | - | - | 0 | security/test_round5_exec, unit/test_mcpx_browser | 16 |
| `astrala/config.py` | 772 | Deployment configuration (astrala.toml). | - | - | astrala.toml | 0 | security/test_auth, security/test_findings, unit/test_access_policy, unit/test_auth_routes, unit/test_config, unit/test_deploy_artifacts, unit/test_security_headers | 01 |
| `astrala/convert.py` | 202 | Hugging Face → MLX conversion / quantization (package `modelsx`). | - | - | models | 0 | security/test_round5_supply, unit/test_modelsx_convert | 19 |
| `astrala/crawler.py` | 335 | Website crawler for knowledge bases. | httpx → `netclient` (libcurl) | - | - | 0 | security/test_round5_web, unit/test_crawler | 08 |
| `astrala/customtools.py` | 149 | Custom tools written in the Agent Studio: a Python function plus a JSON schema. | - | - | runtime, workspace | 0 | - | 06 |
| `astrala/datamigrate.py` | 119 | Upgrade an Orrery 2.x data folder to Astrala 3, in place. | - | - | astrala.db, config.json, data, models.ini, orrery.db | 0 | unit/test_migration | 18 |
| `astrala/dataops.py` | 1422 | Backup, restore and per-user export of an Astrala data folder. No web code here (that is | cryptography → `crypto` (CommonCrypto / Security.framework / hand-written Ed25519) | - | account.json, appx.lock, astrala.db, astrala.toml, config.json, data, llama-runtime.json, manifest.json | 0 | integration/test_media_cleanup, security/test_round5_supply, unit/test_audioin, unit/test_dataops | 20 |
| `astrala/db.py` | 543 | SQLite storage: sessions (transcripts), per-reply metrics, tool events, approvals, | - | agents, approvals, checkpoints, downloads, kb_chunks, kb_sources, kv, replies, sessions, tool_events | agents, chats_legacy, db_path, uploads | 0 | integration/test_media_cleanup, security/test_round5_authz, security/test_round5_exec, security/test_round5_supply, unit/test_actions, unit/test_analytics_scope, unit/test_audiogen (+27) | 01 (schema,migrations,kv,purge); 07 (sessions) |
| `astrala/devtools.py` | 675 | The coding workbench engine: working directories, the path guard, the file tree and viewer, the byte-exact hun | - | devtools_review, devtools_roots | Cargo.toml, data, pyproject.toml, pytest.ini, yarn.lock | 0 | security/test_round5_exec, unit/test_devtools, unit/test_devtools_routes | 16 |
| `astrala/embeddings.py` | 212 | Text embeddings for knowledge bases. | numpy → hand-written + Accelerate (vDSP/BLAS); safetensors → hand-written reader (8-byte header + JSON + mmap); tokenizers → hand-written WordPiece (BERT tokenizer.json only) | - | config.json, sentence_bert_config.json, tokenizer.json | 0 | - | 08 |
| `astrala/engines.py` | 1165 | Engines and open source: what helps Astrala run models, which version is installed, which versions exist, | httpx → `netclient` (libcurl); packaging → hand-written version compare (PEP 440 subset); uvicorn → `http` server (TLS: see ARCHITECTURE §TLS) | - | llama-runtime.json, models, runtime | 0 | security/test_round5_supply, unit/test_bundled_app, unit/test_engines | 23 |
| `astrala/extract.py` | 714 | Text out of an attached file, for the chat composer (nothing is stored). | pypdf → `docs` (PDFKit) | - | runtime | 0 | unit/test_chatx, unit/test_knowledgex | 07 |
| `astrala/flows.py` | 1490 | Topic flows: Copilot-Studio-style conversation graphs stored with a studio agent (`agent["flows"]`). | - | flow_state | - | 0 | security/test_round5_exec, unit/test_flows_model, unit/test_flows_runtime | 13 |
| `astrala/gitops.py` | 665 | Git for the coding workbench: a small, hardened wrapper around the `git` command line. | - | - | - | 0 | security/test_round5_exec, unit/test_gitops | 16 |
| `astrala/gpu_jobs.py` | 51 | One heavy generation at a time. | - | - | - | 0 | unit/test_audiogen, unit/test_gpu_jobs, unit/test_imagegen, unit/test_threed, unit/test_videogen | 04 |
| `astrala/guardian.py` | 66 | Stops a child process when the server that started it dies. | - | - | - | 0 | - | 01 |
| `astrala/guardrails.py` | 632 | Per-agent guardrails: pure checks, no I/O (the feature module astrala/features/studiotest.py enforces them). | regex → `textlib` linear-time regex (WP-02) | - | - | 0 | security/test_round5_authz, unit/test_guardrails, unit/test_studiotest | 14 |
| `astrala/hub.py` | 826 | Model library: what is on disk, Hugging Face search, and downloads with progress. | httpx → `netclient` (libcurl); huggingface_hub → `hfhub` in WP-05 on `netclient` (cache layout + REST API) | - | config.json, config_sentence_transformers.json, model_index.json, models, modules.json, preprocessor_config.json, sentence_bert_config.json, special_tokens_map.json | 0 | unit/test_audiogen, unit/test_imagegen, unit/test_media, unit/test_parser, unit/test_threed, unit/test_videogen | 05 |
| `astrala/icons.py` | 293 | Custom agent icons: uploaded images are never stored or served as they arrived. | PIL → `media` (ImageIO); threed worker: stays Python | - | icons | 0 | - | 09 |
| `astrala/imagegen.py` | 1287 | Image generation: one API over a local engine (stable-diffusion.cpp, run as a child process per job) and the | httpx → `netclient` (libcurl) | imagegen_images | data, model_index.json, rerank.log | 0 | integration/test_videogen_server, security/test_round5_supply, ui/test_ui_create_video, unit/test_audiogen, unit/test_imagegen, unit/test_threed, unit/test_videogen | 21 |
| `astrala/insights.py` | 773 | Deeper analytics for the Analytics page ("insights"): latency breakdown, usage heatmap, memory timeline, | - | insight_alert_state, insight_alerts, insight_memory, insight_model_events | - | 0 | unit/test_insights | 17 |
| `astrala/interpreter.py` | 388 | Code interpreter: run Python the model wrote (data analysis) in an isolated child process. | - | - | astrala.toml, data | 0 | security/test_round5_exec, unit/test_interpreter | 16 |
| `astrala/knowledge.py` | 736 | Knowledge bases for studio agents: sources -> chunks -> retrieval with citations. | numpy → hand-written + Accelerate (vDSP/BLAS); pypdf → `docs` (PDFKit) | - | kb_files | 0 | security/test_findings, unit/test_crawler, unit/test_knowledge, unit/test_knowledgex | 08 |
| `astrala/knowledgex.py` | 424 | Knowledge-base upgrades (package knowledgex): per-chunk metadata and citations, chunk edits, metadata filters, | numpy → hand-written + Accelerate (vDSP/BLAS) | kbx_chunks, kbx_docs, kbx_edits, kbx_pages, kbx_sources, kbx_temp, kbx_testsets | - | 0 | unit/test_knowledgex | 08 |
| `astrala/lanserve.py` | 423 | Serve published agents on the local network: a second listener that exposes ONLY the published-agent surface. | uvicorn → `http` server (TLS: see ARCHITECTURE §TLS) | - | - | 0 | integration/test_lanserve, unit/test_lanserve, unit/test_lanserve_app | 09 |
| `astrala/license.py` | 533 | Licence verification (format version 1). Pure logic: no FastAPI, no database, no clock of its own. | cryptography → `crypto` (CommonCrypto / Security.framework / hand-written Ed25519) | - | license_keys.json | 0 | - | F |
| `astrala/mcp_manager.py` | 220 | Remote MCP servers, added by URL. Tries Streamable HTTP first, then legacy SSE. | mcp → hand-written MCP JSON-RPC client/server (WP-11) on `netclient`/`proc`/`http` | - | - | 0 | - | 11 |
| `astrala/mcp_server.py` | 407 | Astrala as an MCP server: other MCP clients (Claude Desktop / Code, Cursor, VS Code) use a few Astrala capabil | fastapi → `http` (hand-written router/middleware) + `app` (error shapes, validation bodies) | mcpx_audit, mcpx_serve | - | 0 | - | 11 |
| `astrala/mcpx.py` | 624 | More MCP: local (stdio) servers, resources and prompts, untrusted-description handling, tool pinning. | mcp → hand-written MCP JSON-RPC client/server (WP-11) on `netclient`/`proc`/`http` | mcpx_pins | logs, runtime | 0 | unit/test_mcpx | 11 |
| `astrala/media.py` | 439 | Speech-to-text, text-to-speech and image generation engines. | httpx → `netclient` (libcurl); mlx → stays in Python helper; mlx_audio → stays in Python helper; numpy → hand-written + Accelerate (vDSP/BLAS) | - | data | 0 | integration/test_media_cleanup, unit/test_audiogen, unit/test_audioin, unit/test_imagegen, unit/test_media, unit/test_threed, unit/test_videogen | 10 |
| `astrala/migrate.py` | 152 | One-time import of the Llama app's models and settings into Astrala's own presets. | - | - | lora, models.ini, models.user.ini, presets_path | 0 | - | 18 |
| `astrala/modelinfo.py` | 876 | Model introspection and capability detection. | - | - | chat_template.json, config.json, generation_config.json, preprocessor_config.json, processor_config.json, tokenizer_config.json | 0 | unit/test_modelinfo, unit/test_modelsx | 04 |
| `astrala/modelmeta.py` | 169 | What each model can do and how much context it supports, from the best source available: | - | - | modelinfo.json, runtime | 0 | - | 04 |
| `astrala/modelsafety.py` | 305 | Model files are data, never code. | numpy → hand-written + Accelerate (vDSP/BLAS) | - | config.json, generation_config.json, model_index.json, preprocessor_config.json, processor_config.json, tokenizer_config.json, video_preprocessor_config.json | 0 | security/test_model_safety, unit/test_videogen | 05 |
| `astrala/modelsx.py` | 718 | Model tools and memory management (package `modelsx`): pure logic, no routes. | jinja2 → `textlib` template subset (pages); chat-template preview: Python helper `template` | - | - | 0 | security/test_round5_supply, unit/test_modelsx | 19 |
| `astrala/netguard.py` | 522 | SSRF protection for outbound fetches made on behalf of non-admin users. | httpx → `netclient` (libcurl) | - | - | 0 | integration/test_isolation, security/test_appupdate, security/test_findings, security/test_round5_exec, security/test_round5_web, unit/test_actions, unit/test_crawler (+3) | F |
| `astrala/parser.py` | 146 | Streaming parser that splits model output into reasoning, text and tool calls. | - | - | - | 0 | unit/test_chatcore_providers | 04 |
| `astrala/paths.py` | 46 | Where things live. Everything Astrala writes stays under the project folder | - | - | astrala.db, config.json, models.ini, orrery.db | 0 | integration/test_audiogen_real, security/test_findings, security/test_round5_exec, unit/test_audioin, unit/test_chatcore, unit/test_codeenv, unit/test_devtools (+5) | 01 |
| `astrala/presets.py` | 454 | Per-model startup settings, kept in data/models.ini. | - | - | llama-options.json, presets_path, runtime | 0 | unit/test_presets | 05 |
| `astrala/publish.py` | 1701 | Published agents: versions, web keys (channels), the public API, the hosted page and the widget. | fastapi → `http` (hand-written router/middleware) + `app` (error shapes, validation bodies) | agent_icons, agent_publish, agent_versions, feedback, web_key_usage, web_keys | - | 24: `/api/publish` 16, `/api/pub` 5, `/a` 1, `/embed` 1, `/icons` 1 | integration/test_flows_server, integration/test_lanserve, integration/test_publish, integration/test_publish_smoke, integration/test_selftools_server, integration/test_studiotest_server, security/test_pentest (+10) | 09 |
| `astrala/redact.py` | 165 | Mask secrets in text before it leaves the process (exports, backup log copies, log lines). | uvicorn → `http` server (TLS: see ARCHITECTURE §TLS) | - | - | 0 | security/test_pentest, security/test_round5_authz, unit/test_redact | 20 |
| `astrala/rerank.py` | 155 | Second-stage reranking for knowledge-base retrieval. | httpx → `netclient` (libcurl) | - | - | 0 | unit/test_knowledgex | 08 |
| `astrala/rules.py` | 351 | Permission rules: the pure engine (no I/O except path resolution) plus the tiny SQL helpers the agent and the | - | audit_log, permission_rules | - | 0 | security/test_findings, security/test_round5_exec, security/test_round5_lead, unit/test_devtools_routes, unit/test_rules_agent, unit/test_rules_engine | 14 |
| `astrala/runs.py` | 791 | Background runs, batches and schedules. | - | runs_batches, runs_events, runs_runs, runs_schedules | - | 0 | unit/test_runs, unit/test_runs_schedule | 17 |
| `astrala/security.py` | 356 | HTTP-level security helpers: response headers, CSP, proxy-aware client address, | - | - | - | 0 | security/test_findings, unit/test_security_headers | 01 |
| `astrala/selfcheck.py` | 189 | Startup security self-check. | - | - | astrala.db, config.json, data, models.ini | 0 | security/test_auth, security/test_findings | 01 |
| `astrala/tlsredirect.py` | 152 | Redirect-only plain-HTTP listener for `server.http_redirect_port`; `TLS12_CIPHERS`. | asyncio → own accept loop on plain sockets (ARCHITECTURE §4.7.3) | - | - | 0 (listener answers 308 only) | unit/test_tlsredirect, integration/test_tls | 01 |
| `astrala/selftools.py` | 1841 | Management tools: agents (and MCP clients) set up and run Astrala through one catalogue of `astrala_*` tools. | fastapi → `http` (hand-written router/middleware) + `app` (error shapes, validation bodies); starlette → `http` | selftools_audit, selftools_prefs | - | 0 | security/test_selftools_policy, unit/test_selftools | 24 |
| `astrala/sharehtml.py` | 308 | A chat as one standalone HTML file: inline CSS, no scripts, no external requests. | - | - | - | 0 | unit/test_chatx | 07 |
| `astrala/store.py` | 235 | Settings and configuration (data/config.json). Sessions and metrics live in SQLite (db.py). | - | - | config_path | 0 | security/test_appupdate, unit/test_store_uploads | 01 |
| `astrala/studio.py` | 387 | Agent Studio: purpose-built agents stored as JSON files in data/agents. | regex → `textlib` linear-time regex (WP-02) | - | - | 0 | security/test_findings, unit/test_migration, unit/test_studiotest, unit/test_topics | 06 |
| `astrala/studiotest.py` | 708 | Agent testing (Copilot Studio parity): step traces of a run, test suites with evaluators, templates, solutions | - | - | - | 0 | security/test_round5_authz, unit/test_studiotest | 14 |
| `astrala/sysinfo.py` | 72 | Memory numbers for the status area: system RAM and per-process footprint (macOS). | - | - | - | 0 | - | 01 |
| `astrala/terminal.py` | 190 | The workbench command runner: not a TTY. One command at a time per request, as an argument list (`shlex.split` | - | - | - | 0 | security/test_round5_exec, unit/test_devtools | 15 |
| `astrala/threed.py` | 754 | Local 3D model generation (image -> mesh), the `threed` package. | PIL → `media` (ImageIO); threed worker: stays Python; fastapi → `http` (hand-written router/middleware) + `app` (error shapes, validation bodies); huggingface_hub → `hfhub` in WP-05 on `netclient` (cache layout + REST API) | threed_ledger, threed_models | installed.json | 0 | integration/test_threed_real, unit/test_selftools, unit/test_threed | 22 |
| `astrala/tool_runner.py` | 38 | Runs one custom tool in its own process. Started by customtools.py as: | - | - | - | 0 | - | 06 |
| `astrala/tools.py` | 820 | Built-in tools the model can call: files, terminal, search, web. | ddgs → hand-written DuckDuckGo HTML search on `netclient` (WP-06) | - | data | 0 | integration/test_isolation, security/test_findings, security/test_round5_exec, security/test_round5_lead, security/test_round5_web, unit/test_devtools, unit/test_devtools_routes | 06 |
| `astrala/triggers.py` | 361 | Triggers: run an agent with a prompt on a schedule, on an inbound webhook, or when files change in a folder. | - | above, act_runs, act_triggers | - | 0 | security/test_round5_exec, unit/test_actions_triggers | 13 |
| `astrala/usage.py` | 102 | The usage ledger: what each account has used, kept where the account cannot delete it. | - | usage_ledger | - | 0 | security/test_round5_supply, unit/test_selftools | 04 |
| `astrala/vault.py` | 350 | Secrets vault: named secrets per account and (admin) per deployment, encrypted at rest. | cryptography → `crypto` (CommonCrypto / Security.framework / hand-written Ed25519) | act_audit, act_secrets | - | 0 | security/test_round5_exec, security/test_round5_supply, unit/test_actions, unit/test_vault | 12 |
| `astrala/videogen.py` | 936 | Video generation: short clips from a prompt (text-to-video) or from a first frame (image-to-video) with the lo | - | videogen_usage, videogen_videos | model_index.json | 0 | integration/test_videogen_real, unit/test_selftools, unit/test_videogen | 21 |
| `astrala/web.py` | 87 | Server-rendered pages (login, invitation, errors): Jinja2 with autoescape on for | fastapi → `http` (hand-written router/middleware) + `app` (error shapes, validation bodies); jinja2 → `textlib` template subset (pages); chat-template preview: Python helper `template` | - | - | 0 | unit/test_security_headers | 01 |
| `astrala/workspace.py` | 952 | Workspace conveniences (the Claude Code / Cursor ones): projects, persistent memory, skills, custom slash | - | ws_commands, ws_memory, ws_project_chats, ws_projects, ws_skills | - | 0 | security/test_round5_exec, unit/test_workspace, unit/test_workspace_agent | 15 |
| `astrala/features/__init__.py` | 93 | Optional feature modules. Each one is a file in this package and is wired in by the server at import: | - | IF | - | 0 | - | 01 |
| `astrala/features/actions.py` | 985 | Connectors for agents: secrets vault, connections, HTTP actions (+ OpenAPI import), agent-to-agent handoff and | fastapi → `http` (hand-written router/middleware) + `app` (error shapes, validation bodies) | act_handoffs | data, vault.key | 20: `/api/actions` 19, `/api/pub` 1 | integration/test_actions_server, integration/test_protect_bundle, security/test_pentest, security/test_round5_exec, security/test_round5_web | 12 |
| `astrala/features/apicompat.py` | 756 | Other tools can point at Astrala: Anthropic-compatible /v1/messages, an Ollama-compatible API under /ollama, | fastapi → `http` (hand-written router/middleware) + `app` (error shapes, validation bodies) | api_requests | - | 20: `/ollama/api` 8, `/api/apikeys` 6, `/v1/messages` 2, `/ollama` 2, `/api/apilog` 2 | integration/test_apicompat, integration/test_cli_runner, integration/test_lanserve, integration/test_mcpx_server, integration/test_protect_bundle, integration/test_selftools_server, security/test_pentest (+7) | 10 |
| `astrala/features/appupdate.py` | 118 | Settings → Updates: one update check for Astrala itself (logic and safety rules: astrala/appupdate.py). | fastapi → `http` (hand-written router/middleware) + `app` (error shapes, validation bodies) | - | - | 5: `/api/appupdate` 5 | integration/test_appupdate_server, integration/test_protect_bundle, security/test_appupdate, ui/test_ui_appupdate | 25 |
| `astrala/features/appx.py` | 661 | App shell extras (package `appx`): per-user appearance and navigation preferences, the navigation probe | fastapi → `http` (hand-written router/middleware) + `app` (error shapes, validation bodies) | appx_prefs | Astrala.log, appx.lock | 14: `/api/appx` 12, `/sw.js` 1, `/lock` 1 | integration/test_appx_server, security/test_round5_web, unit/test_appx | 23 |
| `astrala/features/audiogen.py` | 259 | Audio generation API for the Create page's Audio tab: speech (several MLX Audio models), custom voices | fastapi → `http` (hand-written router/middleware) + `app` (error shapes, validation bodies) | - | - | 15: `/api/audiogen` 15 | integration/test_audiogen_real, integration/test_audiogen_server, integration/test_protect_bundle, integration/test_selftools_server, unit/test_audiogen, unit/test_selftools | 22 |
| `astrala/features/audioin.py` | 141 | Audio input for chats: upload / voice-message clips, their transcripts, playback. Logic in astrala/audioin.py. | fastapi → `http` (hand-written router/middleware) + `app` (error shapes, validation bodies) | - | - | 5: `/api/audioin` 5 | integration/test_audioin_real, integration/test_audioin_server, integration/test_protect_bundle | 22 |
| `astrala/features/chatcore.py` | 98 | Chat organisation and retention: the sidebar list (pinned / archived / folders / tags), metadata updates that  | fastapi → `http` (hand-written router/middleware) + `app` (error shapes, validation bodies) | - | - | 4: `/api/chatlist` 2, `/api/chats` 1, `/api/retention` 1 | integration/test_chatcore, integration/test_cli_runner, integration/test_protect_bundle, ui/test_ui_chat, ui/test_ui_code, unit/test_chatcore | 07 |
| `astrala/features/chatx.py` | 413 | Chat satellites: attachment text extraction, a chat shared as one HTML file, the prompt library, | fastapi → `http` (hand-written router/middleware) + `app` (error shapes, validation bodies) | compare_runs, prompts | prompts.json, uploads | 15: `/api/prompts` 6, `/api/compare` 5, `/api/attachments` 1, `/api/chats` 1, `/canvas/frame` 1, `/canvas/katex.css` 1 | integration/test_chatx, integration/test_protect_bundle, security/test_route_policy, ui/test_ui_chatx, unit/test_chatx | 07 |
| `astrala/features/codeenv.py` | 312 | The Code page's environment bar (#/code): choosing the folder a coding task works in. | fastapi → `http` (hand-written router/middleware) + `app` (error shapes, validation bodies) | - | Cargo.toml, composer.json, data, deno.json, pyproject.toml | 6: `/api/codeenv` 6 | integration/test_codeenv_server, integration/test_protect_bundle, unit/test_codeenv | 15 |
| `astrala/features/dataops.py` | 345 | Backup & restore, scheduled backups, per-user export and "delete my data". The archive logic is | fastapi → `http` (hand-written router/middleware) + `app` (error shapes, validation bodies); starlette → `http` | - | db_path | 12: `/api/dataops` 12 | integration/test_dataops, integration/test_protect_bundle, security/test_round5_supply, ui/test_ui_dataops | 20 |
| `astrala/features/devtools.py` | 399 | The coding workbench (#/workbench): file browser and viewer, Git panel, Review mode for agent runs, a command | fastapi → `http` (hand-written router/middleware) + `app` (error shapes, validation bodies) | - | - | 31: `/api/devtools` 31 | integration/test_devtools_server, integration/test_macapp_bundle, integration/test_protect_bundle, unit/test_devtools_routes | 16 |
| `astrala/features/engines.py` | 249 | Settings → About & open source: the read-only list of the components Astrala ships with (name, purpose, | fastapi → `http` (hand-written router/middleware) + `app` (error shapes, validation bodies) | engine_history | - | 12: `/api/engines` 12 | integration/test_appupdate_server, integration/test_engines_server, integration/test_macapp_bundle, integration/test_protect_bundle, ui/test_ui_engines, unit/test_engines | 23 |
| `astrala/features/flows.py` | 189 | Topic flows (astrala/flows.py) wired into the server: editor routes, the per-conversation state table, and the | fastapi → `http` (hand-written router/middleware) + `app` (error shapes, validation bodies) | - | - | 4: `/api/flows` 4 | integration/test_flows_server, integration/test_protect_bundle, security/test_round5_exec, ui/test_ui_flows, unit/test_flows_runtime | 13 |
| `astrala/features/imagegen.py` | 362 | Image generation: the Create page's API (jobs with progress, cancel, gallery), /v1/images/edits, | fastapi → `http` (hand-written router/middleware) + `app` (error shapes, validation bodies) | - | - | 12: `/api/imagegen` 10, `/v1/images` 1, `/v1/rerank` 1 | integration/test_imagegen_real, integration/test_imagegen_server, integration/test_protect_bundle, integration/test_threed_server, security/test_round5_supply, unit/test_audiogen, unit/test_imagegen (+4) | 21 |
| `astrala/features/insights.py` | 408 | Insights: the web layer for astrala/insights.py (latency breakdown, heatmap, memory timeline, context growth,  | fastapi → `http` (hand-written router/middleware) + `app` (error shapes, validation bodies) | - | data | 24: `/api/insights` 24 | integration/test_insights_server, integration/test_protect_bundle, security/test_pentest, ui/test_ui_insights | 17 |
| `astrala/features/knowledgex.py` | 524 | Knowledge+ (package knowledgex): reranking, query rewriting, filters and parent retrieval in the test panel; | fastapi → `http` (hand-written router/middleware) + `app` (error shapes, validation bodies); numpy → hand-written + Accelerate (vDSP/BLAS) | - | - | 15: `/api/kbx` 15 | integration/test_knowledgex_server, integration/test_protect_bundle, security/test_round5_authz, security/test_round5_web, ui/test_ui_knowledgex | 08 |
| `astrala/features/lanserve.py` | 202 | Settings → "Agents on your network": serve published agents (hosted page, widget, web-key API) on a second | fastapi → `http` (hand-written router/middleware) + `app` (error shapes, validation bodies) | - | - | 2: `/api/lanserve` 2 | integration/test_lanserve, integration/test_protect_bundle, security/test_round5_web, ui/test_ui_lanserve, unit/test_lanserve, unit/test_lanserve_app | 09 |
| `astrala/features/license.py` | 512 | Feature `license`: licence state, Settings → Licence, and enforcement (astrala/license.py has the format). | fastapi → `http` (hand-written router/middleware) + `app` (error shapes, validation bodies); starlette → `http` | - | data | 4: `/api/license` 4 | - | 23 |
| `astrala/features/mcpx.py` | 613 | Feature `mcpx`: local (stdio) MCP servers, MCP resources / prompts / pinning, Astrala as an MCP server (/v1/mc | fastapi → `http` (hand-written router/middleware) + `app` (error shapes, validation bodies) | mcpx_files | data, vault.key | 18: `/api/mcpx` 16, `/v1/mcp` 2 | integration/test_mcpx_server, integration/test_protect_bundle, integration/test_selftools_server, security/test_round5_authz, security/test_round5_exec, security/test_round5_web, ui/test_ui_mcpx | 11 |
| `astrala/features/media.py` | 309 | Voice and images: OpenAI-compatible /v1 endpoints for speech-to-text, text-to-speech, image generation and | fastapi → `http` (hand-written router/middleware) + `app` (error shapes, validation bodies); numpy → hand-written + Accelerate (vDSP/BLAS) | - | - | 6: `/api/media` 2, `/v1/audio` 2, `/v1/images` 1, `/v1/embeddings` 1 | integration/test_audiogen_server, integration/test_audioin_real, integration/test_imagegen_server, integration/test_media, integration/test_media_real, integration/test_memory_real, integration/test_protect_bundle (+7) | 10 |
| `astrala/features/modelsx.py` | 968 | Model tools and memory management (package `modelsx`). | fastapi → `http` (hand-written router/middleware) + `app` (error shapes, validation bodies) | mx_arena, mx_events, mx_loads, mx_notes | data, lora | 36: `/api/modelsx` 36 | integration/test_modelsx_server, integration/test_protect_bundle, security/test_pentest, security/test_round5_supply, unit/test_modelsx | 19 |
| `astrala/features/rules.py` | 118 | Permission rules and the audit log: routes, schema and retention. The engine is astrala/rules.py; enforcement  | fastapi → `http` (hand-written router/middleware) + `app` (error shapes, validation bodies) | - | - | 5: `/api/rules` 3, `/api/audit` 2 | integration/test_devtools_server, integration/test_protect_bundle, integration/test_rules, integration/test_workspace, security/test_pentest, ui/test_ui_rules | 14 |
| `astrala/features/runs.py` | 758 | Background runs, batches, schedules (see astrala/runs.py for the engine). | fastapi → `http` (hand-written router/middleware) + `app` (error shapes, validation bodies) | - | - | 21: `/api/runs` 21 | integration/test_cli_runner, integration/test_protect_bundle, integration/test_runs_server, security/test_round5_exec, ui/test_ui_runs | 17 |
| `astrala/features/selftools.py` | 126 | Settings > Management tools: the `astrala_*` agent tools (astrala/selftools.py) wired into the app. | fastapi → `http` (hand-written router/middleware) + `app` (error shapes, validation bodies) | - | - | 5: `/api/selftools` 5 | integration/test_protect_bundle, integration/test_selftools_server, ui/test_ui_selftools, unit/test_selftools | 24 |
| `astrala/features/studiotest.py` | 1270 | Agent Studio "Test" tab: test pane with step tracing, test suites, guardrails, templates, solutions and | fastapi → `http` (hand-written router/middleware) + `app` (error shapes, validation bodies) | st_env, st_env_history, st_env_vars, st_guardrail_events, st_guardrails, st_runs, st_suites | kb_files | 29: `/api/studiotest` 29 | integration/test_protect_bundle, integration/test_studiotest_server, security/test_round5_authz, unit/test_studiotest | 14 |
| `astrala/features/threed.py` | 221 | 3D generation: the Create page's 3D tab API (jobs with progress, cancel, per-account gallery of meshes, file | fastapi → `http` (hand-written router/middleware) + `app` (error shapes, validation bodies) | - | - | 10: `/api/threed` 10 | integration/test_protect_bundle, integration/test_threed_real, integration/test_threed_server, unit/test_selftools, unit/test_threed | 22 |
| `astrala/features/videogen.py` | 175 | Video generation: the Create page's Video tab API (jobs with progress, cancel, per-account gallery), the admin | fastapi → `http` (hand-written router/middleware) + `app` (error shapes, validation bodies) | - | - | 9: `/api/videogen` 9 | integration/test_protect_bundle, integration/test_videogen_real, integration/test_videogen_server, unit/test_selftools, unit/test_videogen | 21 |
| `astrala/features/workspace.py` | 595 | Workspace: projects, persistent memory, skills, custom slash commands and hooks. Engine: astrala/workspace.py. | fastapi → `http` (hand-written router/middleware) + `app` (error shapes, validation bodies) | - | astrala-memory.json, data | 31: `/api/workspace` 31 | integration/test_protect_bundle, integration/test_workspace, security/test_pentest, ui/test_ui_chat_commands, ui/test_ui_projects, unit/test_workspace, unit/test_workspace_agent | 15 |
| `astrala/providers/__init__.py` | 2 |  | - | - | - | 0 | - | 04 |
| `astrala/providers/base.py` | 153 | The provider interface. | - | - | - | 0 | unit/test_parser | 04 |
| `astrala/providers/llamacpp.py` | 453 | llama.cpp, managed by Astrala: one `llama serve` process per loaded model, stopped on unload. | httpx → `netclient` (libcurl) | - | llama-chat.pid, llama-embed.pid, llama-servers.json, logs, presets_path, runtime | 0 | - | 05 |
| `astrala/providers/manager.py` | 883 | One model list across every provider, and a scheduler that decides what is in memory. | - | - | - | 0 | unit/test_scheduler | 04 |
| `astrala/providers/mlx.py` | 512 | MLX, in this process (mlx-vlm first, mlx-lm for text-only models). | huggingface_hub → `hfhub` in WP-05 on `netclient` (cache layout + REST API); mlx → stays in Python helper; mlx_lm → stays in Python helper; mlx_vlm → stays in Python helper | - | config.json | 0 | security/test_model_safety | 25 |
| `astrala/providers/openai_compat.py` | 609 | OpenAI-compatible backends: Ollama, LM Studio and any other local server added by URL. | httpx → `netclient` (libcurl) | - | - | 0 | unit/test_audioin, unit/test_chatcore_providers | 04 |
| `astrala/providers/pool.py` | 116 | Several OpenAI-compatible inference servers behind one model name ([[backends]] in astrala.toml). | httpx → `netclient` (libcurl) | - | - | 0 | unit/test_pool | 04 |
| `astrala/auth/__init__.py` | 10 | Accounts, sessions, single sign-on and API keys for Astrala. | - | - | - | 0 | - | 02 |
| `astrala/auth/errors.py` | 21 | One exception type for everything that can go wrong while authenticating. | - | - | - | 0 | - | 02 |
| `astrala/auth/oidc.py` | 723 | Single sign-on: one generic OpenID Connect / OAuth 2.0 authorization-code client | httpx → `netclient` (libcurl); jwt → `crypto` JWT | - | - | 0 | security/test_auth, unit/test_config, unit/test_deploy_artifacts, unit/test_oidc | 18 |
| `astrala/auth/passwords.py` | 136 | Password hashing (scrypt, standard library only) and the password policy. | - | - | - | 0 | unit/test_passwords_totp, unit/test_users | 02 |
| `astrala/auth/principal.py` | 41 | Who is making a request. | - | - | - | 0 | security/test_round5_exec, security/test_selftools_policy, unit/test_selftools | 02 |
| `astrala/auth/ratelimit.py` | 88 | Sliding-window rate limiter kept in the database, so several app instances | - | - | - | 0 | security/test_auth, unit/test_ratelimit | 02 |
| `astrala/auth/routes.py` | 753 | HTTP routes for accounts: pages (/login, /auth/…) and JSON (/api/me…, /api/admin/…). | fastapi → `http` (hand-written router/middleware) + `app` (error shapes, validation bodies) | - | - | 31: `/api/me` 10, `/api/admin` 10, `/auth/oidc` 3, `/auth/invite` 2, `/auth/register` 2, `/login` 1 … | integration/test_apicompat, integration/test_codeenv_server, integration/test_dataops, integration/test_devtools_server, integration/test_isolation, integration/test_lanserve, integration/test_media (+20) | 02 (login,logout,me); 18 (admin,invitations,totp,register,oidc,keys) |
| `astrala/auth/schema.py` | 143 | Account tables. Additive and idempotent: safe to run at every start. | - | api_keys, auth_sessions, identities, invitations, oidc_states, rate_events, users | - | 0 | security/test_auth, unit/test_apicompat, unit/test_dataops, unit/test_ratelimit, unit/test_sessions, unit/test_users | 02 |
| `astrala/auth/service.py` | 411 | AuthService: the one object server.py talks to. | fastapi → `http` (hand-written router/middleware) + `app` (error shapes, validation bodies) | - | - | 0 | unit/test_apicompat | 02 |
| `astrala/auth/sessions.py` | 102 | Server-side login sessions. | - | - | - | 0 | security/test_server_mode, unit/test_auth_routes, unit/test_sessions | 02 |
| `astrala/auth/totp.py` | 77 | Time-based one-time passwords (RFC 6238 / RFC 4226), standard library only. | - | - | - | 0 | security/test_auth, ui/test_ui_admin, unit/test_auth_routes, unit/test_passwords_totp | 02 |
| `astrala/auth/users.py` | 608 | Accounts, invitations, personal API keys and per-user settings. | - | - | - | 0 | security/test_round5_authz, unit/test_apicompat, unit/test_users | 02 |
| `tools/astrala_cli.py` | 321 | astrala-cli: talk to a running Astrala from the command line. | httpx → `netclient` (libcurl) | - | - | 0 | - | 17 |
| `tools/astrala_mcp_stdio.py` | 62 | stdio shim for MCP clients that only launch local commands (e.g. Claude Desktop): proxies each JSON-RPC messag | - | - | - | 0 | - | 11 |
| `tools/audiogen_worker.py` | 274 | Astrala audio generation worker: ONE job per process, so the model's memory is returned when it exits. | mlx → stays in Python helper; mlx_audio → stays in Python helper; numpy → hand-written + Accelerate (vDSP/BLAS) | - | - | 0 | - | 25 |
| `tools/build_macapp.py` | 624 | Build Astrala.app (a menu bar app that runs the bundled Astrala server) and Astrala-<version>.dmg. | packaging → hand-written version compare (PEP 440 subset); protect_build → obsolete (build tool) | - | astrala.example.toml, build-info.json, direct_url.json, path-scan.json, protect-report.json, requirements.lock | 0 | - | 25 |
| `tools/dev_license.py` | 173 | Developer and test tool for Astrala licences (format version 1, see astrala/license.py). | cryptography → `crypto` (CommonCrypto / Security.framework / hand-written Ed25519) | - | license_keys.json | 0 | - | 25 |
| `tools/gpu_lock.py` | 49 | Run one command while holding the machine-wide "one heavy GPU job" lock. | - | - | gpu.lock | 0 | - | 25 |
| `tools/make_shell_template.py` | 18 | Regenerates astrala/templates/app.html from static/index.html (the markup the UI is designed against). | - | - | - | 0 | - | 25 |
| `tools/protect_build.py` | 536 | Protected build: ship Astrala's own code as native machine code instead of readable source. | - | - | exports-meta.json | 0 | - | 25 |
| `tools/route_table.py` | 148 | Generate the route / authorization table of docs/SECURITY.md from the code. | - | - | astrala.toml | 0 | - | 26 |
| `tools/sign_update_feed.py` | 128 | The owner's tool for Astrala's update feed (docs/UPDATES.md). | cryptography → `crypto` (CommonCrypto / Security.framework / hand-written Ed25519) | - | - | 0 | - | 25 |
| `tools/threed_worker.py` | 256 | Astrala 3D worker: image -> mesh with Hunyuan3D-2mini (shape only), run inside engines/threed/venv. | PIL → `media` (ImageIO); threed worker: stays Python; hy3dgen → stays (threed helper); numpy → hand-written + Accelerate (vDSP/BLAS); pymeshlab → stays (threed helper); scipy → stays (threed helper); torch → stays (threed helper) | - | - | 0 | - | 25 |

## Python lines per work package (from the table; shared modules split by measured section size)

| WP | Name | Python lines |
| --- | --- | ---: |
| 01 | core | 3,106 |
| 02 | auth | 2,014 |
| 03 | textlib | 0 |
| 04 | providers | 3,292 |
| 05 | localmodels | 2,201 |
| 06 | agent | 3,072 |
| 07 | chats | 2,312 |
| 08 | knowledge | 2,495 |
| 09 | publish | 2,619 |
| 10 | apicompat | 2,419 |
| 11 | mcp | 1,972 |
| 12 | actions | 2,340 |
| 13 | flows | 2,040 |
| 14 | studiotest-rules | 3,079 |
| 15 | workspace | 2,049 |
| 16 | devtools | 2,449 |
| 17 | runs-insights | 3,051 |
| 18 | auth-extra | 1,370 |
| 19 | modelsx | 2,020 |
| 20 | dataops | 1,932 |
| 21 | imagegen | 2,760 |
| 22 | audio3d | 2,735 |
| 23 | appmgmt | 2,587 |
| 24 | selftools | 1,967 |
| 25 | helpers-macapp | 3,162 |
| 26 | conformance | 148 |
| F | foundation libraries (netclient: netguard.py; license: license.py verification) | 1,055 |
| | **total** | **60,246** |

WP-03 (textlib: regex, templates, diff, glob, shlex) has no Python module of its own: it replaces stdlib/third-party pieces. WP-26 is integration, not lines.
