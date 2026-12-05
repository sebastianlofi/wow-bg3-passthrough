#!/usr/bin/env bash
# Builds wowbg3-early.so (wowbg3_early.c, cursor.c: WoW's quest cursors in BG3) against the sniper
# sysroot bg3le uses (patches/bg3le/build.sh must have run once).
# Output: $WOWBG3_BUILD/wowbg3-early/wowbg3-early.so (+ .sha256).
#   build.sh macos   the same sources as wowbg3-early.dylib for bg3le's Mac build (arm64, macOS 13+, the command line
#                    tools' clang; no SDL there: cursor.c's macOS seams use the Objective-C runtime). Needs BG3LE_SRC
#                    (bg3le_plugin.h). Output: $WOWBG3_BUILD/wowbg3-early/wowbg3-early.dylib (+ .sha256).
set -euo pipefail
source "$(dirname "$0")/../../release/build-env.sh"
if [[ "${1:-linux}" == macos ]]; then
    out="${WOWBG3_EARLY_OUT:-$WOWBG3_BUILD/wowbg3-early}"
    mkdir -p "$out"
    for f in wowbg3_early cursor; do
        /usr/bin/clang -arch arm64 -mmacosx-version-min=13.0 -std=gnu11 -I"$BG3LE_SRC/include" -O2 -fPIC -fvisibility=hidden \
            -Wall -Wextra -Werror -c "$WOWBG3_REPO/plugins/early/$f.c" -o "$out/$f.o"
    done
    /usr/bin/clang -arch arm64 -mmacosx-version-min=13.0 -dynamiclib -o "$out/wowbg3-early.dylib.new" \
        "$out/wowbg3_early.o" "$out/cursor.o" -lobjc -Wl,-install_name,@rpath/wowbg3-early.dylib
    exported="$(nm -gU "$out/wowbg3-early.dylib.new" | awk '{print $3}')"
    [[ "$exported" == _bg3le_plugin_init ]] || { echo "unexpected exports: $exported" >&2; exit 1; }
    mv "$out/wowbg3-early.dylib.new" "$out/wowbg3-early.dylib"
    shasum -a 256 "$out/wowbg3-early.dylib" | tee "$out/wowbg3-early.dylib.sha256"
    exit 0
fi
sniper="$WOWBG3_SNIPER"; out="$WOWBG3_BUILD/wowbg3-early"
need_sniper
mkdir -p "$out"
for f in wowbg3_early cursor; do
  clang --target=x86_64-linux-gnu "--sysroot=$sniper/sysroot" -I"$BG3LE_SRC/include" \
    -I"$sniper/sysroot/usr/include/SDL2" -O2 -fPIC -fvisibility=hidden -Wall -Wextra -Werror \
    -c "$WOWBG3_REPO/plugins/early/$f.c" -o "$out/$f.o"
done
clang --target=x86_64-linux-gnu "--sysroot=$sniper/sysroot" -shared -fPIC -o "$out/wowbg3-early.so.new" \
  "$out/wowbg3_early.o" "$out/cursor.o" -ldl -Wl,-z,defs -Wl,-soname,wowbg3-early.so
check_exports "$out/wowbg3-early.so.new"
check_glibc "$out/wowbg3-early.so.new"
mv "$out/wowbg3-early.so.new" "$out/wowbg3-early.so"
sha256sum "$out/wowbg3-early.so" | tee "$out/wowbg3-early.so.sha256"
