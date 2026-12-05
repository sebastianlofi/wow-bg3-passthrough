#!/usr/bin/env bash
# Builds the mod's plugins for Windows from the same files as the Linux and macOS ones: wowbg3.dll (the main plugin),
# wowbg3_render.dll, wowbg3-launcher.dll, wowbg3-early.dll. A cross-build (release/win/cross-env.sh); the POSIX calls the shared files
# make come from this folder's stand-in headers. The plugin host and the loader: plugins/host-win/build.sh.
#   BG3LE_SRC   bg3le at the commit of patches/bg3le with patches/bg3le and patches/bg3le-win applied and its
#               third-party sources fetched (patches/bg3le/fetch-sources.py): the plugin header, the vendored Script
#               Extender headers the main plugin reads BG3's structures by, Vulkan's and Lua's headers
#   SDL2_INCLUDE  SDL 2's headers (the folder with SDL_scancode.h)
# Output: $WOWBG3_BUILD/win-plugins/*.dll
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"; repo="$here/../.."
source "$repo/release/win/cross-env.sh"
: "${BG3LE_SRC:?}" "${SDL2_INCLUDE:?}" "${WOWBG3_BUILD:?}"
out="$WOWBG3_BUILD/win-plugins"; mkdir -p "$out/obj"
se="$BG3LE_SRC/vendor/bg3se"; tp="$BG3LE_SRC/external/third_party"
vk="$tp/Vulkan/include"
link() { lld-link "${WIN_LDFLAGS[@]}" /dll "/out:$out/$1" "$out/obj/$2" kernel32.lib user32.lib; }

clang-cl "${WIN_CFLAGS[@]}" /std:c11 "/I$here" "/I$vk" "/I$BG3LE_SRC/include" "/I$repo/plugins/render" \
    "/Fo$out/obj/render.obj" -- "$repo/plugins/render/wowbg3_render.c"
link wowbg3_render.dll render.obj

clang-cl "${WIN_CFLAGS[@]}" /std:c11 /wd4996 "/I$here" "/I$BG3LE_SRC/include" "/Fo$out/obj/launcher.obj" -- "$repo/plugins/launcher/wowbg3_launcher.c"
link wowbg3-launcher.dll launcher.obj

# The cursor plugin (plugins/early: WoW's quest and merchant cursors), with its Windows seams in cursor.c.
for f in wowbg3_early cursor; do
    clang-cl "${WIN_CFLAGS[@]}" /std:c11 /wd4996 "/I$here" "/I$BG3LE_SRC/include" "/I$SDL2_INCLUDE" "/Fo$out/obj/$f.obj" \
        -- "$repo/plugins/early/$f.c"
done
lld-link "${WIN_LDFLAGS[@]}" /dll "/out:$out/wowbg3-early.dll" "$out/obj/wowbg3_early.obj" "$out/obj/cursor.obj" \
    kernel32.lib user32.lib gdi32.lib

# The main plugin reads BG3's structures through the Script Extender's headers (as on Linux: -w, they are not ours).
# On Windows it also carries the field table the host's FieldAddress and ObjectFieldAddress read (wowbg3_layout.cpp).
se_flags=(/std:c++latest /w -DOSI_EOCAPP -DOSI_EXTENSION_BUILD -DGLM_FORCE_INTRINSICS -DGOOGLE_PROTOBUF_NO_RTTI
    -DNS_STATIC_LIBRARY -D_ITERATOR_DEBUG_LEVEL=0 -fdelayed-template-parsing "/I$here" "/I$se" "/I$se/BG3Extender" "/I$se/CoreLib"
    "/I$tp/Noesis/NoesisGUI-NativeSDK-win-3.1.7-Indie/Include" "/I$tp/glm" "/I$tp/imgui" "/I$tp/rapidjson/include" "/I$tp/optick/src"
    "/I$tp/tinycrypt/lib/include" "/I$tp/protobuf/src" "/I$tp/lua" "/I$vk" "/I$SDL2_INCLUDE" "/I$BG3LE_SRC/include" "/I$BG3LE_SRC/src/vendor")
clang-cl "${WIN_CFLAGS[@]}" "${se_flags[@]}" "/Fo$out/obj/plugin.obj" -- "$repo/plugins/wowbg3_plugin.cpp"
clang-cl "${WIN_CFLAGS[@]}" "${se_flags[@]}" "/Fo$out/obj/layout.obj" -- "$here/wowbg3_layout.cpp"
lld-link "${WIN_LDFLAGS[@]}" /dll "/out:$out/wowbg3.dll" "$out/obj/plugin.obj" "$out/obj/layout.obj" kernel32.lib user32.lib
ls -l "$out"/*.dll
