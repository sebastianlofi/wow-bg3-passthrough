# Installing WOW-BG3 Passthrough

The release zip has its own README with the same steps; this page adds what is behind them.

## What you need

- Linux, x86_64, with the native Linux build of Baldur's Gate 3 from Steam (not the Windows build
  under Proton). Tested on AMD graphics (Mesa RADV 25.0 and 26.2) and on Nvidia (RTX 4070 Ti, driver 595); Intel is untested.
- Your own World of Warcraft 1.12.1 client, build 5875, English. WOW-BG3 never runs `WoW.exe`; it
  reads the client's `Data/` folder to build the local server's data and the textures it needs.
- About 15 GB of free disk space: your WoW client copy (about 5 GB) and up to about 10 GB the mod builds from it.
- No internet connection, at the first start or later: everything is in the release.
- Nothing else: the release brings the Linux Script Extender (bg3le with WOW-BG3's patches), the
  local WoW server (vmangos and MariaDB) with vmangos' world database, the WoW engine (benilla), a
  Python for its tools and the licence texts of all of them.

## Steps

1. Download `WOW-BG3-0.2.0.zip` from the [Releases page](https://github.com/sebastianlofi/wow-bg3-passthrough/releases) and unpack it anywhere.
2. Copy `WOW-BG3.pak` and the `WOW-BG3/` folder into BG3's Mods folder,
   `~/.local/share/Larian Studios/Baldur's Gate 3/Mods/`, side by side.
3. Copy your WoW 1.12.1 client into `Mods/WOW-BG3/WoW/`, so that `Mods/WOW-BG3/WoW/Data/` exists.
4. With Steam closed, install the Script Extender once:

   ```
   python3 ~/.local/share/"Larian Studios/Baldur's Gate 3/Mods/WOW-BG3/bg3le/install.py"
   ```

   It copies bg3le to `~/.local/share/bg3le` and adds its launch wrapper to BG3's Steam launch
   options, as bg3le's own installer does. If you already use bg3le, its library is replaced by
   WOW-BG3's build; other Script Extender mods keep working. `--uninstall` undoes it, `--dry-run`
   shows what it would do. The same holds in reverse: installing or updating stock bg3le later
   (its own installer, or a mod manager that brings it) puts the stock library back over
   WOW-BG3's patched build, and WOW-BG3 stops working until you run this command again.
5. Start BG3 from Steam, enable WoW-BG3 Passthrough in the mod manager, start a New Game and make or pick a
   character. The loading screen stays up until the WoW side is ready; then you stand in the WoW start
   zone of your character's race.

The very first start builds the server's maps from your WoW files, unpacks the server's world database and
builds the first movement map: under twenty seconds, most of it while you are in character creation, and a
few seconds more on the first loading screen. No internet is needed, then or later.

About the world database: the WoW server needs one (every NPC, quest, item, vendor and spawn), and your WoW
client doesn't contain it. The release carries the one the vmangos project publishes (the WoW server this mod
uses), at a pinned version, with its licence (GPL-2.0) and a note of where it comes from. It is the vmangos
project's own work, not a copy of Blizzard's files. It comes ready made in `server/dbpack/` (MariaDB's data
folder after the import; the first start checks it against its checksum and unpacks it) and as its SQL in
`server/sqlpack/` (the source of the ready-made folder, checked against `server/sql.lock`). Nothing is
downloaded, and nothing is sent anywhere.

## What happens on your machine

- When WOW-BG3 is enabled, its launcher plugin starts two programs next to BG3, inside Steam's
  runtime container: the local WoW server (`server/wowbg3-server.sh run`) and the coordinator
  (`tools/wowbg3-coord.py`). Both stop when BG3 closes. Nothing listens outside your own machine: the WoW server
  answers on 127.0.0.1 only, its database has no port, and the Script Extender's Lua debugger (127.0.0.1:9998 in
  stock bg3le) stays closed in WOW-BG3's build unless you turn it on (`BG3LE_DEBUG=1`).
- The coordinator makes a local WoW account and, per BG3 playthrough, a hidden WoW character that
  matches your BG3 character's race and class. You never log in to anything.
- Data lives in the mod's own folder, `Mods/WOW-BG3/data/` (nothing outside BG3's Mods folder): the server's data and database, the WoW side of your
  saves (snapshots), logs (`logs/`) and status files (`run/launcher.json`, `run/coord.json`: during the first
  start its `Detail` says the server's step, such as the database import's progress, and `Error` why it failed).
- Settings: `Mods/WOW-BG3/settings.conf` (WoW's sound, view distance, test chat commands). Read when
  BG3 starts. This beta ships `debug_commands = 1`, so every `/wowbg3` command typed in WoW's chat
  works, the test ones included (`refill`, `tp`, `where`, `find`, `faction`, `level`, `xprate`, `learn`, `unlearn`); `0`
  leaves only `help`, the party commands (`list`, `add`, `remove`, `pool`, `respec`) and `chat`.

## What it puts on your PC

Everything the mod makes lives in `Mods/WOW-BG3/` (its `data/` folder), with two exceptions the installer makes and
`--uninstall` takes back out:

- `~/.local/share/bg3le/`: the Linux Script Extender (its library, launch wrapper, a few small cache files and its
  logs; it keeps only its newest ten logs).
- BG3's Steam launch option, so Steam starts BG3 with the Script Extender: for every Steam account that has logged
  in on this PC. The installer asks before it stops Steam to change it and keeps a copy of Steam's file beside it
  as `localconfig.vdf.bg3le-backup`; `--uninstall` leaves that copy where it is.

The Script Extender itself does two things in BG3 that are its own and not WOW-BG3's, as it does on Windows: it
keeps Steam achievements on while mods are loaded, and at each start it removes the `ModCrashSanityCheck` folder
BG3 leaves in its profile after a crash (BG3 would switch your mods off otherwise). `"EnableAchievements": false`
in a `ScriptExtenderSettings.json` next to BG3's `bin/bg3` turns the first off.

While BG3 runs, WoW's picture is passed through a folder in memory, `/dev/shm/wow-bg3-<your user id>/<install>` (about
50 to 150 MB depending on your resolution; it is overwritten all the time, never grows, and is gone at the next reboot).
`<install>` is a short code of the mod's folder, so two copies of the mod under one user (two Steam libraries, a game
container beside the desktop) never share it. Only you can read it. If a folder of that name is already there and is
not yours, the mod leaves it alone and uses one of its own in your runtime folder (`$XDG_RUNTIME_DIR/wow-bg3`) instead.

- **Network.** Nothing is downloaded and nothing is sent anywhere: the WoW server's world database is in the
  release (above), and the hidden WoW client does not fetch the login screen's server alert. The local WoW server
  opens no network port: its logon and world servers and its database each listen on a socket file (in the mod's
  own folder, or your temp folder when that path is too long; a named pipe for the database on Windows), which only
  programs on your machine can open. Nothing else
  listens. The Script Extender has a Lua debugger for
  mod authors (127.0.0.1:9998), which stock bg3le opens at every start; WOW-BG3's build keeps it closed unless you
  ask for it (`BG3LE_DEBUG=1` in BG3's launch options, or `"EnableLuaDebugger": true` in
  `ScriptExtenderSettings.json`), because it runs whatever Lua any program on your PC sends it.
- **Processes.** The WoW server, its database and the WoW engine start with BG3 and stop with it, also when BG3
  crashes. Closing BG3 waits for them to save and stop: a second or two, at most thirty. The Script Extender loads only into BG3; other games and programs are untouched.
- **Disk.** Logs are kept to two of each (a log over 16 MB starts afresh at BG3's next start, the older one kept
  as `.1`). The party's textures converted for WoW are kept up to 3 GB (the least recently used go first, and any
  unused for a month). Crash reports keep the newest five. A first start that was stopped part-way is cleaned up at
  the next one. The WoW side of a save BG3 has overwritten or deleted is kept a month (`data/#recycle_bin`), then
  removed. The WoW engine's own crash files keep the newest ten. What is made from your WoW files for the ground
  you walk has an end too: the squares round every flight point are made in the background, a fixed set of about
  0.7 GB (`data/cache/cuts`); movement maps (`data/server/data/mmaps`, about 1.5 MB for each map tile you come
  near, about 3.5 GB if you walked every tile of every map) and collision cells (`data/cache/vmap`, about 0.2 GB
  after a few zones) grow as you explore.
- **Your files.** Nothing is written into BG3's game folder or into your WoW files. The local server's generated
  passwords are readable by your user only.

## Saves

World mode only happens in games started with WOW-BG3 enabled; older saves stay plain BG3 (loading
one says so in a message box). Saving and loading work as in BG3: each BG3 save keeps a snapshot of
the WoW characters, and loading an older save takes them back to that point too. A new server
database (a reinstall that dropped `Mods/WOW-BG3/data/server/` but kept the snapshots) keeps
them as well: when the server starts, it puts each saved WoW character back from its snapshot.

## Removing it

In this order:

1. Disable WoW-BG3 Passthrough in the mod manager and close BG3.
2. Take the Script Extender out, with Steam closed:

   ```
   python3 ~/.local/share/"Larian Studios/Baldur's Gate 3/Mods/WOW-BG3/bg3le/install.py" --uninstall
   ```

   It removes bg3le from BG3's Steam launch options and deletes `~/.local/share/bg3le`. Do this before step 3: the
   installer is inside `Mods/WOW-BG3/`. Skip it only if other mods of yours need bg3le; then install stock bg3le
   again, since the library in `~/.local/share/bg3le` is WOW-BG3's build.
3. Delete `Mods/WOW-BG3.pak` and `Mods/WOW-BG3/` (its `data/` folder holds the server data and snapshots; keep a
   copy of it if you may come back).

Left behind: `localconfig.vdf.bg3le-backup` beside Steam's `localconfig.vdf` (the copy made before the launch
option was set; delete it if you like) and `/dev/shm/wow-bg3-<your user id>/`, gone at the next reboot. World-mode
saves need the mod to load properly.

If you deleted the folder first: BG3 still starts through bg3le. Remove the `bg3le-launch` part from BG3's launch
options in Steam (Properties, General) and delete `~/.local/share/bg3le`.

## When something goes wrong

- The loading screen waits two minutes for the WoW side, and up to fifteen more while the first start is still
  building its data. If it gives up, look at
  `Mods/WOW-BG3/data/logs/` (`coord.log`, `server.log`, `benilla.log`) and bg3le's newest log
  in `~/.local/share/bg3le/logs/`.
- When reporting a bug, attach those logs and `Mods/WOW-BG3/data/run/launcher.json`.
- Characters are black with a pale ring round them, or the picture has a grey haze: the render plugin has no
  colour table. Look for `NO COLOUR TABLE` in `Mods/WOW-BG3/data/capture/layer.log` and in
  `Mods/WOW-BG3/data/logs/coord.log`. `Mods/WOW-BG3/fxbg-table.bin` must be there (it is part of the zip); the
  mod copies it into `Mods/WOW-BG3/data/capture/` at the next start.
- Nothing works any more after a stock bg3le install or update: it replaced WOW-BG3's patched
  library in `~/.local/share/bg3le`. Run WOW-BG3's `bg3le/install.py` again with Steam closed.
- Known issues of this version: [known-issues.md](known-issues.md).
