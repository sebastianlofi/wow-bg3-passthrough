# bg3le patches

WOW-BG3's patches to [bg3le](https://github.com/lenonk/bg3le), the Linux Script Extender for
Baldur's Gate 3, at commit `5c729b72296defd4a09556ee723b12b76a0d445d`.

| Patch | What it does |
|---|---|
| 0001-box-command-parameters | Noesis command parameters boxed from Lua scalars |
| 0002-harness-mouse-input | pointer warp and mouse button events through the SDL injection queue (test tooling) |
| 0003-plugin-state-gates-and-mod-plugins | native plugins from an enabled mod's folder (`NativePlugins` in the mod's Config.json), plugin state gates |
| 0004-prepare-running-hold-and-static-data | holds BG3's client in PrepareRunning (the loading screen stays up) until the WoW side is ready; static data fix |
| 0005-early-plugins | `EarlyNativePlugins`: plugins loaded before BG3 makes its Vulkan objects |
| 0006-boot-path-overrides | path overrides from a file, set before BG3 loads its stats: no mod's Lua runs that early (the mob abilities' spell copies) |
| 0007-loca-written-strings-stay-put | strings written through Ext.Loca stay where the index's views point: a vector growing left short handles' views dangling, and a later load crashed in `bg3le_loca_set` |
| 0008-first-start-stats-wait | on a new install's first start, BG3's stats load waits (at most 20 minutes) while the coordinator refreshes `boot-path-overrides.wait`: it is making the mobs' abilities that load reads, from the server's new database |
| 0009-sync-files-new-spells-for-the-ai | a spell made after the stats load (Create + Sync) is built as the engine's load builds one: its constructor's defaults before `Init` (zeroed, `Init` left out the recharge and BG3's AI never cast it), and filed in `SpellPrototypeManager`'s `CombatAIOverrideSpells` (missing there, the AI read a null and crashed on the holder's first turn).; its `MetaConditions` from the loader's own builder (bg3+0x3835bd0, hooked at its call sites to keep the load's manager and job), so it matches a spell of the load byte for byte |
| 0010-load-an-icon-atlas-on-a-running-game | `Ext.StaticData.LoadIconAtlas(path)`: the engine's own load of one icon atlas file (`TextureAtlasMap::Load`, what its boot calls for every `GUI/*.lsx`), for an atlas whose files are made after boot (WoW's item icons in a new install's first session) |
| 0011-wowbg3-build-in-version-line | the extender's line under the main menu in the original Script Extender's wording (Windows BG3SE: "Script Extender v32 loaded, built on …"), naming the extender and the build: "Script Extender v32 loaded (bg3le, WoW-BG3 build), built on …", where the mod writes its version, build id and the release's build time; the macOS extender says the same with "(bg3se-macos, WOW-BG3 build)" (`patches/bg3se-macos/0008`) |
| 0012-mod-io-folder | a mod's own IO folder: a native plugin maps a top-level `Ext.IO` folder to an absolute one (`bg3le_io_root_add`); WOW-BG3's launcher maps `wow-bg3/` to `Mods/WOW-BG3/data/io`, so nothing the mod makes lives outside its folder; patch 0006's boot overrides are read from there |
| 0013-buffer-memory-record | where the game's buffers live in host memory and which dynamic bindings its descriptor sets have, recorded from the game's first call on every driver (`vkCreateBuffer`, `vkBindBufferMemory(2)`, `vkMapMemory`, `vkCreateDescriptorSetLayout`, `vkAllocateDescriptorSets`, their undoing); `bg3le_vk_buffer_host` and `bg3le_vk_set_dynamic` answer a plugin that started after the game made them (WOW-BG3's render plugin reads BG3's camera block and replays its binds so; reading the driver's own objects worked only on RADV, and counting the dynamic slots it saw written lost the device on Nvidia) |
| 0014-ui-update-under-the-client-lock | the game's Noesis `View::Update`, which BG3 runs on its job workers, holds the client Lua state's lock (the lock the UI's routed events already take from inside it): the client's Lua reads the element tree from the client's thread through Ext.UI's bare pointers, the two overlapped 40 to 50 times a session, and a walk of the main menu read an element the update had freed (signal 11 in `push_dependency`); a wait over 8 ms is logged |
| 0015-osiris-dump-only-when-asked | the list of Osiris's functions and types (an aid for work on the extender) is written only when `BG3LE_OSI_DUMP` names a file; upstream wrote it to `/tmp/bg3le-osi.<pid>.txt` at every start, a file per start that nothing removed |
| 0016-lua-debugger-off-unless-asked | the Lua debugger (a listener on `127.0.0.1:9998` that takes any local connection without a password and runs the Lua it is sent, which can open files) starts only when asked for: `BG3LE_DEBUG=1`, `"EnableLuaDebugger": true` or `"CreateConsole": true` in `ScriptExtenderSettings.json`, or `BG3LE_CONSOLE=1`; upstream started it at every start of the game unless `BG3LE_DEBUG=0` |
| 0017-boot-overrides-before-the-module-load | `boot-path-overrides.txt` also read as it is on the game's first `SDL_PollEvent`, once the plugins are in (the launcher has registered the mod's IO folder): BG3 loads its icon atlases in the same batch of jobs as its stats (`ecl::ModuleLoadSystem`), so 0006's read at `RPGStats::Load` can come after WOW-BG3's icon atlas, which now comes through BG3's own boot load (a placeholder in the pak, the boot overrides pointing at the atlas made from the player's WoW files), was read |
| 0018-lua-strings-compare-by-bytes | Lua's string order (`<`, `<=`, `table.sort`) by bytes, as `strcmp` in the C locale, not by `strcoll`: the game calls `setlocale(LC_ALL, "")` at start, so the order followed the player's locale (Steam hands its games `LC_ALL=en_US.UTF-8` on the Mac) and on macOS each compare cost about 700 times a byte compare (both strings converted to wide characters; 4.3 us against 6 ns for two guids), which showed in server stalls as `table.sort` of WoW guids; each state's build logs `lua: the server state compares strings by their bytes, not by the process's collation (en_US.UTF-8)` |

`build.lock.json` pins every patch by sha256 with the file hashes before and after it, the compiler,
the SDK image and the sha256 of the resulting `libbg3le.so`. `externals.lock.json` pins bg3le's
third-party sources, `sdk-image.lock` the Steam Runtime 3 SDK image.

Build: `build.sh` (clone, `fetch-sources.py`, `apply-patches.py`, bg3le's checks,
`check-view-contract.py`, bg3le's own sniper build). Every object of that build (libc++, abseil,
protobuf, bg3le) is compiled through `repro-cc.sh`, which adds `-ffile-prefix-map` for the
source and build folders (no folder of the building machine ends up in `libbg3le.so` or in the
libc++ the plugins link) and sets `SOURCE_DATE_EPOCH` to the bg3le commit's time (bg3le's "built
on" line), so `libbg3le.so` is byte for byte the same wherever and whenever it is built. See [docs/build.md](../../docs/build.md).

## Licence

These patches are under bg3le's licence (MIT; the parts in bg3le's `vendor/bg3se` tree are MIT with
the Commons Clause). The scripts in this folder are WOW-BG3's (MIT, see the repository's LICENSE).
