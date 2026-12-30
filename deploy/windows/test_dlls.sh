#!/bin/bash
# Puts what the test programs of a native Windows build load next to them: the DLLs of the MSYS2 CLANG64 runtime
# (sandboxed programs and children with an empty PATH find DLLs only in their own folder) and openssl.exe, which some
# tests run. Run in the CLANG64 shell after the build and before ctest:
#   deploy/windows/test_dlls.sh cpp/build-ci
# The files are copied once into <build>/runtime and hard-linked from there.
set -euo pipefail
BUILD="$(cd "$1" && pwd -P)"
BIN="${MINGW_PREFIX:-/clang64}/bin"
STORE="$BUILD/runtime"
mkdir -p "$STORE"
declare -A NEEDS=()

# needs FILE: the CLANG64 DLLs it loads, directly and through other DLLs, one per line (remembered per file)
needs() {
  local todo=("$1") f dll out=""
  declare -A seen=()
  while [[ ${#todo[@]} -gt 0 ]]; do
    f="${todo[0]}"; todo=("${todo[@]:1}")
    if [[ -z "${NEEDS[$f]+x}" ]]; then
      NEEDS[$f]="$(llvm-objdump -p "$f" | sed -n 's/^[[:space:]]*DLL Name: //p' | tr -d '\r' | sort -u)"
    fi
    while read -r dll; do
      [[ -n "$dll" && -z "${seen[$dll]:-}" && -f "$BIN/$dll" ]] || continue
      seen[$dll]=1; out+="$dll"$'\n'; todo+=("$BIN/$dll")
    done <<< "${NEEDS[$f]}"
  done
  printf '%s' "$out"
}

place() {  # name folder
  [[ -f "$STORE/$1" ]] || cp "$BIN/$1" "$STORE/$1"
  [[ -f "$2/$1" ]] || ln "$STORE/$1" "$2/$1"
}

while read -r dir; do
  for exe in "$dir"/*.exe; do
    [[ "$exe" == */openssl.exe ]] && continue
    while read -r dll; do [[ -n "$dll" ]] && place "$dll" "$dir"; done < <(needs "$exe")
  done
  if compgen -G "$dir/*test*.exe" >/dev/null; then
    place openssl.exe "$dir"
    while read -r dll; do [[ -n "$dll" ]] && place "$dll" "$dir"; done < <(needs "$BIN/openssl.exe")
    place libsqlite3-0.dll "$dir"
    # openssl.exe looks for its settings beside its own folder.
    mkdir -p "$dir/../etc/ssl"
    [[ -f "$dir/../etc/ssl/openssl.cnf" ]] || cp "$BIN/../etc/ssl/openssl.cnf" "$dir/../etc/ssl/"
  fi
done < <(find "$BUILD" -name '*.exe' -not -path '*/CMakeFiles/*' -not -path "$STORE/*" -printf '%h\n' | sort -u)
# The language data of text recognition, where astrala-kb-extract looks for it (as in the package: package.sh).
mkdir -p "$BUILD/src/feat_knowledge/astrala-kb-extract.d/tessdata"
cp "$BIN/../share/tessdata/eng.traineddata" "$BUILD/src/feat_knowledge/astrala-kb-extract.d/tessdata/"
echo "runtime files: $(ls "$STORE" | wc -l)"
