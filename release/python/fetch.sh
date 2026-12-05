#!/usr/bin/env bash
# A portable CPython for the release's tools (python-build-standalone, pinned, sha256 checked) with
# numpy, Pillow, lz4, zstandard (Tav's textures, the quest cursors, the item icons).
# Output: $WOWBG3_BUILD/release/python/python. Then pack.sh. An older copy is kept in $WOWBG3_BUILD/old/.
set -euo pipefail
source "$(dirname "$0")/../build-env.sh"
d="$WOWBG3_BUILD/release/python"; mkdir -p "$d"; cd "$d"
# The build for the system this runs on: the release's tools run on the player's machine, which is the build's kind.
case "$(uname -s)-$(uname -m)" in
    Linux-x86_64) TARGET=x86_64-unknown-linux-gnu; SHA256=f937814031eab4698ca6d07ec606ede1825768f3f3e99af76d9db3900bee03c5;;
    Darwin-arm64) TARGET=aarch64-apple-darwin; SHA256=316a463172740e71d8dca1f2730784e325f3f720941137b5d674d5801a632213;;
    *) echo "no pinned python for $(uname -s)-$(uname -m)" >&2; exit 1;;
esac
sha256_check() { if command -v sha256sum >/dev/null; then sha256sum -c -; else shasum -a 256 -c -; fi; }
TAG=20261003; NAME="cpython-3.12.15+$TAG-$TARGET-install_only.tar.gz"
URL="https://github.com/astral-sh/python-build-standalone/releases/download/$TAG/${NAME//+/%2B}"
# Each archive's sha256 is kept above: a checksum fetched from the same page as the download proves nothing about it.
[ -f "$NAME" ] || curl -sSfL -o "$NAME" "$URL"
echo "$SHA256  $NAME" | sha256_check
[ -d python ] && { mkdir -p "$WOWBG3_BUILD/old"; mv python "$WOWBG3_BUILD/old/python-$(date +%Y%m%d-%H%M%S)"; }
tar xzf "$NAME"
./python/bin/python3 -m pip install -q --no-cache-dir numpy==2.5.4 pillow==12.3.0 lz4==4.4.5 zstandard==0.25.0
./python/bin/python3 -c "import numpy, PIL, lz4, zstandard, sys; print(sys.version.split()[0], numpy.__version__, PIL.__version__)"
du -sh python
