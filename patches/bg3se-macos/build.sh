#!/usr/bin/env bash
# Builds WOW-BG3's macOS script extender: bg3se-macos at the pinned commit with the patches of this folder in
# name order. Never touches an installed game (BG3SE_AUTO_DEPLOY=OFF; the installer places the dylib).
#   BG3SE_SRC   checkout to use (default $WOWBG3_BUILD/src/bg3se-macos, cloned when missing)
# Output: $BG3SE_SRC/build/lib/libbg3se.dylib (universal: arm64 + x86_64). Needs: the command line tools, cmake.
set -euo pipefail
source "$(dirname "$0")/../../release/build-env.sh"
: "${BG3SE_SRC:=$WOWBG3_BUILD/src/bg3se-macos}"
BG3SE_URL=https://github.com/tdimino/bg3se-macos.git
BG3SE_COMMIT=19f935483917274953ef0532513b6771d6f96188
here="$WOWBG3_REPO/patches/bg3se-macos"
if [[ ! -d "$BG3SE_SRC/.git" ]]; then
    git clone -q "$BG3SE_URL" "$BG3SE_SRC"
    git -C "$BG3SE_SRC" -c advice.detachedHead=false checkout -q "$BG3SE_COMMIT"
fi
[[ "$(git -C "$BG3SE_SRC" rev-parse HEAD)" == "$BG3SE_COMMIT" ]] || { echo "bg3se-macos must be at $BG3SE_COMMIT" >&2; exit 1; }
git -C "$BG3SE_SRC" submodule update --init --recursive -q
# Patches stack: find the newest one already applied, then apply the rest.
patches=("$here"/[0-9][0-9][0-9][0-9]-*.patch)
first=0
for ((i=${#patches[@]}-1; i>=0; i--)); do
    if git -C "$BG3SE_SRC" apply -R --check "${patches[i]}" 2>/dev/null; then first=$((i+1)); break; fi
done
for ((i=first; i<${#patches[@]}; i++)); do git -C "$BG3SE_SRC" apply "${patches[i]}"; echo "applied: $(basename "${patches[i]}")"; done
cmake -S "$BG3SE_SRC" -B "$BG3SE_SRC/build" -DCMAKE_BUILD_TYPE=Release -DBG3SE_AUTO_DEPLOY=OFF
cmake --build "$BG3SE_SRC/build" -j"$(sysctl -n hw.ncpu)" --target bg3se
shasum -a 256 "$BG3SE_SRC/build/lib/libbg3se.dylib"
