# Video generation (package `video`, feature module `videogen`)

> Historical handoff of the Python app (round 5). The Python code it describes was removed on 2026-12-10; the C++
> state of this area is in `cpp/docs/status/` and the README.

Short clips from a description (text to video) or from a first frame (image to video) on this Mac with the
stable-diffusion.cpp engine the image generator already installs (`engines/sdcpp/current/sd-cli`, release
`master-1206-baf0da0`, `-M vid_gen`). Create page → **Video** tab, plus a JSON API.

## How it works
- `astrala/videogen.py`: families, model-browser hook, request limits, the `sd-cli` child process, WebM reading,
  the job queue, gallery storage. `astrala/features/videogen.py`: routes, POLICY, SCHEMA, KIND_HOOKS registration.
- One child process per job (own process group), started inside `gpu_jobs.heavy("video", ...)`; chat models held by
  the model manager and the speech engines are unloaded first. Cancel kills the process group; the engine process is
  gone after every job, cancel or error (unit and real tests check this with `ps`/`pgrep`).
- Output: `sd-cli` writes **WebM with VP8 video, every frame a key frame** (checked on a real clip: 33/33 key frames).
  Chromium, Firefox and Safari 15+ play it natively, so no ffmpeg or conversion is needed. The poster is the first VP8
  key frame re-wrapped as a WebP image (pure Python; a VP8 key frame is a lossy WebP bitstream).
- **Clips with sound (LTX-2.5)**: this sd-cli build refuses WebM with audio (`[E] media I/O failed: ... WebM audio
  encoding requires FFmpeg`), so for those the engine writes **AVI (MJPEG video + 16-bit stereo 48 kHz PCM)**, which it
  can do without FFmpeg, and `avi_to_webm_wav()` converts it in pure Python: each JPEG frame is re-encoded by Pillow as a
  WebP/VP8 key frame into a WebM, and the PCM becomes a WAV. Both are stored; the player plays the WAV in sync with the
  `<video>` (play, pause, seek, loop). The WebM itself has no audio track. Clip and poster are stored per account through `astrala/media.py` (`save_file`
  with `webm` / `webp`) and served by `/api/media/files/{id}` (owner only, `video/webm`, nosniff, Range requests).
- Progress the page polls: phase (waiting for another heavy job, loading, encoding, sampling, decoding, saving),
  step n of m, percent, elapsed, estimate (from the sampling rate after step 2), peak engine memory.
- Limits (server-side): prompt 2000 chars; 256–1280 px per side and at most 1280×704 worth of pixels, multiples of
  32; 5–121 frames (rounded to 4n+1 for Wan, 8n+1 for LTX); 4–30 fps; 1–60 steps; first frame PNG/JPEG/WebP ≤ 20 MB,
  sniffed by content; **one queued or running clip per account**; optional daily clip quota
  `videogen_daily_videos` (0 = off, counted from a ledger so deleting clips does not reset it); each clip records
  `videogen_tokens_per_video` (5000) against the account's token quota/usage; server mode also applies the
  account's rate limit (`_prepare_run`). Gallery rows follow `retention_days` (daily maintenance).
- Model browser: `classify_video` is appended to `imagegen.KIND_HOOKS`: tested families show as runnable video
  models; UMT5 / Wan VAE / LTX VAE / Gemma-LTX encoder repos as companion files; Wan 14B / I2V-14B / FLF2V / VACE /
  S2V, LTX-2.3 / LTX-Video, HunyuanVideo, LingBot, CogVideoX, Mochi, SkyReels, Open-Sora as "recognised, not tested"
  (pickle-only and Diffusers layouts say so).

## Families
| Family | Files (pinned) | Recipe | Status |
| --- | --- | --- | --- |
| Wan 2.1 T2V 1.3B | `Comfy-Org/Wan-2.1@d6258323e18f14c60d37899da97ca555f3118259` `split_files/diffusion_models/wan2.1_t2v_1.3B_fp16.safetensors` (2.84 GB), `split_files/vae/wan_2.1_vae.safetensors` (0.25 GB); `city96/umt5-xxl-encoder-gguf@b535255bee98c2b0a59ea7c0ae2dcd0c6657b3b7` `umt5-xxl-encoder-Q8_0.gguf` (6.04 GB) | 832×480, 33 frames, 16 fps, 20 steps, CFG 6, flow shift 3, euler, Wan negative prompt | **tested** (text to video) |
| Wan 2.2 TI2V 5B | `QuantStack/Wan2.2-TI2V-5B-GGUF@57437632ddd08bdcbd1508c866aa22e126ed51d2` `Wan2.2-TI2V-5B-Q8_0.gguf` (5.40 GB); `Comfy-Org/Wan-2.2@5df3a4a3ed0628002308022198249dbbbd045d09` `split_files/vae/wan2.2_vae.safetensors` (1.41 GB); same UMT5 | 832×480, 49 frames, 24 fps, 20 steps, CFG 5, flow shift 3; image to video with `-i` | see results below |
| LTX-2.5 dev (with sound) | `unsloth/LTX-2.5-GGUF@ac3c540c6025903784336e99b2dc179385c4c3b7`: `ltx-2.5-22b-dev-Q4_K_M.gguf` (13.58 GB), `vae/ltx-2.5-video-vae-conv-bf16.safetensors` (1.45 GB), `vae/ltx-2.5-audio-vae-bf16.safetensors` (0.36 GB), `text_encoders/gemma4-12b-with-proj-ltx-2.5-bf16.safetensors` (26.26 GB) | 768×512, 49 frames, 24 fps, 20 steps, CFG 3, euler, `--llm` + `--audio-vae`, `--offload-to-cpu` (engine docs `docs/models/ltx2.md`) | **tested** (text to video with sound); image to video is wired (`-i`) but not run |

Why these files: the engine docs (`docs/models/wan.md`, `docs/models/ltx2.md` at the pinned commit) name exactly
these components. Lightricks' own `Lightricks/LTX-2.5` repo is **gated** (skipped); `unsloth/LTX-2.5-GGUF` is not
gated and has the Q4_K_M transformer, the conv video VAE (the engine does not implement the default diffusion
decoder VAE), the audio VAE and the LTX Gemma 4 encoder. That encoder exists only as bf16 safetensors (no GGUF from
an allowed converter); the engine docs convert it with `sd-cli -M convert`. LTX-2.5 needs no separate embeddings
connectors (the projection is bundled in the encoder). The distilled LTX-2.5 variant is recognised but has no recipe.
Note: the Comfy-Org repos were renamed (`Wan_2.1_ComfyUI_repackaged` → `Wan-2.1`, `Wan_2.2_ComfyUI_Repackaged` →
`Wan-2.2`); the new names are used so the cache folder matches.

## Real results (outputs in `.test-data/video-outputs/`)
- **Wan 2.1 T2V 1.3B**, "a red fox trotting through fresh snow in a pine forest, morning light", seed 7, 832×480,
  33 frames at 16 fps (2.1 s), 20 steps: done, WebM 2.28 MB, 33 VP8 frames (all key frames), poster and frame 28
  decoded and looked at (a fox in snow, it moves between frames). 2121 s end to end, engine peak RSS 7.2 GB.
  **The 2121 s were measured while several other workers' GPU generations ran at the same time** (it was not run
  under `tools/gpu_lock.py`); it is not a clean timing. Engine process gone afterwards (checked by the test).
- **Wan 2.2 TI2V 5B, image to video** (first frame = the Wan 2.1 fox poster, uploaded as `image_b64`),
  "the fox keeps trotting through the snow, the camera follows it", seed 5, 640×384, 25 frames at 24 fps (~1 s),
  16 steps, CFG 5, flow shift 3: done **under `tools/gpu_lock.py`**, WebM 0.96 MB, 25 VP8 frames; first and last
  frames decoded and looked at (`wan22-ti2v-5b-i2v-first-last.png`: the given picture, then the fox has moved
  across the frame). 1951 s end to end, engine peak RSS 7.45 GB, engine process gone afterwards. This is far
  slower than the image engine (Qwen-Image ~8 s/step at 1 MP); the run had no per-phase timing yet, so where the
  time goes (sampling vs per-frame VAE decode with `--vae-tiling`) is not measured. Jobs now record
  `phase_seconds` and the engine's `sec_per_step` to find out.
- **Wan 2.2 TI2V 5B, text to video**: not run (time budget); the same model and recipe ran image to video above.
- **LTX-2.5 dev Q4_K_M with sound** (owner's request), "waves rolling onto a sandy beach at sunset, seagulls calling,
  the sound of the surf", seed 4, 512×320, 25 frames at 24 fps (~1 s), 12 steps, CFG 3, through the app's own job
  path **under `tools/gpu_lock.py`**: done in **304.5 s** (encode 21 s, sampling 64 s ≈ 3.9–4.1 s/step per the engine's
  own bar, **VAE decode 219 s**, the rest load/save); engine peak RSS 32.4 GB (direct run: peak memory footprint
  35.6 GB). WebM 0.50 MB, 25 VP8 frames, 512×320; poster looked at (sea, waves, sunset sky, beach); WAV 1.05 s,
  stereo 48 kHz, not silent (RMS ≈ 3900, peak 16621). Files: `ltx25-q4-t2v.webm/.wav/-poster.png/.json`.
  Text encoder: the LTX Gemma 4 12B encoder is published only as bf16 safetensors (26.26 GB); it was converted once
  with the engine's own converter (`sd-cli -M convert -m <bf16> --type q8_0`, 99 s, as `docs/models/ltx2.md` shows) to
  **`~/.cache/huggingface/astrala-converted/gemma4-12b-with-proj-ltx-2.5-Q8_0.gguf` (15.04 GB)**. The app looks in
  `<HF cache parent>/astrala-converted/` first and falls back to the bf16 file; the run above used the Q8_0 GGUF
  (~28 GB of weights instead of ~41 GB; bf16 was not tried, to stay safely inside 64 GB). The setup card downloads the
  bf16 file only: converting it is a manual step (one command, above) today.
- **Where the time goes**: in the LTX run, VAE decode (with `--vae-tiling`) took 72% of the wall time; the Wan runs
  (1951–2121 s) were not split by phase, but decode is the likely main cost there too. Trying without `--vae-tiling`
  (more memory, likely much faster on 64 GB) is the first thing to measure next.

## Downloads (this package)
Wan: 2.84 + 0.25 + 1.41 + 5.40 + 6.04 = 15.9 GB. LTX-2.5: 13.58 + 1.45 + 0.36 + 26.26 = 41.7 GB, plus the 15.04 GB
converted encoder on disk. All pinned (revisions above), sha256 of the resumed 26 GB encoder checked against its LFS
oid. Total ≈ 57.6 GB downloaded.

## Not done
- Wan 2.2 TI2V 5B text to video and LTX-2.5 image to video: wired and covered by fake tests, not run for real.
- First/last-frame (FLF2V) and LTX-2.5 distilled: not offered. No OpenAI-style video endpoint.
- Automatic encoder conversion from the setup card (manual command today).

## Routes and roles
| Route | Role |
| --- | --- |
| `GET /api/videogen/status` | user (admin also sees the bundle list) |
| `POST /api/videogen/jobs`, `GET /api/videogen/jobs`, `GET /api/videogen/jobs/{id}`, `POST /api/videogen/jobs/{id}/cancel` | user (own jobs only, others 404) |
| `GET /api/videogen/videos?offset&limit`, `GET /api/videogen/videos/{id}`, `DELETE /api/videogen/videos/{id}` | user (own only) |
| `POST /api/videogen/setup` `{family}` | admin (starts the pinned bundle downloads; nothing in the request names a repo/path) |
Files: `/api/media/files/{id}` (existing, owner only). No OpenAI-style video endpoint (no established shape).

## Tests
- `tests/unit/test_videogen.py` (fake engine object + the fake sd-cli process), `tests/integration/test_videogen_server.py`
  (server mode, roles, isolation), `tests/ui/test_ui_create_video.py` (Chrome plays the WebM; 1280 light, 390 dark,
  setup card), `tests/integration/test_videogen_real.py` (`real_model`; run it through `tools/gpu_lock.py`).
- Fake engine: `tests/fake_sd_video.py` (progress lines like sd-cli, writes a real VP8 WebM made with Pillow).

## Safety
Every weights path handed to the engine (model, VAE, audio VAE, text encoder, LoRA) passes
`modelsafety.require_safe_file` (safetensors / GGUF only); pickle-only repos are classified "recognised, not tested"
and never runnable (unit test `test_unsafe_weights_refused`).

## README / STATUS lines
- README: "Create → Video makes short clips on this Mac with stable-diffusion.cpp: Wan 2.1 T2V 1.3B, Wan 2.2 TI2V 5B
  (text or a first frame) and LTX-2.5 (Q4, with sound). Clips are WebM, played by the browser; sound is a WAV kept in sync."
- STATUS: "Video generation: Wan 2.1 1.3B t2v, Wan 2.2 5B i2v and LTX-2.5 Q4 t2v with sound verified for real
  (outputs in .test-data/video-outputs/); per-account jobs, gallery, quotas, admin-only setup; 35 unit, 5 integration,
  3 UI, 4 real tests."

## Requests for the lead
- `astrala/media.py`: add `"webm": "video/webm"` to `MEDIA_TYPES` (the feature registers it at import with
  `setdefault` until then).
- `astrala/hub.py` downloads ignore the pinned revision (`hf_hub_download` without `revision=`); pass the bundle's
  revision through `downloads.start` so the setup card fetches exactly the tested files (same for image bundles).
- Icon font subset (`static/vendor/fonts`): add `movie`/`videocam`; the tab uses `layers` meanwhile.
- Module name `videogen` is already in `features.MODULES`.
- `MEDIA_TYPES` also needs `wav` (already there) — the LTX sound track is stored as WAV.
