#!/bin/bash
# pack-server.sh SRC DEST: the portable server folder for macOS, the Mac twin of server/pack-portable.sh.
#   SRC   a Mac build of the server as its build leaves it: bin/ (mangosd, realmd, Extractors/), etc/*.conf.dist,
#         mariadb/ (bin, scripts, share, lib)
#   DEST  the folder a release ships as WOW-BG3/server (must not exist)
# Only what a server needs is copied (no game data; vmangos' database is the release's own pack, which
# build-release.py puts in server/sqlpack and fetch-sql.py unpacks at the first start). The programs of such a build name their libraries by the paths of the Mac they were
# built on (the build's own prefix, a package manager's OpenSSL). Here every library that is not macOS's own is copied
# into DEST/lib and every program is told to look there, relative to itself, so the folder runs from anywhere:
#   install names  -> @rpath/<file>;  run paths -> the pack's lib/ relative to the program;  ad-hoc signed again
#   (a changed arm64 program must be signed to run).
# The last step fails the pack if any program still names a library outside the pack and macOS.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
src="${1:?SRC}"; dest="${2:?DEST}"
[[ -x "$src/bin/mangosd" && -x "$src/mariadb/bin/mariadbd" ]] || { echo "no server build in $src" >&2; exit 1; }
[[ ! -e "$dest" ]] || { echo "Refusing: $dest exists" >&2; exit 1; }
mkdir -p "$dest"/{bin/Extractors,lib,etc,mariadb/bin,mariadb/scripts,mariadb/lib}
cp -L "$src/bin/mangosd" "$src/bin/realmd" "$dest/bin/"
for t in MapExtractor VMapExtractor VMapAssembler MoveMapGenerator; do cp -L "$src/bin/Extractors/$t" "$dest/bin/Extractors/"; done
for f in config.json offmesh.txt mmap_extract.py; do [[ -f "$src/bin/Extractors/$f" ]] && cp -L "$src/bin/Extractors/$f" "$dest/bin/Extractors/"; done
cp -L "$src"/etc/mangosd.conf.dist "$src"/etc/realmd.conf.dist "$dest/etc/"
# vmangos writes its install folder into the .dist files' comments (an example path): the build Mac's folder out.
prefix="$(cd -P "$src/bin/.." && pwd -P)"
for f in "$dest"/etc/*.conf.dist; do
    PREFIX="$prefix" /usr/bin/perl -pi -e 's/\Q$ENV{PREFIX}\E/<server>/g' "$f"
done
# MariaDB: the server, the client, the install script and their data files.
for t in mariadbd mariadb my_print_defaults mariadb-dump resolveip; do cp -L "$src/mariadb/bin/$t" "$dest/mariadb/bin/"; done
cp -L "$src/mariadb/scripts/mariadb-install-db" "$dest/mariadb/scripts/"
rsync -a --exclude='man' --exclude='doc' "$src/mariadb/share" "$dest/mariadb/"
for f in COPYING THIRDPARTY README.md; do [[ -f "$src/mariadb/$f" ]] && cp -L "$src/mariadb/$f" "$dest/mariadb/"; done
cp "$ROOT/server/wowbg3-server.sh" "$ROOT/server/fetch-sql.py" "$ROOT/server/sql.lock" "$dest/"

is_macho() { /usr/bin/file -b "$1" | grep -q '^Mach-O'; }
own() { [[ "$1" == /usr/lib/* || "$1" == /System/* ]]; }   # macOS's own
rpaths() { /usr/bin/otool -l "$1" | awk '/LC_RPATH/{f=1} f && / path /{sub(/^ *path /,""); sub(/ \(offset [0-9]+\)$/,""); print; f=0}'; }   # one a line, spaces kept
deps() { /usr/bin/otool -L "$1" | tail -n +2 | awk '{print $1}'; }
# Where a library named by a program is on this Mac: its path, or for @rpath/x the build's own copy.
find_lib() {
    local name="$1" from="$2" base; base="$(basename "$name")"
    if [[ "$name" == @rpath/* ]]; then
        local r
        [[ -f "$src/mariadb/lib/$base" ]] && { echo "$src/mariadb/lib/$base"; return; }
        while IFS= read -r r; do
            [[ -f "$r/$base" ]] && { echo "$r/$base"; return; }
        done < <(rpaths "$from")
        return 1
    fi
    [[ -f "$name" ]] && echo "$name"
}
# Every library the copied programs need, and the ones those need, into lib/.
todo=()
while IFS= read -r f; do is_macho "$f" && todo+=("$f"); done < <(find "$dest" -type f)
i=0
while (( i < ${#todo[@]} )); do
    f="${todo[$i]}"; i=$((i + 1))
    while IFS= read -r d; do
        own "$d" && continue
        base="$(basename "$d")"
        [[ "$(basename "$f")" == "$base" ]] && continue   # a library's own id
        if [[ ! -f "$dest/lib/$base" ]]; then
            from="$(find_lib "$d" "$f")" || { echo "$f needs $d, which is not on this Mac" >&2; exit 1; }
            cp -L "$from" "$dest/lib/$base"; chmod 644 "$dest/lib/$base"
            todo+=("$dest/lib/$base")
        fi
    done < <(deps "$f")
done
# Names and run paths.
for f in "${todo[@]}"; do
    chmod u+w "$f"
    args=()
    while IFS= read -r d; do
        own "$d" && continue
        [[ "$d" == "@rpath/$(basename "$d")" ]] || args+=(-change "$d" "@rpath/$(basename "$d")")
    done < <(deps "$f")
    while IFS= read -r r; do [[ -n "$r" ]] && args+=(-delete_rpath "$r"); done < <(rpaths "$f" | sort -u)
    case "$f" in
        "$dest"/lib/*) args+=(-id "@rpath/$(basename "$f")" -add_rpath "@loader_path");;
        "$dest"/bin/Extractors/*|"$dest"/mariadb/bin/*) args+=(-add_rpath "@loader_path/../../lib");;
        *) args+=(-add_rpath "@loader_path/../lib");;
    esac
    /usr/bin/install_name_tool "${args[@]}" "$f" 2> >(grep -v 'invalidate the code signature' >&2)
    /usr/bin/codesign --force --sign - "$f" 2> >(grep -v 'replacing existing signature' >&2)
done
chmod 755 "$dest/wowbg3-server.sh" "$dest/fetch-sql.py" "$dest"/bin/mangosd "$dest"/bin/realmd "$dest"/bin/Extractors/* "$dest"/mariadb/bin/* "$dest"/mariadb/scripts/*
# The proof: nothing names a library outside the pack and macOS, and the two servers start far enough to say who they are.
bad=0
for f in "${todo[@]}"; do
    while IFS= read -r d; do
        own "$d" || [[ "$d" == @rpath/* ]] || { echo "STILL OUTSIDE: $f -> $d" >&2; bad=1; }
    done < <(deps "$f")
    if rpaths "$f" | grep -v '^@loader_path' | sed "s|^|ABSOLUTE RUN PATH in $f: |" >&2; then bad=1; fi
done
[[ $bad == 0 ]] || exit 1
"$dest/mariadb/bin/mariadbd" --version
"$dest/bin/mangosd" --version 2>&1 | head -1 || true
du -sh "$dest"; du -sh "$dest"/* | sort -h | tail -6
