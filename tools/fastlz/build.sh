#!/usr/bin/env bash
# Builds libfastlz.so (FastLZ, MIT; bg3tex.py reads BG3's FastLZ-packed textures with it) for the
# sniper runtime. Output: $WOWBG3_BUILD/release/libfastlz.so.
#   build.sh macos   the same source for macOS (arm64, macOS 13+), under the same file name: bg3tex.py loads it by
#                    that name on every system. Output: $WOWBG3_BUILD/release/libfastlz.so.
#   build.sh windows the DLL for Windows, same file name. Output: $WOWBG3_BUILD/release/win/libfastlz.so.
set -euo pipefail
source "$(dirname "$0")/../../release/build-env.sh"
if [[ "${1:-linux}" == windows ]]; then
    # A DLL with the one function bg3tex.py calls, under the same file name (ctypes loads it by path, any extension):
    # clang-cl and lld-link with the Windows SDK (release/win/cross-env.sh).
    source "$WOWBG3_REPO/release/win/cross-env.sh"
    mkdir -p "$WOWBG3_BUILD/release/win"
    clang-cl "${WIN_CFLAGS[@]}" "/Fo$WOWBG3_BUILD/release/win/fastlz.obj" -- "$WOWBG3_REPO/tools/fastlz/fastlz.c"
    lld-link "${WIN_LDFLAGS[@]}" /dll /export:fastlz_decompress /export:fastlz_compress_level \
        "/out:$WOWBG3_BUILD/release/win/libfastlz.so" "$WOWBG3_BUILD/release/win/fastlz.obj"
    sha256sum "$WOWBG3_BUILD/release/win/libfastlz.so" 2>/dev/null || shasum -a 256 "$WOWBG3_BUILD/release/win/libfastlz.so"
    exit 0
fi
if [[ "${1:-linux}" == macos ]]; then
    mkdir -p "$WOWBG3_BUILD/release"
    /usr/bin/clang -arch arm64 -mmacosx-version-min=13.0 -O2 -dynamiclib -fPIC "$WOWBG3_REPO/tools/fastlz/fastlz.c" \
        -o "$WOWBG3_BUILD/release/libfastlz.so" -Wl,-install_name,@rpath/libfastlz.so
    shasum -a 256 "$WOWBG3_BUILD/release/libfastlz.so"
    exit 0
fi
need_sniper
mkdir -p "$WOWBG3_BUILD/release"
cd "$WOWBG3_REPO/tools/fastlz"
clang --target=x86_64-linux-gnu "--sysroot=$WOWBG3_SNIPER/sysroot" -O2 -shared -fPIC fastlz.c -o "$WOWBG3_BUILD/release/libfastlz.so"
sha256sum "$WOWBG3_BUILD/release/libfastlz.so"
