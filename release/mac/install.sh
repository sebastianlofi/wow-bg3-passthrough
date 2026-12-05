#!/bin/bash
# WOW-BG3 on macOS: the one install command (release/mac/README-player.md).
#   bash "$HOME/Documents/Larian Studios/Baldur's Gate 3/Mods/WOW-BG3/bg3le/install.sh" [--uninstall | --dry-run | --files-only]
# A downloaded and unpacked WOW-BG3 folder carries macOS's quarantine mark on every file, and macOS refuses to run
# a marked program or load a marked library: the server, the WoW engine, the python and the plugins would all be
# stopped. This takes the mark off what came in the WOW-BG3 folder and its pak (nothing else), then runs install.py with the
# python that came in the folder (a Mac has no python3 of its own without Apple's developer tools).
here="$(cd "$(dirname "$0")" && pwd)"
folder="$(dirname "$here")"
case "${1:-}" in --uninstall|--dry-run) ;; *)
    # Not data/ (what the mod made itself: the server's maps and the caches, many thousands of files) and not WoW/
    # (the player's own game files, which may be a link to a folder elsewhere): neither came in the download, and
    # walking them took over ten minutes on an install that had been played.
    /usr/bin/xattr -d com.apple.quarantine "$folder" 2>/dev/null
    for entry in "$folder"/*; do
        case "$(basename "$entry")" in data|WoW) continue;; esac
        /usr/bin/xattr -dr com.apple.quarantine "$entry" 2>/dev/null
    done
    [[ -f "$(dirname "$folder")/WOW-BG3.pak" ]] && /usr/bin/xattr -d com.apple.quarantine "$(dirname "$folder")/WOW-BG3.pak" 2>/dev/null
;; esac
py="$folder/python/bin/python3"
[[ -x "$py" ]] || py="$(command -v python3)" || { echo "install: no python in $folder/python (a broken WOW-BG3 download?)" >&2; exit 1; }
exec "$py" "$here/install.py" "$@"
