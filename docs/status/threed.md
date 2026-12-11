# Package `threed` — local 3D model generation (image → mesh, text → picture → mesh)

> Removed on 2026-12-10: 3-D generation has no C++ engine yet and was dropped with the Python app. Kept as history.

Status: works and was really run (image-to-3D on MPS). Text-to-3D chaining is tested with fakes only.

## Candidates checked (from the repositories and model cards, 2026-12-09)

| Model | Weights | Code | Verdict |
| --- | --- | --- | --- |
| **Hunyuan3D-2mini** (`tencent/Hunyuan3D-2mini` @ `f90a0f7df7d5e6f71109cf333f6a95a0ae3194a6`) | `.safetensors` (fp16) for every DiT/VAE variant, not gated | `hy3dgen` in `Tencent-Hunyuan/Hunyuan3D-2` (README: "supports Macos, Windows, Linux"); the shape pipeline is plain PyTorch, its scheduler has an MPS code path, the DINOv2 conditioner is built from the config and its weights are in the same safetensors file | **chosen**: Turbo DiT (3.82 GB) + Turbo VAE (FlashVDM decoder, 0.41 GB); shape only |
| Hunyuan3D-2mini/2 texture (`hunyuan3d-paint-v2-0-turbo`) | text encoder and UNet partly `pytorch_model.bin` / `.bin` (pickle) | needs `custom_rasterizer` (CUDA extension) | not runnable here |
| Hunyuan3D-2.1 | shape model only as `model.fp16.ckpt` (pickle) | | recognised, not runnable |
| Stable Fast 3D (`stabilityai/stable-fast-3d`) | `model.safetensors`, but **gated** (`gated: auto`, licence acceptance) | compiled extensions | not used (gated) |
| TripoSR (`stabilityai/TripoSR`) | only `model.ckpt` (pickle) | | not used |
| TripoSG (`VAST-AI/TripoSG`) | safetensors, MIT | own pipeline + BiRefNet background removal with remote code | recognised, not set up |
| TRELLIS | | CUDA-only kernels | recognised, not runnable |

Background removal: the Hunyuan demo uses `rembg` (U²-Net ONNX downloaded from GitHub at run time). Not used. The worker
keeps a transparent picture's alpha, else removes a plain background by flood fill from the border (numpy/scipy, no
weights, no network); text-to-3D asks the image model for a plain white background. A busy background is kept (noted).

## Pieces

| Piece | Where |
| --- | --- |
| Service: request validation, job queue (one worker, FIFO, cancel, ≤2 pending per account), child process per job inside `gpu_jobs.heavy("3d")`, memory freeing first (imagegen's `free_memory`), storage, quota, retention, text-to-3D chaining, hub hook `classify_3d`, setup (venv + pinned source + weights) | `astrala/threed.py` |
| Routes, POLICY, KIND_HOOKS registration | `astrala/features/threed.py` |
| Worker run in `engines/threed/venv` (`-I`, scrubbed env, offline): background removal, Hunyuan3D-2mini Turbo + FlashVDM, floater/degenerate cleanup, face reduction, GLB/OBJ/STL export, software-rendered preview PNG, `@@ {json}` progress | `tools/threed_worker.py` |
| Create → 3D tab: setup card (admin), picture upload / pick from your images / description (two steps shown), quality / steps / guidance / seed / max faces / background switch, progress, three.js viewer (orbit, zoom, pan, keyboard), GLB/OBJ/STL downloads, gallery (12 per page) with delete | `static/js/pages/create/threed.js`, `static/css/create-threed.css` |
| Viewer library: three.js **0.187.0** from the npm registry (`three-0.187.0.tgz`, integrity `sha512-Qiu7R+Cmh8CstZsY1uJOSWnVlfo7ZtNLV7mF8Jltk3LB3AtDu9cRZlcnRKkAk8Y4z6KKw35z7Y7Urd7jWY8etA==`, checked). Files: `build/three.module.js`, `build/three.core.js`, `examples/jsm/loaders/GLTFLoader.js`, `controls/OrbitControls.js`, `utils/BufferGeometryUtils.js`, `utils/SkeletonUtils.js`, `LICENSE` (MIT). Only change: `from 'three'` → `from './three.module.js'` and `../utils/X.js` → `./X.js` (no import map needed under the CSP). No eval, no workers, no WASM; no Draco/meshopt/KTX2 decoders. 2.3 MB, loaded only when a model is shown. | `static/vendor/three/` |
| Fake engine for tests | `tests/fake_threed_engine.py` |

## Engine environment

- `engines/threed/venv` (git-ignored) created with the app's CPython 3.14 (`python -m venv`), never touching `.venv`.
  `pip install --only-binary=:all: --no-deps` of the exact set in `astrala/threed.py` `LOCK` + `FREEZE_EXTRA` (61 packages):
  torch 2.15.0, torchvision 0.29.2, diffusers 0.43.0, transformers 5.27.0, einops 0.8.2, omegaconf 2.4.0, trimesh 5.2.3,
  safetensors 0.8.0, pillow 13.0.0, opencv-python-headless 5.1.0.95, scikit-image 0.26.0, scipy 1.18.1, numpy 2.5.5,
  pymeshlab 2025.7.post1, fast_simplification 0.2.0, PyYAML 6.0.4, tqdm 4.70.1 (+ their dependencies). 1.4 GB on disk.
- Source: `engines/threed/src` = `Tencent-Hunyuan/Hunyuan3D-2` at commit `f8db63096c8282cb27354314d896feba5ba6ff8a`
  (git fetch of that commit; HEAD verified). Not pip-installed (its setup.py pulls gradio/rembg/onnxruntime); the
  worker puts it on `sys.path`. Only `.safetensors` paths are passed (`from_single_file(..., use_safetensors=True)`).
- Admin "Set up engine" / "Download model" on the 3D tab run the same steps (`POST /api/threed/setup`, gated like the
  Engines page by `engines.policy`).

## Routes

| Route | Minimum role |
| --- | --- |
| `GET /api/threed/status` | user (admins also get engine/weights/setup detail) |
| `POST /api/threed/jobs`, `GET /api/threed/jobs`, `GET /api/threed/jobs/{id}`, `POST /api/threed/jobs/{id}/cancel` | user (own jobs only, 404 otherwise) |
| `GET /api/threed/models`, `GET /api/threed/models/{id}`, `DELETE /api/threed/models/{id}`, `GET /api/threed/models/{id}/file/{glb\|obj\|stl}` | user (own rows; format checked; fixed media type, `nosniff`, `Content-Disposition: attachment`, `CSP: sandbox`) |
| `POST /api/threed/setup` | admin |

No OpenAI-style endpoint (there is no established shape for 3D).

## Limits

Upload ≤ 20 MB, PNG/JPEG/WebP sniffed by content, 16–4096 px per side; description ≤ 2000 characters; steps 1–50;
guidance 0–15; quality draft/standard/high = octree 192/256/380; max faces 1 000–200 000; ≤ 2 waiting jobs per
account; optional `threed_daily_models` (0 = off); each model counts `threed_tokens_per_model` (2000) against the daily
token quota. Files are under the account's media folder (`<media>/<account>/threed/<id>.{glb,obj,stl}`), previews
and uploaded inputs through `media.save_file`; retention follows `retention_days`.

## Real runs (Apple Silicon Mac, 64 GB of memory; each under `tools/gpu_lock.py`)

Input: `.test-data/threed-outputs/input-apple.png` (512×512 red apple on a white plate, made by this app's Qwen-Image 2.1 Turbo).
Settings: Hunyuan3D-2mini Turbo + FlashVDM VAE, 5 steps, guidance 5, octree 256 ("standard"), seed 7, max 100k faces, MPS fp16.

| Run | Wall time | Load / generate | Peak memory | Result |
| --- | --- | --- | --- | --- |
| worker directly (`/usr/bin/time -l`) | 33.3 s | 19.4 s / 9.6 s (+ cleanup, export, preview) | footprint 8.88 GB, max RSS 12.8 GB | GLB 1.8 MB, 50 002 vertices, 100 000 faces (reduced by pymeshlab), watertight, bbox (-0.998, -0.848, -0.970)–(0.959, 0.816, 0.934), no texture, no vertex colours |
| through the server (`test_threed_real`) | 27.5 s job | | RSS 11.76 GB (ps) | same mesh (same seed → identical counts and bounds); engine process gone afterwards |

Checked by eye: the software preview and the three.js viewer (`viewer-apple-light.png`, `viewer-apple-dark.png`, real GLB
in the Create → 3D tab in Chrome, no console errors under the page CSP) show the apple with its stem standing on the
plate. The background step cut away part of the white plate's rim (white on white), and the model completed the plate anyway.
Files are in `.test-data/threed-outputs/` (`run1/` = mesh.glb/.obj/.stl, preview.png, input_rgba.png, log.txt; `server-apple.*`).

Compatibility fix found by the real run: transformers 5 renamed the DINOv2 weights (q/k/v/o_proj, SwiGLU `weights_in` →
`gate_proj` + `up_proj`). The worker remaps the checkpoint's keys when loading (old code: `chunk(2)` → `silu(first) * second`).

## Tests

| Test | Count | Result |
| --- | --- | --- |
| `tests/unit/test_threed.py` (classification of 8 3D repos through `hub.classify`, validation, job path with the fake engine as a real child process: progress, files, ownership, cancel kills the process, failure, not-set-up, quota, pending limit, text-to-3D chaining, retention, scrubbed env, POLICY) | 28 | pass |
| `tests/integration/test_threed_server.py` (server mode: status per role, admin-only setup, upload job + GLB/OBJ headers, A/B isolation on job/cancel/model/file/delete/preview, CSRF, bad input, text-to-3D two steps with the fake sd-cli, gallery source, cancel) | 5 | pass |
| `tests/ui/test_ui_create_threed.py` (upload → progress → WebGL canvas drawn → orbit drag → GLB download → delete; 1280 light, 390 dark; admin setup card; no console errors) | 3 | pass |
| `tests/integration/test_threed_real.py` (`real_model`; real image-to-3D through the server, GLB parsed with trimesh) | 1 | pass (run 2026-12-09 under gpu_lock) |
| `tests/unit` (whole suite, once) | | pass |

## Downloads

- `tencent/Hunyuan3D-2mini` @ `f90a0f7df7d5e6f71109cf333f6a95a0ae3194a6`: `hunyuan3d-dit-v2-mini-turbo/model.fp16.safetensors`
  (3.82 GB, sha256 `bdbcef30dd0149a281e17d5b5b1fdad1122c904e098a42f3100e04e03c247bc4`, matches the LFS oid),
  `hunyuan3d-vae-v2-mini-turbo/model.fp16.safetensors` (0.41 GB), two config.yaml. In the shared HF cache.
- Engine environment 1.4 GB (PyPI wheels), source 159 MB (git), three.js tarball 4.8 MB. Total ≈ 5.8 GB.

## Not done / not verified

- Text-to-3D with the real image model was not run (only with the fake sd-cli); the chain code path is the same `features.imagegen.generate`.
- No texture: Hunyuan3D-Paint needs a CUDA rasterizer and partly pickle weights. Meshes are untextured (grey in the viewer).
- The admin "Set up" buttons were not run end-to-end in the UI (the environment and weights were created by hand with the same
  pinned commands). Weight download in setup uses `hf_hub_download`, which in this huggingface_hub (2.6.0) restarted from zero
  after a network error; on a slow or flaky link it can take very long. The weights here were fetched with a resumable curl
  and checked against the LFS sha256.
- Progress reports only some sampling steps (the pipeline's callback fires at steps 0 and 3 of 5), so the bar jumps.
- Only one 3D model (2mini Turbo); 2.0/2mv share the engine but have no tested recipe.

## Lines for README / STATUS

- README: "Create → 3D makes a 3D mesh (GLB/OBJ/STL) from a picture or a description on the Mac's GPU with Hunyuan3D-2mini
  Turbo (about 30 s, about 9 GB), in its own PyTorch environment set up from the 3D tab; untextured, licence non-commercial and not for the EU/UK/South Korea."
- STATUS: "threed: image-to-3D works (Hunyuan3D-2mini Turbo, MPS, 33 s, 8.9 GB footprint, 50k-vertex watertight mesh); text-to-3D chained through image generation (fake-tested); three.js viewer vendored."

## Requests for the lead

- Run `tools/route_table.py --write` (the `docs/SECURITY.md` route table is stale with the new routes of all packages).
- Optional: add `"glb": "model/gltf-binary"` to `media.MEDIA_TYPES` only if you want 3D files in the general media route; today they are served only by `/api/threed/models/{id}/file/{fmt}` (attachment, nosniff, sandbox).
- The 3D stub in `static/js/pages/create/threed.js` used icon `view_in_ar`, which is not in the icon font subset; the tab now uses `deployed_code`.
- Module `threed` is already in `features.MODULES`. No `.venv` dependencies added.
