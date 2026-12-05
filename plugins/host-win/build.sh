#!/usr/bin/env bash
# Builds wowbg3_host.dll, the Windows plugin host (wowbg3_host_win.cpp says what it is). A cross-build
# (release/win/cross-env.sh). Needs two source folders:
#   BG3LE_SRC    bg3le at the commit of patches/bg3le, with patches/bg3le and patches/bg3le-win applied
#   LUA_DOS_SRC  Norbyte's lua-dos at the commit the pinned Script Extender builds with
#   SDL2_INCLUDE SDL 2's headers (the folder with SDL.h)
# Output: $WOWBG3_BUILD/host-win/wowbg3_host.dll and version.dll (the proxy for BG3's bin folder)
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
source "$here/../../release/win/cross-env.sh"
: "${BG3LE_SRC:?}" "${LUA_DOS_SRC:?}" "${SDL2_INCLUDE:?}" "${WOWBG3_BUILD:?}"
out="$WOWBG3_BUILD/host-win"; obj="$out/obj"; mkdir -p "$obj"
version="${WOWBG3_VERSION:-dev}"
objs=()
cc() {  # cc SOURCE FLAGS...
    local src="$1"; shift
    local o="$obj/$(basename "$src").obj"
    clang-cl "${WIN_CFLAGS[@]}" "$@" "/Fo$o" -- "$src"  # --: a source path that starts with / is no option
    objs+=("$o")
}
# The extender's Lua, as C++ like the extender's own build (LuaLib.vcxproj: CompileAsCpp), without the two programs.
for f in "$LUA_DOS_SRC"/src/*.c; do
    case "$(basename "$f")" in lua.c|luac.c) continue;; esac
    cc "$f" /TP /std:c++20 /w
done
cc "$BG3LE_SRC/external/lz4/lz4.c" /w
cc "$BG3LE_SRC/external/zstd/zstddeclib.c" /w
inc=("/I$here/../win" "/I$BG3LE_SRC/src" "/I$BG3LE_SRC/include" "/I$LUA_DOS_SRC/src" "/I$BG3LE_SRC/external/lz4" "/I$BG3LE_SRC/external/zstd"
     "/I$BG3LE_SRC/external/third_party/Vulkan/include")
for f in plugins.cpp pak.cpp inflate.cpp vulkan_forward.cpp detour_interpose.cpp; do
    cc "$BG3LE_SRC/src/$f" /std:c++20 "/DBG3LE_VERSION=\"wowbg3-host $version\"" "${inc[@]}"
done
cc "$here/wowbg3_host_win.cpp" /std:c++20 "/DWOWBG3_HOST_VERSION=\"$version\"" "${inc[@]}"
cc "$here/wowbg3_host_vk.cpp" /std:c++20 "${inc[@]}"
cc "$here/wowbg3_host_targets.cpp" /std:c++20 "${inc[@]}"
cc "$here/wowbg3_host_gates.cpp" /std:c++20 "${inc[@]}"
# SDL 2's SDL_endian.h defines its own _m_prefetch for clang-cl unless clang's prefetch header is in (its guard,
# __PRFCHWINTRIN_H); clang 23 has _m_prefetch as a builtin, and the definition is an error there. The guard set: the
# builtin is used.
cc "$here/wowbg3_host_input.cpp" /std:c++20 "${inc[@]}" "/I$SDL2_INCLUDE" /D__PRFCHWINTRIN_H
cc "$here/wowbg3_host_io.cpp" /std:c++20 "${inc[@]}"
cc "$here/wowbg3_host_fields.cpp" /std:c++20 "${inc[@]}"
cc "$here/wowbg3_host_paths.cpp" /std:c++20 "${inc[@]}"
# What bg3le exports by name for plugins, exported here too.
host_exports=()
for n in vkGetDeviceProcAddr vkQueuePresentKHR vkCreateImageView bg3le_vk_buffer_host bg3le_vk_set_dynamic; do host_exports+=("/export:$n"); done
lld-link "${WIN_LDFLAGS[@]}" /dll "/out:$out/wowbg3_host.dll" "${host_exports[@]}" "${objs[@]}" kernel32.lib user32.lib shell32.lib ole32.lib
# The way in: version.dll for BG3's bin folder (proxy/version_proxy.c). No C runtime: it runs before anything else.
clang-cl "${WIN_CFLAGS[@]}" /GS- "/Fo$obj/version_proxy.obj" -- "$here/proxy/version_proxy.c"
exports=()
for n in $(grep -o 'X([A-Za-z]*)' "$here/proxy/version_proxy.c" | sed 's/X(\(.*\))/\1/' | grep -v '^name$' | sort -u); do exports+=("/export:$n=jump_$n"); done
lld-link "${WIN_LDFLAGS[@]}" /dll /nodefaultlib /entry:DllMain "/out:$out/version.dll" "${exports[@]}" "$obj/version_proxy.obj" kernel32.lib user32.lib
ls -l "$out/wowbg3_host.dll" "$out/version.dll"
