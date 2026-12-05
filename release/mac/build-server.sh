#!/bin/bash
# build-server.sh: the WoW server's programs for macOS (arm64), built on the Mac itself: MariaDB from its pinned,
# checksummed source (MariaDB publishes no macOS binaries) and vmangos at the pinned commit with patches/vmangos,
# the same commit and patches as the Linux build (server/build-portable.sh). Then release/mac/pack-server.sh makes
# the folder a release ships.
#
# Everything is built under $WOWBG3_BUILD/mac-server, nothing is installed anywhere:
#   src/mariadb-11.4.8, build-mariadb, prefix/mariadb     (about 15 minutes)
#   src/vmangos, build-vmangos, prefix/vmangos            (about 10 minutes)
#   server/   bin, etc and mariadb as links to the two prefixes: pack-server.sh's SRC
# Needs: the Xcode command line tools, cmake, and an OpenSSL to build against (headers and libraries; macOS has
# none of its own): OPENSSL_ROOT, a folder holding include/openssl and lib/libssl.dylib. This script installs
# none. pack-server.sh copies the OpenSSL libraries the built programs name into the pack.
# A step whose result exists is skipped.
set -euo pipefail
source "$(dirname "$0")/../build-env.sh"
MARIADB_VERSION=11.4.8
MARIADB_SRC_URL="https://archive.mariadb.org/mariadb-$MARIADB_VERSION/source/mariadb-$MARIADB_VERSION.tar.gz"
MARIADB_SRC_SHA256=52fa4dca2c5f80afc1667d523a27c06176d98532298a6b0c31ed73505f49e15c
: "${OPENSSL_ROOT:?set OPENSSL_ROOT to an OpenSSL (include/openssl, lib/libssl.dylib)}"
[[ -f "$OPENSSL_ROOT/include/openssl/ssl.h" ]] || { echo "no OpenSSL headers in $OPENSSL_ROOT" >&2; exit 1; }
B="$WOWBG3_BUILD/mac-server"
jobs="${WOWBG3_JOBS:-$(sysctl -n hw.ncpu)}"
mkdir -p "$B/src" "$B/prefix" "$WOWBG3_BUILD/dl"

if [[ ! -x "$B/prefix/mariadb/bin/mariadbd" ]]; then
    tar="$WOWBG3_BUILD/dl/mariadb-$MARIADB_VERSION.tar.gz"
    [[ -f "$tar" ]] || { curl -sSfL -o "$tar.part" "$MARIADB_SRC_URL" && mv "$tar.part" "$tar"; }
    echo "$MARIADB_SRC_SHA256  $tar" | shasum -a 256 -c -
    [[ -d "$B/src/mariadb-$MARIADB_VERSION" ]] || tar -xzf "$tar" -C "$B/src"
    # The storage engines and plugins a WoW server never uses are left out; InnoDB, Aria and MyISAM stay.
    cmake -S "$B/src/mariadb-$MARIADB_VERSION" -B "$B/build-mariadb" -DCMAKE_BUILD_TYPE=RelWithDebInfo \
        -DCMAKE_INSTALL_PREFIX="$B/prefix/mariadb" -DWITH_SSL="$OPENSSL_ROOT" -DWITH_PCRE=bundled -DWITH_UNIT_TESTS=OFF \
        -DPLUGIN_ROCKSDB=NO -DPLUGIN_MROONGA=NO -DPLUGIN_SPIDER=NO -DPLUGIN_OQGRAPH=NO -DPLUGIN_CONNECT=NO \
        -DPLUGIN_S3=NO -DPLUGIN_COLUMNSTORE=NO -DPLUGIN_TOKUDB=NO -DPLUGIN_PERFSCHEMA=NO -DWITH_EMBEDDED_SERVER=OFF \
        -DWITH_WSREP=OFF -DPLUGIN_AUTH_GSSAPI=NO > "$B/mariadb-cmake.log" 2>&1
    cmake --build "$B/build-mariadb" -j "$jobs" > "$B/mariadb-build.log" 2>&1
    cmake --install "$B/build-mariadb" > "$B/mariadb-install.log" 2>&1
fi

if [[ ! -x "$B/prefix/vmangos/bin/mangosd" ]]; then
    clone_pinned "$VMANGOS_URL" "$VMANGOS_COMMIT" "$B/src/vmangos"
    # Our patches in order, each checked against patches/vmangos/SHA256SUMS (the list the Linux build applies).
    (cd "$WOWBG3_REPO/patches/vmangos" && shasum -a 256 -c --quiet SHA256SUMS)
    if [[ -z "$(git -C "$B/src/vmangos" status --porcelain)" ]]; then
        awk '{print $2}' "$WOWBG3_REPO/patches/vmangos/SHA256SUMS" | while read -r name; do
            git -C "$B/src/vmangos" apply "$WOWBG3_REPO/patches/vmangos/$name"; echo "applied: $name"
        done
    fi
    cmake -S "$B/src/vmangos" -B "$B/build-vmangos" -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$B/prefix/vmangos" \
        -DBUILD_FOR_HOST_CPU=0 -DBUILD_EXTRACTORS=1 -DENABLE_MAILSENDER=0 -DENABLE_CPPTRACE=0 \
        -DSUPPORTED_CLIENT_BUILD=5875 -DDEBUG_SYMBOLS=0 -DMYSQL_INCLUDE_DIR="$B/prefix/mariadb/include/mysql" \
        -DMYSQL_LIBRARY="$B/prefix/mariadb/lib/libmariadb.dylib" -DOPENSSL_ROOT_DIR="$OPENSSL_ROOT" > "$B/vmangos-cmake.log" 2>&1
    cmake --build "$B/build-vmangos" -j "$jobs" > "$B/vmangos-build.log" 2>&1
    cmake --install "$B/build-vmangos" > "$B/vmangos-install.log" 2>&1
fi

mkdir -p "$B/server"
for l in bin:../prefix/vmangos/bin etc:../prefix/vmangos/etc mariadb:../prefix/mariadb; do
    [[ -e "$B/server/${l%%:*}" ]] || ln -s "${l#*:}" "$B/server/${l%%:*}"
done
"$B/server/mariadb/bin/mariadbd" --version
ls "$B/server/bin"
