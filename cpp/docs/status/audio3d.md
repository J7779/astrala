> 2026-12-10: MLX, the Python model helpers, local text-to-speech and 3-D were removed; see media-engines.md for the current state (it supersedes this file where they differ).

# feat_audio3d (WP-22): status

Library `astrala_feat_audio3d` (`cpp/src/feat_audio3d/`). It is a FeatureSet with three features: `threed` (order 121), `audiogen` (122) and `audioin` (123). It ports `astrala/{audiogen,audioin,threed}.py` and `astrala/features/{audiogen,audioin,threed}.py`. The models run in helper processes. This library owns the routes, job queues, storage, quotas, limits and the calls to the helpers.

## Routes served (all 30 Python routes, same paths, status codes, texts and JSON fields)

**audiogen**
- `GET /api/audiogen/status`
- `POST /api/audiogen/jobs`, `GET /api/audiogen/jobs`, `GET /api/audiogen/jobs/{jid}`, `POST /api/audiogen/jobs/{jid}/cancel`
- `GET /api/audiogen/items`, `GET /api/audiogen/items/{iid}`, `GET /api/audiogen/items/{iid}/audio` (`fmt=wav|m4a`, `download`), `DELETE /api/audiogen/items/{iid}`
- `GET /api/audiogen/voices`, `POST /api/audiogen/voices` (multipart), `PATCH /api/audiogen/voices/{vid}`, `GET /api/audiogen/voices/{vid}/audio`, `DELETE /api/audiogen/voices/{vid}`
- `POST /api/audiogen/setup` (admin)

**audioin**
- `GET /api/audioin/status`
- `POST /api/audioin/clips` (raw body, `?name=`), `GET /api/audioin/clips/{cid}`, `GET /api/audioin/clips/{cid}/audio`, `DELETE /api/audioin/clips/{cid}`

**threed**
- `GET /api/threed/status`
- `POST /api/threed/setup` (admin)
- `POST /api/threed/jobs`, `GET /api/threed/jobs`, `GET /api/threed/jobs/{jid}`, `POST /api/threed/jobs/{jid}/cancel`
- `GET /api/threed/models`, `GET /api/threed/models/{mid}`, `DELETE /api/threed/models/{mid}`, `GET /api/threed/models/{mid}/file/{fmt}`

Policy rules, schema strings (`schema_*.sql.inc`, copied from Python) and maintenance keys are verbatim:
- maintenance keys: `audio_deleted`, `audio_clips_deleted`, `threed_models_deleted`
- policy rules: `ANY` = `app::kAnyMethod`

File replies use Python's headers:
- `X-Content-Type-Options: nosniff`
- `Content-Security-Policy: default-src 'none'; sandbox`
- `Cache-Control: private, max-age=3600` for audio items and voices, `max-age=86400` for clips and 3-D files
- `Content-Disposition`:
  - audio items: `inline` or `attachment; filename="astrala-<id8>.<fmt>"`
  - voices: `voice-<id8>.wav`
  - clips: `inline; filename="audio.wav"`
  - 3-D files: `attachment; filename="astrala-3d-<id8>.<fmt>"`
- Range and 206 through `FileBody`.

Before any path is built, ids are checked: `media_id_ok`, `[A-Za-z0-9_-]` with length limits, and only the formats `glb|obj|stl` and `wav|m4a`.

## API for other packages (`cpp/include/astrala/feat_audio3d/audio3d.hpp`)
Header-only interfaces in namespace `astrala::feat_audio3d`; include the header, no link dependency. The services are provided when the first of the features `threed` / `audiogen` / `audioin` installs, so look them up after install (at request time or in a later install), and treat a null result as "package not in the build".

Offered by this package:
- `auto speech = svc.find<feat_audio3d::SpeechService>();` (WP-10, `/v1/audio/speech`): `speak(principal, model_id, text, voice, timeout_seconds)` returns `Result<std::string>` WAV bytes. It allows built-in voices only, charges the caller by audio seconds and does not keep the result.
- `auto input = svc.find<feat_audio3d::AudioInput>();` (WP-10 and the agent): `attach(message, ui_message, user, audio_ok, mark_used, info)` / `turn_event(info)` port `audioin.attach` / `turn_event` for the chat and `/v1` message builders.
- `auto jobs = svc.find<feat_audio3d::GenerationJobs>();` (WP-21, `/api/admin/generation/jobs`): `admin_list()` / `admin_cancel(kind, id)` for kinds `"audio"` and `"3d"`. Entries have the fields of `_admin_job`, `error_detail` included. Errors: 404 "No such job", 409 "This job has already finished.".

Looked up by this package on every use; provide them in your own install with `svc.provide<feat_audio3d::X>(ptr)` (all optional, behaviour without them in brackets):
- `svc.provide<feat_audio3d::MediaEngine>(...)` (WP-10): speech-to-text and unloading engines. [Clips are stored with `stt_error` "Speech-to-text is not set up."; `/api/audioin/status` says `"stt": false`.]
- `svc.provide<feat_audio3d::UsageRecorder>(...)` (WP-10): `server._v1_record` with the per-key hooks. [The `replies` row is written directly.]
- `svc.provide<feat_audio3d::ImageMaker>(...)` (WP-21): text-to-3D pictures and gallery sources. [503 "Text to 3D needs an image model; none is ready." / 404 "No such image".]

Functions (link `astrala_feat_audio3d`; they run the sandboxed `astrala-media-probe` child, never decode in the server process):
- `feat_audio3d::probe_audio_child(const std::filesystem::path& work, std::span<const std::uint8_t> data, double max_seconds = 300)` returns `Result<AudioProbe>`. It gives "limit" (413) over the cap.
- `feat_audio3d::decode_wav_child(work, data, std::uint32_t rate, double max_seconds = 300)` returns `Result<std::vector<std::uint8_t>>`: 16-bit mono WAV. The output read is bounded to the cap's worth of samples, and more is "limit" (413). The cap must be in (0, 86400]; anything else is "invalid".
- `feat_audio3d::audioin::sniff(data)`, `normalize(work, data, fmt)` returning `Result<Normalized{wav, seconds}>`, and `transcript_block(name, seconds, text)`.
- Constants `audioin::kMaxUploadMb`, `kMaxSeconds`, `kMaxClipsPerMessage`, `kMaxClipsPerRequest`, `kRate`.

Private (not in the public header): `EnginePolicy` (the Engines page policy for the 3-D engine install; `common.hpp`). [`can_change` false.] The engine install is not ported anyway (see Changes), so it only decides between 403 and 503.

Also used from the local-models package when it is in the build: `svc.find<feat_localmodels::LocalModels>()` for `hub` + `library` (set-up downloads, other speech models), `llamacpp` + `presets` (`audioin.native`).

## Round-6 fixes ported (each has a test)
- **G1:** the audio duration is probed before any decoding, in the sandboxed `astrala-media-probe audio-info` child (network denied, writes denied, CPU limit).
  - Over 300 s: 413 "The audio is longer than the limit of 300 s.".
  - A voice reference over 180 s: 400.
  - Only then does the child decode (`audio-wav RATE 1`); the WAV it returns is checked by our own reader.
- **X7:** speech-to-text is charged 25 tokens per audio second (`prompt_tokens = ceil(seconds*25)`).
- **G7:** voice enrolment checks, in order: `_prepare_run` (rate limit and quota), then the 20-voice cap (429), then the multipart check, then the body read, then the probe and decode.
- **G9:** voice names `[A-Za-z0-9_-]{0,64}`, language names `[A-Za-z_-]{0,16}`.
- **G3/G5:** voice files and the per-day quota keys are handled by feat_dataops `userdata.cpp`, already in the tree. Voices go with "delete my data"; `threed_ledger` and kv quota keys are kept. Not re-implemented here.
- **X8:** `media_storage_mb` per account in server mode gives 507 with Python's text. It is checked on audio and 3-D submit.
- **G4:** job time limits come from `generation_max_seconds_audio` / `generation_max_seconds_3d`, defaulting to 3600 s. At the limit the process group is killed (legacy worker) or the helper is killed (protocol v1). The job error is "The job took longer than the limit of N min and was stopped.".
- **G11:** an engine error line goes to the log and to `error_detail` only (admin list). The account sees Python's generic text.
- **`/v1` speech:** results are not kept.
- **One heavy generation at a time:** `feat_providers::heavy()`, the shared FIFO ticket gate, whenever `astrala_feat_providers` is in the build. The CMake check is deferred to the end of configure; it is on in every configuration listed below. Without feat_providers a private `proc::HeavyGate` with the same FIFO semantics is used. A cancel while waiting works through the job's `stop_token`.

## Engines
- **Speech and music:** `ASTRALA_AUDIOGEN_WORKER` set means the legacy one-shot worker via `feat_helpers::run_legacy_worker` (the test fakes). Otherwise the `audiogen` helper via `HelperHost::once()`:
  - `out` is in the helper's `temp_dir()`;
  - a voice reference is copied into it;
  - `ASTRALA_HELPER_WRITE_DIR` is the account's voice folder, for the `cond_cache`;
  - the output is read through `feat_helpers::contained_file`.
- **3-D:** `ASTRALA_THREED_WORKER` set means the legacy CLI worker (arguments, `@@ {json}` lines, stderr merged; the Python integration and UI tests use it with `tests/fake_threed_engine.py`). That is not the stdin-JSON format `run_legacy_worker` handles, so it runs through `run_child`, which is `proc::Process` wrapped by `proc::wrap_in_sandbox` with the helpers' own profile (`ProcessHelperHost::sandbox_profile(job folder, no writable folder, no network)`), in a new session, with the whole process group stopped on cancel and at the time limit. Otherwise the `threed` helper via `once()` with the 3-D engine's Python. Every file the helper names is opened through `contained_file`. Before either, the two weight files must pass `feat_localmodels::require_safe_file`.

## Verified against Python
- **Data, both directions:** `cpp/tests/feat_audio3d/crosscheck.py`, local mode on port 18911, on scratch `.test-data/cpp-wp22/crosscheck`:
  - Python writes items, voices, clips and 3-D models (rows with the Python SCHEMA, files with `media.save_file`). The C++ server returns JSON equal to Python's `public_item`, `public_voice` and `public_model`, and the same file bytes.
  - The C++ server writes an item (legacy fake worker), a voice and a clip. Python's `public_item` / `audioin.public` give the JSON the server returned; `media.find_file` finds the files; the WAVs open with `wave`. The params JSON, consent text, ledger owner and kv quota key (`audiogen:seconds:owner:<date>`) also match.
  - Result: `python -> c++: ok`, `c++ -> python: ok`.
  - Command: `ASTRALA_SERVER_BIN=cpp/build-wp22/src/server/astrala-server .venv/bin/python -I cpp/tests/feat_audio3d/crosscheck.py`
- **Python HTTP tests against the binary**, with the build including feat_auth, feat_agent, feat_chats and feat_providers:
  - Command pattern: `ASTRALA_SERVER_BIN=$PWD/cpp/build-wp22/src/server/astrala-server .venv/bin/python -m pytest <file> -q -p no:cacheprovider`
  - `tests/integration/test_audiogen_server.py`: 3 of 4 passed. `test_v1_audio_speech_...` is waiting for WP-10 (`/v1/audio/speech` route; use `SpeechService`).
  - `tests/integration/test_threed_server.py`: 2 of 5 passed. The other three wait for WP-21 imagegen:
    - `test_status_and_setup_roles`: `image_ready`;
    - `test_upload_job_files_and_isolation`: the preview is served by `/api/media/files/{id}`;
    - `test_text_to_3d_two_steps_and_gallery_source`: needs `ImageMaker`.
  - `tests/integration/test_audioin_server.py`: the four failures wait for WP-10 and the agent wiring:
    - `stt` / transcript: needs `MediaEngine`;
    - the chat turn needs the agent to call `AudioInput::attach`;
    - `/v1` input_audio is WP-10.
  - `tests/ui/test_ui_create_audio.py`, `test_ui_create_threed.py`, `test_ui_chat_audio.py`: fail on console 404s and the Create page not opening. These pages load other packages' routes (imagegen / media / chat), so they are waiting for WP-21 and WP-10.
  - The Python harness picks OS-assigned free ports for these runs (not 18900–18949); the tests were not changed.

## Tests (`cpp/tests/feat_audio3d/`, executable `test_feat_audio3d`): 36 tests (first report: 25; the new ones are under Changes)
- **`unit_test.cpp` (9):**
  - parse messages match Python, number formatting included;
  - G9 names;
  - classifiers;
  - audioin text helpers;
  - 3-D image checks: 415 for a non-image, the 16–4096 side limits including a 100000×100000 header, 413 for size;
  - mutation loops with fixed seeds: 4000 mutated JSON bodies through both parsers (seed 22), 3000 mutated WAVs through sniff and the WAV reader (seed 2222).
- **`routes_test.cpp` (13):**
  - an ownership table over 17 per-object routes. For each, bob gets 404 for alice's object and anonymous gets 401; lists are empty for bob; alice's data is unchanged.
  - setup routes: 403 for a user;
  - traversal ids: 403/404;
  - file headers, Range 206, m4a;
  - hostile uploads:
    - text, empty, truncated and WebM input;
    - a header declaring hours: 415 from the probe;
    - a real 301 s file: 413, with no decode and no STT call;
    - path-like names cleaned;
    - 26 MB: 413;
    - voice: wrong type 415, 181 s 400, too short, no consent, non-multipart;
  - G7 order; X8 507 and the daily quota; G11; FIFO and single-runner with a mixed audio/3-D queue; owner and admin cancel (409/404); cancelling a running job; speak not kept; the pending limit; status shapes per role; audioin attach / turn_event (other account's clip is "missing"); local mode.
- **`helper_test.cpp` (3):**
  - audiogen through the real `ProcessHelperHost` (sandboxed) with `fixtures/fake_audiogen_helper.py`;
  - threed through the real `ProcessHelperHost` with `fixtures/fake_threed_helper.py`, including a helper that returns a symlink out of its folder, which is refused through `contained_file`;
  - legacy worker end to end over HTTP: done, engine failure hidden from the account, a 1 s time limit kills the worker within 15 s.
- **Results 2026-12-09** (all warning-free with the hardening flags and `-Werror`; `-j2`):
  - default `cpp/build-wp22`: 36 tests, 0 failed checks (full rebuild after the core header changes)
  - ASan/UBSan `cpp/build-wp22-asan`: 36 / 0, no sanitizer report
  - Release `cpp/build-wp22-rel`: 36 / 0
  - TSan `cpp/build-wp22-tsan`: 36 / 0, no ThreadSanitizer report
  - `crosscheck.py` against the default build: `python -> c++: ok`, `c++ -> python: ok`
- **Configure line:** `-DASTRALA_ONLY="base;http;db;crypto;proc;netclient;textlib;tls;media;app;server;docs;ws;license;feat_helpers;feat_providers;feat_localmodels;feat_audio3d"`, plus `feat_auth;feat_agent;feat_chats` for the Python runs.

No model was loaded, no generation run and nothing downloaded. Fake engines and helpers write tones and an empty GLB.

## Deliberate differences from Python
1. **Probing and decoding:** probe and decode run in the sandboxed `astrala-media-probe` child. A WAV whose RIFF size contradicts the file length is refused by the probe as unreadable (415). Python's decoder would report the declared length (413). Either way it is refused before decoding.
2. **m4a twin:** always written, by `media::encode_m4a_aac`; Python needed `afconvert`. `"m4a": true` in status.
3. **Model safety:** `feat_localmodels::require_safe_dir(folder, label, strict=true)`; Python's audio path uses `strict=False`, which tolerates stray code files and `auto_map`. Strict is used here because the set-up filter never downloads code, so a code file in a pinned snapshot did not come from Astrala; it is refused (fail closed).
4. **Set-up download folder:** the downloader writes to the library's download root (the user's download folder when set, else the HF cache); Python's `snapshot_download` always used the HF cache. Both roots are searched for snapshots.
5. **Set-up error texts:** `"<repo>: <message>"` instead of Python's `"<ExceptionType>: <message>"` (cut to 400 characters).
6. **audioin's 15-minute sweep loop:** runs as daily maintenance plus the per-account sweep after uploads (at most every 10 min per account). There is no separate timer thread.
7. **`prepare_run` without the agent package** (server mode): 503 "The agent is not available in this build." (fail closed). Local mode does not call it, as in Python.

## Not implemented (marked `NOT IMPLEMENTED` in the code)
- Nothing. The 3-D engine install is refused on purpose (see Changes, item 2).

## Limits and constants
- **Audio jobs:** text 5000, caption 1000, lyrics 4000, voice upload 15 MB.
- **Voice references:**
  - 5–60 s of speech, at most 180 s raw;
  - 20 voices per account;
  - 3 pending audio jobs per account.
- **Audio clips:**
  - 25 MB and 300 s per clip;
  - 4 per message, 8 per request;
  - 512 MB per account.
- **3-D:**
  - prompt 2000;
  - upload 20 MB;
  - picture sides 16–4096;
  - 200000 faces;
  - 2 pending jobs per account.
- **Engine and child processes:**
  - engine line cap 400;
  - child line cap 1 MiB;
  - stop grace 5 s;
  - probe timeout 60 s, probe input 64 MiB.
- **Defaults:**
  - `media_storage_mb` 10240;
  - `audiogen_tokens_per_second` 25;
  - `threed_tokens_per_model` 2000.

## Files
- `cpp/include/astrala/feat_audio3d/audio3d.hpp`
- `cpp/src/feat_audio3d/`:
  - `CMakeLists.txt`
  - `common.hpp/.cpp`
  - `setup.hpp/.cpp`
  - `audiogen.hpp/.cpp`
  - `audioin.hpp/.cpp`
  - `threed.hpp/.cpp`
  - `routes.hpp/.cpp`
  - `register.cpp`
  - `schema_{audiogen,audioin,threed}.sql.inc`
- `cpp/tests/feat_audio3d/`:
  - `main.cpp`
  - `a3support.hpp`
  - `unit_test.cpp`
  - `routes_test.cpp`
  - `helper_test.cpp`
  - `safety_test.cpp`
  - `setup_test.cpp`
  - `legacy3d_test.cpp`
  - `probe_test.cpp`
  - `settings_test.cpp`
  - `crosscheck.py`
  - `fixtures/{legacy_audio_worker,fake_audiogen_helper,fake_threed_helper,legacy_threed_probe}.py`
- No change under `tests/`, so there is no patch file.

## Settings keys (for the core's feature defaults)
Python adds these with `DEFAULT_SETTINGS.setdefault` in `install`, so `PUT /api/settings` keeps them. Python has no range check for any of them (`update_settings` only checks `permission_mode` and `retention_days`); readers convert with `float(v or 0)` / `int(v or 0)`, and the meaning of 0 is given below. The C++ readers (`setting_number`) do the same; a non-number counts as 0.

| Key | Owner | Python default | Meaning / range as read |
|---|---|---|---|
| `audiogen_daily_seconds` | audiogen | `0` | seconds of generated audio per account per day; `<= 0` = no limit |
| `audiogen_tokens_per_second` | audiogen | `25` | usage tokens charged per audio second; `<= 0` = not charged |
| `threed_tokens_per_model` | threed | `2000` | usage tokens charged per 3-D model; `<= 0` = not charged |
| `threed_daily_models` | threed | `0` | 3-D models per account per day; `<= 0` = no limit |

Read by this package but registered by the media feature (`astrala/features/media.py SETTINGS`; whoever ports it registers them): `media_storage_mb` `10240` (X8 cap, server mode; `<= 0` = no cap), `media_stt_max_seconds` `3600` (`<= 0` = 3600), `generation_max_seconds_{image,video,3d,audio}` `0` (`<= 0` = the defaults 1800 / 7200 / 3600 / 3600 s).

## Requests for the lead
0. **Media probe program (`cpp/src/media/probe_main.cpp`, media library; not my file): a seconds cap argument.** Needed so clips between 300 s and `media_stt_max_seconds` are decoded in the sandboxed child. `decode_wav_child` / `probe_audio_child` already pass the cap as a trailing argument whenever it is not 300; today's probe ignores it, so they fail closed ("limit" for anything over 300 s) until this lands. The exact change:
   - usage line and header comment: `audio-info [MAX_SECONDS]` and `audio-wav RATE CH [MAX_SECONDS]`.
   - Add a parser for a positive decimal no larger than 86400. Use `std::from_chars` into a double and refuse non-finite values, `<= 0` and `> 86400`, with exit 64. The parent sends `{:.3f}`.
   - `audio-info`: `const AudioLimits lim{.max_input_bytes = kMaxInput, .max_seconds = cap.value_or(kAudioMaxSeconds)};` then `probe_audio(data, lim)`.
   - `audio-wav`: accept `args.size() > 3` as today, read `args[4]` when `args.size() > 4`, and call `decode_audio(data, *rate, ch, lim)` with the same `lim`. `decode_audio` already enforces `max_seconds` on the header and while samples arrive, so a lying header cannot grow the child past the cap.
   - `kCpuSeconds` (60) stays. A long compressed clip that needs more CPU fails as "timeout", which is closed. Raise it only if 3600 s AAC decodes are seen to need it.
   - With that in place, feat_apicompat can call `decode_wav_child(work, data, media::kSttRate, stt_cap)` for every accepted clip and delete its in-process `media::decode_audio` branch in `decode_capped` (media.cpp).
1. (Done: the header moved, see "API for other packages".)
2. **Core settings defaults:** wire the table in "Settings keys" when features can register defaults. Until then they can only be set in `config.json` (reads work).
3. **WP-21:** serve the 3-D preview and input pictures at `/api/media/files/{id}`, and provide `ImageMaker` (`image_row`, `generate`, `available`).
4. **WP-10:** route `/v1/audio/speech` to `SpeechService::speak`. Call `AudioInput::attach` / `turn_event` from the chat and `/v1` message builders, and have the agent package do the same.
5. **Server link warning:** linking `astrala-server` warns "ignoring duplicate libraries: libastrala_app.a". It comes from `cpp/src/server/CMakeLists.txt` linking several feature libraries; it is not a compiler warning.
6. **Other packages' state** at the time of the run:
   - `cpp/tests/app/pipeline_test.cpp:416` (`Status` unqualified) breaks `test_app` in a full build;
   - `cpp/src/feat_agent/integrations.cpp` currently fails to compile (`override` of a non-virtual).

   Both are other packages' files; my targets were built individually.

## Changes since the first report (2026-12-09)
1. **Public header.** `cpp/src/feat_audio3d/audio3d.hpp` moved to `cpp/include/astrala/feat_audio3d/audio3d.hpp`. It now holds only `SpeechService`, `AudioInput`, `GenerationJobs`, `MediaEngine`, `UsageRecorder` and `ImageMaker`. `EnginePolicy` moved to the private `common.hpp`. The exact lookups are in "API for other packages".
2. **Set-up routes ported** (`setup.hpp/.cpp`) with `feat_localmodels::DownloadManager` through `svc.find<LocalModels>()->hub` / `library`. The downloader enforces: pinned 40-hex revisions only; size and SHA-256 / blob id checked before a file is visible; gated repositories refused; redirects only to Hub hosts; the token never sent to the file host; pickle content refused.
   - **`POST /api/audiogen/setup`:** lists the tree of the model and each companion repo at its pinned revision. It keeps what `snapshot_download` would keep: the allow patterns `*.json *.txt *.safetensors *.model *.jinja *.tiktoken`, minus pickle and code extensions, minus anything `downloadable()` refuses. `refs/main` is written when missing. The state texts are Python's ("Downloading <repo> (<size> GB)", "Installed <repo>@<rev10>"). The state appears as `setup` in the model list. While a setup runs, the running state is returned again. 404 "No such model."; 503 when the local-models package is not in the build.
   - **`POST /api/threed/setup` with `weights`:** downloads exactly the four `MODEL["files"]` at the pinned revision with no token (`token=False`). It fails if the tree does not list all four. step/detail match Python, including the per-file "Downloading <rel> (<x.xx> GB)" and the final "Model files downloaded".
   - **`engine` / `all` (not ported, on purpose):** after Python's 400 / 409 / 403 checks, the answer is 503 "Installing the 3D engine is not available in this build of the server. Set it up with the Python app, or point ASTRALA_THREED_PYTHON at it." Python's `install_engine` does three things:
     - creates a venv and runs `pip install` of the pinned LOCK list (wheels only, `--no-deps`, pinned versions plus FREEZE_EXTRA). That runs an installer and fetches code from PyPI.
     - runs `git init` / `git fetch` of the pinned `SRC_COMMIT` of the Hunyuan3D-2 source, checks `git rev-parse HEAD` equals the pin, and writes `installed.json`. That fetches code.
     - Per the brief, neither step is ported. Ported refusals: an unknown `what` gives 400, a running setup gives 409, and a policy that cannot change gives 403 with its reason.
3. **Model safety.** The simplified scan is replaced by `feat_localmodels::require_safe_dir(folder, label, strict=true)`. It runs in `models()` (an unsafe folder is not ready and carries `unsafe`) and again in `payload()` right before the folder goes to a helper (fail closed). The 3-D weights pass `require_safe_file` before either engine path. `other_speech` is filled from `Library::scan()`: items with task `tts`, not in the registry, whose `config.json` `model_type` is a folder in the helper venv's `mlx_audio/tts/models`, excluding kokoro. The entry fields are Python's.
4. **Legacy 3-D worker** (`ASTRALA_THREED_WORKER`). Kept, because the Python integration and UI tests use it. `run_child` now wraps it with `proc::wrap_in_sandbox` and the helpers' own profile, `ProcessHelperHost::sandbox_profile(job folder, none, no network)`. It already ran in a new session with a process-group stop on cancel and on the time limit.
5. **`audioin.native`** is ported:
   - llama.cpp: `LlamaCppProvider::props(name)["modalities"]["audio"]` when the model is loaded, otherwise the preset's `mmproj` read with `read_gguf_metadata` for `clip.has_audio_encoder` (cached by path and mtime);
   - LM Studio / custom / OpenAI: the provider's request features;
   - anything else: false.
6. **Settings keys** are listed with defaults and meaning in "Settings keys".
7. **Tests** (+7, 32 in all; `HF_HOME` and `HF_HUB_CACHE` point into `.test-data/cpp-wp22/<build>`, and `HF_TOKEN` is unset):
   - **`safety_test.cpp`:**
     - one case per refusal, each making the model not ready and the job request 503: pickle extension, pickle content, zip content, code file, `trust_remote_code`, `model_file`, `auto_map`, unparsable config, hidden folder, directory link out;
     - other speech models from a library scan (kokoro and unknown types left out, no `_path` in the public list);
     - the GGUF projector check, including truncation at every offset.
   - **`setup_test.cpp`:** a fake Hub (`cpp/tests/feat_localmodels/fake_hub.py`) on 127.0.0.1:18921–18923 with a loopback resolver; nothing reaches the internet.
     - audiogen downloads only allowed files at the pin and writes `refs/main`. The token goes to the API but never to the CDN. The model becomes ready from the download folder.
     - companion repo with corrupt bytes: error, the bad file never becomes visible;
     - gated repo: refused;
     - moved pin: refused, no fallback to main;
     - threed weights: the four files only, no token on any request;
     - engine / all: refused.
   - **`legacy3d_test.cpp`:** the legacy worker with `fixtures/legacy_threed_probe.py`.
     - It cannot write outside its job folder or connect to a loopback listener on 18924. Each check was confirmed to fail with the sandbox removed.
     - It finishes with a GLB via `tests/fake_threed_engine.py`.
     - On cancel, its grandchild process is gone.
8. **CMake:** `feat_localmodels` added to the library's DEPS. New sources: `setup.cpp` and the three test files.

### Second follow-up (2026-12-09)
9. **Public probe and audio-input functions** for feat_apicompat. These are declared in `audio3d.hpp`, with the signatures apicompat.md asks for plus a defaulted cap. apicompat can drop its copy in `local_speech.cpp` and stop including the private `audioin.hpp`.
   - `probe_audio_child(work, data[, max_seconds])` and `decode_wav_child(work, data, rate[, max_seconds])`, with `AudioProbe`;
   - `audioin::sniff`, `normalize` (with `Normalized`), `transcript_block` and the clip limits.
10. **Seconds cap.**
    - Both functions pass the cap to the child as a trailing argument when it is not 300.
    - The probe result is checked against the cap: over it is "limit" (413).
    - The decoder's output read from the child is bounded to `(ceil(cap) + 1) s * rate * 2 + 64 KiB`. The returned WAV is also checked against the cap itself (header slack 1 KiB).
    - The probe program is in the media library, so its side is a request ("Requests", item 0, with the exact change). Until it lands, a cap above 300 s fails closed in the child, and nothing is decoded in the server.
11. **Settings.** The core now has the keys in its defaults table. `settings_test.cpp` checks:
    - Python's defaults are shown;
    - an administrator sets each of the 8 keys this package reads through `PUT /api/settings` (200, kept);
    - an account gets 403 naming the key;
    - the package reads the new values (`settings_of`, `setting_number`, `job_limit`).
12. **Tests** (+4, 36 in all):
    - **`probe_test.cpp`:**
      - with a 10 s cap, a 9.5 s clip probes and decodes while a 10.5 s clip is "limit" from both functions;
      - bad caps (0, negative, 1e9, NaN) and a zero rate are refused;
      - a header that claims two hours over 4 KiB of samples is refused by both and by `normalize`;
      - a real 2-hour silent WAV (21.6 MB at 1.5 kHz) with a 3600 s cap is refused by both and by `normalize`. The peak memory of the test process grows by less than 160 MB.
      - That bound covers the per-call stdin copy of the input, which ASan's quarantine keeps alive, measured at +73 MB under ASan. Decoding that clip in the process instead was measured at +504 MB, and the check then fails.
    - **`settings_test.cpp`:** the settings checks above.
    - `crosscheck.py` against the rebuilt default server: `python -> c++: ok`, `c++ -> python: ok`.


### Third follow-up (2026-12-09)
13. **Over-the-cap status fixed.** Once the probe program took `MAX_SECONDS`, the child refused a clip over the cap itself, with exit 2 and `limit: ...` on stderr. `probe_refusal` gave every exit-2 refusal status 415. It now maps `limit` to 413 and every other refusal to 415. The child already tells the two apart (`cpp/tests/media/probe_args_test.cpp` checks exit 2 "limit"), so `probe_main.cpp` is unchanged.
    - `probe_test.cpp` now also checks that non-audio sent with a cap is 415 from both functions, and that an over-cap clip is 413 from `decode_wav_child`.
    - **Callers (read, not built here):** feat_apicompat's `child_error` in `media.cpp` maps by code: `limit` gives 413 "The audio is longer than N s", `unavailable` stays as it is, anything else gives 415. It no longer has an in-process decode branch, so nothing decodes in the server.
    - Results after a full rebuild (`-j2`, one at a time): `test_feat_audio3d` 36 tests / 0 failed checks and `test_media` 43 / 0 in each of default, ASan/UBSan, Release and TSan, with no sanitizer report.
