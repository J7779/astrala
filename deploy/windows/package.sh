#!/bin/bash
# Builds the Windows package of Astrala from the C++ tree: dist/Astrala-<version>-windows-x86_64.zip, a folder that runs
# from wherever it is unpacked. No Python is used or bundled, and nothing is code-signed.
#
#   deploy/windows/package.sh [OUT_DIR]          default OUT_DIR: <repo>/dist
#
# Runs in either of two places:
#   - natively, in MSYS2's CLANG64 shell on Windows (the GitHub workflow .github/workflows/windows.yml);
#   - cross-compiling on Linux in the image of deploy/windows/Dockerfile.cross (llvm-mingw + the MSYS2 CLANG64 libraries
#     in /clang64), e.g.
#       docker run --rm -v "$PWD":/src -w /src astrala-windows-cross deploy/windows/package.sh /src/dist
#
# Steps:
#   1. configure and build the server, the template helper, the sandboxed children and the command-line programs in
#      Release (cpp/build-release-windows);
#   2. build astrala-engine.exe and its tool programs (astrala-engine.d\*.exe) from the pinned, verified engine sources
#      (engines/build.sh fetch; CPU backend unless ASTRALA_ENGINE_GPU=vulkan|cuda);
#   3. lay out the package, add every DLL the programs need from the CLANG64 runtime, and zip it:
#        Astrala-<ver>-windows-x86_64\
#          Astrala.cmd                 starts the server (bin\astrala-server.exe), arguments passed through
#          static\ resources\          the program files (the server's root)
#          bin\                        astrala-server.exe, astrala-engine.exe (+ astrala-engine.d\), the sandboxed
#                                      children, astrala.exe, astrala-mcp-stdio.exe, the DLLs they load, and
#                                      .astrala-package (marks an installed package: the server then runs only the
#                                      engine next to it); astrala-kb-extract.d\tessdata holds the OCR language data
#          Helpers\                    template.exe (the browser and JavaScript helpers are macOS/Linux only)
#          licenses\                   Astrala's licence and the engines' licence texts
#
# Data: %LOCALAPPDATA%\Astrala (or ASTRALA_DATA). Windows SmartScreen warns on the first start of an unsigned program.
# Environment: ASTRALA_BUILD_JOBS (default 6), ASTRALA_ENGINE_GPU (cpu|vulkan|cuda, default cpu),
#              ASTRALA_SKIP_ENGINE=1 (package without astrala-engine, e.g. for a quick check).
set -euo pipefail
umask 022

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd -P)"
OUT="${1:-$ROOT/dist}"
mkdir -p "$OUT"
OUT="$(cd "$OUT" && pwd -P)"
BUILD="$ROOT/cpp/build-release-windows"
JOBS="${ASTRALA_BUILD_JOBS:-6}"
[[ "$JOBS" =~ ^[0-9]+$ && "$JOBS" -ge 1 && "$JOBS" -le 64 ]] || { echo "ASTRALA_BUILD_JOBS must be 1..64" >&2; exit 2; }

case "$(uname -s)" in
  MINGW*|MSYS*|CLANG*)
    [[ "${MSYSTEM:-}" == CLANG64 ]] || { echo "package.sh: run it in MSYS2's CLANG64 shell" >&2; exit 1; }
    SYSROOT="${MINGW_PREFIX:-/clang64}"
    PKGDB=/var/lib/pacman/local
    TOOLCHAIN=() ;;
  Linux)
    [[ -d /clang64 ]] || { echo "package.sh: on Linux, run it in the deploy/windows/Dockerfile.cross image" >&2; exit 1; }
    SYSROOT=/clang64
    PKGDB=/clang64-pkgdb
    TOOLCHAIN=(-DCMAKE_TOOLCHAIN_FILE="$ROOT/deploy/windows/toolchain-mingw-clang.cmake") ;;
  *) echo "package.sh: runs in MSYS2 CLANG64 on Windows or in the Windows cross-build image on Linux" >&2; exit 1 ;;
esac
OBJDUMP="$(command -v llvm-objdump || true)"
[[ -n "$OBJDUMP" ]] || { echo "llvm-objdump is needed to find the DLLs the programs load" >&2; exit 1; }

VERSION="$(sed -n 's/^project(astrala VERSION \([0-9][0-9.]*\).*/\1/p' "$ROOT/cpp/CMakeLists.txt" | head -1)"
[[ -n "$VERSION" ]] || { echo "cannot read the version from cpp/CMakeLists.txt" >&2; exit 1; }
NAME="Astrala-$VERSION-windows-x86_64"
echo "Astrala $VERSION (Windows x86-64) -> $OUT/$NAME.zip"

# ---- 1. server, helper, children, tools
# The engine sources come first: without them CMake configures no astrala-engine target.
[[ "${ASTRALA_SKIP_ENGINE:-0}" == 1 ]] || "$ROOT/engines/build.sh" fetch
cmake -S "$ROOT/cpp" -B "$BUILD" -G Ninja -DCMAKE_BUILD_TYPE=Release -DASTRALA_ENGINE_GPU="${ASTRALA_ENGINE_GPU:-cpu}" \
  -DASTRALA_ENGINE_JOBS="$JOBS" \
  "${TOOLCHAIN[@]}" >/dev/null
cmake --build "$BUILD" -j "$JOBS" --target astrala-server template astrala astrala-mcp-stdio \
  astrala-chats-extract astrala-kb-extract astrala-media-probe
PROGRAMS=("$BUILD/src/server/astrala-server.exe" "$BUILD/src/clitools/astrala.exe"
          "$BUILD/src/clitools/astrala-mcp-stdio.exe" "$BUILD/src/feat_chats/astrala-chats-extract.exe"
          "$BUILD/src/feat_knowledge/astrala-kb-extract.exe" "$BUILD/src/media/astrala-media-probe.exe")
HELPERS=("$BUILD/helpers/template.exe")
for p in "${PROGRAMS[@]}" "${HELPERS[@]}"; do
  [[ -f "$p" ]] || { echo "missing after the build: $p" >&2; exit 1; }
done

# ---- 2. astrala-engine (the tool programs link statically: no DLLs)
if [[ "${ASTRALA_SKIP_ENGINE:-0}" != 1 ]]; then
  cmake --build "$BUILD" -j 1 --target astrala-engine   # one engine after another, each with $JOBS jobs
  "$ROOT/engines/build.sh" licenses
  [[ -f "$BUILD/bin/astrala-engine.exe" && -d "$BUILD/bin/astrala-engine.d" ]] \
    || { echo "the build did not produce $BUILD/bin/astrala-engine.exe (+ astrala-engine.d)" >&2; exit 1; }
fi

# ---- 3. layout
STAGE="$(mktemp -d)"
trap 'rm -rf "$STAGE"' EXIT
PKG="$STAGE/$NAME"
mkdir -p "$PKG/bin" "$PKG/Helpers" "$PKG/resources" "$PKG/licenses"
cp -R "$ROOT/static" "$PKG/static"
cp -R "$ROOT/resources/templates" "$ROOT/resources/agent_templates" "$PKG/resources/"
for p in "${PROGRAMS[@]}"; do cp "$p" "$PKG/bin/"; done
for p in "${HELPERS[@]}"; do cp "$p" "$PKG/Helpers/"; done
if [[ "${ASTRALA_SKIP_ENGINE:-0}" != 1 ]]; then
  cp "$BUILD/bin/astrala-engine.exe" "$PKG/bin/"
  cp -R "$BUILD/bin/astrala-engine.d" "$PKG/bin/astrala-engine.d"
  cp "$ROOT/engines/build/licenses/"* "$PKG/licenses/"
  cp "$ROOT/engines/MANIFEST.md" "$PKG/licenses/ENGINES.md"
fi
[[ -f "$ROOT/LICENSE" ]] && cp "$ROOT/LICENSE" "$PKG/licenses/Astrala-LICENSE.txt"

declare -A SHIPPED=()   # files copied from the CLANG64 runtime, relative to it (for their licence texts)
[[ -d "$PKGDB" ]] || { echo "package.sh: pacman's package records ($PKGDB) are needed for the licence texts" >&2; exit 1; }

# OCR language data, read by astrala-kb-extract from <program>.d\tessdata
if [[ -f "$SYSROOT/share/tessdata/eng.traineddata" ]]; then
  mkdir -p "$PKG/bin/astrala-kb-extract.d/tessdata"
  cp "$SYSROOT/share/tessdata/eng.traineddata" "$PKG/bin/astrala-kb-extract.d/tessdata/"
  SHIPPED["share/tessdata/eng.traineddata"]=1
else
  echo "warning: $SYSROOT/share/tessdata/eng.traineddata not found: text recognition will not work" >&2
fi

# Time zones for schedules (Windows has no zoneinfo folder)
[[ -f "$SYSROOT/share/zoneinfo/Europe/Berlin" ]] || { echo "package.sh: the CLANG64 tzdata package is needed" >&2; exit 1; }
cp -RL "$SYSROOT/share/zoneinfo" "$PKG/resources/zoneinfo"
SHIPPED["share/zoneinfo/Europe/Berlin"]=1

# The DLLs the programs load, found in the CLANG64 runtime folder, recursively. A DLL that is not there is a Windows
# system DLL (kernel32, ws2_32, ...) and is not shipped. Helpers\template.exe loads them from bin\ via the same names,
# so they are copied next to it too.
declare -A SEEN=()
collect() {  # file destdir
  local dll
  while read -r dll; do
    local key="${dll,,}"
    [[ -n "${SEEN[$2/$key]:-}" ]] && continue
    SEEN[$2/$key]=1
    if [[ -f "$SYSROOT/bin/$dll" ]]; then
      cp "$SYSROOT/bin/$dll" "$2/"
      SHIPPED["bin/$dll"]=1
      collect "$SYSROOT/bin/$dll" "$2"
    fi
  done < <("$OBJDUMP" -p "$1" | sed -n 's/^[[:space:]]*DLL Name: //p' | tr -d '\r')
}
for p in "$PKG"/bin/*.exe; do collect "$p" "$PKG/bin"; done
for p in "$PKG"/Helpers/*.exe; do collect "$p" "$PKG/Helpers"; done

# The licence texts of everything shipped from the CLANG64 runtime (DLLs, OCR data). pacman's record of the installed
# packages says which package each file comes from, its version and licence, and which licence files it installed
# (share/licenses/<package>/...); those files are copied to licenses\third-party\<package>\. The package fails if a
# shipped file belongs to no package or its package installed no licence text.
NOTICE="$PKG/licenses/THIRD-PARTY-NOTICES.txt"
{
  echo "Third-party components shipped with Astrala $VERSION for Windows"
  echo
  echo "These files come from MSYS2's CLANG64 packages (https://packages.msys2.org). Each package's licence texts are in"
  echo "licenses\\third-party\\<package>\\. Source code: https://github.com/msys2/MINGW-packages (the build recipes and"
  echo "patches) and each project's upstream repository; for the packages under the GPL or LGPL, the exact sources of"
  echo "the version listed are available from https://repo.msys2.org/mingw/sources/."
  echo
} > "$NOTICE"
declare -A PKG_FILES=() PKG_DONE=()
missing=()
for rel in $(printf '%s\n' "${!SHIPPED[@]}" | LC_ALL=C sort); do
  owner="$(grep -l -x -F "${SYSROOT#/}/$rel" "$PKGDB"/*/files 2>/dev/null | head -1 || true)"
  [[ -n "$owner" ]] || { missing+=("$rel (no package)"); continue; }
  PKG_FILES["$(dirname "$owner")"]+="$rel "
done
for dir in $(printf '%s\n' "${!PKG_FILES[@]}" | LC_ALL=C sort); do
  desc="$dir/desc"
  name="$(sed -n '/^%NAME%$/{n;p;}' "$desc")"
  ver="$(sed -n '/^%VERSION%$/{n;p;}' "$desc")"
  lic="$(sed -n '/^%LICENSE%$/,/^$/{/^%LICENSE%$/d;/^$/d;s/^spdx://;p;}' "$desc" | paste -sd ' ' -)"
  url="$(sed -n '/^%URL%$/{n;p;}' "$desc")"
  short="${name#mingw-w64-clang-x86_64-}"
  texts=()
  while read -r f; do
    [[ -f "/$f" ]] || continue
    sub="${f#*/share/licenses/}"
    mkdir -p "$PKG/licenses/third-party/$(dirname "$sub")"
    cp "/$f" "$PKG/licenses/third-party/$sub"
    texts+=("$sub")
  done < <(grep -E "^${SYSROOT#/}/share/licenses/.+[^/]$" "$dir/files" || true)
  if [[ ${#texts[@]} -eq 0 ]]; then
    # Some packages install their licence elsewhere (ICU: share/icu/<ver>/LICENSE) ...
    while read -r f; do
      [[ -f "/$f" ]] || continue
      mkdir -p "$PKG/licenses/third-party/$short"
      cp "/$f" "$PKG/licenses/third-party/$short/$(basename "$f")"
      texts+=("$short/$(basename "$f")")
    done < <(grep -E "^${SYSROOT#/}/share/[^/]+/(.+/)?(LICENSE|COPYING|NOTICE)[^/]*$" "$dir/files" || true)
  fi
  if [[ ${#texts[@]} -eq 0 && -d "$ROOT/deploy/windows/licenses/$short" ]]; then
    # ... and some install none: the upstream texts are kept in deploy/windows/licenses/<package>/.
    mkdir -p "$PKG/licenses/third-party/$short"
    for f in "$ROOT/deploy/windows/licenses/$short"/*; do
      cp "$f" "$PKG/licenses/third-party/$short/"
      texts+=("$short/$(basename "$f")")
    done
  fi
  [[ ${#texts[@]} -gt 0 ]] || missing+=("$short (no licence text in the package or in deploy/windows/licenses)")
  {
    echo "$short $ver  -  licence: ${lic:-unknown}"
    [[ -n "$url" ]] && echo "  project: $url"
    echo "  files: ${PKG_FILES[$dir]% }"
    for t in "${texts[@]}"; do echo "  licence text: licenses\\third-party\\${t//\//\\}"; done
    echo
  } >> "$NOTICE"
done
if [[ ${#missing[@]} -gt 0 ]]; then
  printf 'licence texts missing for:\n' >&2; printf '  %s\n' "${missing[@]}" >&2
  [[ "${ASTRALA_ALLOW_MISSING_LICENSES:-0}" == 1 ]] || exit 1
fi

printf '{"name":"Astrala","version":"%s","platform":"windows-x86_64"}\n' "$VERSION" > "$PKG/bin/.astrala-package"
printf '%s\r\n' \
  '@echo off' \
  'rem Starts the Astrala server from this folder. Data: %ASTRALA_DATA%, else %LOCALAPPDATA%\Astrala.' \
  'setlocal' \
  'set "here=%~dp0"' \
  'rem The program folder may be read-only once installed: the workspace lives in the data folder, as in the macOS app.' \
  'if not defined ASTRALA_WORKSPACE (' \
  '  if defined ASTRALA_DATA (set "ASTRALA_WORKSPACE=%ASTRALA_DATA%\workspace") else (set "ASTRALA_WORKSPACE=%LOCALAPPDATA%\Astrala\workspace")' \
  ')' \
  '"%here%bin\astrala-server.exe" --root "%here:~0,-1%" %*' > "$PKG/Astrala.cmd"

# No symlinks (the engine checks refuse them)
find "$PKG" -type l | grep -q . && { echo "symlinks in the package" >&2; exit 1; }

# Reproducible: fixed timestamps, sorted names
find "$PKG" -exec touch -h -d "@${SOURCE_DATE_EPOCH:-1764806400}" {} + 2>/dev/null || true
rm -f "$OUT/$NAME.zip"
(cd "$STAGE" && find "$NAME" -type f | LC_ALL=C sort > "$STAGE/files.txt" \
  && cmake -E tar cf "$OUT/$NAME.zip" --format=zip --mtime="2025-12-04 00:00:00 UTC" --files-from="$STAGE/files.txt")
(cd "$OUT" && sha256sum "$NAME.zip" > "$NAME.zip.sha256")
echo "Package: $OUT/$NAME.zip"
