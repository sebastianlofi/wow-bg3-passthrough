#!/usr/bin/env bash
# build-all.sh [VERSION]: every part of the release from source, then the zip and its sources archive
# (docs/build.md). Steps already done are skipped where the part exists; set REBUILD=1 to redo them.
# Output: $WOWBG3_BUILD/dist/WOW-BG3-VERSION.zip and WOW-BG3-VERSION-sources.tar.gz. VERSION defaults to
# WOWBG3_VERSION (release/build-env.sh: 0.1.0).
set -euo pipefail
source "$(dirname "$0")/build-env.sh"
v="${1:-$WOWBG3_VERSION}"
B="$WOWBG3_BUILD"
R="$WOWBG3_REPO"
step() { echo; echo "== $*"; }
have() { [[ "${REBUILD:-0}" != 1 && -e "$1" ]]; }

step "bg3le (sysroot, libc++, libbg3le.so)"
# Kept only when it is the build patches/bg3le/build.lock.json pins: a library left from other patches (0.2.0.7
# shipped one without 0012) is built again, and a build that still differs stops here.
bg3le_lib="$WOWBG3_SNIPER/bg3le/libbg3le.so"
bg3le_want="$(python3 -c 'import json, sys; print(json.load(open(sys.argv[1]))["library_sha256"])' "$R/patches/bg3le/build.lock.json")"
bg3le_locked() { [[ -f "$bg3le_lib" && "$(sha256sum "$bg3le_lib" | cut -d' ' -f1)" == "$bg3le_want" ]]; }
if [[ "${REBUILD:-0}" == 1 ]] || ! bg3le_locked; then
    [[ -e "$bg3le_lib" ]] && echo "$bg3le_lib is not the locked build ($bg3le_want): building it again"
    bash "$R/patches/bg3le/build.sh"
fi
bg3le_locked || { echo "$bg3le_lib: sha256 $(sha256sum "$bg3le_lib" | cut -d' ' -f1), patches/bg3le/build.lock.json library_sha256 $bg3le_want" >&2; exit 1; }
step "plugins"
bash "$R/plugins/launcher/build.sh"
bash "$R/plugins/build.sh"
bash "$R/plugins/render/build.sh"
bash "$R/plugins/early/build.sh"
step "fight bridge"
bash "$R/bridge/build.sh"
step "benilla (player build for sniper)"
have "$B/benilla-target-sniper-player/release/benilla" || bash "$R/patches/benilla/build.sh"
step "portable server"
source "$R/server/pins.sh"
if ! have "$WOWBG3_SERVER_BUILD/wowbg3-server"; then
    have "$WOWBG3_SERVER_BUILD/out/.complete" || bash "$R/server/build-portable.sh"
    bash "$R/server/pack-portable.sh"
fi
step "database pack (vmangos' SQL, pinned in server/sql.lock)"
have "$B/sqlpack/vmangos-sql.tar.xz" || python3 "$R/release/make-sqlpack.py" "$B/sqlpack"
step "python and FastLZ"
have "$B/release/python/py/bin/python3" || { bash "$R/release/python/fetch.sh"; bash "$R/release/python/pack.sh"; }
bash "$R/tools/fastlz/build.sh"
step "the server's database, ready made"
# MariaDB's data folder after the import of the SQL sql.lock pins: a first start unpacks it (server/dbpack.py).
# The packed server's own copies of the scripts are the repository's at its packing: taken again here.
cp "$R/server/wowbg3-server.sh" "$R/server/fetch-sql.py" "$R/server/sql.lock" "$R/server/dbpack.py" "$WOWBG3_SERVER_BUILD/wowbg3-server/"
# (a pack without pack.info is from before the names were checked: made again)
if ! have "$B/dbpack/db.sha256" || ! have "$B/dbpack/pack.info" || [ "$(cat "$B/dbpack/sql.version" 2>/dev/null)" != "$(python3 "$R/server/fetch-sql.py" version)" ]; then
    rm -rf "$B/dbpack" "$B/dbpack-var"
    WOWBG3_SERVER_VAR="$B/dbpack-var" WOWBG3_SQL_PACK="$B/sqlpack" WOWBG3_PYTHON="$B/release/python/py/bin/python3" \
        bash "$WOWBG3_SERVER_BUILD/wowbg3-server/wowbg3-server.sh" dbpack "$B/dbpack"
    rm -rf "$B/dbpack-var"
fi
step "licence texts and upstream sources"
python3 "$R/release/licences/collect.py" fetch texts sources
step "release $v"
python3 "$R/release/build-release.py" --version "$v" --out "$B/dist" \
    --launcher "$B/wowbg3-launcher/wowbg3-launcher.so" --plugin "$B/wowbg3-plugin/wowbg3.so" \
    --server "$WOWBG3_SERVER_BUILD/wowbg3-server" --benilla "$B/benilla-target-sniper-player/release/benilla" \
    --fight-bridge "$B/link-target-sniper/release/wow-bg3-link" \
    --sqlpack "$B/sqlpack" --python "$B/release/python/py" --fastlz "$B/release/libfastlz.so" --sources "$B/licences/sources" \
    --dbpack "$B/dbpack"
