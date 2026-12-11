# Package `imagegen` — local image generation, Create page, more model types

> Historical handoff of the Python app (round 5). The Python code it describes was removed on 2026-12-10; the C++
> state of this area is in `cpp/docs/status/` and the README.

## What exists

| Piece | Where |
| --- | --- |
| Image service: model recognition, local bundles, request validation, job queue (one worker, FIFO, progress step n of N, cancel, seeds, per-user storage, quota, retention), stable-diffusion.cpp engine (one `sd-cli` child per job, own process group, scrubbed environment), reranker child | `astrala/imagegen.py` |
| Routes, engine/model setup (admin), `/v1/images/edits`, `/v1/rerank`, hub classifier hook, Engines-page registration, retention | `astrala/features/imagegen.py` |
| `/v1/images/generations` and the `generate_image` agent tool now go through the same queue (local engine or the configured OpenAI-compatible endpoint); `media.resolve("image")` knows local models; `/api/media/status` lists them | `astrala/features/media.py`, `astrala/media.py` |
| Create page `#/create`: prompt, model / size / images / steps / guidance / seed / negative prompt, live progress (phase, step n of N, preview when the engine writes one), cancel, paginated gallery (24 per page), view / download / use in chat / edit / reuse prompt / delete, setup card (install engine, download models); tabs Text to speech and Transcribe (existing /v1 audio endpoints) | `static/js/pages/create.js`, `static/css/create.css` |
| Settings → Voice & images: local image models selectable, link to Create | `static/js/settings/media.js` |
| Engine binaries | `engines/sdcpp/<release>/` (`current` symlink), `engines/.gitignore` ignores everything |

### Model and engine used

- **Model**: the owner's "Qwen Image 2.1 Turbo" exists: official `Qwen/Qwen-Image-2.1-Turbo` (diffusers, bf16, 8-step
  distilled checkpoint of Qwen-Image 2.1; transformer 14.2 GB + Qwen3-VL-8B text encoder 17.5 GB). It needs PyTorch +
  diffusers, so Astrala runs a GGUF conversion of exactly that checkpoint:
  - `unsloth/Qwen-Image-2.1-Turbo-GGUF` @ `bd53e520a64472adaff780da0b2f2d7eb1605e30`, `qwen-image-2.1-turbo-Q8_0.gguf` (7.64 GB;
    unsloth's LPIPS vs bf16 0.036 — closest to bf16 short of F16)
  - `Comfy-Org/Qwen-Image-2.1` @ `aacf31a6d48e707f352ecba714cee0680da3479b`, `vae/qwen_image_2.1_vae_bf16.safetensors` (0.68 GB)
  - `Qwen/Qwen3-VL-8B-Instruct-GGUF` @ `f982a07559d4a2f6c8744d840bf6fccab30eea96`, `Qwen3VL-8B-Instruct-Q8_0.gguf` (8.71 GB) and
    `mmproj-Qwen3VL-8B-Instruct-F16.gguf` (1.16 GB, only for editing)
  - all safetensors/GGUF in the shared Hugging Face cache; no pickle files, no remote code.
- **Engine**: stable-diffusion.cpp, official GitHub release `master-1206-baf0da0`, asset
  `sd-master-baf0da0-bin-Darwin-macOS-26.7.2-arm64.zip` (48.0 MB), SHA-256
  `04093bda28eec97511b173a573e39575f2c26f68b326cb54318acf8a5a204e2f` (matches the digest GitHub publishes for the asset).
  Its docs (`docs/models/qwen_image_2.1.md`) support Qwen-Image 2.1 and the Turbo schedule (`--sigmas qwen-image-2.1-turbo`,
  8 steps, CFG 1), editing with `-r` + `--llm_vision`. Nothing was installed into `.venv`.
- **Reranker**: `ggml-org/Qwen3-Reranker-0.6B-Q8_0-GGUF` @ `a02f48bb4f057028298c21fa033da2b30d7742d5`,
  `qwen3-reranker-0.6b-q8_0.gguf` (639 MB), served by the bundled `bin/llama serve --rerank`.

### Real runs (Apple Silicon Mac, 64 GB of memory; nothing else loaded: port 8080 not answering, 81 % memory free)

`sd-cli` directly, Q8_0 Turbo + Q8_0 Qwen3-VL encoder, 8 steps, CFG 1, euler, `--sigmas qwen-image-2.1-turbo`, measured with `/usr/bin/time -l`:

| Prompt | Size | Wall time | Sampling | Peak memory footprint | Checked by eye |
| --- | --- | --- | --- | --- | --- |
| red fox in a snowy pine forest at sunrise, photorealistic | 1024×1024 | 102.5 s (first run, cold disk cache) | ~8.5 s/step | 9.25 GB | matches: fox, snow, pines, golden backlight |
| coffee shop storefront, sign "ASTRALA CAFE", rainy evening | 1216×832 | 83.3 s (load 5 s, prompt 2.6 s, sampling 72.5 s, VAE 7.5 s) | 7.7–8.9 s/step | 9.24 GB | sign text correct, evening light; rain barely visible |
| watercolor lighthouse on a cliff, waves, seagulls | 832×1216 | 83.2 s | ~8.5 s/step | 9.24 GB | matches, watercolor style |
| edit of the fox image: "make it night with a full moon, keep the fox" (`-r`, `--llm_vision`) | 768×768 | 53.3 s | 44.1 s total | 11.4 GB | matches: same fox and pose, night, full moon |
| through the server (`test_imagegen_real`), 512×512 | 512×512 | passes; process gone afterwards | | | PNG 512×512 |

sd.cpp loads the text encoder, encodes, then loads the denoiser (peak stays ~9–11 GB instead of the ~17 GB of all weights).
The `--preview proj` file is written during sampling (checked: 13–16 KB PNGs), so the Create page shows a live preview.

### Model types (hub classification through `hub.EXTRA_CLASSIFIERS`)

- Runnable here: Qwen-Image 2.1 / 2.1 Turbo denoisers as GGUF or ComfyUI single files (`type: image`, `turbo`, `edit`),
  GGUF rerankers (`type: reranker`, no longer listed as chat models).
- Recognised, not runnable, with the reason: diffusers / mflux layouts; GGUF of other diffusion families (FLUX, Z-Image, SD3,
  SDXL, SD1/2, Chroma, HiDream, Qwen-Image v1 / Edit) — "stable-diffusion.cpp can run this family, no tested setup yet";
  Qwen-Image companion repos (VAE / encoders / LoRAs); video, music, 3D, OCR (non-chat), detection/segmentation/depth/
  classification, time series — `task` = video | music | 3d | ocr | detection | timeseries, reason starts "Recognised: … Not runnable here: …".
- Left as chat models: the Qwen3-VL encoder GGUF, Qwen-Image prompt-enhancer LLMs, OCR vision chat GGUFs.
- Hugging Face repo details for an image GGUF repo offer quants (Q4_K_M recommended) instead of every file.

### Memory and unloading

- Before a local job: every model the manager holds on a managed provider (MLX, llama.cpp) is unloaded through the public
  `manager.unload(model_id, reason="imagegen")`, and the speech engines are dropped (`Media.unload_all()`).
- The engine is a child process per job: model memory exists only while a job runs; the process exits at the end of the
  job, on cancel (SIGTERM, then SIGKILL to the process group) and on failure. This is "unload right after the job"; a
  keep-warm mode (sd-server with an idle timer) is **not** implemented.
- The reranker child stops after `idle_unload_seconds` (the chat models' setting).

## How it was tested

| Test | Count | Result |
| --- | --- | --- |
| `tests/unit/test_imagegen.py` (round 6: + classification of every family, companions resolved per family, exact sd-cli arguments for Z-Image / FLUX.1 schnell / FLUX.2 klein edit / SDXL img2img / SDXL Lightning LoRA / SD 1.5 / Chroma / Kontext, Qwen-Image 2.1 arguments unchanged, bundles per family pinned, strength + edits-only, image job waits for another heavy job and can be cancelled while waiting; classification fixtures, local bundles, args, validation, queue/cancel/ownership/quota/retention/memory freeing with a fake engine, sd-cli lifecycle with a fake binary incl. exit after job, cancel and failure, child env scrubbed, reranker with a fake llama: auth key file 0600, idle stop) | 53 | pass |
| `tests/integration/test_imagegen_server.py` (server mode, fake sd-cli + fake HF cache: status, jobs, gallery, A/B isolation on job/cancel/image/delete/file/edit source, CSRF, cancel, bad input, `/v1/images/generations` + `/v1/images/edits` through the local engine, admin-only setup; round 6: picker lists every family with tested/missing flags, each family runs end to end with its exact command line read back from the fake PNG, img2img and reference edit, Kontext edits-only, setup per family) | 8 | pass |
| `tests/integration/test_imagegen_real.py` (real Qwen-Image 2.1 Turbo 512×512 in 8 steps, process gone afterwards; real Qwen3-Reranker ordering + idle stop; round 6: one 1024×1024 image each for Z-Image Turbo, FLUX.2 klein, SDXL, SDXL Lightning, FLUX.1 schnell, saved to .test-data/images-outputs/) | 7 | Qwen + 5 families pass (2026-12-09, under tools/gpu_lock.py); reranker not re-run |
| `tests/ui/test_ui_create.py` (generate 2 images with progress, gallery, dialog, reuse prompt, delete; 1280 light and 390 dark; setup card with per-family rows; round 6: picker optgroups per family, disabled models with missing files, "not tested" note, Z-Image steps 8, Lightning fixed steps, generate then image-to-image with strength, "More models" dialog; no console errors) | 4 | pass |
| `tests/unit/test_media.py` (existing; still passes with the new image path) | 26 | pass |

## Round 6: more image families (package `images`)

Every family is a recipe in `FAMILIES` (`astrala/imagegen.py`), taken from the stable-diffusion.cpp docs of the pinned
release (`docs/models/<family>.md` and `docs/dgl/<family>/*.dgl` at commit `baf0da0`): weights flag (`--diffusion-model`
or `-m`), companion files with filename patterns, defaults (steps, CFG, sampler, scheduler), few-step variant, edit mode,
sizes, pinned bundle. Every local job runs inside `gpu_jobs.heavy("image", …)` (phase `waiting` while another
generation holds the GPU; cancellable while waiting).

| Family | Recipe (sd-cli) | Edit | Bundle the setup card offers (pinned) | Status |
| --- | --- | --- | --- | --- |
| Qwen-Image 2.1 (Turbo) | unchanged | reference (`-r` + `--llm_vision`) | unchanged, ~18.2 GB | tested (real test re-run, passes) |
| Z-Image (Turbo) | `--diffusion-model` + `--vae` FLUX ae + `--llm` Qwen3 4B; Turbo 8 steps CFG 1, base 20 / CFG 5; euler, discrete | img2img (`-i --strength`) | `leejet/Z-Image-Turbo-GGUF` z_image_turbo-Q3_K.gguf 3.14 GB, `unsloth/Qwen3-4B-GGUF` Qwen3-4B-Q4_K_M.gguf 2.50 GB, `Comfy-Org/z_image_turbo` split_files/vae/ae.safetensors 0.34 GB | tested (real run below) |
| FLUX.2 klein (4B/9B) | `--diffusion-model` + `--vae` FLUX.2 VAE + `--llm` Qwen3 4B (8B for 9B); 4 steps CFG 1, euler, flux2 | reference (`-r`) | `leejet/FLUX.2-klein-4B-GGUF` flux-2-klein-4b-Q4_0.gguf 2.46 GB, Qwen3-4B (shared), `Comfy-Org/flux2-klein-4B` split_files/vae/flux2-vae.safetensors 0.34 GB | tested (real run below) |
| FLUX.1 schnell | `--diffusion-model` + `--vae` ae + `--clip_l` + `--t5xxl`; 4 steps CFG 1, euler, flux | img2img | `leejet/FLUX.1-schnell-gguf` flux1-schnell-q4_k.gguf 6.89 GB, `comfyanonymous/flux_text_encoders` t5xxl_fp8_e4m3fn.safetensors 4.89 GB + clip_l.safetensors 0.25 GB, ae (shared) | tested (real run below) |
| SDXL base 1.0 (+ Lightning 4-step LoRA variant) | `-m` + `--vae` sdxl fp16-fix; 20 steps CFG 7 euler_a discrete; Lightning: `<lora:sdxl_lightning_4step_lora:1>` + `--lora-model-dir`, 4 steps CFG 1 euler sgm_uniform (fixed) | img2img | `stabilityai/stable-diffusion-xl-base-1.0` sd_xl_base_1.0.safetensors 6.94 GB, `madebyollin/sdxl-vae-fp16-fix` sdxl_vae.safetensors 0.34 GB, `ByteDance/SDXL-Lightning` sdxl_lightning_4step_lora.safetensors 0.39 GB | tested (real run below) |
| Stable Diffusion 1.5 | `-m`; 20 steps CFG 7 euler_a discrete, 512 sizes | img2img | `stable-diffusion-v1-5/stable-diffusion-v1-5` v1-5-pruned-emaonly.safetensors 4.27 GB (offered, not downloaded here) | recognised, not tested |
| FLUX.1 dev | as schnell, 20 steps | img2img | none (gated) | recognised, runnable with your own files, not tested |
| FLUX.1 Kontext | as FLUX.1 + reference `-r`; edits only | reference | none (gated) | recognised, not tested |
| FLUX.2 dev | `--llm` Mistral Small 3.2 24B, FLUX.2 VAE | reference | none (gated) | recognised, not tested |
| FLUX.2 klein Base | as klein, 20 steps CFG 4 | reference | none | recognised, not tested |
| SD 3.5 (medium/large) | `-m` + `--clip_l` `--clip_g` `--t5xxl`; 20 steps CFG 4.5 euler | img2img | none (gated) | recognised, not tested |
| Chroma | `--diffusion-model` + `--vae` ae + `--t5xxl`, `--model-args chroma_use_dit_mask=false`; 20 steps CFG 4 | img2img | none | recognised, not tested |
| Qwen-Image v1 / Qwen-Image-Edit | `--vae` qwen_image_vae + `--llm` Qwen2.5-VL 7B (+ mmproj for Edit), CFG 2.5, `--flow-shift 3` | img2img / reference (Edit, edits only) | none | recognised, not tested |
| SD 2.x, HiDream, Ovis-Image, Chroma Radiance | — | — | — | recognised, no recipe ("not runnable here") |

Shared companions are found once in the cache for every family (FLUX ae: Z-Image, FLUX.1, Chroma; Qwen3 4B: Z-Image and
FLUX.2 klein 4B, verified identical by SHA-256 in Comfy-Org's repos; CLIP-L/T5: FLUX.1, Chroma, SD3). The FLUX.1 schnell VAE
comes from `Comfy-Org/z_image_turbo` because `black-forest-labs/FLUX.1-schnell` is gated on Hugging Face.

UI: the image tab's model picker lists every installed model grouped by family (`<optgroup>`; "(not tested)" on untested
families; models with missing companion files listed disabled with what is missing; "edits only" for Kontext / Qwen-Image-
Edit). A note under the prompt says "Not tested here" for untested families. Editing: reference families keep "Edit";
img2img families show "Image to image from this picture" with a Strength field (0.05–1, default 0.6). Admins get "More
models": one row per family with its pinned files, what is on disk, and a Download button (`POST /api/imagegen/setup
{"what":"models","family":"<id>"}`; without `family` it is the Qwen-Image 2.1 bundle as before).

LoRA: only the built-in SDXL Lightning variant (a LoRA found in the cache is applied as a picker entry). User LoRA files
for any family: not done.

### Real runs (round 6)

Through a test server (`tests/integration/test_imagegen_real.py::test_family_generates_a_real_image`, run under
`tools/gpu_lock.py`, Apple Silicon Mac with 64 GB of memory, other workers' jobs serialised by the lock), seed 42, 1024×1024, each PNG read and checked
by eye; files and settings in `.test-data/images-outputs/`. Seconds are the job's wall time (load + encode + sample + decode);
peak memory is the sd-cli process RSS sampled each second.

| Family / model | Prompt | Steps, CFG, sampler | Seconds | Peak RSS | Result by eye |
| --- | --- | --- | --- | --- | --- |
| Z-Image Turbo Q3_K + Qwen3-4B Q4_K_M + FLUX ae | wooden sign in a sunny park that says "ASTRALA" | 8, 1, euler/discrete | 69.0 | 3.7 GB | correct: "ASTRALA" spelled right, white letters on wood, park |
| FLUX.2 klein 4B Q4_0 + Qwen3-4B Q4_K_M + FLUX.2 VAE | same | 4, 1, euler/flux2 | 25.2 | 3.4 GB | correct: "ASTRALA" in coloured letters, sunny park |
| FLUX.1 schnell q4_k + T5-XXL fp8 + CLIP-L + ae | same | 4, 1, euler/flux | 55.0 | 7.5 GB | correct: "ASTRALA" in white letters, park, blue sky |
| SDXL base 1.0 + fp16-fix VAE | red fox sitting in fresh snow, golden hour | 20, 7, euler_a/discrete | 42.2 | 5.3 GB | fox in snow, warm backlight; legs slightly odd (base SDXL) |
| SDXL base + Lightning 4-step LoRA | same | 4, 1, euler/sgm_uniform | 13.8 | 10.7 GB | fox in snow, golden light, clean anatomy |
| Qwen-Image 2.1 Turbo (unchanged) | red apple, 512×512 | 8, 1 | passes | | re-run twice this round (before and after the crash), passes |

Image to image / editing was exercised with the fake engine only (exact `-i --strength` / `-r` arguments asserted per
family); no real img2img or reference edit was run for the new families.

## Not done / not verified

- Keep-warm image engine (idle time > 0 for images): the engine always exits after each job.
- The live preview was confirmed as a file written by sd-cli, not watched in the browser during a real run.
- Audio into chat: llama.cpp accepts OpenAI `input_audio` parts with LFM3-Omni (verified by hand: a `say` WAV of "The weather
  in Paris is sunny and warm today." came back verbatim), but wiring it into chat needs files this package does not own
  (see Requests).
- Families marked "recognised, not tested" above; user LoRA files; `astrala/hub.py` downloads ignore the pinned `revision`
  (the setup endpoint passes it; see Requests).
- "Use in chat" attaches through an `attach-image` event that `chat.js` does not handle yet; until then it copies the image
  to the clipboard and says so.
- Remote endpoints do not support editing.

## Routes (all with explicit POLICY)

| Route | Minimum role |
| --- | --- |
| `GET /api/imagegen/status` | user (admins also get engine path, bundle state, setup) |
| `POST /api/imagegen/jobs`, `GET /api/imagegen/jobs`, `GET /api/imagegen/jobs/{id}`, `GET /api/imagegen/jobs/{id}/preview`, `POST /api/imagegen/jobs/{id}/cancel` | user (own jobs only, 404 otherwise) |
| `GET /api/imagegen/images`, `GET /api/imagegen/images/{id}`, `DELETE /api/imagegen/images/{id}` | user (own images only) |
| `POST /api/imagegen/setup` | admin |
| `POST /v1/images/edits`, `POST /v1/rerank` | public prefix; the handlers authenticate (`_v1_principal`), apply rate limit/quota and key model limits |

## Decisions

- Images are files in the existing per-account media folder (`/api/media/files/{id}`, sandbox CSP) plus a row in
  `imagegen_images`; retention deletes rows and files older than `retention_days`.
- Each image counts `imagegen_tokens_per_image` (default 1000) output tokens against the daily token quota; optional
  `imagegen_daily_images` cap (0 = off); at most 3 waiting jobs per account.
- Turbo models ignore the steps field (the sigma schedule fixes 8 steps) and negative prompts need CFG > 1.
- `/v1/images/generations` with `b64_json` now also stores the image in the caller's gallery.

## Edits outside the package's own files

`astrala/hub.py` (small, additive): `EXTRA_CLASSIFIERS` hook list called first in `_classify`; library scan keeps every
non-chat/non-embedding task (was a fixed tuple); repo details offer quants for sd.cpp GGUF image repos.

## New dependencies

None in `.venv`. External: stable-diffusion.cpp binary release (engines/sdcpp, git-ignored).

## Round 6 downloads (all into the shared Hugging Face cache with `revision=` pinned; no pickle, no remote code)

clip_l.safetensors 0.25 GB, FLUX ae 0.34 GB, Qwen3-4B-Q4_K_M.gguf 2.50 GB, flux2-vae.safetensors 0.34 GB,
flux-2-klein-4b-Q4_0.gguf 2.46 GB, z_image_turbo-Q3_K.gguf 3.14 GB, sdxl_vae.safetensors 0.34 GB,
sdxl_lightning_4step_lora.safetensors 0.39 GB, sd_xl_base_1.0.safetensors 6.94 GB, flux1-schnell-q4_k.gguf 6.88 GB,
t5xxl_fp8_e4m3fn.safetensors 4.89 GB — about 28.5 GB. Revisions are the ones in `FAMILIES[*]["bundle"]`. Quantisations
were chosen small because the network ran at 0.4–15 MB/s: Z-Image Q3_K (the engine's own Z-Image example), klein Q4_0,
FLUX.1 schnell q4_k, text encoders Q4_K_M / fp8 — all gave correct pictures above.

## Round 6 requests for the lead

- `astrala/hub.py` `Downloads._run`: pass `revision=f.get("revision")` to `hf_hub_download` when a file dict carries one.
  `/api/imagegen/setup` now sends the pinned revision of every bundle file; today the hub downloads the repo's main.
- README: "Create → Image runs Qwen-Image 2.1, Z-Image Turbo, FLUX.1 schnell, FLUX.2 klein and SDXL (with a 4-step
  Lightning variant) locally through stable-diffusion.cpp; FLUX.1 dev/Kontext, FLUX.2 dev, SD 3.5, SD 1.5, Chroma and
  Qwen-Image v1/Edit run with your own files but are marked not tested."
- STATUS: "images (round 6): 5 new families verified with real 1024×1024 images (Z-Image Turbo 69 s, FLUX.2 klein 25 s,
  FLUX.1 schnell 55 s, SDXL 42 s, SDXL Lightning 14 s); per-family download bundles; model picker grouped by family;
  img2img/reference edit per family (fake-engine tested); image jobs inside gpu_jobs.heavy."
