#!/usr/bin/env bash
# Builds libbg3le.dylib: bg3le for macOS on Apple silicon. The same source as the Linux build
# ($BG3LE_SRC at the pinned commit with patches/bg3le applied and its externals fetched, see
# patches/bg3le/build.sh and bg3le's tools/fetch-externals.sh) plus this folder's patch, which adds the macOS
# seams and leaves every Linux line as it is.
#
# Everything is built under $WOWBG3_BUILD/bg3le-macos, nothing is installed anywhere:
#   externals/   abseil and protobuf-lite for arm64 against the system's libc++ (the Mac game's own)
#   dobby/       Dobby (inline hooks), cloned at the pinned commit
#   build/       the CMake build; libbg3le.dylib
# Needs: the Xcode command line tools, cmake, and SDL2's headers (the vendored bg3se headers name SDL's types;
# the Mac game has no SDL): WOWBG3_SDL2_INCLUDE, a folder holding SDL.h.
set -euo pipefail
source "$(dirname "$0")/../../release/build-env.sh"
here="$WOWBG3_REPO/patches/bg3le-macos"
out="$WOWBG3_BUILD/bg3le-macos"
ext="$BG3LE_SRC/external/third_party"
DOBBY_URL=https://github.com/jmpews/Dobby.git
DOBBY_COMMIT=5dfc8546954ce3b3198132ab13fddb89ee92cdd7
[[ -f "$BG3LE_SRC/include/bg3le_plugin.h" && -d "$ext/abseil" && -d "$ext/protobuf" ]] || {
    echo "no patched bg3le source with its externals in $BG3LE_SRC" >&2; exit 1; }
[[ -f "${WOWBG3_SDL2_INCLUDE:-}/SDL.h" ]] || { echo "no SDL2 headers: set WOWBG3_SDL2_INCLUDE" >&2; exit 1; }
for p in "$here"/[0-9][0-9][0-9][0-9]-*.patch; do
    if git -C "$BG3LE_SRC" apply -R --check "$p" 2>/dev/null; then continue; fi
    git -C "$BG3LE_SRC" apply "$p"; echo "applied: $(basename "$p")"
done
jobs="${WOWBG3_JOBS:-$(sysctl -n hw.ncpu)}"   # WOWBG3_JOBS: fewer on a Mac that is in use
common=(-DCMAKE_BUILD_TYPE=Release -DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_OSX_DEPLOYMENT_TARGET=13.3
        -DCMAKE_POSITION_INDEPENDENT_CODE=ON)
mkdir -p "$out"
if [[ ! -f "$out/externals/abseil-install/lib/libabsl_strings.a" ]]; then
    cmake -S "$ext/abseil" -B "$out/externals/abseil-build" "${common[@]}" -DCMAKE_CXX_STANDARD=17 \
        -DCMAKE_CXX_VISIBILITY_PRESET=hidden -DABSL_PROPAGATE_CXX_STD=ON -DABSL_ENABLE_INSTALL=ON \
        -DBUILD_TESTING=OFF -DCMAKE_INSTALL_PREFIX="$out/externals/abseil-install"
    cmake --build "$out/externals/abseil-build" -j "$jobs"
    cmake --install "$out/externals/abseil-build"
fi
if [[ ! -f "$out/externals/protobuf-build/libprotobuf-lite.a" ]]; then
    cmake -S "$ext/protobuf" -B "$out/externals/protobuf-build" "${common[@]}" -DCMAKE_CXX_STANDARD=17 \
        -DCMAKE_CXX_VISIBILITY_PRESET=hidden -Dprotobuf_BUILD_TESTS=OFF -Dprotobuf_BUILD_PROTOC_BINARIES=OFF \
        -Dprotobuf_BUILD_SHARED_LIBS=OFF -Dprotobuf_ABSL_PROVIDER=package \
        -DCMAKE_PREFIX_PATH="$out/externals/abseil-install"
    cmake --build "$out/externals/protobuf-build" --target libprotobuf-lite -j "$jobs"
fi
if [[ ! -f "$out/dobby/lib/libdobby.a" ]]; then
    clone_pinned "$DOBBY_URL" "$DOBBY_COMMIT" "$out/dobby-src"
    cmake -S "$out/dobby-src" -B "$out/dobby-build" "${common[@]}" -DDOBBY_BUILD_EXAMPLE=OFF \
        -DDOBBY_BUILD_TEST=OFF -DDOBBY_DEBUG=OFF
    cmake --build "$out/dobby-build" --target dobby_static -j "$jobs"
    mkdir -p "$out/dobby/include" "$out/dobby/lib"
    cp "$out/dobby-src/include/dobby.h" "$out/dobby/include/"
    cp "$(find "$out/dobby-build" -name libdobby.a | head -1)" "$out/dobby/lib/libdobby.a"
fi
cmake -S "$BG3LE_SRC" -B "$out/build" "${common[@]}" -DBG3LE_PROTOBUF_BUILD="$out/externals/protobuf-build" \
    -DABSL_PREFIX="$out/externals/abseil-install" -DBG3LE_DOBBY="$out/dobby" \
    -DBG3LE_SDL2_INCLUDE="$WOWBG3_SDL2_INCLUDE"
cmake --build "$out/build" --target bg3le -j "$jobs"
shasum -a 256 "$out/build/libbg3le.dylib" | tee "$out/build/libbg3le.dylib.sha256"
