#!/usr/bin/env bash
# fetch-python.sh: the release's portable Python for Windows, as release/python/fetch.sh makes it for Linux and macOS:
# python-build-standalone's CPython (same tag and version, pinned, sha256 checked) with numpy, Pillow, lz4 and
# zstandard at the same versions. Made on Linux or macOS: the four packages are Windows wheels fetched by pip (download
# only, nothing installed on this machine) and unpacked into the Windows Python's site-packages, which is all a wheel
# install does for these four. Output: $WOWBG3_BUILD/release/python-win/py (build-release.py --python).
#   WOWBG3_BUILD   where it goes
#   PYTHON         a Python with pip to fetch the wheels (default python3)
set -euo pipefail
: "${WOWBG3_BUILD:?}"; PYTHON="${PYTHON:-python3}"
d="$WOWBG3_BUILD/release/python-win"; mkdir -p "$d"; cd "$d"
sha256_check() { if command -v sha256sum >/dev/null; then sha256sum -c -; else shasum -a 256 -c -; fi; }
TAG=20261003; TARGET=x86_64-pc-windows-msvc; NAME="cpython-3.12.15+$TAG-$TARGET-install_only.tar.gz"
SHA256=4b6f0beebbb695a0f3ea237b8c3eaa5bd424f47a7bc25b2fbe3a43390c770f08
URL="https://github.com/astral-sh/python-build-standalone/releases/download/$TAG/${NAME//+/%2B}"
[ -f "$NAME" ] || curl -sSfL -o "$NAME" "$URL"
echo "$SHA256  $NAME" | sha256_check
[ ! -e py ] || { echo "Refusing: $d/py exists (move it aside first)" >&2; exit 1; }
mkdir -p unpack && tar xzf "$NAME" -C unpack && mv unpack/python py && rmdir unpack
rm -rf wheels && mkdir wheels
"$PYTHON" -m pip download -q --no-cache-dir --only-binary=:all: --platform win_amd64 --python-version 3.12 \
    --implementation cp -d wheels numpy==2.5.4 pillow==12.3.0 lz4==4.4.5 zstandard==0.25.0
for w in wheels/*.whl; do "$PYTHON" -m zipfile -e "$w" py/Lib/site-packages/; done
# What pack.sh leaves out of the Linux copy: tests, idle, tk, the docs, pip and its caches.
for x in Lib/test Lib/idlelib Lib/tkinter Lib/ensurepip Lib/turtledemo Lib/pydoc_data tcl include; do
    [ ! -e "py/$x" ] || mv "py/$x" "$d/left-out-$(basename "$x")"
done
for x in py/Lib/site-packages/pip py/Lib/site-packages/pip-*.dist-info py/Scripts/pip*; do
    [ ! -e "$x" ] || mv "$x" "$d/left-out-$(basename "$x")"
done
ls py/Lib/site-packages | grep -E -i "^(numpy|PIL|lz4|zstandard)$" | tr '\n' ' '; echo
du -sh py
