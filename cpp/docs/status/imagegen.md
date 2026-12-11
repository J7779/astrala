> 2026-12-10: MLX, the Python model helpers, local text-to-speech and 3-D were removed; see media-engines.md for the current state (it supersedes this file where they differ).

# feat_imagegen (WP-21): status

Library `astrala_feat_imagegen` (`cpp/src/feat_imagegen/`). It is a FeatureSet with two features: `imagegen` (order 108) and `videogen` (order 120). It ports `astrala/{imagegen,videogen}.py` and `astrala/features/{imagegen,videogen}.py`, plus `/v1/images/generations` from `astrala/features/media.py`. Images and clips are made by stable-diffusion.cpp's `sd-cli`, one supervised child per job.

## Routes served (same paths, status codes, texts and JSON fields as Python)

**imagegen**
- `GET /api/imagegen/status`
- `POST /api/imagegen/jobs`, `GET /api/imagegen/jobs`, `GET /api/imagegen/jobs/{jid}`, `GET /api/imagegen/jobs/{jid}/preview`, `POST /api/imagegen/jobs/{jid}/cancel`
- `GET /api/imagegen/images`, `GET /api/imagegen/images/{iid}`, `DELETE /api/imagegen/images/{iid}`
- `POST /api/imagegen/setup` (admin; `what=models` starts the pinned downloads, `what=engine`: bundled only, see "Changes since the first report")
- `GET /api/admin/generation/jobs`, `POST /api/admin/generation/jobs/{kind}/{jid}/cancel` (admin). The list merges image and video jobs with `svc.find<feat_audio3d::GenerationJobs>()` (kinds `audio`, `3d`); cancel routes by kind. Path as in Python (`/api/admin/generation/...`, not `/api/admin/jobs`).
- With feat_apicompat in the build (deferred CMake check, `ASTRALA_IMAGEGEN_APICOMPAT`): `POST /v1/images/generations`, `POST /v1/images/edits` (multipart), `POST /v1/rerank` (see Stubs). They use `feat_apicompat::v1_principal` + `account_quota` (the `_guard`), and the key's model list (`_check_key_model`). `b64_json` results are deleted from the gallery after they are read (X8).
- **Remote image endpoints** (coordinator request after WP-10): when `media_image_model` (or the request's `model`) is `provider::model` naming a configured, enabled provider, `pick` answers `{"id","remote":true,"ready":true,"edit":false}` (Python's `remote` / `_remote_any`) and `models()` lists it. The job goes through the same queue, pending limit, daily quota, storage cap and key model check; it skips the heavy gate and sd-cli, as Python does. `run_remote_job` posts `{model, prompt, n, response_format:"b64_json"[, size]}` to `<base>/v1/images/generations` through `feat_providers::endpoint_client` (the endpoint policy; `Authorization: Bearer <api_key>`; 600 s; answer capped). `url` items are fetched through the same client (40 MB cap). Each image is sniffed, then stored as a per-account file like a local result, and usage is recorded for the principal. Texts as `media.Media.image`: "The image endpoint answered N.", "Could not fetch the generated image.", "The image endpoint returned no image.", "Editing through an image endpoint is not supported.".
- Without feat_apicompat: `GET /api/media/files/{fid}` (owner only, Python's headers). With it, feat_apicompat serves that route over the same `<data>/media/<safe user>/<fid>.<ext>` layout.

**videogen**
- `GET /api/videogen/status`
- `POST /api/videogen/jobs`, `GET /api/videogen/jobs`, `GET /api/videogen/jobs/{jid}`, `POST /api/videogen/jobs/{jid}/cancel`
- `GET /api/videogen/videos`, `GET /api/videogen/videos/{vid}`, `DELETE /api/videogen/videos/{vid}`
- `POST /api/videogen/setup` (admin, pinned downloads)

Policy rules and schemas are verbatim (`register.cpp`, `schema_*.sql.inc`). The `audio` / `audio_id` columns of old `videogen_videos` tables are added by schema add-column steps (Python did it in startup). Maintenance keys: `images_deleted`, `videos_deleted`.

## For other packages
- `svc.find<feat_audio3d::ImageMaker>()` is provided by this package (coordinator request a): `available()`, `image_row(user, id)` (owner only), `generate(principal, prompt, image_model, seed, stop)`. It goes through the same queue, the caller's quotas and the storage cap, and charges `principal` (a personal key's caller counts against the key).
- `svc.find<feat_imagegen::State>()` is private (src header).
- Uses, when present: `feat_audio3d::GenerationJobs` (admin list), `feat_audio3d::UsageRecorder` (else the `replies` row is written directly, as audio3d does), `feat_audio3d::MediaEngine::unload_all` and `svc.models()` managed providers (free memory before a job), `feat_localmodels::LocalModels` (library scan, downloads).
- One heavy generation at a time across all generators: every job waits in `feat_providers::heavy(kind, label, cancel_token)` (coordinator request d). Waiting is cancellable.
- The hub classifier (`classify_image` with the video hook) is registered at startup through `feat_localmodels::register_classifier`.
- `svc.check_before_start("generate", {model, user})` is consulted once the job holds the gate.

## Security behaviour (each has a test that fails when the check is removed; mutation loop below)
- **G2:** `<lora:...>` (any case and spacing) in prompt or negative is refused with 400 "Prompts cannot contain <lora:...> tags."; the argv builders strip tags again. Only the family's own installed LoRA (found by the family's file patterns: the allow-list) gets the app's tag, with `--lora-model-dir` set to its folder.
- **Weights:** every file handed to sd-cli (model, VAE, encoders, vision encoder, LoRA, audio VAE) passes `feat_localmodels::require_safe_file` (safetensors/GGUF names, no pickle content): 422 with modelsafety's text. All paths are absolute paths built from the library scan.
- **Numeric ranges:** exactly Python's, replayed from Python's own output (`fixtures/python.json`: 21 image and 15 video bodies, 18 resolved video settings).
- **G8:** an input picture (edit source, first frame) is sniffed and its size read from the header before anything else; over 4096 px a side: 400 with media's text.
- **G4:** per-kind limits (`generation_max_seconds_image|video`, defaults 1800 / 7200 s). At the limit or on cancel the child's group gets SIGTERM, 5 s, then every descendant is killed (`proc::Process::stop`). Error text: `timeout_message`. Admins list and cancel every account's jobs (no prompts in the list).
- **G5:** daily image quota from the usage ledger (`feat_providers::usage_images_used`); daily video quota from `videogen_usage`. Deleting images or videos does not reset either.
- **X8:** per-account storage cap (`media_storage_mb`, server mode, 507) before a job is queued. `b64_json` results on `/v1/images/*` are not kept.
- **X4:** usage is recorded for the job's principal (`UsageRecorder` / `replies`), so a personal key's limits count images and clips.
- **G11:** the account sees only the mapped reason ("The machine ran out of memory." ...). The engine's own line (400 chars) is in `error_detail`, which only the admin job list shows, and in the server log.
- **G10:** sd-cli runs under a Seatbelt profile (`sdcpp_sandbox_profile`: default allow, `(deny network*)`, `(deny file-write*)` except the job folder, `/dev/null`, stdout/stderr and ttys), in its own session, with the minimal engine environment and `TMPDIR` set to the job folder. It is recorded in `<data>/runtime/gen/<pid>.json` (`track_child`), reaped at the next start if the server died (`reap_strays`, startup), and watched by the guardian when the server binary is `astrala-server`.
- **Outputs:** the job folder is `<data>/runtime/sdcpp/<prefix><token>` (0700). Its device and inode are recorded; outputs are read through the folder's descriptor with `O_NOFOLLOW`, regular files with one link only, size-capped, and the folder identity is re-checked. Every image is sniffed (PNG/JPEG/WebP) and every clip parsed (`media::webm_info`) before it is stored.
- **Ownership:** jobs, previews, gallery rows, edit sources and first frames are looked up with the caller's id; foreign ids answer 404. `source_image` for video is validated (`[A-Za-z0-9_-]{8,64}`, 400 "Bad image id"); file ids are validated by `find_file` before a path is built.

## Video (Wan and LTX)
- Families, defaults, frame steps, negative prompts and argv exactly as `videogen.py` (Wan 2.2 TI2V 5B, Wan 2.1 T2V 1.3B, LTX-2.5 with sound). Bundles are downloaded with their pinned revisions through `DownloadManager::start`.
- LTX writes `clip.avi` (MJPEG + PCM); it is converted to WebM (VP8 key frames re-encoded through `media::encode_webp`) plus a WAV, as `avi_to_webm_wav`.
- The LTX Gemma encoder conversion (`sd-cli -M convert`) stays a documented manual step; converted files are found in `<HF cache parent>/astrala-converted/`.

## Tests
`cpp/tests/feat_imagegen/` (executable `test_feat_imagegen`, fake engine `astrala-fake-sdcli` from `fake_sdcli.cpp`; never the real sd-cli, no model, no download; HF_HOME, HF_HUB_CACHE and ASTRALA_ENGINES under `.test-data/cpp-wp21/`).
- `fixtures_test.cpp` (7 tests): Python parity from `fixtures/python.json`, written by `gen_fixtures.py` from the Python modules: classification, local models (image 10, video 3), bundle status and families, request parsing, resolved video settings, 50 image and 6 video argv, progress parsing (image n=1/n=2, video), engine-failure and time-limit texts.
- `security_test.cpp` (14 tests): G2, safe weights, G8, end-to-end generate + gallery + folder clean-up, two-account ownership table over every route, G4 (time limit kills a grandchild; cancel kills the child; per-kind limit from settings), admin list/cancel, G5 (image and video), X8 + X4 + ImageMaker, G11, G10 (writes outside the folder and to /tmp refused, a loopback connection refused while a listener waits), output containment (link, non-image, swapped folder), output flood, Python-written rows.

## Results of the first report (2026-12-09; superseded by "Changes since the first report" below)
- **Debug** (`build-wp21`): 21 tests, 0 failed checks, 0 warnings.
- **TSan** (`build-wp21-tsan`): 21 tests, 0 failed checks, no race reports. Two defects it exposed are fixed: the job `pid` is now `std::atomic` (status readers raced the on_start writer), and the video `size` regex matched against a temporary string (dangling match). The dangling match also failed 2 checks in Release.
- **ASan** (`build-wp21-asan`): 21 tests, 0 failed checks on the binary from before the last two fixes. The rebuild is blocked by `feat_apicompat/local_speech.cpp`, which another package was still editing (missing `<unistd.h>` and `shapes::` qualifier).
- **Release** (`build-wp21-rel`): blocked the same way. The last Release binary predates the dangling-match fix and shows its 2 failures. It needs one rebuild once apicompat compiles.
- **Python, debug binary with apicompat + audio3d** (built with the remote-endpoint port, before the atomic `pid` and size-match fixes; the later relink failed because `build-wp21` was reconfigured to include feat_appmgmt, which does not link, so `cpp/build-wp21/src/server/astrala-server` is currently absent): `test_media.py` 5/5 (includes `test_images_files_are_per_account`, through the remote `ollama::fake-img` path), `test_imagegen_server.py` 8/8, `test_videogen_server.py` 5/5, `test_threed_server.py` 5/5.
- **UI tests** (`test_ui_media.py` 2, `test_ui_create.py` 4, `test_ui_create_video.py` 3): they fail only on browser-console 404s for `/api/appx/{prefs,nav,badges,lock}`. feat_appmgmt is not in the binary because it still fails to build in the shared tree. Their functional assertions passed.
- **Mutation loop** (`mutate.py`, 16 mutations): not run. The shared tree kept changing under the builds. Each security check is covered by a named test in `security_test.cpp`.

## Deliberate differences
- The admin path is Python's (`/api/admin/generation/...`).
- The `audio` columns are added through schema steps.
- The job folder lives under `<data>/runtime/sdcpp/` and sd-cli runs in a Seatbelt sandbox; Python used a tempdir.
- `ASTRALA_SDCPP_BIN` must be absolute.
- Remote endpoint failures read "The image endpoint answered 0." where Python surfaced the httpx exception text.

## Stubs
- `/v1/rerank` answers 503 with Python's text "llama.cpp is not installed, so reranking is not available." once the request is validated and a local reranker is found (see "Changes since the first report", item 3, for what is missing).

## Requests for the lead
- (Resolved) The packages that did not build for the first report now build. The whole tree builds in all four configurations.
- Stale objects compiled against an older `feature.hpp` crashed `RoutesImpl::add`; deleting them fixed it. Builds that run during header edits need a clean rebuild.
- The test harness uses ephemeral ports, not 19450–19499.
- A real-Metal run may need the sandbox to allow the Metal shader cache.
- (Done) UI tests rerun with every package: green.
- `/v1/rerank` needs a rerank-mode llama.cpp launcher in feat_localmodels (item 3 below) before it can answer anything other than 503.
- Real-generation stage: verify the Metal sandbox candidates in item 7 under the GPU lock.

## Changes since the first report (2026-12-09)

### 1. Clean builds in four configurations
- **Builds:** all four configurations were built from scratch with the current tree, every package, no `ASTRALA_ONLY`, `-j2`, one build at a time: `build-wp21` (Debug, also `astrala-server`), `build-wp21-asan` (Debug + ASan/UBSan), `build-wp21-rel` (Release) and `build-wp21-tsan` (Debug + TSan).
- **Tests:** `test_feat_imagegen` has 23 tests with 0 failed checks in each configuration. There are no ASan, UBSan, LeakSanitizer or TSan reports.
- **Release:** the two earlier Release failures (`fixture_request_parsing_matches_python`, `fixture_video_settings_and_argv_match_python`) are gone with the size-match fix in `requests.cpp`.
- **The one remaining warning,** seen in every configuration including TSan, was not a compiler warning. It was Apple ld's "ignoring duplicate libraries" for `feat_agent`, `feat_flows` and `feat_publish` (a dependency cycle repeated on the link line) when linking `test_feat_imagegen`. The fix is the same as `astrala-server` and `test_app` already use: `LINKER:-no_warn_duplicate_libraries` on `test_feat_imagegen`, for Apple only. This is a linker diagnostic, not a `-Wno-*` compiler flag. After relinking: 0 warnings in all four, and TSan rerun at 23 tests, 0 failed, no reports.
- **New tests:** `engine_is_bundled_only_and_setup_starts_nothing` and `via_run_is_treated_as_its_account`.
- **Final state, after the mutation loop and the test hardening below:** all four configurations were rebuilt and each run twice. 23 tests, 0 failed checks, 0 warnings, no sanitizer reports, no stray fake processes.
- **Two test-only defects found by running repeatedly (fixed):**
  - The G10 test checked that `/tmp/astrala-wp21-escape` does not exist without removing it first. A file left by the "G10 writes" mutant made the real code fail. The test now removes its probe before the run.
  - The Python-row compatibility test inserted a row dated 2023, which the retention purge in maintenance could delete mid-test under ASan. The row is now dated now; the columns are unchanged. The remote endpoint path is covered by the Python `test_media.py`.

### 2. Mutation loop
Script: `/private/tmp/claude-501/s/597798690409/scratchpad/mut/mutate.py <builddir> [names]`. Each mutant removes one check, rebuilds `test_feat_imagegen` in `build-wp21` (Debug, nothing else building) and runs the named test (exit code != 0 or a 90 s hang means killed). The source is restored afterwards (verified with `git status`).

Two flaws in the first runs were fixed before the final run:
- A mutant that did not compile with `-Werror` let the old binary run. The binary is now deleted before each build.
- macOS's GNU make 3.81 compares mtimes to the second, so a restore and the next write of the same file within one second kept a stale object. The script now waits 1.2 s around writes.

Final run (all 17 mutants):

| Mutant (check removed) | File | Test | Result |
|---|---|---|---|
| G2 refuse `<lora:>` in requests | requests.cpp | g2_* | killed |
| G2 strip tags in argv | requests.cpp | g2_* | killed |
| safe weights (`require_safe_file`) | requests.cpp | weights_* | killed |
| G8 header cap on input pictures | requests.cpp | g8_* | killed |
| G10 `(deny network*)` | engine.cpp | g10_* | killed |
| G10 `(deny file-write*)` | engine.cpp | g10_* | killed |
| G4 time limit | engine.cpp | g4_cancel_* | killed |
| G4 stop the tree (replaced by SIGKILL to the child only) | engine.cpp | g4_cancel_* | killed (see below) |
| job ownership in `get` | service.cpp | ownership_* | killed |
| gallery row ownership (`AND user_id`) | service.cpp | ownership_* | killed |
| G5 daily quota | service.cpp | g5_* | killed |
| X8 storage cap | service.cpp | x8_* | killed |
| X4 usage charged to the principal | service.cpp | x8_* | killed |
| G11 engine line kept for admins only | service.cpp | g11_* | killed |
| `O_NOFOLLOW` on outputs | engine.cpp | outputs_* | killed |
| bundled-only engine (`can_install_engine`) | routes.cpp | engine_is_bundled_* | killed |
| folder identity at open | engine.cpp | outputs_* | **survived** alone |

Checks no test catches alone:
- **Folder identity.** It is two layers: the device/inode check when the folder is opened, and the re-check after reading. The test swaps the folder before reading, which either layer refuses, so removing one survives. Removing both fails `outputs_only_regular_images_from_the_job_folder` (run by hand). A swap between the two checks would need a test hook inside `collect_outputs`, and I did not add one.
- **G4 tree, before this round.** The fake's grandchild stayed in the child's process group, which `proc` kills whenever it reaps the leader. So the "SIGKILL to the child only" mutant used to survive. The fake's grandchild now calls `setsid()`, which only the descendant walk (`stop()` → `kill_tree`) reaches, and the mutant is killed. The real code passes with it.
- **Folder-swap test.** It now also writes a valid `out_00.png` into the swapped-in folder, with a control read of the real folder first. Before, the replacement folder was empty, so the test proved nothing.

### 3. `/v1/rerank`
The route is this package's (Python `features/imagegen.py` `v1_rerank`). It does **not** go through `SchedulerView::rerank`, because Python's route does not use providers. Python's route works like this:
1. It picks a local GGUF reranker from the hub cache (`_rerank_model` over `local_rerankers`, with the `rerank_model` setting).
2. It runs it through `imagegen.Reranker`: one `llama serve --rerank -m <gguf> --host 127.0.0.1 --port <free> --api-key <per-launch>` child, stopped after the idle time.
3. It posts `{query, documents}` to that child's `/v1/rerank`.

`SchedulerView::rerank` is `rerank.model_scores`, which knowledge search uses against a provider's endpoint. Serving `/v1/rerank` through it would change the meaning of `model` (a provider model instead of a downloaded GGUF) and the 404/503 texts.

What is missing in C++ is a rerank-mode launcher in feat_localmodels next to `LlamaCppProvider`. It would take:
- a GGUF path;
- `llama_binary(LlamaRuntimeConfig)`;
- the same Seatbelt profile and guardian;
- `--rerank` plus a per-launch API key on loopback;
- an idle reaper (Python's `Reranker.reap`).

It would return a loopback endpoint that this route could call. `llama_binary` and the server supervision already exist in `feat_localmodels/llamacpp.hpp`, but nothing starts a server in rerank mode.

Until that exists, the route behaves as follows:
- It validates exactly as Python: `_guard`, the query/documents/top_n texts, and `_rerank_model`'s 404 "No such reranker." / 503 "No reranker is downloaded. ...".
- It checks the key's model list.
- It then answers 503 "llama.cpp is not installed, so reranking is not available.", which is Python's text when `llama_binary()` finds nothing.

### 4. Engine install: bundled only (lead decision)
- `POST /api/imagegen/setup {"what":"engine"}` (admin) starts nothing: no download, no git clone, no build, no process, no thread. It answers 200 `{"ok":true,"setup":{...}}`, the same shape as Python:
  - with no engine: state `"error"` and detail "The image engine (stable-diffusion.cpp) ships with Astrala, and this copy has none. Reinstall Astrala to get it back; it is not downloaded or built from the Create page.";
  - with an engine: state `"done"` and "... ships with Astrala and is installed.".
- `GET /api/imagegen/status` (admin) reports `can_install_engine: false` and the same text in `engine_install_note`, so the Create page shows no install button.
- The `engines_policy` helper is gone. The video setup route has no engine path. A job without an engine still gets Python's 503 text.
- Test: `engine_is_bundled_only_and_setup_starts_nothing`. It checks that a non-admin gets 403, the state and text with and without an engine, that the setup state is still `error` 300 ms later (nothing running in the background), and that the engines folder is unchanged.

### 5. Python suites against one binary with every package
- **Setup:** one binary, `cpp/build-wp21/src/server/astrala-server`, built with every package. Scratch `ASTRALA_DATA=.test-data/cpp-wp21/py/data`, holding a `config.json` with `{"llama_app_imported": true}`; `HF_HOME` under `.test-data/cpp-wp21/hf`.

  | Suite | Result |
  |---|---|
  | `test_media.py` | 5/5 |
  | `test_imagegen_server.py` | 8/8 |
  | `test_videogen_server.py` | 5/5 |
  | `test_threed_server.py` | 5/5 |
  | `test_ui_media.py` | 2/2 |
  | `test_ui_create.py` | 4/4 |
  | `test_ui_create_video.py` | 3/3 |

- 32/32 passed, so there are no red assertions to attribute. The earlier UI failures were the `/api/appx/*` 404s of the absent feat_appmgmt, and they are gone.

### 6. `Via::run` (core item 31)
This package never branches on `via`. Every decision is keyed by the account id or by the key record:
- **Daily image and video quotas:** by `user_id` (ledger and `videogen_usage`).
- **Storage cap:** `check_storage(user)`, in server mode, for every caller.
- **Per-account files:** stored under the account; every lookup uses the account id.
- **Key model list:** only when `v1_principal` returned a key record, i.e. a personal key on `/v1`. A run never reaches HTTP, because the pipeline drops a run principal.
- **Usage:** charged to the principal handed in (`ImageMaker::generate`). A run is charged as its account.

A run therefore gets exactly a session's limits and never more. `session_principal()` is only the fallback for jobs queued without a principal (the Create page). New test `via_run_is_treated_as_its_account`: a `Via::run` principal through `ImageMaker` is stored under its account, invisible to another account, refused 429 once the account's daily quota is used (the session then sees the same count), and refused 507 by the storage cap.

### 7. Sandbox additions a real Metal run may need (to verify under the GPU lock; not applied)
The current profile is `(version 1) (allow default) (deny network*) (deny file-write*)`, plus write access to the job folder, `/dev/null`, stdout/stderr and ttys. Reads, Mach lookups (`com.apple.MTLCompilerService`), IOKit and XPC are allowed by default, so only writes can be missing. For each candidate, verify it with `log stream --predicate 'sender == "Sandbox"'` during one real run, and add it only if a denial shows up:
1. **Metal shader/pipeline cache of the process:** `<DARWIN_USER_CACHE_DIR>/com.apple.metal/sd-cli/` (`libraries.data`, `functions.data`, `*.maps`).
   - Narrowest rule: `(allow file-write* (subpath (string-append (param "CACHE") "/com.apple.metal/sd-cli")))`, with `CACHE` = `confstr(_CS_DARWIN_USER_CACHE_DIR)` without its trailing `/`, passed with `-D`.
   - Most of these writes are usually made by `MTLCompilerService` in its own process, outside this sandbox, so they may need nothing.
2. **The GPU-family cache folder:** `<DARWIN_USER_CACHE_DIR>/com.apple.metal/<GPU id>_<build>/` (e.g. `16777235_322`). Rule: `(allow file-write* (regex #"^<CACHE>/com\.apple\.metal/[0-9]+_[0-9]+/"))`.
3. **`file-write-create` of the `com.apple.metal` and `sd-cli` folders themselves**, on the first run only. Rule: `(allow file-write-create (literal "<CACHE>/com.apple.metal") (literal "<CACHE>/com.apple.metal/sd-cli"))`. Better: have the server create them, mode 0700, before the job starts.
4. **ggml's Metal library compile:** sd-cli's ggml embeds its `.metal` source and compiles at start. Only a build with `GGML_METAL_EMBED_LIBRARY=OFF` reads `default.metallib` next to the binary (a read, already allowed).
5. **Temporary files:** `TMPDIR` already points into the job folder. If a denial names `<DARWIN_USER_TEMP_DIR>`, fix it by also setting `DARWIN_USER_TEMP_DIR`/`TMPDIR` for the child, not by allowing writes there.

Nothing under `~/Library` beyond `<CACHE>/com.apple.metal` should be opened. Network stays denied.

### Round 3 (2026-12-09): key model list before availability; the update policy before the bundled-only answer
**What was wrong**
- `/v1/images/generations` answered 503 "No image model is set up" before it checked the key's model list. This let a restricted key learn whether any image model is set up. `/v1/rerank` checked the key only after its 404/503, so a restricted key could probe which rerankers exist. Python runs `_check_key_model` after `pick` on this route, but the security rule is that authorisation comes first. The `test_server_mode` test expects 403.
- `POST /api/imagegen/setup {"what":"engine"}` gave its bundled-only 200 without consulting the update policy. Python checks `engines.policy(cfg)` first: in a container, or in server mode without `[updates] allow = true`, the answer is 403 with the policy's text.

**Changes**
- `src/feat_imagegen/routes.cpp`:
  - New `check_key_models(caller, requested, resolved)`. For a key with a model list, the requested id (when the request names one) and the resolved id must both be on the list. When nothing resolves, `model_allowed(key, "")` is false, so the answer is 403.
  - `/v1/images/generations`, `/v1/images/edits` and `/v1/rerank` now run, in order: `v1_principal` (key validity, surface, rate and daily-token limits), `account_quota` (server mode), input validation, the key model list against the requested and resolved model, then availability (503/404) and model capability (400).
  - `engines_policy` is back. Setup with `what=engine` answers 403 with its reason first (container, or server mode without updates). Only then comes the bundled-only answer: nothing is downloaded, cloned or built. The admin status gives `engine_install_note` = the policy's reason when changes are not allowed; `can_install_engine` stays false.
- The Create API (`/api/imagegen/jobs`, `/api/videogen/jobs`) cannot be reached by an API key over HTTP (`key_may_use_app`). The one in-process path for keys is the selftools management tools (core item 34), and `feat_selftools/execute.cpp` (`model_route`) checks the key's model list before it dispatches. So authorisation also comes first there.
- `tests/feat_imagegen/security_test.cpp`:
  - New `engine_setup_follows_the_update_policy_first`, in server mode: a user gets 403; the admin gets 403 with "[updates] allow = true"; the status shows the policy note; a user's status has no `can_install_engine`; nothing is running.
  - `engine_is_bundled_only_and_setup_starts_nothing` now runs in local mode, where the policy allows.
- `tests/feat_imagegen/test_v1_key_order.py` (new, pytest against the binary through the shared `ServerMode` harness). It uses a key limited to `no-such-provider::*`, a key limited to `ollama::fake-img`, and a key limited to `local::*`:
  - With nothing set up, the narrow key gets 403 on generations (with and without `model`), edits and rerank (with and without `model`). The session gets 503 / 404 on the same requests.
  - The allowed key naming a model outside its list gets 403.
  - With the remote model set up, the narrow key gets 403 on generations and edits. The allowed key gets 200 on generations, and on edits the capability answer, 400, not 403.
  - On rerank, a key allowed `local::*` that names a missing reranker gets past authorisation to Python's 404.

**Remaining wire difference**
- When the policy allows changes, Python answers 200 and starts the pinned-release install (state "running"). Here the answer is 200 with state "error" (no engine: "ships with Astrala ... Reinstall Astrala") or "done" (engine present), and nothing starts.
- On `/v1/images/generations` with nothing set up, a key with a model list now gets 403 where Python gives 503. That is the intended security order.
- A `/v1/rerank` case with an available reranker outside the key's list is not tested: no reranker can be "downloaded" in the test hub without the rerank launcher.

**Results** (`build-wp21` rebuilt from an empty folder after core items 33–34, every package; scratch `ASTRALA_DATA=.test-data/cpp-wp21/py3/data` with `{"llama_app_imported": true}`)
- `test_server_mode.py`: 12/12 passed, including `test_model_restricted_key_on_every_model_endpoint`.
- `test_round5_supply.py`: all passed, including `test_sup7_image_engine_install_follows_the_update_policy`.
- `test_v1_key_order.py` 1/1, `test_media.py` 5/5, `test_imagegen_server.py` 8/8, `test_ui_create.py` 4/4.
- `test_feat_imagegen`: 24 tests, 0 failed checks, 0 warnings in all four configurations (Debug rebuilt from an empty folder; ASan/UBSan, Release and TSan rebuilt after the core header changes). No sanitizer reports.
