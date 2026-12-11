# platform (builder "paths", 2026-12-10)

Public header: `cpp/include/astrala/platform/paths.hpp` (namespace `astrala::platform`, library `astrala_platform`,
DEPS base; `cpp/src/platform/CMakeLists.txt`). `astrala_app` now DEPS `platform`, so every `-DASTRALA_ONLY=...` list
that contains `app` must also contain `platform`.

## Contract (.scratch/NOPY.md point 5)
- `data_dir()`: `$ASTRALA_DATA` (~ expanded, made absolute, normalised) else `~/Library/Application Support/Astrala`.
- `models_dir()` = data_dir()/models; `hf_hub_dir()` = models_dir()/hub (HF hub layout).
- `engines_user_dir()` = data_dir()/engines; user-installed engines live in `engines_user_dir()/<family>/<program>`,
  family = `engine_family(program)`: llama-* -> llama, whisper-* -> whisper, sd / sd-* -> sdcpp, ace-* -> acestep.
- `engine_binary(program)`: `$ASTRALA_ENGINES_DIR/<p>`, `engines_user_dir()/<family>/<p>`,
  `<X.app>/Contents/Resources/engines/<p>`, `<repo>/engines/build/bin/<p>` (repo = nearest ancestor of the running
  executable holding cpp/CMakeLists.txt, at most 8 levels). Accepts only a regular non-symlink file, executable,
  owned by euid or root, not group/world writable; every folder from the (resolved) root down: real folder, owned by
  euid or root, not group/world writable. Names: 1..64 of [A-Za-z0-9._+-], no leading '.' or '-'. Never PATH.
- Helpers: `engine_family`, `valid_program_name`, `EngineCandidate`, `engine_candidates`, `first_acceptable`,
  `engine_file_problem`, `current_executable`, `child_hf_home/child_hf_hub_cache/child_llama_cache`.
- Import: `legacy_hf_hub_dir()` (HF_HUB_CACHE, HF_HOME/hub, ~/.cache/huggingface/hub), `list_importable(src, dest)`,
  `import_hf_cache(src, dest, ImportOptions{only, force_copy})`. Kinds: gguf, sdcpp (GGUF or single-file
  safetensors, not diffusers), whisper (ggml-*.bin or GGUF named whisper), acestep (GGUF named ace-step). MLX never
  (name contains mlx in any case, config.json with "quantization" / mlx library_name or tags, *.npz, mlx_config.json).
  rename(2), else copy + verify (type, link target, size, bytes, entry count) + rename into place + delete source.
  Limits: kImportMaxFilesPerRepo 100000, kImportConfigMax 1 MiB.
- Route: GET/POST `/api/engines/hf-import` (feat_appmgmt engines_routes.cpp; admin via the existing
  `^/api/engines(/|$)` rule; POST needs `"confirm": true`, optional `"repos": [...]`, body <= 64 KiB, <= 2000 repos;
  audited as `engines.hf_import`).

## Tests
test_platform (9 tests, fake trees under .test-data/paths/<build>), feat_appmgmt engines tests (runtime copy into
<data>/engines/llama, tamper check, hf-import route), feat_localmodels engine_lookup_test.cpp. Debug, ASan+UBSan and
Release: platform, app, netclient, feat_appmgmt, feat_localmodels all pass.
