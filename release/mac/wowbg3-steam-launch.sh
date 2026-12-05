#!/bin/bash
# WOW-BG3 on macOS: Steam's launch option for Baldur's Gate 3 is
#   "$HOME/Library/Application Support/WOW-BG3/wowbg3-steam-launch.sh" %command%
# It starts the unmodified, Larian-signed game with the script extender loaded through
# DYLD_INSERT_LIBRARIES (the game is not hardened, so dyld honours it). Nothing is written into the
# game's .app, so its signature stays Larian's. That is all it does: the WoW side (server, coordinator,
# benilla) is started by the launcher plugin inside BG3, the same plugin as on Linux (plugins/launcher).
here="$HOME/Library/Application Support/WOW-BG3"
log="$here/launch.log"
dylib="$here/bg3le/libbg3le.dylib"   # WOW-BG3's build of bg3le for macOS (release/mac/install.py puts it there)
{
    echo "== $(date '+%F %T') launch"
    printf 'arg: %q\n' "$@"
    echo "cwd: $PWD"
    echo "DYLD_INSERT_LIBRARIES(steam): ${DYLD_INSERT_LIBRARIES:-}"
} >> "$log"
# %command% is the .app (or its binary); start the binary itself so the environment reaches it.
cmd=("$@")
if [[ "${cmd[0]}" == *.app ]]; then
    exe="${cmd[0]}/Contents/MacOS/$(/usr/libexec/PlistBuddy -c 'Print CFBundleExecutable' "${cmd[0]}/Contents/Info.plist")"
    cmd=("$exe" "${cmd[@]:1}")
fi
# One-shot extra game arguments for a test run (e.g. -loadSaveGame NAME), one per line; used once.
if [[ -f "$here/next-args" ]]; then
    while IFS= read -r a; do [[ -n "$a" ]] && cmd+=("$a"); done < "$here/next-args"
    mv "$here/next-args" "$here/next-args.used"
fi
# A development setup's environment for the game (KEY=VALUE per line in wowbg3.env, kept): WOWBG3_HOME and
# WOWBG3_DATA point the launcher plugin (plugins/launcher) at a WOW-BG3 folder and data folder of its own.
# A player's install has no such file: the plugin finds its folder beside WOW-BG3.pak in Mods.
extra_env=()
if [[ -f "$here/wowbg3.env" ]]; then
    while IFS= read -r kv; do [[ "$kv" =~ ^WOWBG3_[A-Z_]+= ]] && extra_env+=("$kv"); done < "$here/wowbg3.env"
fi
# One-shot extra environment for a test run (KEY=VALUE per line, e.g. BG3SE_SKIP_VIDEOS=1); used once.
if [[ -f "$here/next-env" ]]; then
    while IFS= read -r kv; do [[ "$kv" == *=* ]] && extra_env+=("$kv"); done < "$here/next-env"
    mv "$here/next-env" "$here/next-env.used"
fi
exe="${cmd[0]}"
inject=""
if [[ -f "$dylib" ]]; then
    inject="${DYLD_INSERT_LIBRARIES:+$DYLD_INSERT_LIBRARIES:}$dylib"
fi
# Steam for macOS is an Intel app, so it starts this script under Rosetta, and a universal game
# started from here would inherit that and run its x86_64 half (slow, and the extender's hooks
# fault there). LaunchServices picks the native half when you press Play; do the same with arch.
# arch is a protected system binary, so macOS drops DYLD_* from its environment: arch -e hands
# the variable to the game itself.
if [[ "$(/usr/sbin/sysctl -n hw.optional.arm64 2>/dev/null)" == 1 ]]; then
    pre=(/usr/bin/arch -arm64)
    [[ -n "$inject" ]] && pre+=(-e "DYLD_INSERT_LIBRARIES=$inject")
    for kv in "${extra_env[@]}"; do pre+=(-e "$kv"); done
    cmd=("${pre[@]}" "${cmd[@]}")
else
    [[ -n "$inject" ]] && export DYLD_INSERT_LIBRARIES="$inject"
    for kv in "${extra_env[@]}"; do export "$kv"; done
fi
printf 'exec: %q\n' "${cmd[@]}" >> "$log"
cd "$(dirname "$exe")" || exit 1
exec "${cmd[@]}"
