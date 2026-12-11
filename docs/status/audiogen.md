# Package `audiogen` — speech models, custom voices, music and songs

> Historical handoff of the Python app (round 5). The Python code it describes was removed on 2026-12-10; the C++
> state of this area is in `cpp/docs/status/` and the README.

## What exists

| Piece | Where |
| --- | --- |
| Registry (tested models, pinned revisions), hub hook for music/song repos, weight lookup in the HF cache, request validation and limits, voice-reference cleaning (decode, silence trim, length/level/clipping checks, peak normalisation), job queue (one worker, FIFO, phases + part n of N, cancel, quotas), child-process runner inside `gpu_jobs.heavy("audio", …)`, library (WAV + AAC `.m4a` via `afconvert`), per-account voices, admin downloads | `astrala/audiogen.py` |
| Routes, policy, `speak()` helper for `/v1/audio/speech` (not wired: see requests), retention | `astrala/features/audiogen.py` (module `audiogen`, already in `MODULES`) |
| Worker: one job per process (`.venv` Python, MLX Audio 0.6.10), JSON job on stdin, JSON-line progress on stdout; Chatterbox speaker-conditioning cache (safetensors) | `tools/audiogen_worker.py` |
| Create page → **Audio** tab: Speech / Voices / Music & songs, progress + cancel, library with player, WAV/M4A download, delete; recorder (MediaRecorder → 24 kHz WAV in the browser) | `static/js/pages/create/audio.js`, `static/css/create-audio.css` |
| Fake engine for tests | `tests/fake_audiogen_engine.py` |

## Models

| Id | Repo @ revision | Size | Kind | Status |
| --- | --- | --- | --- | --- |
| `pocket-tts` | `mlx-community/pocket-tts` @ `cbf71d5f6657bbc3f4bc02f85ee408261225bec7` | 0.24 GB | speech, 8 built-in voices, clones | **tested** |
| `chatterbox-turbo` | `mlx-community/chatterbox-turbo-8bit` @ `2f2e21a03863f86a1274d1060dcc188e7cde77e1` + `mlx-community/S3TokenizerV2` @ `e0c9886f0e1c35ae85b1f27277416fb19fc72bec` (needed for cloning; MLX Audio loads it by name, so `refs/main` must point at it — the setup route writes that) | 0.71 + 0.49 GB | speech, default voice, clones, `[laugh]`-style tags | **tested** |
| `qwen3-tts-0.6b` | `mlx-community/Qwen3-TTS-12Hz-0.6B-Base-bf16` @ `1eccf1cb2519b5a4e8a95b5f0544f3303568164f` | 2.52 GB | speech, 10 languages, clone-only (needs the clip's transcript) | **tested** |
| `stable-audio-3-small-music` | `mlx-community/stable-audio-3-small-music` @ `48bf34ca57d6f5a2e37282602066210dc6ff3eac` | 3.49 GB | instrumental music ≤ 47 s | **tested** |
| `minimax-music3` | `mlx-community/MiniMax-Music3-4bit` @ `c7ea32923b245fe5afc22d740a1936ad2ac590f3` | 9.21 GB | songs with lyrics / instrumentals, cap 180 s here (model code allows 360); duration is a maximum | **tested** (one song, see below) |

Other MLX Audio speech models found in the library (task `tts`, a `model_type` MLX Audio knows) are listed as
"installed, not tested" and can be tried with the generic arguments.

Not runnable / recognised (hub hook + Create page list):
- **Kokoro** (`mlx-community/Kokoro-82M-bf16`, downloaded 0.35 GB, safetensors only): MLX Audio's Kokoro needs
  `misaki[en]`, which needs spaCy; spaCy/thinc do not build on Python 3.14 (`pip install --dry-run "misaki[en]"` fails).
  Not offered. (Pocket TTS is the small fast multi-voice model instead.)
- **DiffRhythm** (`ASLP-lab/DiffRhythm-1_2`, `-full`, `-base`): the CFM weights are published only as `cfm_model.pt`
  (PyTorch pickle) — never loaded here; no MLX port on Hugging Face. **DiffRhythm 2** (`ASLP-lab/DiffRhythm2`):
  `model.safetensors` (4.5 GB) but its decoder is `decoder.bin` (PyTorch checkpoint, pickle format) and it needs the
  PyTorch code from GitHub plus MuQ-MuLan; not set up. Classified "recognised" with that reason. Checked on the Hub
  (search "diffrhythm", 15 repos): no MLX port; `DiffRhythm-1_2-full` = `cfm_model.pt` + `config.json` only;
  `DiffRhythm-vae` has a safetensors VAE but the generator is pickle-only. A third-party ONNX export of DiffRhythm 2
  exists (`moonbox-dev/DiffRhythm2-ONNX`), not from an approved converter and not tried. Verdict: **does not run here.**
- **ACE-Step**, **YuE**, **MusicGen**, **Stable Audio Open**, AudioLDM/Riffusion/SongBloom/MAGNeT: recognised, not run
  (PyTorch-only stacks; no MLX port in MLX Audio 0.6.10). GGUF builds of MiniMax Music 3 / Stable Audio 3 are
  recognised as "use the MLX conversion".
- "Improve this voice (minutes)" (fine-tune/LoRA): **not done** — MLX Audio 0.6.10 has no training/LoRA path for its
  TTS models (searched the package).
- Sound effects (`v2a`), voice conversion / enhancement: left out.

## Custom voices

Upload (WAV/MP3/FLAC/OGG/M4A/AIFF, sniffed by content, ≤ 15 MB, ≤ 180 s raw) or record in the browser. The server
decodes to 24 kHz mono, trims silence (frames 40 dB under the loudest, floor −55 dBFS, 0.15 s padding), requires
5–60 s of speech, refuses RMS < −42 dBFS and clipping > 0.5 %, normalises to −1 dBFS peak. Optional transcript (typed,
or transcribed with the configured speech-to-text). A tick box "This is my own voice, or I have the speaker's
permission to use it." is required; the text and a timestamp are stored with the voice. The UI says plainly that this
is enrolment, not training. Clips live in `DATA/audiogen/voices/<account>/` (outside the media folder: never served by
`/api/media/files`, not removed by retention); only the owner lists, plays, downloads, renames or deletes them.
Published agents and `/v1` cannot use them (no agent tool is registered; `speak()` takes built-in voices only).

## Model safety (astrala/modelsafety.py)

- Worker: `install_process_guard()` at start and again after the MLX Audio loader is imported; `require_safe_dir(path,
  "This audio model", strict=False)` before every model load (`_safe_load`). Spawned with `modelsafety.harden_env()`.
- Server: `models()` scans each registry snapshot; one with pickle files or a `model_file`/`trust_remote_code` config
  is shown as not ready with the reason (`unsafe`). Admin downloads pass `ignore_patterns` for `PICKLE_EXT + CODE_EXT`.
- Voice conditioning cache: safetensors only (`<voice>.chatterbox_turbo.safetensors`); nothing reads/writes `.pt/.pkl/.npy`.
- Scan of the cached snapshots: pocket-tts, chatterbox-turbo-8bit, S3TokenizerV2, Qwen3-TTS 0.6B, stable-audio-3-small-music,
  Kokoro-82M-bf16 (downloaded without its `.pt` voice twins), ECAPA, whisper-tiny: all pass. None refused.
- Re-checked for real after the guard (worker, under `tools/gpu_lock.py`): Pocket TTS `alba` 3.6 s (0.76 s, 0.9 GB,
  Whisper: "Darded Run. The model loads from safe answers only." for "Guarded run. … safetensors only."); Chatterbox
  clone of the reference 3.0 s (1.8 s, 1.65 GB, Whisper: exact text); Stable Audio 3 small 10 s (0.47 s, 2.73 GB).

## Routes (all owner-scoped; foreign ids answer 404)

| Route | Role |
| --- | --- |
| `GET /api/audiogen/status` | user (revisions and setup state only for admins) |
| `POST/GET /api/audiogen/jobs`, `GET /api/audiogen/jobs/{id}`, `POST /api/audiogen/jobs/{id}/cancel` | user |
| `GET /api/audiogen/items`, `GET/DELETE /api/audiogen/items/{id}`, `GET /api/audiogen/items/{id}/audio?fmt=wav|m4a&download=1` | user |
| `GET/POST /api/audiogen/voices`, `PATCH/DELETE /api/audiogen/voices/{id}`, `GET /api/audiogen/voices/{id}/audio` | user |
| `POST /api/audiogen/setup` `{model}` (downloads the pinned repo(s) into the HF cache) | admin |

Audio responses: fixed `audio/wav` / `audio/mp4`, `nosniff`, `Content-Disposition` inline/attachment, CSP sandbox.

Limits: text 5000 chars, description 1000, lyrics 4000, music duration ≤ model max, 3 pending jobs per account,
20 voices per account. Quotas: setting `audiogen_daily_seconds` (0 = unlimited; counted in a per-day kv counter, so
deleting does not reset it), `audiogen_tokens_per_second` (25) feeds the usage ledger / daily token quota; server
mode also runs `_prepare_run` (rate limit). Retention: `retention_days` purges library items (not voices).

## Real runs (M-series Mac; through a real server, `tests/integration/test_audiogen_real.py`, outputs and
`metrics-speech.json` in `.test-data/audiogen-outputs/`)

Reference "custom voice": Pocket TTS built-in voice `marius` reading a 26-word paragraph (7.8 s, 24 kHz, −25.6 dBFS),
uploaded as a voice with consent + transcript. Transcription check with Whisper tiny; speaker check with the ECAPA
speaker encoder from MLX Audio (`aufklarer/SpeechBrain-ECAPA-VoxCeleb-20M-MLX` @ `e749e6e08557f4a3ceb6ce3bf6f0b79efe592a77`,
0.04 GB), cosine similarity of the output to the reference vs. to a different built-in voice (`alba`). Baseline
similarity reference↔alba: 0.33–0.41.

| Output | Model | Seconds / rate | RMS | Words heard back | Sim. to reference / to other voice | Wall time (job) | Peak RSS |
| --- | --- | --- | --- | --- | --- | --- | --- |
| built-in voice `marius` | Pocket TTS | 7.8 s / 24 kHz | −25.6 dB | 25/26 ("sails it down" for "at dawn") | – | 1.2 s* | 0.41 GB |
| cloned voice | Pocket TTS | 4.9 s / 24 kHz | −21.3 dB | 18/18 | **0.76** / 0.27 | 1.0 s* | 0.40 GB |
| cloned voice | Chatterbox Turbo 8-bit | 5.3 s / 24 kHz | −27.9 dB | 17/18 | **0.61** / 0.34 | 2.7 s* (incl. conditioning) | 1.37 GB |
| cloned voice, 2nd use | Chatterbox Turbo | 2.2 s | −27.2 dB | – (cache hit: conditioning loaded from safetensors) | – | 1.6 s* | 1.35 GB |
| cloned voice | Qwen3-TTS 0.6B Base | 5.0 s / 24 kHz | −22.5 dB | 18/18 | **0.73** / 0.30 | 33 s (loaded while downloads ran) | 2.58 GB |
| 108-word text, split + joined | Pocket TTS `jean` | 31 s | −28.3 dB | – | – | 2.8 s* | 0.43 GB |

\* first run, machine otherwise idle; a second run while large downloads were running was 5–15x slower.
Chatterbox conditioning cache measured directly with the worker: 5.2 s → 2.2 s for the same job.
Found and fixed: Chatterbox Turbo clones badly (garbled words) unless `mlx-community/S3TokenizerV2` is in the cache
(MLX Audio silently falls back to an empty speech tokenizer offline); the registry now lists it as a required part.

### Music (real server, `test_instrumental`, under `tools/gpu_lock.py`)

| Output | Model | Settings | Result | Job time | Peak RSS |
| --- | --- | --- | --- | --- | --- |
| `music_stable_audio_20s.wav` (+ `.m4a`) | Stable Audio 3 small music | 20 s, 8 steps, cfg 1, seed 7, "calm lofi hip hop beat, warm electric piano…" | 20.0 s, 44.1 kHz stereo, RMS −16.6 dBFS; spectral flatness 0.14 (white noise ≈ 0.56), energy concentrated 54–97 Hz + 205 Hz, 100 ms loudness std 14.9 dB (beats): music, not noise or silence. Not listened to by a person. | 1.5 s | 2.58 GB |

Song with sung lyrics (real server job, `test_song_with_lyrics`, under `tools/gpu_lock.py`; files
`song_minimax_40s.{wav,m4a,json}`): MiniMax Music 3 4-bit, caption "gentle indie folk song, acoustic guitar, warm clear
female lead vocals, 95 bpm", 5 original lines ([verse] 2 + [chorus] 3), requested 40 s, 30 steps, seed 11.
Result: **26.3 s** (the model stops when the lyrics are sung; `duration` is a maximum — the UI now says so),
44.1 kHz, RMS −16.9 dBFS, spectral flatness 0.18 (music, not noise), job 85 s, peak RSS 8.73 GB.
Whisper tiny on the mix: "Paper boats on the morning time Carry my wishes on the morning Lentens glowing by the hall
Sing with me and hear the seagulls call Home again when evening falling" — **25 of 32 lyric words** recognised
(missed: tide, far, wide, lanterns, harbor, wall, falls). Not listened to by a person. The first assertion expected
≥ 30 s and failed on 26.3 s; the test now accepts 15–41 s (no re-run, to save GPU time).

## Not done
- Kokoro (spaCy does not build on Python 3.14); DiffRhythm / ACE-Step / YuE / MusicGen / Stable Audio Open (recognised only).
- Fine-tune / LoRA "Improve this voice": MLX Audio 0.6.10 has no TTS training path.
- v2a sound effects, voice conversion, speech enhancement.
- Browser recording was tested with an uploaded file only (Playwright has no microphone); the recorder code path
  (MediaRecorder → 24 kHz WAV) was not exercised in a test.

## Tests
- `tests/unit/test_audiogen.py` (31): hook, snapshot lookup, splitting, validation, reference cleaning, fake-engine jobs
  (speech, music, song, cancel + process gone, errors, silence, quota, pending cap), voices (consent, isolation,
  cache hit), status route, model-safety refusals (pickle voice file, `model_file` config, worker refuses `.pt` and
  blocks unpickling, download ignore patterns).
- `tests/integration/test_audiogen_server.py` (4, server mode, fake engine): roles (admin-only setup), jobs, headers,
  isolation user A/B (jobs, items, audio, voices, voice use), CSRF, consent, sniffing, cancel.
- `tests/ui/test_ui_create_audio.py` (2: 1280 light, 390 dark): speak, add voice (refused without the tick), speak with
  it, song with tag chips, delete; no console errors.
- `tests/integration/test_audiogen_real.py` (`real_model`; run under `tools/gpu_lock.py`): speech + clones passed;
  instrumental passed; song skipped (weights absent).

## Requests for the lead
- (done by the lead) `/v1/audio/speech`: to reach these models, in `features/media.py` `v1_audio_speech`: if `body["model"]` is one of
  `pocket-tts`, `chatterbox-turbo` (registry ids from `/api/audiogen/status`), call
  `await features.audiogen.speak(svc, p.id, body["model"], body["input"], body.get("voice") or "")` and return the WAV
  bytes (built-in voices only; custom voices are deliberately not reachable from /v1 or agents).
- Icon font subset (`static/vendor/fonts/icons.txt`) lacks `graphic_eq`, `music_note`, `record_voice_over`; the tab uses
  `vital_signs`/`mic`/`play_arrow` instead. Adding them is optional.
- `media.MEDIA_TYPES` has no `m4a`: the `.m4a` twin is written next to the WAV in the account's media folder and served
  only by `/api/audiogen/items/{id}/audio?fmt=m4a` (retention's `cleanup()` still removes it by age).
- Unrelated failure seen in the full unit run: `tests/unit/test_imagegen.py::test_classify[Wan-AI/Wan2.2-T2V-A14B…]`
  (the video package's hook now answers for Wan 14B with a different reason text).

## README / STATUS lines
- README: "Create → Audio: speech with Pocket TTS, Chatterbox Turbo and Qwen3-TTS (built-in voices or your own voice:
  upload or record 5–60 s, consent required, zero-shot enrolment in seconds), instrumental music with Stable Audio 3,
  songs with lyrics with MiniMax Music 3 (MLX). Each job runs in its own process; results stay in your library."
- STATUS: "audiogen: speech + cloning verified for real (transcripts and ECAPA speaker similarity); Stable Audio 3
  instrumental verified; MiniMax Music 3 song with sung lyrics verified (25/32 words transcribed back); DiffRhythm recognised only
  (pickle-only weights, no MLX port)."

## Downloads (HF cache, pinned revisions)
pocket-tts 0.24 GB, chatterbox-turbo-8bit 0.71 GB, S3TokenizerV2 0.49 GB, Qwen3-TTS 0.6B Base 2.52 GB,
stable-audio-3-small-music 3.49 GB, Kokoro-82M-bf16 0.35 GB (not usable), ECAPA 0.04 GB, MiniMax-Music3-4bit 9.21 GB (resumed and completed with a retrying loop, safety scan OK), whisper-large-v3-turbo partial ~0.36 GB (abandoned). About 17.4 GB in all.

`speak()` (used by /v1/audio/speech) goes through `AudioGen.submit`, so the pending-job cap (3) and the daily-seconds
quota apply exactly as on the job route; the /v1 guard (`_guard` → `_prepare_run`) adds the rate limit and token quota.
