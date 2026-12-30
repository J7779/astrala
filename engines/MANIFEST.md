# Astrala engines — build manifest

llama.cpp, whisper.cpp, stable-diffusion.cpp and acestep.cpp are compiled from source as part of Astrala's own build
into ONE program, `astrala-engine` (CMake target in `cpp/src/engine/`), run by the core as a separate sandboxed child
process: `astrala-engine <tool> [args...]`, tool = `llama-server`, `llama-bench`, `llama-fit-params`, `whisper-cli`, `whisper-server`,
`sd-cli`, `sd-server`, `ace-lm`, `ace-synth`, `ace-server`, `ace-understand` (same options, output and exit codes as
the upstream program of that name; unknown tool: usage, exit 2). No separate llama-server / sd-cli / whisper-cli /
ace-* files ship. Sources: `engines/src/` (pinned and verified by `engines/build.sh fetch|verify`), gitignored.
Target: macOS arm64, Metal, minimum macOS 27.0 (same as the C++ core). Recorded 2026-12-10 on Apple clang 21.0.0,
CMake 4.4.5; the llama.cpp pin was moved on 2026-12-29 (see "The llama.cpp pin"), the other three are unchanged.

## Projects

| Project | Repository | Pin | Commit | Licence | Tools in astrala-engine |
|---|---|---|---|---|---|
| llama.cpp | https://github.com/ggml-org/llama.cpp | tag `b13805` (2026-12-29, rolling build, see below) | `7bbd213072979b31829186d401fdfd8bd917e655` | MIT | `llama-server`, `llama-bench`, `llama-fit-params` |
| whisper.cpp | https://github.com/ggml-org/whisper.cpp | tag `v1.9.6` (2026-11-23, latest release) | `96ec4d9823e9d0211944172da35f9f29134af990` | MIT | `whisper-server`, `whisper-cli` |
| stable-diffusion.cpp | https://github.com/leejet/stable-diffusion.cpp | tag `master-1218-1f84309` (2026-12-09, latest release) | `1f843098c1f25f432846aa7e4fc11011b53ff51c` | MIT | `sd-cli`, `sd-server` |
| acestep.cpp | https://github.com/ServeurpersoCom/acestep.cpp | no tags upstream; `master` of 2026-11-17 | `973517be024ff8b6bbd50e0adc9e308ab2ed71b3` | MIT | `ace-server`, `ace-synth`, `ace-lm`, `ace-understand` |

acestep.cpp canonical upstream: `ServeurpersoCom/acestep.cpp` is the original (not a fork). `ace-step/acestep.cpp`
redirects to `ACE-Music/acestep.cpp`, which GitHub lists as a fork of ServeurpersoCom's, last pushed 2026-05-18.

### The llama.cpp pin

`b13805` is a rolling build (upstream publishes one for most merges and marks it "pre-release"), not a stable release.
The newest stable tag, `v1.2.0` (2026-12-16), is older than Muse Glimmer 1.5 (2026-12-18) and lacks what it needs:

| Upstream change | Merged | What it brings |
|---|---|---|
| 35153, 35170, 35195 | 12-18, 12-19 | Glimmer 1.5 vision and video; frame sampling and precision fixes |
| 35283 | 12-21 | token-aware Muse parser: tool calls no longer fail with "unparsed peg-native output"; reasoning budget |
| 35590 | 12-24 | tool arguments that may have several types |
| 35795 | 12-28 | the model sees the `response_format` schema |
| 35707 | 12-24 | GLM-5.4 (text) |

35302, 35428 and 35466 were closed without a merge: 35283 covers the first two, upstream rejected the third.

Why this build and not an earlier one: 34944 (2026-12-23) let the Metal backend reuse memory that was still needed in
mixture-of-experts models (upstream issue 36170, seen with Muse Spark). 36186 fixes it and is first in `b13804`, so no
tag from 2026-12-23 up to `b13802` may be used on a Mac. Go back to a stable tag as soon as one contains 35795 and 36186.

Known and open upstream at this build:
- `server-metal`, one of upstream's own checks, fails: one test of an audio decision model (`/v1/systemone`, with a debug
  assertion switched on), which Astrala does not use. It stops at the first failure (591 tests passed before it). The other
  macOS and Metal checks pass.
- 36108: with several slots, requests that share part of a prompt can wait for each other for ever. Models with a sliding
  window (Muse Glimmer) are not affected unless `swa-full` is set. `parallel = 1` in the preset avoids it.
- 35393: rare broken tool-call arguments with Muse Glimmer 1.5 and a DFlash-2 draft model on Metal; not reproduced by
  others, never seen without the draft model.
- 35796: a request with both tools and `response_format` is refused (HTTP 400), as at `v1.1.1`.

Differences from `v1.1.1` that matter here: no option Astrala passes was removed and no CMake option it sets changed;
images are decoded by Wuffs instead of stb; ggml-metal no longer needs MetalKit (still linked for the other engines). At
every start, also for `--help` and `--version`, llama.cpp moves the user's own `~/.config/llama.cpp/config.ini` to
`~/.config/llama/` (35229); `engines/build.sh check` therefore runs the tools with an empty home folder.

Submodules (checked out at the commits the superproject records; `build.sh` fails if any differs):

| Project | Submodule | Commit | Licence |
|---|---|---|---|
| stable-diffusion.cpp | `ggml` | `5db9ef67837ac4595b7d1470ef8070bf6c69b0f3` | MIT |
| stable-diffusion.cpp | `thirdparty/libwebp` | `0c9546f7efc61eac7f79ae115c3f99c91c21c443` | BSD-3-Clause |
| stable-diffusion.cpp | `thirdparty/libwebm` | `5bf12267eea773a32fcf4949de52b0add158a8d5` | BSD-3-Clause |
| stable-diffusion.cpp | `thirdparty/cutlass` | `ad7b2f5e84fcfa124cb02b91d5bd26d238c0459e` | BSD-3-Clause (CUDA only, not compiled) |
| stable-diffusion.cpp | `examples/server/frontend` | `19e97be6eb0891d39bc2e68bb3037a9fdccf5e1c` | MIT (not built: `SD_SERVER_BUILD_FRONTEND=OFF`) |
| acestep.cpp | `ggml` (ServeurpersoCom/ggml fork) | `ef4555b7aede4467a5de803b103615e0a5f30dd8` | MIT |

Code vendored inside the repositories (compiled in): llama.cpp `vendor/` cpp-httplib (MIT), nlohmann/json (MIT),
Wuffs (Apache-2.0 or MIT), miniaudio (MIT-0/public domain), sheredom subprocess.h (Unlicense), hash (sha1, sha256, xxHash; licences in
`vendor/hash/`, not reviewed); whisper.cpp `examples/`
json.hpp (MIT); stable-diffusion.cpp `thirdparty/` cpp-httplib, json.hpp, stb, miniz, zip (MIT/public domain),
darts-clone (BSD-2), oniguruma (BSD-2), utf8proc (MIT); acestep.cpp `vendor/` cpp-httplib (MIT, no TLS),
yyjson (MIT), minimp3 (CC0).

## Build (cpp/src/engine/CMakeLists.txt, isolate.cmake, engine_main.cpp)

- Fetch (`engines/build.sh fetch`): `git init` + `git fetch --depth 1` of the release tag (the tag must dereference to
  the pinned commit) or of the pinned commit; `HEAD` checked against the pin; submodules `--depth 1`, `protocol.file`
  disabled, then `git submodule status --recursive` must show every submodule at its recorded commit. A present tree
  is reused only if `HEAD` is the pin and `git status --porcelain` is empty. `engines/build.sh verify` runs the same
  checks without any network access; the CMake build runs it before every engine build (target
  `engine_sources_verified`).
- One ggml per project (not one shared ggml), because the projects need incompatible copies: stable-diffusion.cpp
  builds leejet/ggml with extensions (`GGML_MAX_NAME=160`, which changes `struct ggml_tensor`; `GGML_TYPE_F8_E5M2`;
  `GGML_GLU_OP_SITU`; scheduler callbacks; extra Metal kernels `sd_ggml_register_metal_*`; its
  `SD_USE_UPSTREAM_GGML` mode drops those kernels), acestep.cpp builds the ServeurpersoCom/ggml fork with
  `GGML_MAX_NAME=128` and an older API, whisper.cpp v1.9.6 vendors an older ggml than llama.cpp b13805; and the four
  projects define the same CMake target names (ggml, ggml-base, ggml-cpu, ggml-metal, common), so they cannot share
  one CMake tree. Each project is therefore a CMake sub-build (`ExternalProject_Add` with `SOURCE_DIR` =
  `engines/src/<project>`, no download/update step), configured with the upstream options below.
- Symbol isolation (instead of a `#define` prefix header, which cannot rename C++ mangled names, Objective-C or
  generated Metal-library symbols): `isolate.cmake` links each project's program objects and libraries with
  `ld -r` into one relocatable object. Each program's `main` becomes `<tool>_main` (`ld -alias _main _<tool>_main`);
  every other symbol (that project's whole ggml, its libraries, the programs' own code) is made local
  (`-exported_symbols_list` / `-unexported_symbols_list`; `ld -r` turns private externs into local symbols). Strong
  symbols defined by two programs of the same project (71 in stable-diffusion.cpp: `examples/common/*.cpp` is compiled
  into both sd-cli and sd-server) are localised per program first; weak definitions (inline variables, templates)
  stay shared within the project. The script fails unless `nm -gU` of the object lists exactly the `<tool>_main`
  entry points. Checked on the build of 2026-12-10: `engine_llama.o` 2, `engine_whisper.o` 2, `engine_sd.o` 2,
  `engine_acestep.o` 4 global symbols, no global symbol defined twice, each object holds its own (local)
  `_ggml_init`; the final link reports no duplicate symbols; `nm -gU astrala-engine` lists only the 10 entry points
  (and `__mh_execute_header`). Each ggml copy keeps its Metal shader library embedded (`GGML_METAL_EMBED_LIBRARY=ON`):
  four embedded libraries, no `.metallib` file.
- `astrala-engine` = `engine_main.cpp` (the dispatcher, compiled with Astrala's full flags incl. `-Werror`) + the four
  objects, linked with Foundation, Metal, MetalKit, Accelerate. Output `<build>/bin/astrala-engine`, ad-hoc signed
  with the hardened runtime (`codesign --options runtime`, identifier `org.astrala.engine`); `astrala-pack` re-signs
  it inside the app. The target is not part of `all` (build it by name); `ASTRALA_ENGINE` defaults to ON only for
  Release builds without sanitizers.
- Third-party compiler flags (all four sub-builds, C/C++/ObjC/ObjC++): Astrala's hardening from
  `cpp/cmake/Hardening.cmake` — `-fstack-protector-strong -ftrivial-auto-var-init=zero -fno-common
  -fno-strict-aliasing -fno-delete-null-pointer-checks -mbranch-protection=standard -fPIE -U_FORTIFY_SOURCE
  -D_FORTIFY_SOURCE=3 -fsanitize=signed-integer-overflow,bounds -fsanitize-trap=signed-integer-overflow,bounds
  -D_LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_EXTENSIVE` — plus `-ffile-prefix-map` (no absolute paths), upstream
  Release optimisation (`-O3 -DNDEBUG`). Deliberately NOT applied to third-party code: Astrala's warning flags and
  `-Werror` (scoped exception, documented in cpp/src/engine/CMakeLists.txt). No LTO in the sub-builds (plain Mach-O
  objects for `ld -r`). Link: `-Wl,-pie -Wl,-dead_strip`, Release `-Wl,-x`.
- Common CMake options: `-DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF -DCMAKE_POSITION_INDEPENDENT_CODE=ON
  -DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_OSX_DEPLOYMENT_TARGET=27.0 -DGGML_METAL=ON -DGGML_METAL_EMBED_LIBRARY=ON
  -DGGML_NATIVE=OFF -DGGML_BLAS=ON -DGGML_BLAS_VENDOR=Apple -DGGML_OPENMP=OFF -DGGML_CCACHE=OFF`, Unix Makefiles,
  `/usr/bin/clang` / `clang++`.
- Reproducibility: `SOURCE_DATE_EPOCH=1764806400`, `ZERO_AR_DATE=1`, `LC_ALL=C` (set by engines/build.sh),
  generic arm64 code (`GGML_NATIVE=OFF`). Rebuild checked 2026-12-10: deleting the whole engine sub-build (cpp/build-engine1-rel/src/engine) and running
  build.sh again gave the same bytes (sha256 8ef9d9a4...96e8, before and after signing; 5 min 10 s). Not checked: a build
  in a different folder or on another machine (the -ffile-prefix-map flags are meant to cover the folder).
- Per project:
  - llama.cpp: `LLAMA_OPENSSL=OFF LLAMA_CONNECT=OFF LLAMA_LLGUIDANCE=OFF LLAMA_BUILD_UI=OFF LLAMA_USE_PREBUILT_UI=OFF
    LLAMA_BUILD_TESTS=OFF LLAMA_BUILD_EXAMPLES=OFF LLAMA_BUILD_TOOLS=ON LLAMA_BUILD_SERVER=ON`.
    `LLAMA_CURL` no longer exists (libcurl was removed upstream; the option is only a deprecation warning),
    so it is not passed. Downloads now go through cpp-httplib; without TLS `-hf` / `--model-url https://…` fail with
    "HTTPS is not supported" (verified). A plain `http://` `--model-url` would still be attempted: Astrala must never
    pass `-hf`, `-mu`/`--model-url` or set `LLAMA_ARG_MODEL_URL` / `LLAMA_ARG_HF_REPO`. `llama-server` has no
    built-in web UI (UI build and the build-time Hugging Face UI download are off).
  - whisper.cpp: `WHISPER_CURL=OFF WHISPER_SDL2=OFF WHISPER_COREML=OFF WHISPER_COMMON_FFMPEG=OFF WHISPER_BUILD_TESTS=OFF
    WHISPER_BUILD_EXAMPLES=ON WHISPER_BUILD_SERVER=ON`.
  - stable-diffusion.cpp: `SD_METAL=ON SD_BUILD_SHARED_LIBS=OFF SD_BUILD_SHARED_GGML_LIB=OFF SD_OPENSSL=OFF
    SD_BUILD_BORINGSSL=OFF SD_SERVER_BUILD_FRONTEND=OFF SD_BUILD_TESTS=OFF SD_BUILD_EXAMPLES=ON`. Without TLS the
    HTTP/HTTPS model downloader (`examples/common/download_http.cpp`) is not compiled; `--autodl` stays in `--help`
    (default off). `sd-server` is built without its pnpm web frontend.
  - acestep.cpp: no network or TLS options exist (its httplib is server-only, no TLS). The project adds
    `-D_FORTIFY_SOURCE=2` as a compile definition; CMake puts definitions before flags, so the `-U`/`-D_FORTIFY_SOURCE=3`
    in the flags wins. Needs macOS >= 26 (floating-point `std::from_chars`).
- Build and install: `engines/build.sh` (fetch + verify, `cmake --build <ENGINES_CPP_BUILD, default cpp/build-engine>
  --target astrala-engine`, install `engines/build/bin/astrala-engine` re-signed, licence texts into
  `engines/build/licenses/`, checks). `deploy/macos/build_app.sh` runs it on its Release folder and passes
  `--engine engines/build/bin/astrala-engine` to `astrala-pack`, which puts the program at
  `Astrala.app/Contents/MacOS/astrala-engine` (next to astrala-server) and this manifest plus the licence texts in
  `Contents/Resources/engine-licenses/`.
- Licence texts bundled (engines/build.sh `LICENSES`): llama.cpp, its cpp-httplib, sha256, xxhash, rotate-bits, wuffs;
  whisper.cpp; stable-diffusion.cpp, its ggml, libwebp, libwebm, darts-clone, utf8proc, oniguruma; acestep.cpp, its
  ggml, cpp-httplib (17 files, all MIT except as listed above). Header-only vendored code (nlohmann/json, stb,
  miniaudio, subprocess.h, yyjson, minimp3, miniz, zip) carries its notice in the compiled source header.
- Checks (`engines/build.sh check`, run after every build): regular non-symlink executable; `otool -L` lists only
  `/usr/lib/*` and `/System/Library/*` (libSystem, libc++, libobjc, Foundation, CoreFoundation, Metal, MetalKit,
  Accelerate); `codesign --verify --strict`; flags `0x10002(adhoc,runtime)`; `astrala-engine <tool> --help` prints the
  usage for all 10 tools; an unknown tool exits 2.
- How the core finds it: `platform::engine_command(tool)` returns `{"/abs/astrala-engine", tool}`. Inside an app
  bundle the ONLY place is `<X.app>/Contents/MacOS/astrala-engine` (`$ASTRALA_ENGINES_DIR`, the data folder and
  repository paths are ignored: a signed app runs only its own engine). Outside a bundle, a set `$ASTRALA_ENGINES_DIR`
  is the only place (tests: no fallback to a real engine); otherwise (development) `<repo>/cpp/<build>/bin` (the build folder of the running executable),
  `<repo>/engines/build/bin`. The data folder is never searched; regular, non-symlink, executable, owned by the user or root, no
  group/world-writable file or folder on the way; never `$PATH`. In-app engine installs/upgrades are removed.

## The program (engines/build/bin/astrala-engine, build of 2026-12-10)

This build, its checksum and the model runs below are from before the llama.cpp pin moved (`v1.1.1`). The full program has
not been built with `b13805` yet: record its size and checksum here after the next `engines/build.sh`.

Checked for `b13805` on 2026-12-29 (macOS 27.3, arm64, Apple clang 21.0.0), without a model: the llama.cpp sub-build alone,
with the options and flags of cpp/src/engine/CMakeLists.txt, compiles without warnings; `isolate.cmake` gives an object that
exports only its three entry points; linked with the dispatcher and stand-ins for the other engines and signed, all three
tools print `--help` (exit 0) with every option Astrala passes, and `--version` as below. Not checked: loading any model,
speed, the link with the other three engines, Linux and Windows.

| File | Bytes | SHA-256 |
|---|---|---|
| astrala-engine | 98816528 | `8ef9d9a4becfea6557f9f0e72a1db5b42192127a131cbac6f951cc86ebd696e8` |

Isolated objects before the final link (dead-stripped in the link): llama 28.9 MB, whisper 9.8 MB, sd and acestep
the rest (125.2 MB together). The earlier separate programs (engines/build/bin, 11 files incl. llama-cli) were 221 MB together.

| Tool | `--help` | Version output |
|---|---|---|
| llama-server, llama-bench | exit 0 | `version: 1.2.0-dev (build 1, commit 7bbd213)` |
| whisper-cli, whisper-server | exit 0 | `whisper.cpp version: 1.9.6-dev` (cli) |
| sd-cli, sd-server | exit 0 | `stable-diffusion.cpp version master-1218-1f84309, commit 1f84309` |
| ace-lm, ace-synth, ace-server, ace-understand | exit 1 after usage (upstream behaviour) | banner `acestep.cpp 973517b (2026-11-17)` |

acestep.cpp also builds `quantize`, `neural-codec`, `mp3-codec` upstream; they are not part of astrala-engine.

## Models verified to load (read-only, files used in place in the Hugging Face cache; llama.cpp at `v1.1.1`)

Merged program, 2026-12-10, while other builders were compiling (load average 20-34), `-p 512 -n 128 -r 3 -ngl 99
-fa on` (Metal + BLAS, 6 threads). Run back to back with the earlier separate llama-bench under the same load, the two
are equal within noise; the lower absolute numbers than the earlier quiet-machine run come from the load.

| Tool | Model | astrala-engine | separate llama-bench, same load | earlier separate build, quiet |
|---|---|---|---|---|
| llama-bench | `synthetic0x/Qwen4-35B-A3B-Heretic-GGUF` Q4_K_M (33.52 GiB) | pp512 1118.95 ± 45.27, tg128 57.48 ± 0.51 | – | pp512 1192.42, tg128 58.63 |
| llama-bench | `Qwen/Qwen3-VL-8B-Instruct-GGUF` Q8_0 (8.11 GiB) | pp512 1143.74 / 1176.68 / 1137.94, tg128 30.19 / 25.63 / 25.23 | pp512 1172.71 / 1155.97, tg128 25.58 / 25.86 | pp512 1479.19, tg128 33.35 |
| sd-cli | Qwen-Image 2.1 Turbo: `unsloth/Qwen-Image-2.1-Turbo-GGUF` Q8_0 + `Comfy-Org/Qwen-Image-2.1` VAE bf16 + Qwen3-VL-8B Q8_0 as `--llm`; `--sigmas qwen-image-2.1-turbo --steps 8 --cfg-scale 1.0 --sampling-method euler`, 512x512, seed 42 | correct image (`.test-data/engine1/qwen_image_2.1_turbo_512.png`); sampling 17.3 s, VAE decode 1.5 s, 25.2 s wall | – | sampling 16.5 s, VAE 1.4 s, 27.0 s wall |

Not verified with a model (no suitable model on this Mac): whisper.cpp (only an MLX Whisper model is present),
acestep.cpp (no ACE-Step 1.5 GGUF present), Wan video, llama-server / sd-server as servers.

## Replaced prebuilt engines (left in place, not deleted)

- `bin/llama` (2026-12-04): llama.cpp `1.1.0-dev (build 12970, commit 2d4f84836)`, single "unified" binary, signature
  `adhoc,linker-signed` (no hardened runtime).
- `engines/sdcpp/master-1206-baf0da0/` (+ `current` symlink): prebuilt universal `sd-cli`/`sd-server` that load
  `@rpath/libstable-diffusion.dylib` from beside them (a replaceable dylib).
