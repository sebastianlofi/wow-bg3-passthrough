# WOW-BG3 Passthrough

WOW-BG3 0.1.0: https://github.com/sebastianlofi/wow-bg3-passthrough

Play vanilla World of Warcraft (1.12.1) as the world of a new Baldur's Gate 3 game.
Your BG3 characters walk WoW's world; fights against WoW's mobs are BG3 fights;
BG3 saves keep the WoW side too.

This is the macOS build: a test build, behind the Linux one (see "What the Mac build does not do yet").
Apple Silicon only, BG3 from Steam, tested on one Mac so far.

**Photosensitivity and epilepsy warning.** This is a work-in-progress mod. When the passthrough
between WoW and BG3 glitches, the screen can flash suddenly, including bright white flashes. If
you or anyone watching has photosensitive epilepsy or is sensitive to flashing lights, be careful
playing it. Stop right away if you feel unwell.

## What you need

- A Mac with Apple Silicon, macOS 13 or newer.
- Baldur's Gate 3 for macOS from Steam, version 4.1.1.7631656 (Patch 8). On another version the mod
  switches the parts it cannot check off instead of guessing.
- Your own World of Warcraft 1.12.1 client (build 5875, English).
  WOW-BG3 contains no Blizzard files. It reads your client's `Data/` folder
  to build what the local WoW server needs, on your machine.
- About 10 GB free disk space for the generated server data.
- No internet connection: nothing is downloaded, at the first start or later.

Everything else is in this download: the Script Extender (bg3le, with WOW-BG3's patches and its macOS
port), the local WoW server, the WoW engine (benilla), Python and the tools. Nothing is installed
system-wide, and nothing is written into the game's own files.

Strongly recommended, not included: a level mod, because BG3 stops at level 12 without one. From Nexus
Mods: UnlockLevelCurve or Expansion Level 13-20, then 5e Spells with its spell list patch, and Advanced
Tabletop Spells for more level 7 to 9 spells. Only UnlockLevelCurve has been tried with WOW-BG3, to level 14. 5e Spells needs Script
Extender, and whether it works on the Script Extender in this download is unknown.

## Install

1. Open BG3's Mods folder (Finder, Go, Go to Folder):
   `~/Documents/Larian Studios/Baldur's Gate 3/Mods`
2. Copy `WOW-BG3.pak` and the `WOW-BG3` folder from this download into it.
   They sit side by side: `Mods/WOW-BG3.pak` and `Mods/WOW-BG3/`.
3. Copy your WoW 1.12.1 client files into `Mods/WOW-BG3/WoW/`,
   so that `Mods/WOW-BG3/WoW/Data/` exists.
4. Quit Steam (Steam menu, Quit Steam). Then, in Terminal, once:

   ```
   bash ~/Documents/"Larian Studios/Baldur's Gate 3/Mods/WOW-BG3/bg3le/install.sh"
   ```

   What it does:
   - takes macOS's "downloaded from the internet" mark off the `WOW-BG3` folder and `WOW-BG3.pak`.
     The programs in this download are not signed by an Apple developer account, and macOS
     refuses to run them while they carry that mark;
   - copies the Script Extender (`libbg3le.dylib`) and a small launch script into
     `~/Library/Application Support/WOW-BG3`;
   - puts that script in front of `%command%` in BG3's Steam launch options, for every Steam
     user on this Mac. Steam rewrites that setting when it quits, which is why Steam must be
     closed; the installer stops and says so if it is not.

   The game itself is not touched: the script loads the extender into the unmodified game when
   Steam starts it. Undo: the same command with `--uninstall`.

   If you would rather set the launch option yourself, run it with `--files-only` and put this in
   Steam, Baldur's Gate 3, Properties, Launch Options:
   `"$HOME/Library/Application Support/WOW-BG3/wowbg3-steam-launch.sh" %command%`

## Play

1. Start BG3 from Steam.
2. Mod Manager: enable WoW-BG3 Passthrough.
   The local WoW server starts in the background now; nothing is online.
   The very first time it builds its data from your WoW files (a few minutes);
   a New Game started meanwhile keeps its loading screen up until it is done.
3. New Game. Make or pick a character and start.
   The loading screen stays up until the WoW side is ready, then you are in
   the WoW start zone of your character's race:

| BG3 race | Origin characters | WoW race | Faction | Start zone |
|---|---|---|---|---|
| Human | Gale, Wyll | Human | Alliance | Northshire (Elwynn Forest) |
| Half-Elf | Shadowheart | Human | Alliance | Northshire (Elwynn Forest) |
| Halfling | | Human | Alliance | Northshire (Elwynn Forest) |
| Elf | Astarion | Night Elf | Alliance | Shadowglen (Teldrassil) |
| Dwarf | | Dwarf | Alliance | Coldridge Valley (Dun Morogh) |
| Gnome | | Gnome | Alliance | Coldridge Valley (Dun Morogh) |
| Half-Orc | | Orc | Horde | Valley of Trials (Durotar) |
| Githyanki | Lae'zel | Troll | Horde | Valley of Trials (Durotar) |
| Tiefling | Karlach | Undead | Horde | Deathknell (Tirisfal Glades) |
| Drow | | Undead | Horde | Deathknell (Tirisfal Glades) |
| Dragonborn | | Tauren | Horde | Camp Narache (Mulgore) |

The Dark Urge goes by the race you pick for them.

On the first start the WoW server's maps and the first movement maps are built
from your WoW files, and its world database is unpacked ready made from this
download (`WOW-BG3/server/dbpack/`, a few seconds), while BG3's loading screen
waits. No internet is needed. The first time, BG3 stays on its loading screen
for about two minutes before the main menu: it waits for the mobs' abilities,
made from that database. Later starts and loads take under a minute.

About the world database: the WoW server needs one (every NPC, quest, item, vendor and spawn), and your WoW
client doesn't contain it. The release carries the one the vmangos project publishes (the WoW server this mod
uses), at a pinned version, with its licence (GPL-2.0) and a note of where it comes from. It is the vmangos
project's own work, not a copy of Blizzard's files. It comes ready made in `server/dbpack/` (MariaDB's data folder
after the import; the first start checks it against its checksum and unpacks it) and as its SQL in
`server/sqlpack/` (the source of the ready-made folder, checked against `server/sql.lock`). Nothing is downloaded,
and nothing is sent anywhere.

To change which abilities a mob gets, see "Changing mob abilities" in the
project's README: a file of yours in ~/Library/Application Support/WOW-BG3/abilities-rules.json.

World mode only happens in games started with WOW-BG3 enabled.
Saves you made before installing it stay normal BG3; loading one with WOW-BG3
enabled says so in a message box (OK to close, the game goes on as plain BG3).

Saving and loading work as in BG3. Loading an older save also takes the WoW
character back to where it was in that save.

## Levels

WoW levels run to 60, the end goal. The level BG3 shows beside a character is that character's own BG3
level, not your WoW level. WoW levels 2, 3 and 4 each open a party place; from WoW level 5 each level earns
one BG3 level-up for one party member, and every 5th earns two. BG3's XP bar shows how far you are into your
WoW level, and `/wowbg3 pool` lists your party slots and the level-ups waiting.

Your characters do not all level together: one WoW level is one level-up for one character of your choice,
not a level for the whole party. Going from BG3 level 3 to 4 across a party of four takes four level-ups.

| WoW level | Level-ups earned | A party of four at BG3 level |
|---|---|---|
| 5 | 2 | 1 to 2 |
| 10 | 8 | 3 |
| 20 | 20 | 6 |
| 30 | 32 | 9 |
| 40 | 44 | 12 |
| 50 | 56 | 15 |
| 57 | 64 | 17 |
| 60 | 68 | 18 |

BG3 stops at level 12 without a level mod (see "What you need"), which a party of four reaches around WoW 40;
later level-ups wait in the pool. The goal is to unlock the levels past 12 for all four, to match WoW up to 60,
and to add new spells for those new levels. That is still to come.

## What the Mac build does not do yet

The Linux build is the reference; this one runs the same code with the Mac's own drawing (Metal) underneath.
Working: New Game into world mode, WoW's world drawn under BG3's characters with BG3's depth, shadows and
light on it, WoW's ambient light on the characters, the picture's colours matched to WoW's; WoW's mobs and
NPCs with their BG3 stand-ins hidden, and fights as BG3 turn-based fights (tried: one fight, won).
Not yet on the Mac:

- BG3's characters as WoW sees them (the hero's copy inside WoW, and the frame-exact lock of the two
  pictures that depends on it). Fast camera moves can show WoW's picture a frame behind.
- BG3's own bloom cut, overlays, surfaces and shade discs over WoW's ground.
- A BG3 stand-in that wears a mesh the hero wears too (a human NPC beside a human hero) can show parts of
  its BG3 body over WoW's figure.
- WoW's quest cursors in BG3, WoW's textures on BG3's grid and sight checks, BG3 achievements.
- Sometimes the character is drawn black after a load (seen early, not since; if it happens, send
  bg3le's newest log, which names the cause it measured).

## Where things are

`~/Library/Application Support/WOW-BG3/` holds everything outside the Mods folder:

- Server data, database, save snapshots: in it and in `server/`
- Logs of the WoW side: `logs/` (`logs/coord.log` says what the WoW side is doing)
- What the plugin is doing: `run/launcher.json`
- The Script Extender and its launch script: `bg3le/`, `wowbg3-steam-launch.sh`, `launch.log`
- bg3le's own logs: `~/Library/Application Support/bg3le/logs/`
- Settings: `Mods/WOW-BG3/settings.conf` (WoW's sound, view distance, the test
  commands of `/wowbg3` in WoW's chat). Read when BG3 starts.
  This beta ships `debug_commands = 1`, so every `/wowbg3` command typed in
  WoW's chat works, the test ones included: `refill`, `tp`, `where`, `find`,
  `faction`, `time`, `level`, `xprate`, `learn` and `unlearn`. Set it to 0 to leave only `help`, the party
  commands (`list`, `add`, `remove`, `pool`, `respec`), `waypoint` and `chat`.

## Remove

Disable WOW-BG3 in the Mod Manager. Quit Steam and run the install command with `--uninstall`
(the launch option goes, the extender is removed). Then delete `Mods/WOW-BG3.pak` and
`Mods/WOW-BG3/`. To drop the WoW server data and snapshots too, delete
`~/Library/Application Support/WOW-BG3/`. World-mode saves need the mod to load properly.

## When something goes wrong

- macOS says a program "cannot be opened" or "is damaged": the download mark is still on it. Run
  the install command again (it takes the mark off the whole `WOW-BG3` folder).
- The loading screen waits at most two minutes for the WoW side. If it gives
  up, look at `~/Library/Application Support/WOW-BG3/logs/` and bg3le's newest log.
- Report a bug with those logs and `launcher.json` from the `run` folder.
- The WoW side runs with the Python that comes in `WOW-BG3/python/`. Nothing else to install.
- BG3 starts without the mod doing anything: check that Steam's launch option is still there
  (Steam, Baldur's Gate 3, Properties). `launch.log` gets a line at every start that went through it.

## Licences

WOW-BG3's own code: see `LICENSE` in the WOW-BG3 repository. The programs WOW-BG3
bundles keep their own licences: the WoW server (vmangos, GPL-2.0) and its world
database (vmangos', GPL-2.0, `server/sqlpack/`), its database program (MariaDB, GPL-2.0), OpenSSL (Apache-2.0), the WoW client engine (benilla, MIT or Apache-2.0),
bg3le (MIT; its Script Extender part is MIT with the Commons Clause, so it may not be sold),
Python with its packages, and the libraries they use. `THIRD-PARTY-NOTICES.md` says
which is which; the full texts are in `WOW-BG3/LICENSES/`. This Mac test build's notices are the
Linux release's: where the Mac build differs (MariaDB and the server built from source on a Mac,
OpenSSL 3 and 4 instead of 1.1, no GCC libraries) the notices are still to be redone before it is
published.
World of Warcraft and Baldur's Gate 3 belong to their owners; this mod is not made
or endorsed by Blizzard or Larian.
