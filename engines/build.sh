#!/bin/bash
# The four C++ engines Astrala runs as sandboxed child processes (llama.cpp, whisper.cpp, stable-diffusion.cpp,
# acestep.cpp), compiled from source into ONE program, astrala-engine, for macOS arm64 with Metal.
#
#   engines/build.sh            fetch (pinned commits, verified) + build astrala-engine + install + sign + check
#   engines/build.sh fetch      only fetch/verify the sources into engines/src/
#   engines/build.sh verify     only check that engines/src/ holds exactly the pinned commits (no network; the
#                               CMake build runs this before every engine build)
#   engines/build.sh licenses   only copy the licence texts of the fetched sources to engines/build/licenses/
#   engines/build.sh check      only re-run the checks on engines/build/bin/astrala-engine
#   engines/build.sh clean      remove engines/src/ and engines/build/
#   ENGINES_JOBS=N              parallel jobs of each engine sub-build (default 6)
#   ENGINES_CPP_BUILD=DIR       CMake build folder (default cpp/build-engine)
#
# The program itself is built by Astrala's CMake (target astrala-engine, cpp/src/engine/CMakeLists.txt: each project
# compiled with Astrala's hardening flags, isolated into one object, linked with the dispatcher). This script builds
# it in cpp/build-engine (Release, ASTRALA_ONLY=engine) and installs it as engines/build/bin/astrala-engine, where a
# development server finds it (platform::engine_command). Every source tree is checked out at the commit pinned
# below; the script fails if the fetched commit, the release tag or any submodule does not match. The pins are
# documented in engines/MANIFEST.md.
set -euo pipefail
umask 022
export LC_ALL=C

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)"
REPO="$(cd "$HERE/.." && pwd -P)"
SRC="$HERE/src"
OUT="$HERE/build"
BIN="$OUT/bin"
CPPBUILD="${ENGINES_CPP_BUILD:-$REPO/cpp/build-engine}"   # the CMake build folder of astrala-engine
JOBS="${ENGINES_JOBS:-6}"

# ---- pins ---------------------------------------------------------------------------------------------------
# name | repository | release tag ("-" = upstream publishes no tags; pinned by commit) | commit
PROJECTS=(
  "llama|https://github.com/ggml-org/llama.cpp|b13805|7bbd213072979b31829186d401fdfd8bd917e655"
  "whisper|https://github.com/ggml-org/whisper.cpp|v1.9.6|96ec4d9823e9d0211944172da35f9f29134af990"
  "sd|https://github.com/leejet/stable-diffusion.cpp|master-1218-1f84309|1f843098c1f25f432846aa7e4fc11011b53ff51c"
  "acestep|https://github.com/ServeurpersoCom/acestep.cpp|-|973517be024ff8b6bbd50e0adc9e308ab2ed71b3"
)
# The tools of astrala-engine (astrala-engine <tool> ...), one per upstream program.
TOOLS="llama-server llama-bench llama-fit-params whisper-cli whisper-server sd-cli sd-server ace-lm ace-synth ace-server ace-understand"

# ---- toolchain ----------------------------------------------------------------------------------------------
OS="$(uname -s)"
case "$OS/$(uname -m)" in
  Darwin/arm64) export CC=/usr/bin/clang CXX=/usr/bin/clang++ ;;
  Linux/*)      export CC="${CC:-clang}" CXX="${CXX:-clang++}" ;;   # deploy/linux/Dockerfile.build: clang-22 + libc++
  *) case "${1:-all}" in verify|fetch|licenses|clean) ;; *) echo "build.sh: builds on macOS arm64 and Linux" >&2; exit 1 ;; esac ;;
esac
export SOURCE_DATE_EPOCH=1764806400   # 2025-12-04T00:00:00Z: fixed timestamp for anything that embeds one
export ZERO_AR_DATE=1                 # deterministic static archives

log() { printf '\033[1m[engines] %s\033[0m\n' "$*"; }
die() { printf '[engines] ERROR: %s\n' "$*" >&2; exit 1; }

# ---- fetch --------------------------------------------------------------------------------------------------
fetch() {  # name url tag commit
  local name="$1" url="$2" tag="$3" commit="$4" dir="$SRC/$1"
  if [[ -d "$dir/.git" ]] && [[ "$(git -C "$dir" rev-parse HEAD 2>/dev/null)" == "$commit" ]] \
     && [[ -z "$(git -C "$dir" status --porcelain --ignore-submodules=none 2>/dev/null)" ]]; then
    verify_submodules "$dir" "$name"
    log "$name: source present at $commit"
    return
  fi
  log "$name: fetching $url @ tag  $commit"
  rm -rf "$dir"
  mkdir -p "$dir"
  git -C "$dir" init -q
  git -C "$dir" remote add origin "$url"
  if [[ "$tag" != "-" ]]; then
    git -C "$dir" fetch -q --depth 1 --no-tags origin "+refs/tags/$tag:refs/tags/$tag"
    local tagged
    tagged="$(git -C "$dir" rev-parse "refs/tags/$tag^{commit}")"
    [[ "$tagged" == "$commit" ]] || die "$name: tag $tag is $tagged upstream, pinned $commit (tag moved?)"
  else
    git -C "$dir" fetch -q --depth 1 --no-tags origin "$commit"
  fi
  git -C "$dir" -c advice.detachedHead=false checkout -q "$commit"
  [[ "$(git -C "$dir" rev-parse HEAD)" == "$commit" ]] || die "$name: checked out $(git -C "$dir" rev-parse HEAD), expected $commit"
  if [[ -f "$dir/.gitmodules" ]]; then
    git -C "$dir" -c protocol.file.allow=never submodule update -q --init --recursive --depth 1
  fi
  verify_submodules "$dir" "$name"
}

verify_submodules() {  # dir name: every submodule checked out exactly at the commit the superproject records
  local dir="$1" name="$2" line
  [[ -f "$dir/.gitmodules" ]] || return 0
  while IFS= read -r line; do
    [[ -z "$line" ]] && continue
    [[ "${line:0:1}" == " " ]] || die "$name: submodule not at the pinned commit: $line"
  done < <(git -C "$dir" submodule status --recursive)
}

verify_tree() {  # name commit: present, at the pin, clean, submodules at their recorded commits; never fetches
  local name="$1" commit="$2" dir="$SRC/$1" head
  [[ -d "$dir/.git" ]] || die "$name: $dir missing (run engines/build.sh fetch)"
  head="$(git -C "$dir" rev-parse HEAD 2>/dev/null || true)"
  [[ "$head" == "$commit" ]] || die "$name: $dir is at ${head:-?}, pinned $commit (run engines/build.sh fetch)"
  [[ -z "$(git -C "$dir" status --porcelain --ignore-submodules=none 2>/dev/null)" ]] \
    || die "$name: $dir has local changes (git -C $dir status)"
  verify_submodules "$dir" "$name"
}

# ---- build --------------------------------------------------------------------------------------------------
build_engine() {
  log "astrala-engine: configure $CPPBUILD"
  # a new folder is configured for the engine alone; an existing one (deploy/macos/build_app.sh passes its Release
  # folder) keeps its library selection
  local only=()
  [[ -f "$CPPBUILD/CMakeCache.txt" ]] || only=(-DASTRALA_ONLY=engine -G "Unix Makefiles")
  cmake -S "$REPO/cpp" -B "$CPPBUILD" -DCMAKE_BUILD_TYPE=Release ${only[@]+"${only[@]}"} \
    -DASTRALA_ENGINE=ON -DASTRALA_ENGINE_JOBS="$JOBS" > "$OUT/configure.log" 2>&1 \
    || { tail -40 "$OUT/configure.log"; die "cmake configure failed (log: $OUT/configure.log)"; }
  log "astrala-engine: build (four engine sub-builds, one after another, each with ENGINES_JOBS jobs, then the link; logs under $CPPBUILD/src/engine/*-ep/)"
  cmake --build "$CPPBUILD" --target astrala-engine -j 1 > "$OUT/build.log" 2>&1 \
    || { grep -E 'error|Error' "$OUT/build.log" | head -40; die "build failed (log: $OUT/build.log)"; }
  mkdir -p "$BIN"
  # only astrala-engine (and on Linux its tool folder) is installed: anything else is removed
  find "$BIN" -mindepth 1 -maxdepth 1 ! -name astrala-engine ! -name astrala-engine.d -exec rm -rf {} +
  install -m 0755 "$CPPBUILD/bin/astrala-engine" "$BIN/astrala-engine.tmp"
  if [[ "$OS" == Darwin ]]; then
    codesign --force --sign - --options runtime --timestamp=none --identifier org.astrala.engine "$BIN/astrala-engine.tmp" \
      >/dev/null 2>&1 || die "codesign failed"
  else
    # Linux: astrala-engine runs the tool programs in astrala-engine.d/ (cpp/src/engine/engine_other.cmake)
    rm -rf "$BIN/astrala-engine.d"
    cp -R "$CPPBUILD/bin/astrala-engine.d" "$BIN/astrala-engine.d"
  fi
  mv -f "$BIN/astrala-engine.tmp" "$BIN/astrala-engine"
  log "installed $BIN/astrala-engine"
}

# ---- licence texts shipped with the app (Contents/Resources/engine-licenses, copied by astrala-pack) ----------------
# <source file under engines/src> | <name in engines/build/licenses>
LICENSES=(
  "llama/LICENSE|llama.cpp-LICENSE.txt"
  "llama/vendor/cpp-httplib/LICENSE|llama.cpp-cpp-httplib-LICENSE.txt"
  "llama/vendor/hash/sha256/LICENSE|llama.cpp-sha256-LICENSE.txt"
  "llama/vendor/hash/xxhash/LICENSE|llama.cpp-xxhash-LICENSE.txt"
  "llama/vendor/hash/rotate-bits/LICENSE.md|llama.cpp-rotate-bits-LICENSE.txt"
  "llama/vendor/wuffs/LICENSE|llama.cpp-wuffs-LICENSE.txt"
  "whisper/LICENSE|whisper.cpp-LICENSE.txt"
  "sd/LICENSE|stable-diffusion.cpp-LICENSE.txt"
  "sd/ggml/LICENSE|stable-diffusion.cpp-ggml-LICENSE.txt"
  "sd/thirdparty/libwebp/COPYING|stable-diffusion.cpp-libwebp-COPYING.txt"
  "sd/thirdparty/libwebm/LICENSE.TXT|stable-diffusion.cpp-libwebm-LICENSE.txt"
  "sd/thirdparty/LICENSE.darts_clone.txt|stable-diffusion.cpp-darts-clone-LICENSE.txt"
  "sd/thirdparty/utf8proc/LICENSE.md|stable-diffusion.cpp-utf8proc-LICENSE.txt"
  "sd/thirdparty/oniguruma/COPYING|stable-diffusion.cpp-oniguruma-COPYING.txt"
  "acestep/LICENSE|acestep.cpp-LICENSE.txt"
  "acestep/ggml/LICENSE|acestep.cpp-ggml-LICENSE.txt"
  "acestep/vendor/cpp-httplib/LICENSE|acestep.cpp-cpp-httplib-LICENSE.txt"
)

collect_licenses() {  # the upstream licence files; header-only vendored code carries its notice in the source header
  local spec from to
  rm -rf "$OUT/licenses"; mkdir -p "$OUT/licenses"
  for spec in "${LICENSES[@]}"; do
    IFS='|' read -r from to <<< "$spec"
    [[ -f "$SRC/$from" ]] || die "licence file missing: engines/src/$from"
    install -m 0644 "$SRC/$from" "$OUT/licenses/$to"
  done
  log "licence texts: $OUT/licenses (${#LICENSES[@]} files)"
}

# ---- checks -------------------------------------------------------------------------------------------------
check_engine() {  # static (system libraries only), signed with hardened runtime, every tool prints its usage
  local f="$BIN/astrala-engine" bad=0 deps sig t home="$OUT/check-home"
  [[ -x "$f" && ! -L "$f" ]] || { echo "  astrala-engine: MISSING"; return 1; }
  if [[ "$OS" == Darwin ]]; then
    deps="$(otool -L "$f" | tail -n +2 | awk '{print $1}' | grep -Ev '^(/usr/lib/|/System/Library/)' || true)"
    [[ -z "$deps" ]] || { echo "  non-system dylib dependency: $deps"; bad=1; }
    codesign --verify --strict "$f" 2>/dev/null || { echo "  signature invalid"; bad=1; }
    sig="$(codesign -dv "$f" 2>&1 || true)"
    [[ "$sig" == *"flags=0x10002(adhoc,runtime)"* ]] || { echo "  not ad-hoc + hardened runtime"; bad=1; }
  else
    # Linux: each program links only the C runtime and, in a GPU build, the GPU driver libraries (libc++ is static)
    local p
    for p in "$f" "$BIN"/astrala-engine.d/*; do
      deps="$(ldd "$p" 2>/dev/null | awk '{print $1}' | grep -Ev '^(linux-vdso|/lib.*/ld-linux|libc\.so|libm\.so|libpthread|libdl|librt|libgcc_s|libvulkan|libcuda|libcublas|libcudart)' || true)"
      [[ -z "$deps" ]] || { echo "  $(basename "$p"): unexpected shared library dependency: $deps"; bad=1; }
    done
  fi
  # An empty home: llama.cpp reads the user's own config.ini on every start, --help included, and since upstream 35229
  # (2026-12-21) moves it from ~/.config/llama.cpp to ~/.config/llama. A build check must not touch it.
  rm -rf "$home"; mkdir -p "$home"
  for t in $TOOLS; do
    # acestep.cpp programs print their usage and exit 1; the others exit 0
    if ! (cd "$OUT" && HOME="$home" XDG_CONFIG_HOME="$home" "$f" "$t" --help </dev/null >"$OUT/$t.help.txt" 2>&1); then
      grep -qiE 'usage|options' "$OUT/$t.help.txt" || { echo "  $t: --help failed"; bad=1; continue; }
    fi
    echo "  $t: usage ok"
  done
  rm -rf "$home"
  if "$f" no-such-tool >/dev/null 2>&1; then echo "  unknown tool accepted"; bad=1;
  else [[ $? -eq 2 ]] || { echo "  unknown tool: exit code is not 2"; bad=1; }; fi
  if [[ "$OS" == Darwin ]]; then
    echo "  astrala-engine: $(stat -f %z "$f") bytes, sha256 $(shasum -a 256 "$f" | cut -d' ' -f1)"
  else
    echo "  astrala-engine: $(stat -c %s "$f") bytes, sha256 $(sha256sum "$f" | cut -d' ' -f1)"
  fi
  return $bad
}

# ---- main ---------------------------------------------------------------------------------------------------
cmd="${1:-all}"
case "$cmd" in
  clean)
    log "removing $SRC and $OUT"
    rm -rf "$SRC" "$OUT"
    exit 0 ;;
  verify)
    for spec in "${PROJECTS[@]}"; do
      IFS='|' read -r name _ _ commit <<< "$spec"
      verify_tree "$name" "$commit"
    done
    exit 0 ;;
  licenses)
    collect_licenses
    exit 0 ;;
  fetch|all|check) ;;
  *) die "usage: $0 [all|fetch|verify|licenses|check|clean]" ;;
esac

if [[ "$cmd" != "check" ]]; then
  command -v cmake >/dev/null || die "cmake not found"
  mkdir -p "$SRC" "$OUT"
  for spec in "${PROJECTS[@]}"; do
    IFS='|' read -r name url tag commit <<< "$spec"
    fetch "$name" "$url" "$tag" "$commit"
  done
  [[ "$cmd" == "fetch" ]] && exit 0
  build_engine
  collect_licenses
fi
log "checks"
check_engine && log "astrala-engine ok" || die "checks failed"
