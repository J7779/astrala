#!/bin/bash
# Builds the Linux package of Astrala from the C++ tree: dist/Astrala-<version>-linux-<arch>.tar.gz, a folder that runs
# from wherever it is unpacked. No Python is used or bundled.
#
#   deploy/linux/package.sh [OUT_DIR]           default OUT_DIR: <repo>/dist
#
# Steps:
#   1. configure and build the server, the helper programs, the sandboxed children and the command-line programs in
#      Release (cpp/build-release-linux);
#   2. build astrala-engine (engines/build.sh: the pinned, verified sources of llama.cpp, whisper.cpp,
#      stable-diffusion.cpp and acestep.cpp; CPU backend unless ASTRALA_ENGINE_GPU=vulkan|cuda);
#   3. lay out the package and pack it:
#        Astrala-<ver>-linux-<arch>/
#          astrala                     starts the server (bin/astrala-server), arguments passed through
#          static/ resources/          the program files (the server's root)
#          bin/                        astrala-server, astrala-engine (+ astrala-engine.d/), the sandboxed children,
#                                      astrala, astrala-mcp-stdio, and .astrala-package (marks an installed package:
#                                      the server then runs only the engine next to it)
#          Helpers/                    template, browser (the JavaScript helpers are macOS-only)
#          licenses/                   Astrala's licence and the engines' licence texts
#
# Requirements at run time: glibc, bubblewrap (`bwrap`, used to sandbox engines and helpers; Astrala refuses to run
# them without it), and the shared libraries of deploy/linux/Dockerfile.build (SQLite, libarchive, OpenSSL 3, ICU, libcurl,
# libxml2, poppler-glib, Tesseract, Leptonica, libheif, FFmpeg) at the versions of the build image's distribution
# (Ubuntu 26.04) or newer; tesseract-ocr-eng for text recognition.
# Environment: ASTRALA_BUILD_JOBS (default 6), ASTRALA_ENGINE_GPU (cpu|vulkan|cuda, default cpu),
#              ASTRALA_SKIP_ENGINE=1 (package without astrala-engine, e.g. for a quick CI check).
set -euo pipefail
umask 022

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd -P)"
OUT="${1:-$ROOT/dist}"
mkdir -p "$OUT"
OUT="$(cd "$OUT" && pwd -P)"
BUILD="$ROOT/cpp/build-release-linux"
JOBS="${ASTRALA_BUILD_JOBS:-6}"
[[ "$JOBS" =~ ^[0-9]+$ && "$JOBS" -ge 1 && "$JOBS" -le 64 ]] || { echo "ASTRALA_BUILD_JOBS must be 1..64" >&2; exit 2; }
[[ "$(uname -s)" == Linux ]] || { echo "package.sh: Linux only" >&2; exit 1; }

VERSION="$(sed -n 's/^project(astrala VERSION \([0-9][0-9.]*\).*/\1/p' "$ROOT/cpp/CMakeLists.txt" | head -1)"
[[ -n "$VERSION" ]] || { echo "cannot read the version from cpp/CMakeLists.txt" >&2; exit 1; }
ARCH="$(uname -m)"
NAME="Astrala-$VERSION-linux-$ARCH"
echo "Astrala $VERSION ($ARCH) -> $OUT/$NAME.tar.gz"

# ---- 1. server, helpers, children, tools
cmake -S "$ROOT/cpp" -B "$BUILD" -G Ninja -DCMAKE_BUILD_TYPE=Release -DASTRALA_ENGINE_GPU="${ASTRALA_ENGINE_GPU:-cpu}" >/dev/null
# The JavaScript helpers (interpreter, custom_tool) need JavaScriptCore, which only macOS has: not built on Linux.
HELPER_NAMES=(template browser)
cmake --build "$BUILD" -j "$JOBS" --target astrala-server "${HELPER_NAMES[@]}" astrala astrala-mcp-stdio \
  astrala-chats-extract astrala-kb-extract astrala-media-probe
PROGRAMS=("$BUILD/src/server/astrala-server" "$BUILD/src/clitools/astrala" "$BUILD/src/clitools/astrala-mcp-stdio"
          "$BUILD/src/feat_chats/astrala-chats-extract" "$BUILD/src/feat_knowledge/astrala-kb-extract"
          "$BUILD/src/media/astrala-media-probe")
HELPERS=(); for h in "${HELPER_NAMES[@]}"; do HELPERS+=("$BUILD/helpers/$h"); done
for p in "${PROGRAMS[@]}" "${HELPERS[@]}"; do
  [[ -x "$p" ]] || { echo "missing after the build: $p" >&2; exit 1; }
done

# ---- 2. astrala-engine
if [[ "${ASTRALA_SKIP_ENGINE:-0}" != 1 ]]; then
  ENGINES_CPP_BUILD="$BUILD" ENGINES_JOBS="$JOBS" "$ROOT/engines/build.sh"
  ENGINE_BIN="$ROOT/engines/build/bin"
  [[ -x "$ENGINE_BIN/astrala-engine" && -d "$ENGINE_BIN/astrala-engine.d" ]] \
    || { echo "engines/build.sh did not produce $ENGINE_BIN/astrala-engine(.d)" >&2; exit 1; }
fi

# ---- 3. layout
STAGE="$(mktemp -d)"
trap 'rm -rf "$STAGE"' EXIT
PKG="$STAGE/$NAME"
mkdir -p "$PKG/bin" "$PKG/Helpers" "$PKG/resources" "$PKG/licenses"
cp -R "$ROOT/static" "$PKG/static"
cp -R "$ROOT/resources/templates" "$ROOT/resources/agent_templates" "$PKG/resources/"
for p in "${PROGRAMS[@]}"; do install -m 0755 "$p" "$PKG/bin/"; done
for p in "${HELPERS[@]}"; do install -m 0755 "$p" "$PKG/Helpers/"; done
if [[ "${ASTRALA_SKIP_ENGINE:-0}" != 1 ]]; then
  install -m 0755 "$ENGINE_BIN/astrala-engine" "$PKG/bin/"
  cp -R "$ENGINE_BIN/astrala-engine.d" "$PKG/bin/astrala-engine.d"
  chmod 0755 "$PKG/bin/astrala-engine.d" "$PKG/bin/astrala-engine.d"/*
  cp "$ROOT/engines/build/licenses/"* "$PKG/licenses/"
  cp "$ROOT/engines/MANIFEST.md" "$PKG/licenses/ENGINES.md"
fi
[[ -f "$ROOT/LICENSE" ]] && cp "$ROOT/LICENSE" "$PKG/licenses/Astrala-LICENSE.txt"
printf '{"name":"Astrala","version":"%s","platform":"linux-%s"}\n' "$VERSION" "$ARCH" > "$PKG/bin/.astrala-package"
cat > "$PKG/astrala" <<'EOF'
#!/bin/sh
# Starts the Astrala server from this folder. Data: $ASTRALA_DATA, else ~/.local/share/Astrala.
here="$(cd "$(dirname "$0")" && pwd -P)"
# The program folder is read-only once installed: the workspace lives in the data folder, as in the macOS app.
if [ -z "${ASTRALA_WORKSPACE:-}" ]; then
  data="${ASTRALA_DATA:-${XDG_DATA_HOME:-$HOME/.local/share}/Astrala}"
  export ASTRALA_WORKSPACE="$data/workspace"
fi
exec "$here/bin/astrala-server" --root "$here" "$@"
EOF
chmod 0755 "$PKG/astrala"
# strip debug info (Release links with --strip-all already; this catches anything that was not)
find "$PKG/bin" "$PKG/Helpers" -type f -perm -u+x ! -name '*.sh' ! -name astrala -exec strip --strip-unneeded {} + 2>/dev/null || true

# Nothing writable by group/others, no symlinks (the engine checks refuse them)
find "$PKG" -type l | grep -q . && { echo "symlinks in the package" >&2; exit 1; }
chmod -R go-w "$PKG"

tar -C "$STAGE" --owner=0 --group=0 --numeric-owner --sort=name --mtime="@${SOURCE_DATE_EPOCH:-1764806400}" \
  -czf "$OUT/$NAME.tar.gz" "$NAME"
(cd "$OUT" && sha256sum "$NAME.tar.gz" > "$NAME.tar.gz.sha256")
echo "Package: $OUT/$NAME.tar.gz"
