# WOW-BG3 Passthrough

WOW-BG3: https://github.com/sebastianlofi/wow-bg3-passthrough

Play vanilla World of Warcraft (1.12.1) as the world of a new Baldur's Gate 3 game.
Your BG3 characters walk WoW's world; fights against WoW's mobs are BG3 fights;
BG3 saves keep the WoW side too.

This is the Windows build: a test build, behind the Linux one. BG3 from Steam, Vulkan mode, tested on one PC so far.

**Photosensitivity and epilepsy warning.** This is a work-in-progress mod. When the passthrough
between WoW and BG3 glitches, the screen can flash suddenly, including bright white flashes. If
you or anyone watching has photosensitive epilepsy or is sensitive to flashing lights, be careful
playing it. Stop right away if you feel unwell.

## What you need

- Windows 10 or 11, 64-bit.
- Baldur's Gate 3 from Steam, run in **Vulkan** mode (BG3's launcher, or the `bg3.exe` in its `bin` folder; the
  DirectX 11 mode is not supported).
- Your own World of Warcraft 1.12.1 client (build 5875, English).
  WOW-BG3 contains no Blizzard files. It reads your client's `Data\` folder
  to build what the local WoW server needs, on your machine.
- About 15 GB of free disk space: your WoW client copy (about 5 GB) and up to about 10 GB the mod builds from it.

Everything else is in this download: the local WoW server (with MariaDB), the WoW engine (benilla), Python and
the tools. Nothing is installed system-wide, and nothing in the game's own files is changed: the install puts one
small file beside `bg3.exe` and sets one setting of the Script Extender.

**Smart App Control.** Windows 11's Smart App Control, when it is on, refuses programs and plugins that are not
signed and that Microsoft does not know. WOW-BG3's files are not signed yet (the Script Extender's are not either), so
with it on Windows may refuse some of them, file by file, and the mod then misses those parts. It is off on most PCs
and on only on some new Windows 11 installs (check: Windows Security, App & browser control, Smart App Control
settings). The installer says when it is on and goes ahead; after BG3 has started once with the mod, run it again with
`--check` (step 5 below). It reads Windows' log and names the files that were refused, if any. Smart App Control cannot
allow single files: you can wait for a signed release, or switch it off yourself. Switching it off lowers Windows'
protection against unknown programs on the whole PC, and on some Windows 11 versions it cannot be switched back on
without resetting Windows. The installer never changes it.

## Install

1. Open BG3's Mods folder: `%LOCALAPPDATA%\Larian Studios\Baldur's Gate 3\Mods` (paste it into Explorer's address bar).
2. Copy `WOW-BG3.pak` and the `WOW-BG3` folder from this download into it.
   They sit side by side: `Mods\WOW-BG3.pak` and `Mods\WOW-BG3\`.
3. Copy your WoW 1.12.1 client files into `Mods\WOW-BG3\WoW\`,
   so that `Mods\WOW-BG3\WoW\Data\` exists.
4. Close Steam. Then run, once, from this download's folder (in a Command Prompt opened there):

   ```
   "%LOCALAPPDATA%\Larian Studios\Baldur's Gate 3\Mods\WOW-BG3\python\python.exe" install-windows\install.py
   ```

   What it does:
   - finds BG3 in Steam's libraries (or give its folder with `--game "D:\...\Baldurs Gate 3"`);
   - puts WOW-BG3's loader (`version.dll`) beside `bg3.exe`. It hands every call on to Windows' own `version.dll`
     and loads the mod's plugin host from `Mods\WOW-BG3`; without that folder it does nothing. If another mod
     already has a `version.dll` there, the installer stops and changes nothing;
   - installs Norbyte's Script Extender (its own updater, `DWrite.dll`) if BG3 has none yet;
   - sets the Script Extender's update channel and version to the build this mod is made for (Devel, 34): the
     mod's plugin host attaches through an interface that only that build has. While it is set, the Script
     Extender shows its "experimental version" note at BG3's main menu. Your other Script Extender mods keep working.

   Undo: the same command with `--uninstall` (the loader goes, the extender's setting goes back to what it was).
5. Only if Smart App Control is on: after BG3's first start with the mod (Play, below), run the same command with
   `--check`. It changes nothing; it says which of the mod's files Windows refused and what each one does.

## Play

1. Start BG3 from Steam (Vulkan).
2. Mod Manager: enable WoW-BG3 Passthrough.
3. New Game. Make or pick a character and start. The loading screen stays up until the WoW side is ready, then you
   are in the WoW start zone of your character's race (the table in the project's README).

The first start takes a few minutes: the WoW server's data and the first movement maps are built from your WoW
files while BG3's loading screen waits. Later starts and loads take under a minute.

World mode only happens in games started with WOW-BG3 enabled. Saves you made before installing it stay normal BG3.

## What the Windows build does not do yet

This test build runs the WoW side and BG3's own picture through the mod. Parts of the mod that read BG3's engine
at addresses found in the Linux game are off on Windows until each is found in the Windows game: they switch
themselves off instead of guessing, and the mod's log says which. See the project's open issues for the list.

## Removing it

Switch WoW-BG3 Passthrough off in the mod manager and close BG3, run the installer with `--uninstall`, then delete
`Mods\WOW-BG3.pak` and `Mods\WOW-BG3\`.
