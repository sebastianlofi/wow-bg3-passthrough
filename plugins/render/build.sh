#!/usr/bin/env bash
# Builds wowbg3_render.so, the render plugin (wowbg3_render.c with the shared capture code in
# plugins/capture/), against the pinned Steam sniper sysroot (glibc <= 2.31). Source paths in its
# debug info are written relative to this repository, bg3le's headers as bg3le/, the sysroot's as
# sniper/ and clang's own headers as clang/ (-ffile-prefix-map), so no folder of the build machine is in it.
# Output: $WOWBG3_BUILD/wowbg3-render/wowbg3_render.so (+ .sha256).
#   build.sh macos   the layer's code on Metal (wowbg3_host_mtl.m with ../capture and ../gpu) as wowbg3_render.dylib for bg3le's Mac build (arm64,
#                    macOS 13+, the command line tools' clang): $WOWBG3_BUILD/wowbg3-render/wowbg3_render.dylib
set -euo pipefail
source "$(dirname "$0")/../../release/build-env.sh"
if [[ "${1:-linux}" == macos ]]; then
    out="${WOWBG3_RENDER_OUT:-$WOWBG3_BUILD/wowbg3-render}"
    mkdir -p "$out"
    # The Metal shaders travel in the plugin as their source (Metal compiles it at run time; the offline
    # compiler is part of full Xcode only): plugins/capture/msl/*.metal, made from the Vulkan layer's SPIR-V by
    # tools/gen_msl.py and checked in. Each must be the one its SPIR-V header gives, and must compile here, with
    # the same run-time compiler (mslcheck), so a stale or broken shader stops the build.
    python3 "$WOWBG3_REPO/tools/gen_msl.py" --check
    /usr/bin/clang -arch arm64 -fobjc-arc -O1 "$WOWBG3_REPO/plugins/render/mslcheck.m" -o "$out/mslcheck" -framework Foundation -framework Metal
    # plugins/render/*.metal: what macOS alone needs (each says why at its top), written as Metal.
    "$out/mslcheck" "$WOWBG3_REPO"/plugins/capture/msl/*.metal "$WOWBG3_REPO"/plugins/render/*.metal > "$out/mslcheck.log" || { cat "$out/mslcheck.log" >&2; exit 1; }
    { (cd "$WOWBG3_REPO/plugins/capture/msl" && for f in *.metal; do xxd -i "$f"; done)
      (cd "$WOWBG3_REPO/plugins/render" && for f in *.metal; do xxd -i "$f"; done); } > "$out/wowbg3_msl.h"
    # Every generated source, for the table's Metal backend (it finds a shader by the SPIR-V hash its file records).
    { echo "static const MtlbSource g_msl_all[] = {"
      (cd "$WOWBG3_REPO/plugins/capture/msl" && for f in *.metal; do n="${f//./_}"; echo "    {$n, sizeof $n},"; done)
      echo "};"; } > "$out/wowbg3_msl_index.h"
    /usr/bin/clang -arch arm64 -mmacosx-version-min=13.0 -fno-objc-arc -O2 -g0 -fPIC -dynamiclib \
      -fvisibility=hidden -Wall -Wextra -Werror -Wno-unused-parameter -Wno-unused-function \
      -I"$BG3LE_SRC/include" -I"$out" "$WOWBG3_REPO/plugins/render/${WOWBG3_RENDER_MTL:-wowbg3_host_mtl.m}" \
      -o "$out/wowbg3_render.dylib.new" -framework Foundation -framework Metal -framework QuartzCore -framework IOSurface \
      -Wl,-install_name,@rpath/wowbg3_render.dylib
    exported="$(nm -gU "$out/wowbg3_render.dylib.new" | awk '{print $3}')"
    [[ "$exported" == _bg3le_plugin_init ]] || { echo "unexpected exports: $exported" >&2; exit 1; }
    mv "$out/wowbg3_render.dylib.new" "$out/wowbg3_render.dylib"
    shasum -a 256 "$out/wowbg3_render.dylib" | tee "$out/wowbg3_render.dylib.sha256"
    exit 0
fi
sysroot="$WOWBG3_SNIPER/sysroot"
[[ -f "$sysroot/usr/include/vulkan/vk_layer.h" ]] || { echo "no sniper sysroot in $WOWBG3_SNIPER: run patches/bg3le/build.sh first"; exit 1; }
need_clang
out="$WOWBG3_BUILD/wowbg3-render"
mkdir -p "$out"
cd "$WOWBG3_REPO"  # the compile folder in the debug info: "." too
resource_dir="$(clang -print-resource-dir)"
clang --target=x86_64-linux-gnu --sysroot="$sysroot" -std=c11 -D_GNU_SOURCE -O2 -g -fPIC -shared \
    -fvisibility=hidden -Wall -Wextra -Werror -Wl,--no-undefined -Wl,-z,defs -Wl,-soname,wowbg3_render.so \
    "-ffile-prefix-map=$WOWBG3_REPO=." "-ffile-prefix-map=$BG3LE_SRC=bg3le" "-ffile-prefix-map=$WOWBG3_SNIPER=sniper" \
    "-ffile-prefix-map=$resource_dir=clang" -I "$BG3LE_SRC/include" -I "$WOWBG3_REPO/plugins/render" \
    -o "$out/wowbg3_render.so.new" "$WOWBG3_REPO/plugins/render/wowbg3_render.c" -ldl -lpthread -lm
check_exports "$out/wowbg3_render.so.new"
max_glibc="$(readelf -V "$out/wowbg3_render.so.new" | grep -o 'GLIBC_2\.[0-9]*' | sort -t. -k2 -n | tail -1)"
echo "max GLIBC: ${max_glibc:-none}"
[[ -z "$max_glibc" || "${max_glibc#GLIBC_2.}" -le 31 ]]
mv "$out/wowbg3_render.so.new" "$out/wowbg3_render.so"
(cd "$out" && sha256sum wowbg3_render.so | tee wowbg3_render.so.sha256)
