# Media on the C++ engines (builder "media", 2026-12-10): status

MLX and the Python model helpers are gone from the C++ core. Every local media feature now runs a C++ engine program
found through `platform::engine_binary()` (cpp/include/astrala/platform/paths.hpp). Chat and vision run only through
llama.cpp (feat_localmodels).

## What runs where

| Feature | Engine | Code |
|---|---|---|
| Chat, vision | llama-server (unchanged path) | feat_localmodels/llamacpp.cpp |
| Speech to text (`/v1/audio/transcriptions`, audioin, dictation) | `whisper-cli`, one child per request | feat_apicompat/local_speech.cpp, feat_audio3d/engines.cpp `run_whisper` |
| Music and songs (`/api/audiogen/jobs`, kind `music`) | `ace-lm` then `ace-synth` (acestep.cpp) | feat_audio3d/audiogen.cpp, engines.cpp `run_music` |
| Images, video | `sd-cli` (stable-diffusion.cpp) | feat_imagegen |
| Text to speech, voice cloning | removed: local TTS answers 410 `gone`; `/api/audiogen/voices*` answer 410; `kind:"speech"` jobs answer 410 | audiogen.cpp `kSpeechRemoved`, local_speech.cpp |
| 3-D | removed: no `/api/threed/*` routes (default 404). The 3-D tables are still created (`CREATE IF NOT EXISTS`) so old data folders open unchanged | feat_audio3d/register.cpp |

Remote (OpenAI-compatible) speech and image endpoints are unchanged; reading replies aloud still works through one.

## Engine child processes (feat_audio3d/engines.cpp)

- argv vectors only, no shell. Own process group; cancel and the time limit send SIGTERM, then SIGKILL after 5 s.
- Seatbelt profile per job: no network, file writes only inside the job folder `data/runtime/<kind>/<random>` (0700).
- Environment: the hardened child environment with HOME/TMPDIR set to the job folder.
- Outputs are read with O_NOFOLLOW from the job folder. They must be regular files with one link, on the same device, under a size cap. WAV output must have a RIFF/WAVE header. The whisper JSON must be under 16 MiB, at most 16 levels deep, and at most 100000 segments. Text is repaired to valid UTF-8.
- Progress comes from engine lines (`Step N/M`, `NN%`) and is bounded.
- A missing program gives 503 `unavailable`. Timeout gives 504. Cancel gives 499. A non-zero exit gives 500 `engine`; the engine's text goes to the admin only.
- Model safety: whisper.cpp `ggml-*.bin` is accepted only with the GGML magic bytes. Everything else must be GGUF or safetensors. There is no lenient mode any more: `require_safe_dir(strict=false)` is strict. Pickle and remote code are never accepted.

## Models and presets (checked against the Hugging Face API, no downloads)

- ACE-Step 1.5 Turbo: `Serveurperso/ACE-Step-1.5-GGUF@666ac702…`. Files: `acestep-5Hz-lm-4B-Q8_0.gguf`, `Qwen3-Embedding-0.6B-Q8_0.gguf`, `acestep-v15-turbo-Q8_0.gguf`, `vae-BF16.gguf` (8.1 GB). Setup downloads only these files.
- Whisper: `ggerganov/whisper.cpp`. Settings → Voice & images offers `ggml-base.bin` (148 MB) and `ggml-large-v3-turbo-q8_0.bin` (874 MB). `/api/hub/download` now accepts a `files` list of whisper ggml names from any repo.
- Qwen-Image 2.1: steps 20, cfg 6.0, sampler euler. Turbo: 8 fixed steps, cfg 1.0, euler, `--sigmas qwen-image-2.1-turbo`. The text encoder is Qwen3-VL-8B (upstream docs/models/qwen_image.md), not Qwen2.5-VL as the brief said.
- New video families:
  - `wan-2.2-t2v-a14b` and `wan-2.2-i2v-a14b`: a LowNoise model plus `--high-noise-diffusion-model`, `--high-noise-steps 8`, cfg 3.5, flow-shift 3, `--offload-to-cpu`.
  - `wan-2.1-i2v-14b`: `--clip_vision clip_vision_h.safetensors`, cfg 6.
  - `wan-2.1-t2v-14b`: no bundle.
  - Wan 2.1 T2V 1.3B, Wan 2.2 TI2V 5B and LTX-2.5 are kept. LTX now also uses `--offload-to-cpu`.
- llama-server children:
  - `-hf`, `-mu`, `--model-url`, `--docker-repo` and the other `--hf-*` options are refused.
  - A preset with `hf-repo`, `hf-file`, `model-url` or `hf-token` is refused.
  - Every `HF_*`, `HUGGING*` and `LLAMA_ARG_*` variable is removed from the child environment. HF_HOME, HF_HUB_CACHE and LLAMA_CACHE point into Astrala's models folder.

## Tests (debug, asan, release: see the final report for the run)

- `feat_audio3d/engines_test.cpp` uses a C++ fake engine (`fake_engine.cpp`, target `astrala-fake-audio-engine`, copied as ace-lm / ace-synth / whisper-cli). It covers success, cancel, timeout, engine failure, missing program, symlink and hard-link output, non-WAV and non-JSON output, oversized output, line floods, the sandbox refusing writes outside the job folder, progress parsing, a mutation loop over the whisper JSON parser, and ACE-Step readiness (all four files present, no pickle).
- `feat_apicompat/speech_test.cpp` uses a fake whisper-cli written as a shell script at run time. It covers the whole HTTP flow, unsafe model files (422), a missing program (503), the probe child, the before-start hook, and the time limit killing the process group.
- `feat_imagegen`:
  - Wan A14B pairing, CLIP vision and their flags; a pickle high-noise model is refused.
  - Qwen 2.1 defaults.
  - The `python.json` fixture was updated for the new families (additions only).
  - The bundled-only test accepts a dev-built `engines/build/bin/sd-cli`.
- `feat_localmodels`: whisper ggml magic, no lenient safety mode, llama download options refused.
- `feat_helpers`: host lookup and refusals for C++ helper programs (merged the "tools" patch), plus customtool_test.

## Not done

- `proc` tests still run Python children (`tests/proc/scripts/child.py`, `fixtures/demo_helper.py`). The 16 helper-protocol tests that need `cpp/helpers/astrala_helper.py`, which was deleted, report SKIP. They need a C++ protocol peer. The `proc_python` ctest and `tests/proc/python` were removed.
- `feat_helpers/routes_test.cpp` still starts `fixtures/feed_server.py` (app update feed). `feat_helpers/programs_tests/test_programs.py` and `macapp/test_macapp_cpp.py` are still Python.
- `/api/hub/download` with whisper `files` has only been built. It is not tested, because the hub tests use a Python fake hub.
- `Library::scan` (library.cpp) does not classify a repo that holds only whisper ggml files. local_speech reads the HF cache itself instead.
