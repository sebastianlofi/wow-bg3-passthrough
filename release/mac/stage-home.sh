#!/bin/bash
# stage-home.sh: a WOW-BG3 folder for macOS in the release's layout (release/build-release.py), from this
# tree and the Mac builds, for wowbg3-steam-launch.sh (WOWBG3_HOME):
#   server/              the portable server folder (bin, etc, mariadb, wowbg3-server.sh)
#   benilla/benilla      benilla's player build; benilla/AddOns/WowBg3Layout (wow-addon/)
#   tools/wowbg3-coord.py, tools/link/tools/*.py (+ relenv.py), tools/server/tools/world-console.py,
#   tools/bin/wow-bg3-link (the fight bridge)
#   settings.conf, launcher.conf (release/launcher.conf.in, as the Linux release), python/ (optional)
#   fxbg-table.bin (the render plugin's colour table),
#   wowbg3-launcher.dylib (plugins/launcher, build.sh macos), wowbg3.dylib (plugins/build.sh macos),
#   wowbg3_render.dylib (plugins/render, build.sh macos; with --render) and
#   WOW-BG3.pak, whose Config.json lists them as the Linux release does, by their .so names: bg3le loads
#   the file of that name that ends as the system's libraries do (build-release.py's pak_files). The folder
#   is the release's Mods/WOW-BG3/, the pak goes beside it.
#
#   stage-home.sh OUT --server DIR --benilla BIN --bridge BIN --launcher DYLIB --plugin DYLIB [--render DYLIB]
#                 [--python DIR] [--link]
# --link makes symbolic links to the builds instead of copies (a development folder that follows the builds);
# the Python tools are always copied (stage again after changing them).
# OUT must not exist yet, or be a folder this script made (it holds .wowbg3-stage), which is moved aside
# to OUT.old-DATE first (never deleted).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
out="" server="" benilla="" bridge="" python="" launcher="" plugin="" render="" link=0
while [[ $# -gt 0 ]]; do
    case "$1" in
        --server) server="$2"; shift 2;;
        --benilla) benilla="$2"; shift 2;;
        --bridge) bridge="$2"; shift 2;;
        --python) python="$2"; shift 2;;
        --launcher) launcher="$2"; shift 2;;
        --plugin) plugin="$2"; shift 2;;
        --render) render="$2"; shift 2;;
        --link) link=1; shift;;
        -*) echo "unknown option $1" >&2; exit 2;;
        *) out="$1"; shift;;
    esac
done
[[ -n "$out" && -f "$server/wowbg3-server.sh" && -x "$benilla" && -x "$bridge" && -f "$launcher" && -f "$plugin" ]] || {
    sed -n '2,19p' "$0" >&2; exit 2; }
[[ -z "$render" || -f "$render" ]] || { echo "no render plugin at $render" >&2; exit 2; }
abs() { (cd "$(dirname "$1")" && echo "$PWD/$(basename "$1")"); }
server="$(abs "$server")" benilla="$(abs "$benilla")" bridge="$(abs "$bridge")"
[[ -n "$python" ]] && python="$(abs "$python")"
if [[ -e "$out" ]]; then
    [[ -f "$out/.wowbg3-stage" ]] || { echo "$out exists and is not a staged folder" >&2; exit 1; }
    mv "$out" "$out.old-$(date +%Y%m%d-%H%M%S)"
fi
put() {  # put SRC DST: a copy, or with --link a symbolic link
    mkdir -p "$(dirname "$2")"
    if [[ $link == 1 ]]; then ln -s "$1" "$2"; else cp -R "$1" "$2"; fi
}
copy() {  # always a copy: relenv.py and the coordinator find their folders from their own resolved path
    mkdir -p "$(dirname "$2")"; cp -R "$1" "$2"
}
mkdir -p "$out"
put "$server" "$out/server"
put "$benilla" "$out/benilla/benilla"
copy "$ROOT/wow-addon/WowBg3Layout" "$out/benilla/AddOns/WowBg3Layout"  # a copy: the coordinator appends to its Settings.lua
copy "$ROOT/tools/wowbg3-coord.py" "$out/tools/wowbg3-coord.py"
copy "$ROOT/tools/relenv.py" "$out/tools/link/tools/relenv.py"
copy "$ROOT/tools/world-console.py" "$out/tools/server/tools/world-console.py"
# The tools build-release.py ships (TOOLS + TOOLS_LATER), read from it so the two lists stay one.
for f in $(python3 -c "import ast,sys; t=ast.parse(open(sys.argv[1]).read())
print(' '.join(e.value for n in t.body if isinstance(n, ast.Assign) and n.targets[0].id in ('TOOLS','TOOLS_LATER') for e in n.value.elts))" \
        "$ROOT/release/build-release.py"); do
    [[ -f "$ROOT/tools/$f" ]] && copy "$ROOT/tools/$f" "$out/tools/link/tools/$f"
done
put "$bridge" "$out/tools/bin/wow-bg3-link"
cp "$ROOT/release/settings.conf" "$out/settings.conf"   # the player's own settings: always a copy
cp "$ROOT/release/launcher.conf.in" "$out/launcher.conf"
# The render plugin's colour table, a run-time file of the release (build-release.py ships it the same way).
[[ -f "$ROOT/plugins/capture/fxbg-table.bin" ]] || { echo "plugins/capture/fxbg-table.bin is missing (tools/colour_table.py)" >&2; exit 1; }
cp "$ROOT/plugins/capture/fxbg-table.bin" "$out/fxbg-table.bin"
cp "$launcher" "$out/wowbg3-launcher.dylib"   # copies: bg3le loads them from Mods/WOW-BG3/
cp "$plugin" "$out/wowbg3.dylib"
[[ -n "$render" ]] && cp "$render" "$out/wowbg3_render.dylib"
python3 - "$ROOT/release" "$out/WOW-BG3.pak" "${render:+wowbg3_render.so}" <<'PY'
import importlib.util, sys
spec = importlib.util.spec_from_file_location("build_release", sys.argv[1] + "/build-release.py")
br = importlib.util.module_from_spec(spec); sys.path.insert(0, sys.argv[1]); spec.loader.exec_module(br)
# The render plugin under its Linux name: pak_files lists it as an early plugin by that name.
br.lspk.write(sys.argv[2], br.pak_files(br.RELEASE_VERSION, [br.LAUNCHER, br.PLUGIN] + [n for n in sys.argv[3:] if n]))
PY
[[ -n "$python" ]] && put "$python" "$out/python"
mkdir -p "$out/WoW"
echo "staged $(date '+%F %T') from $ROOT (link=$link)" > "$out/.wowbg3-stage"
echo "staged $out"
