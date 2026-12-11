# engine — astrala-engine (status 2026-12-10, builder engine1)

llama.cpp, whisper.cpp, stable-diffusion.cpp and acestep.cpp compiled from the pinned sources in engines/src into one
program, `astrala-engine <tool> [args...]` (cpp/src/engine). Design, flags, pins, licences and measurements:
engines/MANIFEST.md.

- `cpp/src/engine/CMakeLists.txt`: one ExternalProject sub-build per upstream project (own ggml each), the hardening
  code-generation flags without warnings/-Werror for third-party code only, `engine_sources_verified`
  (`engines/build.sh verify`), the `astrala-engine` target (not in `all`; ON by default in Release without sanitizers).
- `cpp/src/engine/isolate.cmake`: `ld -r` per project, main renamed to `<tool>_main`, everything else local; fails
  unless the object exports exactly the entry points.
- `cpp/src/engine/engine_main.cpp`: the dispatcher (10 tools; unknown tool or no tool: usage, exit 2; `--help`: exit 0).
- Core: `platform::engine_command(tool)` / `engine_program()` / `engine_tool_known()` / `kEngineTools` /
  `engine_candidates_for(exe)` replace `engine_binary` / `engine_family` / `engines_user_dir` (removed). In an app
  bundle only `Contents/MacOS/astrala-engine` is used; outside one a set `$ASTRALA_ENGINES_DIR` only (no fallback), else the build folder,
  `engines/build/bin`; callers in feat_localmodels, feat_imagegen, feat_audio3d, feat_apicompat,
  feat_appmgmt updated. feat_appmgmt: in-app llama.cpp install / upgrade / runtime selection removed (routes kept,
  they answer `kEngineShipsWithApp`); registry lists acestep.cpp; llama.cpp has no version index.
- Packaging: `astrala-pack --engine FILE` -> `Contents/MacOS/astrala-engine`, MANIFEST.md and licence texts ->
  `Contents/Resources/engine-licenses/`; deploy/macos/build_app.sh builds the engine in its Release folder through
  engines/build.sh.

Not verified at run time: whisper.cpp and acestep.cpp tools beyond `--help` (no ggml Whisper or ACE-Step GGUF model on
this Mac); llama-server / sd-server as servers.
