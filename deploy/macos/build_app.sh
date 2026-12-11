#!/bin/zsh
# Builds Astrala.app and dist/Astrala-<version>.dmg from the C++ tree. No Python is used or bundled.
#
#   deploy/macos/build_app.sh [OUT_DIR]          default OUT_DIR: <repo>/dist
#
# Steps:
#   1. configure and build the C++ server, the helper programs (interpreter, custom_tool, template, browser), the
#      command-line programs (astrala, astrala-mcp-stdio) and astrala-pack in Release (cpp/build-release);
#   2. build astrala-engine (llama.cpp, whisper.cpp, stable-diffusion.cpp, acestep.cpp compiled into one program from
#      the pinned sources in engines/src) in the same Release folder through engines/build.sh;
#   3. astrala-pack: Astrala.app (server and astrala-engine in Contents/MacOS, helpers in Contents/Helpers, the
#      engine pins and licence texts in Contents/Resources/engine-licenses, the Swift menu bar app, program files),
#      ad-hoc signature with the hardened runtime, the bundle check, the .dmg;
#   4. with ASTRALA_SIGN_IDENTITY set (a Developer ID Application identity in the keychain): every Mach-O and the
#      app are signed again with that identity (hardened runtime, secure timestamp) and the .dmg is made again.
#      Notarisation stays a separate, manual step (xcrun notarytool).
#
# Environment:
#   ASTRALA_SIGN_IDENTITY   codesign identity (default: none = ad-hoc signature only)
#   ASTRALA_BUILD_JOBS      parallel build jobs (default 6)
#   ASTRALA_PACK_ARGS       extra astrala-pack arguments, e.g. "--license-keys FILE --license-required
#                           --update-url URL --update-public-key KEY" (word-split; no shell evaluation)
# The version is cpp/CMakeLists.txt's project(astrala VERSION x.y.z).
set -euo pipefail
setopt no_nomatch

ROOT="${0:A:h:h:h}"
OUT="${1:-$ROOT/dist}"
OUT="${OUT:A}"
BUILD="$ROOT/cpp/build-release"
JOBS="${ASTRALA_BUILD_JOBS:-6}"
[[ "$JOBS" == <1-64> ]] || { print -u2 "ASTRALA_BUILD_JOBS must be a number from 1 to 64"; exit 2; }

VERSION="$(sed -n 's/^project(astrala VERSION \([0-9][0-9.]*\).*/\1/p' "$ROOT/cpp/CMakeLists.txt" | head -1)"
[[ -n "$VERSION" ]] || { print -u2 "cannot read the version from cpp/CMakeLists.txt"; exit 1; }
print "Astrala $VERSION -> $OUT"

# ---- 1. C++ server, helpers, tools (Release)
cmake -S "$ROOT/cpp" -B "$BUILD" -DCMAKE_BUILD_TYPE=Release >/dev/null
cmake --build "$BUILD" -j "$JOBS" --target astrala-server interpreter custom_tool template browser astrala astrala-mcp-stdio astrala-pack \
  astrala-chats-extract astrala-kb-extract astrala-media-probe
SERVER="$BUILD/src/server/astrala-server"
HELPERS="$BUILD/helpers"
for p in "$SERVER" "$HELPERS"/{interpreter,custom_tool,template,browser} "$BUILD/src/clitools/astrala" "$BUILD/src/clitools/astrala-mcp-stdio"; do
  [[ -x "$p" ]] || { print -u2 "missing after the build: $p"; exit 1; }
done
# The sandboxed children the server starts, found next to it in Contents/MacOS: chat attachments, knowledge-base
# documents and text recognition, and media (audio, icons). Without them every upload fails with "... is missing".
CHILDREN=("$BUILD/src/feat_chats/astrala-chats-extract" "$BUILD/src/feat_knowledge/astrala-kb-extract" "$BUILD/src/media/astrala-media-probe")
for p in "${CHILDREN[@]}"; do
  [[ -x "$p" ]] || { print -u2 "missing after the build: $p"; exit 1; }
done
PACK="$BUILD/src/buildtools/astrala-pack"

# ---- 2. astrala-engine (llama.cpp, whisper.cpp, stable-diffusion.cpp, acestep.cpp in one program), built in the same
#         Release folder from the pinned sources (engines/build.sh: fetch + verify, build the astrala-engine target,
#         install engines/build/bin/astrala-engine, the licence texts in engines/build/licenses, checks)
ENGINES_CPP_BUILD="$BUILD" ENGINES_JOBS="$JOBS" "$ROOT/engines/build.sh"
ENGINE="$ROOT/engines/build/bin/astrala-engine"
[[ -x "$ENGINE" ]] || { print -u2 "engines/build.sh did not produce $ENGINE"; exit 1; }

# ---- 3. the app and the disk image (ad-hoc signature, bundle check)
mkdir -p "$OUT"
extra=()
[[ -n "${ASTRALA_PACK_ARGS:-}" ]] && extra=(${=ASTRALA_PACK_ARGS})
allow=()
[[ "$OUT" == "$ROOT/dist" ]] && allow=(--allow-dist)
skip=()
[[ -n "${ASTRALA_SIGN_IDENTITY:-}" ]] && skip=(--skip-dmg)
"$PACK" --out "$OUT" --server "$SERVER" --version "$VERSION" --helpers "$HELPERS" \
  --tool "$BUILD/src/clitools/astrala" --tool "$BUILD/src/clitools/astrala-mcp-stdio" \
  --tool "${CHILDREN[1]}" --tool "${CHILDREN[2]}" --tool "${CHILDREN[3]}" \
  --engine "$ENGINE" "${allow[@]}" "${skip[@]}" "${extra[@]}"
APP="$OUT/Astrala.app"
DMG="$OUT/Astrala-$VERSION.dmg"
for p in "${CHILDREN[@]}"; do
  [[ -x "$APP/Contents/MacOS/${p:t}" ]] || { print -u2 "not in the app: ${p:t}"; exit 1; }
done

# ---- 4. optional: a real signing identity
if [[ -n "${ASTRALA_SIGN_IDENTITY:-}" ]]; then
  print "Signing with: $ASTRALA_SIGN_IDENTITY"
  ENT="$ROOT/macapp/app.entitlements"
  # Inside out: every Mach-O except the app's main executable, then the app itself (which seals the rest).
  find "$APP/Contents" -type f -perm -u+x ! -path "$APP/Contents/MacOS/Astrala" -print0 |
    while IFS= read -r -d '' f; do
      if file -b "$f" | grep -q 'Mach-O'; then
        codesign --force --options runtime --timestamp --sign "$ASTRALA_SIGN_IDENTITY" "$f"
      fi
    done
  codesign --force --options runtime --timestamp --entitlements "$ENT" --sign "$ASTRALA_SIGN_IDENTITY" "$APP"
  codesign --verify --deep --strict "$APP"
  "$PACK" --check "$APP" >/dev/null || print -u2 "note: astrala-pack --check expects ad-hoc signatures; review its findings"
  rm -f "$DMG"
  STAGE="$(mktemp -d)"
  trap 'rm -rf "$STAGE"' EXIT
  ditto "$APP" "$STAGE/Astrala.app"
  ln -s /Applications "$STAGE/Applications"
  hdiutil create -volname "Astrala $VERSION" -srcfolder "$STAGE" -fs APFS -format ULFO -ov "$DMG" >/dev/null
  codesign --force --timestamp --sign "$ASTRALA_SIGN_IDENTITY" "$DMG"
  hdiutil verify "$DMG" >/dev/null
fi

print "App: $APP"
[[ -f "$DMG" ]] && print "Disk image: $DMG"
