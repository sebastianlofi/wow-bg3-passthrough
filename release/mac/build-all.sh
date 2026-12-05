#!/bin/bash
# build-all.sh [VERSION]: every part of the macOS release from source, then the folder and its zip: the Mac twin of
# release/build-all.sh, with the same sources and the same release builder (build-release.py --platform macos).
# Output: $WOWBG3_BUILD/dist/WOW-BG3-VERSION-macos.zip. Steps already done are skipped where the part exists;
# REBUILD=1 redoes them. Run on a Mac with Apple Silicon.
#
# Needs on the Mac (this script installs nothing): the Xcode command line tools, cmake, Rust $RUST_TOOLCHAIN in
# $RUSTUP_HOME/$CARGO_HOME (release/build-env.sh), and two settings from the environment:
#   OPENSSL_ROOT           an OpenSSL to build the server against (release/mac/build-server.sh)
#   WOWBG3_SDL2_INCLUDE    a folder holding SDL.h (patches/bg3le-macos/build.sh)
#   WOWBG3_SPIRV_CROSS     spirv-cross, only when a shader changed: tools/gen_msl.py makes plugins/capture/msl
#                          again; the render plugin's build checks that they match the SPIR-V
# BG3LE_SRC must be bg3le at the pinned commit with patches/bg3le applied and its externals fetched, as for the
# Linux build (patches/bg3le/build.sh does that on Linux; on a Mac: clone, apply the patches, run bg3le's
# tools/fetch-externals.sh).
set -euo pipefail
source "$(dirname "$0")/../build-env.sh"
v="${1:-$WOWBG3_VERSION}"
B="$WOWBG3_BUILD"
R="$WOWBG3_REPO"
step() { echo; echo "== $*"; }
have() { [[ "${REBUILD:-0}" != 1 && -e "$1" ]]; }

step "bg3le for macOS (libbg3le.dylib)"
have "$B/bg3le-macos/build/libbg3le.dylib" || bash "$R/patches/bg3le-macos/build.sh"
step "plugins"
bash "$R/plugins/launcher/build.sh" macos
bash "$R/plugins/build.sh" macos
bash "$R/plugins/render/build.sh" macos
bash "$R/plugins/early/build.sh" macos
step "fight bridge"
bash "$R/bridge/build.sh" macos
step "benilla (player build, host)"
have "$B/benilla-target-player/release/benilla" || WOW_BG3_SNIPER=0 bash "$R/patches/benilla/build.sh"
step "server (MariaDB and vmangos from source, then the portable pack)"
have "$B/mac-server/server/bin/mangosd" || bash "$R/release/mac/build-server.sh"
if ! have "$B/mac-server/pack/wowbg3-server.sh"; then
    [[ ! -e "$B/mac-server/pack" ]] || mv "$B/mac-server/pack" "$B/mac-server/pack.old-$(date +%Y%m%d-%H%M%S)"
    bash "$R/release/mac/pack-server.sh" "$B/mac-server/server" "$B/mac-server/pack"
fi
step "database pack (vmangos' SQL, pinned in server/sql.lock)"
have "$B/sqlpack/vmangos-sql.tar.xz" || python3 "$R/release/make-sqlpack.py" "$B/sqlpack"
step "python and FastLZ"
have "$B/release/python/py/bin/python3" || { bash "$R/release/python/fetch.sh"; bash "$R/release/python/pack.sh"; }
bash "$R/tools/fastlz/build.sh" macos
step "the server's database, ready made"
# As release/build-all.sh: MariaDB's data folder after the import of the SQL sql.lock pins, made by the packed server's
# own wowbg3-server.sh (this tree's copy) with this Mac's MariaDB; a first start unpacks it (server/dbpack.py).
# WOWBG3_DBPACK names a pack made elsewhere instead (build-release.py checks it the same way).
dbpack="${WOWBG3_DBPACK:-$B/mac-server/dbpack}"
if [[ -z "${WOWBG3_DBPACK:-}" ]]; then
    cp "$R/server/wowbg3-server.sh" "$R/server/fetch-sql.py" "$R/server/sql.lock" "$R/server/dbpack.py" "$B/mac-server/pack/"
    if ! have "$dbpack/db.sha256" || ! have "$dbpack/pack.info" || [ "$(cat "$dbpack/sql.version" 2>/dev/null)" != "$(python3 "$R/server/fetch-sql.py" version)" ]; then
        rm -rf "$dbpack" "$B/mac-server/dbpack-var"
        WOWBG3_SERVER_VAR="$B/mac-server/dbpack-var" WOWBG3_SQL_PACK="$B/sqlpack" WOWBG3_PYTHON="$B/release/python/py/bin/python3" \
            bash "$B/mac-server/pack/wowbg3-server.sh" dbpack "$dbpack"
        rm -rf "$B/mac-server/dbpack-var"
    fi
fi
step "release $v"
# The upstream sources archive and the licence texts are the Linux release's so far (release/licences/collect.py
# reads the Linux build trees): a Mac build is a test build until that is done, hence --allow-missing.
python3 "$R/release/build-release.py" --platform macos --version "$v" --out "$B/dist" \
    --launcher "$B/wowbg3-launcher/wowbg3-launcher.dylib" --plugin "$B/wowbg3-plugin/wowbg3.dylib" \
    --render "$B/wowbg3-render/wowbg3_render.dylib" --cursor-plugin "$B/wowbg3-early/wowbg3-early.dylib" \
    --bg3le "$B/bg3le-macos/build/libbg3le.dylib" \
    --server "$B/mac-server/pack" --benilla "$B/benilla-target-player/release/benilla" \
    --fight-bridge "$B/link-target/release/wow-bg3-link" \
    --sqlpack "$B/sqlpack" --dbpack "$dbpack" \
    --python "$B/release/python/py" --fastlz "$B/release/libfastlz.so" --allow-missing
python3 "$R/tools/test_release_mac.py" "$B/dist/WOW-BG3-$v-macos"
