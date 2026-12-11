# WP-05 localmodels — status

Library `astrala_feat_localmodels` (`cpp/src/feat_localmodels/`, headers `cpp/include/astrala/feat_localmodels/`).
Two features in one set (`astrala_features_localmodels()`): **"presets"** (order 19) and **"localmodels"** (order 25).
DEPS: app netclient crypto textlib feat_providers feat_providers_parser.

## API for other packages

Namespace `astrala::feat_localmodels`. Find the live objects with
`svc.find<feat_localmodels::LocalModels>()` (after order 25 install) or `svc.find<feat_localmodels::Presets>()`
(after order 19).

- `localmodels.hpp` — `LocalModels{presets, library, hub, downloads, llama_runtime, llamacpp}`.
- `presets.hpp` — `Presets` (the only models.ini writer: load/text/save/set_text/has/get/raw/set_raw/update/remove/
  ensure/sections/llama_sections/effective/sampling/llama_args/path), `KeyValues` + `kv_find` (no temporaries:
  the rvalue overload is deleted) / `kv_merge` / `kv_to_json`, `section_for`, `model_id_for`, `form_for`,
  `encode_value`/`decode_value`, `parse_llama_help`, `LlamaOptions`, `is_blocked_llama_key`.
  The "presets" feature also provides it to WP-04 as `feat_providers::PresetStore` (tested: the manager's
  `presets()` is this store, not `ini_presets`).
- `library.hpp` — `Library` (scan(max_age) / find / embedding_path / download_root / roots / embeddings_dir /
  invalidate / **delete_model**), `classify`, `register_classifier` (WP-25/22 may add classifiers at startup),
  `gguf_role` / `gguf_quant` / `gguf_split` / `gguf_stem`, `media_task`, `audio_input`. `delete_model` is also
  provided as `feat_providers::ModelLibrary` (POST /api/models/delete).
- `hfhub.hpp` — `HubClient` (search, repo → `RepoInfo{json, sizes, commit, gated}`, tree), `DownloadManager`
  (start / resume / cancel / dismiss / list / active / on_done / shutdown), `DownloadFile`, `git_blob_id`, `kHubHosts`.
- `modelsafety.hpp` — `kind_of`, `downloadable`, `scan_names`, `scan_dir`, `content_is_pickle`, `require_safe_dir`,
  `require_safe_file`, `explain` (errors: code "unsafe", 422, Python's texts). WP-22/25 call `require_safe_dir`
  before handing a folder to a helper.
- `gguf.hpp` — `parse_gguf_metadata`, `read_gguf_metadata`, `gguf_chat_template` (hard caps on strings, arrays,
  key count, nesting, kept keys, total bytes).
- `rerank.hpp` (header-only) — `Reranker::scores(model_path, query, documents, stop)` → one score per document in
  input order; `svc.find<feat_localmodels::Reranker>()`. Implemented by `LlamaReranker` (llamacpp.hpp).
- `llamacpp.hpp` — `LlamaCppProvider` (app::Provider + feat_providers::ModelInfoSource; `sweep_strays`,
  `command_for`, `props`, `public_info`), `LlamaRuntimeConfig`, `llama_binary`, `llama_options`,
  `llama_sandbox_profile`, `find_servers` / `LlamaServerInfo::to_json`, `reap_orphans`, `LlamaTransport` (test seam).

Hooks wired with WP-04 at install (order 25): `add_provider(llamacpp)`, `add_loaded_reporter` ("llama_processes" =
find_servers), `add_sweeper` (llama.cpp stray sweep), `provide<ModelLibrary>`.

## Final report

**Implemented**
- Model safety (modelsafety.py): safetensors/GGUF only; pickle by extension and by content (pickle protocol bytes,
  zip); code files and `auto_map`/trust_remote_code configs refused; fail-closed on unreadable/too many/symlinked-out.
- GGUF header reader (modelinfo.py `_parse_gguf`) with hostile-input tests, truncation at every offset and a
  fixed-seed 20 000-iteration mutation loop (run under ASan+UBSan).
- Presets (presets.py) — byte-for-byte round trip with files written by Python (interop test runs the Python module
  with -I in a scratch ASTRALA_DATA), legacy `orrery-` keys, llama `--help` table, llama_args, forms.
- Library scan (hub.py Library): HF cache + models/ + embeddings dir, split GGUF groups, mmproj/draft, partial bytes,
  auto presets for complete GGUFs, delete (quant-only or whole repo, presets removed).
- Hub client + downloads (hub.py): pinned commit only (UI route pins to info.sha and writes refs/main), gated refused,
  HEAD must report the same commit / etag / size as the pinned tree, redirects only to allowed hosts (checked by
  netclient on every hop), token never sent to the CDN, size+SHA-256 verified before the file enters the cache
  (git blob id for non-LFS files), pickle content check on weights, partial files only as `.incomplete`, resume with
  Range, cancel keeps the partial, dismiss(discard) deletes it, downloads DB row.
- llama.cpp provider (llamacpp.py): command line (`--host 127.0.0.1 --port --alias --api-key-file
  <runtime>/llama-<slug>.key --cors-origins http://127.0.0.1`, --no-webui/--no-ui, --offline, load context last),
  key file 0600 (wiped from memory, deleted on stop), free port, log rotation, env without LLAMA_*, registry
  `runtime/llama-servers.json`, guardian (`--astrala-guardian`), Seatbelt sandbox (no outbound network but loopback,
  writes only logs/runtime/temp), health wait + /props, stop = SIGTERM 6 s then SIGKILL, crash detection with log
  tail, orphan reaping, stray sweep, GGUF-only check on model/mmproj/draft/lora/control-vector, embeddings.
  Chat goes through WP-04 `to_openai_messages` + `build_payload("llamacpp")` + `chat_stream` (the interim parser
  was removed).
- Routes (12, server.py): GET/PUT /api/preset, GET/PUT /api/presets, GET /api/hub/search, /repo, POST /download,
  GET /downloads, POST /downloads/{id}/cancel|resume, DELETE /downloads/{id}, GET /api/hub/local. Status key
  `downloads_active`. Policy rules and the downloads schema declared.

**Tests** (`cpp/tests/feat_localmodels/`, 35 cases): units (safety, presets, GGUF, classify), hub (fake Hub with
API/CDN/evil listeners on 18751-18753: every refusal, verified download, resume, cancel/dismiss, embeddings,
library fixture, delete), llama (fake llama-server: command line, load/stream/tool calls/embed/unload, guardian,
crash on start, slow start, crash mid-stream, hang on shutdown, wrong port, orphan reap, stray sweep), routes
(TestApp with the providers feature: payloads/errors, PresetStore identity, ModelLibrary, llama_processes).
Mutation spot-checks: removing the commit-hash check or the gated check makes hub_download_refusals fail.
Builds: debug, ASan+UBSan, Release — zero warnings, all green; TSan once — green, no reports.
Python: `tests/integration/test_api.py::test_presets_roundtrip` passes against the C++ server. Other Python tests
touching these routes were not run (they need fake/real model backends or would run the repository's bin/llama).

**Deliberate differences from Python** — gated repos refused; downloads need pinned commits; the repo listing uses
`/tree/<sha>`; Hub/HTTP error texts carry netclient messages instead of httpx class names; list/dict preset values
are written as JSON (not Python repr); legacy-key rewrite per line; invalid UTF-8 in configs/ini is repaired; new
GGUF caps; HfCache `.locks` not used; the llama server runs sandboxed; stray-sweep stops are not written to the
manager's unload log; PUT /api/preset `reload` restarts loaded llama.cpp models directly (context not carried over).

**NOT IMPLEMENTED / unverified**
- Images in llama.cpp chat use WP-04's `to_openai_messages` (vision flag from /props) — not tested against a real
  server. Nothing was tested against a real llama-server, a real model or huggingface.co (by rule).
- Sandbox profile verified only with the fake (Python) server; the real llama binary's Metal/temp needs are untested.
- The Python HTTP hub/downloads tests were not run (they would reach the internet).
- Files: no edits outside `cpp/`; no `tests/` changes, so no `cpp/docs/patches/wp05-tests.patch`.

## Changes since the first report (2026-12-09)

- **Restore listener** (core item 26): `svc.add_after_restore("localmodels.presets", …)` runs
  `reload_after_restore(LocalModels&)` (new in localmodels.hpp): `Presets::reload()` (new) re-reads models.ini, then
  the library cache and the manager's model list (`invalidate_models`) are dropped. Unlike `load()`, `reload()` keeps
  the current presets when the file is unusable (unreadable, > kMaxPresetsBytes, invalid UTF-8, NUL bytes) and
  returns the error, which the core logs ("models.ini was not reloaded: …"). Python would empty its presets on such a
  file; this is a deliberate difference. Running llama-servers are not touched (new settings apply at the next load).
  Tests: `routes_after_restore_rereads_presets` (changed file served; malformed file keeps the previous presets, the
  error appears in the captured log), `llama_restore_leaves_running_server_alone` (same pid, still ready, still streams).
- **Scratch Hugging Face cache everywhere:** the test binary's main() sets `HF_HOME` / `HF_HUB_CACHE` to
  `.test-data/cpp-wp05/<build>/hf-home` before any test, so TestApp's `paths.hf_hub` is scratch (checked in the routes
  test); the scan route `GET /api/hub/local?refresh=1` is now tested. The Python run used
  `HF_HOME=.test-data/cpp-wp05/pytest-hf`.
- **Scheduler view (WP-04 scheduler.hpp):** the stray sweep is registered with `SchedulerView::add_sweeper` and every
  stop is recorded with `log_event("unload", "llamacpp::<model>", {"reason": "stray", "verified": true})`, as
  Python's `_log`; the earlier "not in the unload log" difference is gone. `add_loaded_reporter` stays on
  `ProviderManager` (not part of the view); nothing else duplicated it. Test: `routes_stray_sweep_is_in_the_event_log`
  (also checks `llama_processes` of GET /api/models/loaded).
- **Counts:** 38 tests, 0 failed checks in each configuration: debug (`build-wp05`), ASan+UBSan (`build-wp05-asan`),
  Release (`build-wp05-rel`), TSan (`build-wp05-tsan`, no reports). Zero warnings in this package's targets.
  `tests/integration/test_api.py::test_presets_roundtrip` passes against the debug server.
- Built with `-j2`, one configuration at a time, after a full reconfigure. While I worked, the core's own `test_app`
  (cpp/tests/app/hooks_test.cpp: `content_type` initializers, `Json::as_int`) and briefly `app/events.hpp` did not
  compile. Those are another package's work in progress, so the ASan and Release runs built only
  `test_feat_localmodels` and `astrala-server`.

### Rerank launcher (2026-12-09)

- `LlamaReranker` (llamacpp.hpp; interface `Reranker` in header-only rerank.hpp, provided by feature "localmodels").
  It ports imagegen.py `Reranker`:
  - one `llama serve` child: `<llama_binary> -m <gguf> --rerank --host 127.0.0.1 --port <free> --api-key-file <runtime>/rerank-<rand>.key --no-webui --offline -c 8192 -ub 8192 -b 8192`;
  - a per-launch `token_urlsafe(24)` key in a 0600 file (O_EXCL, no symlink), deleted and wiped on stop;
  - environment PATH/HOME/TMPDIR/LANG/LC_ALL only; its own session; log appended to `logs/rerank.log`;
  - the chat servers' Seatbelt profile and guardian;
  - `/health` polled every 250 ms for up to 60 s with the key;
  - POST `/v1/rerank {query, documents}`, scores mapped back by `index`;
  - one call at a time, as Python's lock; restarted for another model.
- **Before anything starts:**
  - the model must be an absolute local `.gguf` path inside the model folders (`models/` + `Library::roots()`), with its symlink target inside too, and pass `require_safe_file`;
  - then `svc.check_before_start("load", {"model", "kind": "reranker"})` is called, and its refusal is returned as code "license" with its status.
- **Python's error texts and statuses:**
  - 503 "llama.cpp is not installed, so reranking is not available.";
  - 500 "The reranker failed to start (see logs/rerank.log).";
  - 504 "The reranker did not become ready in time.";
  - 502 "The reranker answered N.".
- **New refusal (Python has none, because its paths come from the library):** 403 "The reranker model must be a GGUF file in the model library."
- **Stopping:**
  - idle reaper: `SchedulerView::add_sweeper` → `reap(idle_unload_seconds)` (0 = keep, as `_reap_loop`);
  - `stop()` kills the whole process group (SIGTERM, 5 s, then the tree) on a model change, idle, and server shutdown;
  - `reap_rerank_strays(runtime)` (at construction and on each sweep) kills rerank children whose Astrala died (ppid 1, `<runtime>/rerank-` key file on the command line).
- **No heavy gate or memory accounting:** Python registers the reranker with neither, so neither is added here. Stray-reaper stops are not written to the event log, because Python has no such log entry.
- **Tests** (`rerank_test.cpp`, 7 cases, using the fake binary with `--rerank`):
  - input-order scores although the fake answers in reverse;
  - one start for repeated calls, `check_before_start` called once per start;
  - key file 0600; a second loopback client without the key, or with a wrong one, gets 401;
  - guardian present; loopback flags on the command line;
  - a model change restarts the child (old pid gone, key removed);
  - refusals before any process (outside the folders, `..`, an escaping symlink, safetensors, `.bin` pickle, remote URL, relative, missing, pickle content under `.gguf`, licence refusal): no start, no log file;
  - no binary → 503; crash on start → 500; never healthy → 504 and stopped;
  - sandbox probe: the data folder is not writable and connecting to 192.0.2.1 is denied;
  - idle reap (0 keeps, recent keeps, idle stops);
  - a SIGTERM-ignoring child with a `sleep` grandchild is killed together with the grandchild;
  - 4 threads × 5 calls plus a concurrent reaper (under TSan);
  - routes test: `svc.find<Reranker>()` from the header-only interface.
- **Mutation spot-checks:**
  - turning the sandbox off makes the probe test fail (3 checks);
  - skipping the model check makes the refusal test fail.

  Note: with the sandbox off, the probe's connect to 192.0.2.1 (a TEST-NET address that is never routed) timed out once.
- **Not covered:**
  - the stray reaper's ppid-1 case is not tested, because it needs a dead parent;
  - nothing was tested with the real `llama serve --rerank`.
- **Counts:** 45 tests, 0 failed checks in debug, ASan+UBSan, Release and TSan (no reports). The full debug build has zero warnings.
- **Build note:** macOS make compares mtimes to the second, so a source file restored within the same second as its last build can leave a stale object. Spot-checks now touch the file again a second later.

## Requests

- **To feat_imagegen (`/v1/rerank`, features/imagegen.py `v1_rerank`).** After validation, `_rerank_model` and the key-model check, replace the 503 stub with:

  ```cpp
  #include "astrala/feat_localmodels/rerank.hpp"   // header-only; no link dependency
  auto rr = svc.find<astrala::feat_localmodels::Reranker>();
  if (!rr) return std::unexpected(app::http_error(503, "llama.cpp is not installed, so reranking is not available."));
  auto scores = rr->scores(m["path"].str(), query, texts, ctx.stop_token());   // m = _rerank_model's pick
  if (!scores) return std::unexpected(app::http_error(scores.error().status ? scores.error().status : 502, scores.error().message));
  // then FM._record(...), sort indices by (*scores)[i] descending, cut at top_n, build {"object","model","results"} as Python.
  ```

  Use whatever stop token the route has (or `{}`). `scores.error().status` already carries Python's status: 503, 500, 504 or 502, plus 403/422/license for refused models. Python's `ImageError(text, status)` maps to `http_error(status, text)` the same way. The idle reaper, stray reaping and the shutdown stop are owned by feat_localmodels; imagegen does not need a reap loop.
