#!/usr/bin/env bash
# build-windows.sh: the portable WoW server for Windows, as build-portable.sh makes it for Linux: mangosd and realmd
# (pinned vmangos core plus patches/vmangos, checked against its SHA256SUMS) and the data extractors, cross-built
# with clang-cl (release/win/clang-cl.cmake: the LLVM release on PATH, Microsoft's runtime and SDK in
# $WOWBG3_WINSDK), linked against the pinned MariaDB for Windows' own client library; then packed with that
# MariaDB's server, client and install programs. Runs on Linux or macOS.
#   VMANGOS_SRC          a checkout of the pinned core (server/sql.lock CORE_SQL_COMMIT), clean: the patches go on here
#   MARIADB_WIN_ZIP      where the pinned MariaDB zip is kept (fetched when missing)
#   WOWBG3_SERVER_BUILD  the build folder (must not exist); output $WOWBG3_SERVER_BUILD/server
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
repo="$(cd "$here/.." && pwd)"
source "$here/pins.sh"
: "${VMANGOS_SRC:?}" "${MARIADB_WIN_ZIP:?}" "${WOWBG3_SERVER_BUILD:?}" "${WOWBG3_WINSDK:?}"
stage="$WOWBG3_SERVER_BUILD"
[[ ! -e "$stage" ]] || { echo "Refusing: $stage exists (move it aside first)" >&2; exit 1; }
sha() { if command -v sha256sum >/dev/null; then sha256sum "$@"; else shasum -a 256 "$@"; fi; }
[[ "$(git -C "$VMANGOS_SRC" rev-parse HEAD)" == "$CORE_SQL_COMMIT" ]] || { echo "VMANGOS_SRC is not at $CORE_SQL_COMMIT" >&2; exit 1; }
[[ -z "$(git -C "$VMANGOS_SRC" status --porcelain)" ]] || { echo "VMANGOS_SRC has changes: the patches go on a clean checkout" >&2; exit 1; }
if [[ ! -f "$MARIADB_WIN_ZIP" ]]; then
    mkdir -p "$(dirname "$MARIADB_WIN_ZIP")"
    curl -sSfL -o "$MARIADB_WIN_ZIP.part" "$MARIADB_WIN_URL" && mv "$MARIADB_WIN_ZIP.part" "$MARIADB_WIN_ZIP"
fi
echo "$MARIADB_WIN_SHA256  $MARIADB_WIN_ZIP" | sha -c - >/dev/null
(cd "$repo/patches/vmangos" && sha -c --quiet SHA256SUMS)
mkdir -p "$stage"/{src,build,mdb,server}

# The core with our patches, in its own copy (the checkout stays clean).
git -C "$VMANGOS_SRC" archive --format=tar HEAD | tar x -C "$stage/src"
awk '{print $2}' "$repo/patches/vmangos/SHA256SUMS" | while read -r p; do
    (cd "$stage/src" && git apply "$repo/patches/vmangos/$p")
done
unzip -q "$MARIADB_WIN_ZIP" -d "$stage/mdb"
mdb="$(echo "$stage"/mdb/mariadb-*-winx64)"

gen=(-G "Unix Makefiles"); command -v ninja >/dev/null && gen=(-G Ninja)
cmake "${gen[@]}" -S "$stage/src" -B "$stage/build" -DCMAKE_TOOLCHAIN_FILE="$repo/release/win/clang-cl.cmake" \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$stage/install" -DBUILD_FOR_HOST_CPU=0 -DBUILD_EXTRACTORS=1 \
    -DENABLE_MAILSENDER=0 -DENABLE_CPPTRACE=0 -DSUPPORTED_CLIENT_BUILD=5875 \
    -DMYSQL_INCLUDE_DIR="$mdb/include/mysql" -DMYSQL_LIBRARY="$mdb/lib/libmariadb.lib" > "$stage/configure.log" 2>&1
nice -n 10 cmake --build "$stage/build" -j "${WOWBG3_JOBS:-4}" > "$stage/build.log" 2>&1 || { tail -30 "$stage/build.log"; exit 1; }
cmake --install "$stage/build" > "$stage/install.log" 2>&1

# Packed as the Linux server is: bin/ (mangosd, realmd, the extractors), etc/, mariadb/, the control program.
dest="$stage/server"; o="$stage/install"
mkdir -p "$dest"/{bin/Extractors,etc,mariadb/bin,mariadb/share}
cp "$o/mangosd.exe" "$o/realmd.exe" "$dest/bin/"
for t in MapExtractor VMapExtractor VMapAssembler MoveMapGenerator; do
    f="$(find "$o" -iname "$t.exe" -type f | head -1)"; [ -n "$f" ] || { echo "no $t.exe" >&2; exit 1; }
    cp "$f" "$dest/bin/Extractors/"
done
for f in config.json offmesh.txt; do
    g="$(find "$o" -name "$f" -type f | head -1)"; [ -n "$g" ] && cp "$g" "$dest/bin/Extractors/"
done
cp "$o"/mangosd.conf.dist "$o"/realmd.conf.dist "$dest/etc/"
# The DLLs the programs load, beside them: MariaDB's client library, the OpenSSL vmangos links, Microsoft's runtime.
# (mangosd and realmd import LIBEAY32.dll and libmariadb.dll; the bundled libmySQL.dll is not used.) Windows looks
# for a program's DLLs beside it first, so the extractors in bin/Extractors get their own copies.
for d in "$dest/bin" "$dest/bin/Extractors"; do
    cp "$mdb/lib/libmariadb.dll" "$stage/src/dep/windows/lib/x64_release/libeay32.dll" "$d/"
    cp "$mdb"/bin/{msvcp140,vcruntime140,vcruntime140_1}.dll "$d/"
done
# MariaDB: the server (mariadbd.exe is a stub over server.dll), the client, the install program and the data files.
# mysqld.exe too: the install program starts the server by that old name (bin\mysqld.exe; without it the first start
# failed, "mysqld.exe is not recognized ... database creation failed", Windows slot 2026-11-25).
cp "$mdb"/bin/{mariadbd,mysqld,mariadb,mariadb-install-db,my_print_defaults,mariadb-dump}.exe "$mdb"/bin/server.dll "$dest/mariadb/bin/"
cp "$mdb"/bin/*.dll "$dest/mariadb/bin/"
cp -R "$mdb/share/." "$dest/mariadb/share/"
cp "$repo/server/wowbg3_server.py" "$repo/server/fetch-sql.py" "$repo/server/sql.lock" "$repo/server/dbpack.py" "$dest/"
(cd "$dest" && find . -type f | sort > "$stage/files.txt")
du -sh "$dest"
