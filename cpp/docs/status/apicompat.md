# apicompat (WP-10): `feat_apicompat`

This package provides:
- the OpenAI-compatible `/v1` API;
- the Anthropic, Ollama and Responses API shapes;
- API-key limits, the request log, and the key and log admin routes;
- the speech, transcription, embeddings and media-file routes;
- the `MediaEngine`, `UsageRecorder` and `feat_mcp::V1Gate` interfaces for other packages.

It registers three features as one FeatureSet (`astrala_features_apicompat()`):

| Feature | Order | Python source |
|---|---|---|
| `apicompat_v1` | 48 | server.py, the OpenAI-compatible section |
| `media` | 100 | features/media.py |
| `apicompat` | 101 | features/apicompat.py |

The POLICY rows are copied verbatim:
- media: `(GET, ^/api/media/(status|files/[A-Za-z0-9_-]+)$, user)`
- apicompat:
  - `(ANY, ^/ollama(/|$), public)`
  - `(ANY, ^/api/apikeys(/|$), user)`
  - `(ANY, ^/api/apilog(/|$), user)`

The table `api_requests` and its 3 indexes are copied verbatim from `apicompat.SCHEMA` (`src/feat_apicompat/schema.sql.inc`).

## Routes

| Route | Python |
|---|---|
| `GET /v1/models`, `POST /v1/chat/completions` (stream and non-stream, tools, usage, input audio) | server.py `v1_models`, `v1_chat`, `_openai_messages`, `_v1_principal`, `_v1_record` |
| `POST /v1/messages`, `POST /v1/messages/count_tokens` | features/apicompat.py + api_anthropic.py |
| `POST /v1/responses` | api_responses.py |
| `GET\|HEAD /ollama[/]`, `/ollama/api/{version,tags,ps,show,chat,generate,embed,embeddings}` | api_ollama.py |
| `GET /api/apikeys`, `GET\|PUT /api/apikeys/aliases`, `POST /api/apikeys`, `PATCH\|DELETE /api/apikeys/{id}`, `GET /api/apilog`, `GET /api/apilog/usage` | features/apicompat.py |
| `GET /api/media/status`, `GET /api/media/files/{fid}`, `POST /v1/audio/transcriptions`, `POST /v1/audio/speech`, `POST /v1/embeddings` | features/media.py, media.py |

Not this package's routes:
- `/v1/images/generations` belongs to WP-21.
- `/v1/mcp` belongs to WP-11; it uses this package's `V1Gate`.

## Public header `include/astrala/feat_apicompat/apicompat.hpp`

- **Constants:**
  - `kMaxBody`, `kRetentionDays`, `kMaxLogRows`, `kPruneEvery`, `kAliasesKv`, `kMaxStops`
  - `kMaxEmbedInputs` 512, `kMaxEmbedChars` 32000
  - `kSttMaxUploadMb` 25, `kSttMaxSecondsDefault` 3600, `kSttTokensPerSecond` 25
  - `kMaxTtsChars` 8000, `kStorageMbDefault`, `kOllamaVersion` "0.12.0"
  - `kLogErrorChars` 200, `kLogUserAgentChars` 120
- **`shapes::` general:**
  - `surface_of`, `fnmatch_case` (`fnmatch.fnmatchcase` on code points), `model_allowed`
  - `openai_effort`, `responses_effort`
  - `StopScanner` (code points)
  - `openai_messages`
- **`shapes::` Anthropic:** `anthropic_to_internal`, `anthropic_effort`, `anthropic_count_tokens`, `anthropic_error_body`, `anthropic_sse`, `anthropic_usage`, `MessageStream`.
- **`shapes::` Ollama:** `ollama_chat_messages`, `ollama_images`, `ollama_params_of`, `ollama_model_details`, `ollama_now_iso`, `Collector`.
- **`shapes::` Responses:** `responses_to_internal`, `ResponseBuilder`.
- **`shapes::` OpenAI usage and finish:** `openai_usage`, `openai_finish`, `openai_tool_obj`.
- **`shapes::` media helpers:** `split_sentences`, `subtitles`, `safe_user`, `media_type`, `valid_file_id`, `stt_tokens`.
- **Outside `shapes`:**
  - files: `save_media_file`, `find_media_file`, `cleanup_media`, `save_data_url`
  - callers: `V1Caller`, `v1_principal`, `account_quota`, `v1_record`
  - log: `prune_log`, `tokens_used`

## Services this package offers (`svc.provide`)

- **`feat_audio3d::MediaEngine`:**
  - speech-to-text through the configured engine (local `SpeechEngine` or remote endpoint), capped by `media_stt_max_seconds`
  - `stt_available`
  - `unload_all`
- **`feat_audio3d::UsageRecorder`:** `_v1_record`, which writes the `replies` row.
- **`feat_mcp::V1Gate`:**
  - `check` runs the same per-key hook as the rest of `/v1`: access token, revoked/expired, surface, rpm, `tokens_day`. It uses only the header and works with or without feat_mcp.
  - `record` writes an `api_requests` row (surface `mcp`) and updates the key's token counter, so `tokens_day` counts `/v1/mcp` use.

## Services this package looks up at request time

- `feat_apicompat::Models`: a test seam. When absent, the package uses ProviderManager + PresetStore + `feat_chats::ModelContext`.
- `feat_apicompat::SpeechEngine`: a test seam. When absent, the package's own local engine is used (`local_speech.cpp`; see "Changes since the first report").
- `feat_localmodels::LocalModels`: its `Library::scan()` is where the local speech models come from.
- `app::HelperHost` (`svc.helpers().shared`): it runs the `mlx_speech` helper.
- `feat_audio3d::SpeechService`: the `/v1/audio/speech` requests for the Create audio models.
- `feat_publish::PublishApi`: handles `wk_`/`ws_` tokens on `/v1/chat/completions` and `/v1/models`. It is linked only when feat_publish is in the build; CMake checks this at the end of configure.
- `feat_auth::AuthCore`: key storage, lookup, `update_api_key` and `count_api_key_use` are reused, not re-implemented. feat_auth is the only writer of `api_keys`.

## Wire compatibility (acceptance test)

`cpp/tests/feat_apicompat/wire_compare.py`:
- **Setup:** Python server.py and the C++ binary run side by side in local mode on scratch data folders (`.test-data/cpp-wp10/wire/`). Both use the same fake upstreams from `tests/fake_openai_server.py`, on ports 19001–19003 for the fakes and 19010/19011 for the two servers.
- **Coverage:** 38 cases.
  - OpenAI: plain, tags model, stream, tools, tools stream, unknown model, bad body, models.
  - Anthropic: plain, stream, tools, tools stream, thinking, thinking stream, stop sequences, empty messages, missing max_tokens, bad JSON, count_tokens.
  - Responses: plain, stream with tools, stream text, previous id.
  - Ollama: root, version, tags, chat, chat stream with think and options, chat tools, generate, generate stream, empty generate (load), show, show missing, embed, embeddings, embed of a non-embedding model, bad messages.
- **Comparison:**
  - status and content type;
  - JSON field for field;
  - SSE event for event;
  - NDJSON line for line.
- **Normalised:** ids, timestamps and durations.
- **Excluded from the comparison:**
  - local GGUF/MLX folders in model lists, which come from other packages;
  - the JSON decoder's own message inside FastAPI's 422, which comes from the core.
- **Result:** 38/38 identical, against the WP-10 binary and against the full binary.

## Tests

`cpp/tests/feat_apicompat/` has 44 tests (third follow-up, 2026-12-09). All 44 pass in debug (build-wp10), ASan+UBSan (build-wp10-asan), Release (build-wp10-rel) and ThreadSanitizer (build-wp10-tsan). Each configuration was built from clean (`--clean-first`), with zero warnings and no sanitizer reports. Builds used `-j2`, one at a time. `test_media` (43 tests) passes in the same four configurations. `stream_test.cpp` and `speech_test.cpp` are described under "Changes since the first report".

- **`shapes_test.cpp` (12 tests):**
  - ports `tests/unit/test_apicompat.py`: translation, thinking to effort, tool_choice, invalid bodies, Anthropic event order and accumulation, hidden reasoning, stop reasons, StopScanner, Ollama messages, tool ids, options, Collector, Responses translation and events;
  - fnmatch and model restrictions;
  - media helpers, checked against Python output.
- **`routes_test.cpp` (16 tests), real HTTP with the real auth package and fake models:**
  - every shape answers;
  - each shape uses its own error body;
  - cross-origin is refused (and not logged);
  - a model-restricted key is refused on every model endpoint, including transcription and embeddings;
  - surfaces, rpm (429 + Retry-After), daily tokens and the key counters;
  - an API key never reaches the app API;
  - the request log holds no prompt, no key and no anonymous 4xx;
  - an anonymous large body gets 413 before the credential is checked;
  - the key admin routes: limits validation, PATCH, aliases, revoke;
  - speech is returned and never kept;
  - the 503 texts without an engine;
  - transcription: cap 413 before decoding, 25 tokens per second, json/text/srt/vtt/verbose_json, 400/415;
  - embeddings: float and base64, errors;
  - `/v1` input audio: 4 per message, 8 per request and base64 checks before the provider is called;
  - access-token mode on chat, messages, responses, embeddings, speech, transcriptions and models, with and without the token; a key alone is refused, and the token sent as `x-api-key` passes;
  - multipart: hostile shapes (unterminated, empty, traversal file name, no name, 70 kB header line, two files) and a **fixed-seed mutation loop of 300 mutated bodies** (flip, cut, insert, truncate). Each mutated body must get 200, 400, 413, 415 or 422, and the server is still serving afterwards.
- **`mcp_gate_check.cpp` (2 tests, built only when feat_mcp is in the build):**
  - a key over `tokens_day` gets the identical 429 answer on `/v1/mcp` and `/v1/chat/completions`;
  - gate records land in the log;
  - `/v1/mcp` follows the access-token rule.

### Python tests against the binary

The binary was built with: auth, authx, providers, helpers, audio3d, chats, agent, knowledge, imagegen, localmodels, appmgmt, mcp, publish, runs, workspace, actions, dataops, apicompat.

| Test file | Result | Notes |
|---|---|---|
| `tests/integration/test_api.py` | 22/22 | |
| `tests/integration/test_isolation.py` | 63/63 | |
| `tests/integration/test_apicompat.py` | 9/9 | includes the `--token` test |
| `tests/integration/test_audiogen_server.py` | 5/5 | |
| `tests/integration/test_audioin_server.py` | 4/4 | |
| `tests/integration/test_publish_smoke.py` | 7/7 | |
| `tests/integration/test_lanserve.py` | 7/7 | |
| `tests/security/test_pentest.py` | 19/19 | |
| `tests/security/test_round6_generators.py` | 27/27 | |
| `tests/security/test_server_mode.py` | 12/12 | includes `test_api_key_cannot_drive_the_app_api`, `test_model_restricted_key_on_every_model_endpoint`, `test_anonymous_large_body…` |
| `tests/ui/test_ui_api.py` | 3/3 | |
| `tests/integration/test_publish.py` | 16/16 | rerun 2026-12-09 |
| `tests/integration/test_media.py` | 5/5 | rerun 2026-12-09; the image package fixed its 503 on its own side |
| `tests/ui/test_ui_media.py` | not rerun | was 0/2 because of the same image 503 |

Rerun on 2026-12-09 against the new full binary: test_apicompat 9/9, test_audioin_server 4/4, test_audiogen_server 5/5, test_api 22/22, test_server_mode 12/12, test_publish 16/16, test_media 5/5. The other rows are from the first report.

## How streams end

All four formats are written as the model produces them. OpenAI, Anthropic and Responses since 2026-12-09; Ollama NDJSON since the third follow-up. See "Changes since the first report".

| API | Written | Content type | Ends with |
|---|---|---|---|
| OpenAI | incrementally | `text/event-stream; charset=utf-8` | the literal `data: [DONE]\n\n` (not sent after an abandoned stream) |
| Anthropic | incrementally | same | `event: message_stop`; after a provider error, an `error` event instead |
| Responses | incrementally | same | `event: response.completed`; after a provider error, an `error` event instead |
| Ollama | incrementally (`stream_bytes_event`) | `application/x-ndjson` | the final `"done": true` line; after a provider error, an `{"error": …}` line instead |

The bytes of a finished stream are identical to Python's: `wire_compare.py` now also compares the raw bytes of every event stream, with ids and times normalised.

## Deliberate differences from Python

- **An abandoned stream is charged.** When the client leaves before the provider reports usage, the output so far is charged at about 4 bytes per token (rounded up). Python charges nothing in that case. The row is written with status 200 and `stream` 1, as Python's middleware writes it.
- **Response headers of streams** come from the core: `Cache-Control: no-cache` and `X-Accel-Buffering: no` (Python: `no-store` from the guard). This now includes Ollama's NDJSON, which Python sends with `no-store` and no `X-Accel-Buffering`.
- **Remote speech-to-text:** a clip whose header can be probed and is over `media_stt_max_seconds` is refused with 413 before it is forwarded. When the endpoint reports no duration, the probed duration is charged (Python charges 0). Speech-to-text for `MediaEngine` and `/v1` input audio is charged by the measured length.
- **The request log** covers this package's routes, plus `/v1/mcp` through `V1Gate::record`. It matches Python row for row for refused keys and anonymous requests (`log_parity.py`, see "Changes since the first report"). `/v1/images/generations` is logged only if WP-21 logs it.
- **Local speech models** are checked with `require_safe_dir(strict=true)`. Python's MLX loaders use `strict=False`, so a stray code file or `auto_map` in the folder is refused here and tolerated there.
- **Local speech jobs** have the `audio` job time limit (`generation_max_seconds_audio`, default 3600 s). When it passes, the answer is 504 `timeout_message` and the helper's process group is killed. Python's in-process speech has no limit.
- **Remote voice names:** Python's `\w` accepts non-ASCII letters; here a non-ASCII remote voice name falls back to the default voice.

## Not implemented

Nothing in this package is marked NOT IMPLEMENTED as of the third follow-up (2026-12-09).

## Limits and constants

The `apicompat.hpp` constants are listed above. Internal ones:
- remote media timeout 300 s;
- remote answer cap 8 MB for a transcription and 256 MB for speech audio;
- clip limits come from `feat_audio3d::audioin`: 4 per message, 8 per request, 25 MB, 300 s.

## Files

- `cpp/include/astrala/feat_apicompat/apicompat.hpp`
- `cpp/src/feat_apicompat/`: `CMakeLists.txt`, `apicompat_internal.hpp`, `shapes.cpp`, `gate.cpp`, `routes_v1.cpp`, `routes_admin.cpp`, `media.cpp`, `local_speech.cpp`, `audioin_v1.cpp`, `mcp_gate.cpp`, `publish_hook.cpp`, `register.cpp`, `schema.sql.inc`
- `cpp/tests/feat_apicompat/`: `main.cpp`, `fakes.hpp`, `shapes_test.cpp`, `routes_test.cpp`, `stream_test.cpp`, `speech_test.cpp`, `mcp_gate_check.cpp`, `fixtures/fake_speech.py`, `wire_compare.py`, `log_parity.py`

## Requests for the lead

1. (Done) Raw stream bytes and content type: core item 30.
2. (Done) Public media probe: feat_audio3d's `probe_audio_child` / `decode_wav_child`. The private copy is gone.
3. (Done) Seconds cap for `astrala-media-probe`: made in `probe_main.cpp` by this package at the coordinator's request (see media.md).
4. **Build dependencies:**
   - feat_apicompat links feat_audio3d for the public `audioin` helpers and `probe_audio_child` / `decode_wav_child` (all in `include/astrala/feat_audio3d/audio3d.hpp`). It no longer includes anything from `src/feat_audio3d`.
   - It also links feat_publish when that is in the build.
   - It now also links feat_helpers (`contained_file`) and feat_localmodels (`Library`, `require_safe_dir`).
   - Please keep `feat_audio3d`, `feat_helpers` and `feat_localmodels` in any list that has `feat_apicompat`.

The Python sources were unchanged during this work: no uncommitted changes, and the last commit to them predates the start.

## Changes since the first report (2026-12-09)

### 1. Real streaming
- **What changed.** OpenAI, Anthropic and Responses streams now go through `start_stream` (`gate.cpp`), which uses `svc.runs().start(RunSpec)`, `StreamReply{.raw = true}` and `app::sse_raw_event(data, event)`. The routes are registered with `RouteOptions{.stream = true}`.
- **Frame order.** Frames are written as events arrive: the OpenAI chunks, then `data: [DONE]`; Anthropic's named events through `message_stop`; Responses through `response.completed`.
- **Disconnect.** The run's stop token is passed to `Models::stream`. When the client leaves, the core stops the run and the provider sees the stop.
- **Exactly one write at the end.** The log row, the `replies` row and the key counters are written once, when the run body ends: finished, failed, or abandoned. `logged()` no longer writes a row for a `StreamReply`.
- **Usage of an abandoned stream.** The provider's usage is recorded when it reported one. Otherwise the output so far is charged at about 4 bytes per token.
- **Ollama.** NDJSON is still buffered. NOT IMPLEMENTED; the exact core additions needed are under "Not implemented".
- **Tests (`stream_test.cpp`, 5 tests; the fake model pauses mid-stream):**
  - the first frame arrives while the fake is still waiting, for all three formats;
  - a client that closes mid-stream stops the fake (it sees the stop), and exactly one `api_requests` row and one `replies` row are written. The key is charged requests=1, tokens=2 (for "first").
  - finished and failed streams write one row each. The error text is logged, and the provider's usage is recorded.
  - text containing `\n\ndata: [DONE]\n\nevent: message_stop\r\ndata: {}` produces exactly one `[DONE]` or one `message_stop` at a line start, so it cannot forge a frame;
  - 8 concurrent streams, half of them abandoned. All 8 rows are written, and ThreadSanitizer is clean.
- **Wire comparison.** `wire_compare.py` now also compares the raw bytes of every event stream after normalising ids and times: 38/38 identical.

### 2. Local speech engines (`local_speech.cpp`)
- **Where the models come from.** `LocalSpeech` takes the model library's `stt`/`tts` items (`feat_localmodels::LocalModels::library->scan()`, filtered as `Media.local_models`) and resolves them as `Media.resolve`.
- **How a job runs:**
  - the helper is `mlx_speech`, through `svc.helpers().shared()`; it is long-lived, so a model stays loaded as in Python. A helper restart forgets the loaded models; this is tracked by the start count.
  - Before each job:
    - `check_before_start("generate", {"kind", "model"})`;
    - `require_safe_dir(path, "This speech model" / "This voice model", strict = true)`;
    - `feat_providers::heavy()`.
  - `stt.load`/`tts.load` run when needed, then `stt.run`/`tts.run` with the `audio` job time limit.
  - On timeout the answer is 504 with Python's `timeout_message`, and `Helper::kill()` kills the process group.
  - The audio returned by `tts.run` is accepted only through `feat_helpers::contained_file` inside the helper's temp folder, with sample count and rate bounded. It is written out as WAV or 16-bit PCM.
- **Uploads.** Every uploaded clip (local and remote transcription, `MediaEngine`, `/v1` input audio through `transcribe_wav`) is first probed in the sandboxed `astrala-media-probe` child. Clips up to 300 s are also decoded there; longer ones are decoded in-process after the probe (see request 3).
- **Tests (`speech_test.cpp`, 5 tests).** They use the real `cpp/helpers/mlx_speech.py` with fake models from `fixtures/fake_speech.py`. No model is loaded and nothing is downloaded; the library fixture is in `.test-data/cpp-wp10/speech/hub`.
  - stt and tts end to end, including the `loaded` status, WAV and PCM;
  - an unsafe folder (`pytorch_model.bin`) gets 422 and never reaches the helper;
  - non-audio gets 415 from the probe child;
  - the before-start hook's refusal is passed through (403);
  - a hanging model gets 504 within the limit, its grandchild `sleep` is gone afterwards, and the next job works on a fresh helper.

### 3. Request log parity
- **The check.** `log_parity.py` sends the same requests to Python and to the C++ binary, then compares the `api_requests` rows and key counters.
- **Cases:**
  - keys: revoked, expired, unknown, wrong surface, right surface, rpm 1/2, `tokens_day` 1/2, model not allowed (on `/v1` and `/ollama`);
  - no key: foreign Origin; the owner's bad JSON; an unknown model; a finished stream.
- **Result:** 14/14 rows identical.
  - A revoked, expired or unknown key, and a foreign Origin, give no row in either implementation: the key does not authenticate, so the request is "from nobody".
  - A key refused for surface, rpm, `tokens_day` or model gives a row with the key id and Python's error text in both.
- **Two fixes made:**
  - the owner's 422 for an unparseable body is now logged (`json_object()` moved inside `logged`, also on embeddings and speech);
  - a list `detail` is logged as Python's `str()` (a repr).
- **Correction to the first report.** Key refusals were already being logged; the first report was wrong to say they were not.

### 4. Key PATCH and counters
- `PATCH /api/apikeys/{id}` calls `Users::update_api_key`.
- The request counter and token counter call `Users::count_api_key_use` (with `count_request = false` for `/v1/mcp` tokens).
- This package no longer writes SQL to `api_keys`, and its copy of `_key_limits` was removed.

### 5. `/v1/images/generations`
- **What this package passes.** The route is the image package's own (feat_imagegen `routes.cpp`). From this package it uses only:
  - `feat_apicompat::v1_principal(ctx, &body)` (the per-key hook: token rule, revoked/expired, surface, rpm, `tokens_day`), which returns `V1Caller{principal, key}`;
  - `account_quota(ctx, principal)`;
  - `shapes::model_allowed(key, model)`.

  No model, setting or provider is passed.
- **How the image builder resolves remotely.** It reads `media_image_model` and `config.providers[pid]` (url, enabled) plus `svc.models().provider(pid)`. That is the same rule as this package's `/api/media/status` image entry.
- **Status.** On 2026-12-09 `tests/integration/test_media.py` passes 5/5 against the full binary, so the 503 for `ollama::fake-img` is fixed on the image package's side.

### Third follow-up (2026-12-09)

**Results**
- **Four configurations:** `test_feat_apicompat` passes 44/44 and `test_media` 43/43 in each of debug, ASan+UBSan, Release and TSan, all built from clean with `-j2`.
- **Full binary** (build-wp10-full: auth, authx, providers, helpers, audio3d, chats, agent, knowledge, imagegen, localmodels, appmgmt, mcp, publish, runs, workspace, actions, dataops, apicompat):
  - `wire_compare.py` 38/38 and `log_parity.py` 14/14;
  - test_apicompat 9/9, test_audioin_server 4/4, test_audiogen_server 5/5, test_server_mode 12/12, test_publish 16/16, test_media 5/5, test_api 22/22, **test_ui_media 2/2**.

**1. Compile errors in `local_speech.cpp`.** The `<unistd.h>` include and the `shapes::split_sentences` qualification were already in the tree when this follow-up arrived; the other builder had an older copy. All four configurations now build from clean. The `<unistd.h>` use is gone anyway with the private probe copy (item 3).

**2. Ollama NDJSON streams**
- **Routes.** `/ollama/api/chat` and `/ollama/api/generate` stream incrementally through `start_ndjson_stream` (gate.cpp). It sets `StreamReply::content_type = "application/x-ndjson"` and writes `stream_bytes_event`, one line per chunk. These are the only NDJSON routes Python streams.
- **Same rules as the SSE streams:** one log row, replies row and counter update when the run ends; the stop token reaches the provider on disconnect; partial usage is charged.
- **Line safety in every build type, Release included.**
  - The stream body gets only a `LineFn(const Json&, bool ensure_ascii)`, so a line can only come from the JSON serialiser and never from concatenated model text.
  - `ndjson_line` serialises the value, refuses any result holding CR or LF in every build type (the stream then ends there), and appends exactly one LF.
  - The serialiser escapes CR and LF inside strings as Python does. Like Python's `ensure_ascii=False`, it leaves U+2028/2029 raw; they are not line breaks in NDJSON, and leaving them keeps the bytes identical.
- **The old buffered `stream_reply` is gone.**
- **Tests (+3 in `stream_test.cpp`):**
  - `ndjson_line` keeps raw LF, CRLF, `}\n{`, U+2028/2029 and the forgery string inside one line that parses back to the same text;
  - on both routes the first line arrives while the fake model is paused, and a disconnect stops the fake. Exactly one row is written, and the key is charged 2 tokens.
  - model output `x\n}\n{"done":true}\r\n{"error":"forged"}\n` + U+2028 arrives on both routes as JSON lines that each parse whole. There is exactly one `done` line (the last), no `error` line and no CR, and the text reassembles exactly.
  - These pass in Release too.
- **Wire comparison.** `wire_compare.py` now compares the raw bytes of NDJSON streams as well as SSE: 38/38.

**3. Sandboxed decode of every clip**
- **Private copy removed.** The copy in `local_speech.cpp` and the private `src/feat_audio3d` include paths (library and tests) are gone. `decode_capped` and `audioin_v1.cpp` use the public `feat_audio3d::probe_audio_child` / `decode_wav_child` / `audioin::*`.
- **No in-process decode.** `decode_capped` has no in-process `media::decode_audio` branch any more. Every uploaded clip is probed and then decoded in the child, with the cap passed (capped at the child's 86400 s limit). Only the child's WAV is read here, by our own strict reader. No uploaded audio is ever decoded in the server process.
- **Probe program.** `probe_main.cpp` (media library) has the optional `[MAX_SECONDS]` argument as specified in audio3d.md request 0. It has 3 tests in `cpp/tests/media/probe_args_test.cpp`, and media.md records the change.
- **Test (+1 in `routes_test.cpp`, `long_clips_are_decoded_only_in_the_child`):**
  - a 301 s clip with `media_stt_max_seconds` 400 is transcribed (decoded in the child; duration 301.0);
  - a 2-hour clip (1.5 kHz, 21.6 MB) against the 3600 s cap gets 413 at the probe, and the engine is not called. The server process's peak memory grows by less than 160 MB; an in-process decode would add about 460 MB.

**4. `tests/ui/test_ui_media.py`**
- **Full binary, including appmgmt and imagegen: 2/2 pass** (both viewport sizes).
- **Earlier run on a smaller binary.** For a while feat_agent did not compile (`feat_agent/register.cpp`: `feat_flows` undeclared, another builder's work in progress). So I first ran the test on a binary without agent, workspace, publish and mcp (build-wp10-media: core + auth, authx, providers, helpers, localmodels, audio3d, chats, knowledge, imagegen, appmgmt, apicompat).
  - Every media assertion passed: status, transcription, image generation, settings, and the `.media-models` list once feat_knowledge was in.
  - Without feat_knowledge, `.media-models` never appears. The models page loads `/api/hub/local`, `/api/embeddings` and `/api/migrate/llama` with `Promise.all`, and `/api/embeddings` (feat_knowledge's) answered 404.
  - With feat_knowledge, the only failing assertion was line 108, `assert not [u for u in missing if u not in others]`. The missing URLs were `/api/agents`, `/api/tools`, `/api/subagents`, `/api/codeenv/recent` and `/api/codeenv/tasks…`, from the packages left out.
- **Seen while checking, for the coordinator (not this package's).** On a fresh scratch data folder, `GET /api/migrate/llama` showed that the binary had imported from the real `~/.config/llama` (models added and LoRA files copied into the scratch data folder) on first start. Python test harnesses set `llama_app_imported` in config.json to avoid this; anyone starting the binary on a scratch folder without it reads the owner's real llama.cpp configuration.

## Follow-up (2026-12-09, mcpfix builder): a run principal at the /v1 gate
- `src/feat_apicompat/gate.cpp` `v1_principal`: a `app::Via::run` principal is refused for every method except
  GET/HEAD/OPTIONS with 403 "CSRF token missing or invalid.", as feat_auth's `check_csrf_parts` (core item 31, row 6).
  A run never arrives over HTTP; the gate now says so itself. Test `v1_gate_refuses_a_run_principal_for_writes`
  (`tests/feat_apicompat/via_run_test.cpp`, the principal swapped into the handler's context): POST and DELETE 403,
  the same as a session pass, GET passes. Fails (4 checks) when the check is removed. 45/45 in debug, ASan+UBSan,
  Release and TSan (`cpp/build-mcpfix*`).
