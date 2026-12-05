# Building for Windows (work in progress)

The Windows build is made from the same files as the Linux and macOS ones. It is not finished: the parts below
build, the game-side features are still being found in the Windows game, and there is no Windows release yet.

## What is different on Windows

Linux BG3 gets the mod's plugins from bg3le, the Linux Script Extender. Windows BG3 has the original Script
Extender, which loads no plugins, so the mod brings a small host of its own:

| File | Where it goes | What it is |
|---|---|---|
| `version.dll` | beside `bg3.exe` | the loader: hands every call on to Windows' own `version.dll` and loads the host |
| `wowbg3_host.dll` | `Mods\WOW-BG3\` | the plugin host: bg3le's own plugin loader, the same plugin interface (`bg3le_plugin.h`), `Ext.Plugins` and the few `Ext._Internal` calls the mod's Lua makes, through the Script Extender's exported native interface |
| `wowbg3.dll`, `wowbg3_render.dll`, `wowbg3-launcher.dll` | `Mods\WOW-BG3\` | the mod's plugins, from the files the `.so` ones are built from |

The Script Extender itself is the stock one (its `DWrite.dll` beside `bg3.exe`), not patched. The mod's pak is the
same file on every system: it lists its plugins by their `.so` names and the host loads the `.dll` of each.

## Recipe

Everything is cross-built with clang-cl and lld-link (the LLVM release `release/build-env.sh` pins) against
Microsoft's C runtime and Windows SDK headers and libraries in the layout `xwin splat` makes. That works on Linux
and macOS; on a Windows PC `release\win\fetch-tools.ps1` fetches the same tools and SDK into one folder
(`-AcceptMicrosoftLicence`: the SDK comes under Microsoft's licence).

Sources beside this tree:

- `BG3LE_SRC`: bg3le at the commit of `patches/bg3le`, with `patches/bg3le` (apply-patches.py) and then
  `patches/bg3le-win/*.patch` applied, and its third-party sources fetched (`patches/bg3le/fetch-sources.py`).
- `LUA_DOS_SRC`: Norbyte's lua-dos at the commit the Script Extender release is built with (4fff4e1 for v33). The
  host talks to the extender's Lua states with its own copy of that Lua, so the two must be the same.
- `SDL2_INCLUDE`: SDL 2's headers.
- `WOWBG3_WINSDK`: the xwin folder (`crt/`, `sdk/`).

```bash
export WOWBG3_BUILD=/path/to/build
bash plugins/host-win/build.sh      # wowbg3_host.dll, version.dll
bash plugins/win/build.sh           # wowbg3.dll, wowbg3_render.dll, wowbg3-launcher.dll
```

The fight bridge: `cargo build --release --target x86_64-pc-windows-msvc` in `bridge/` with `lld-link` as the linker
and the SDK's `lib` folders given to rustc (`-Lnative=...`).

## How the shared files stay one

`plugins/win/` holds stand-ins for the POSIX calls the shared plugin files make (files, `stat` with nanoseconds,
atomic rename, threads, memory pages, child processes). A shared file gets a Windows arm only where the systems
really differ (`#ifdef _WIN32` beside the Linux and macOS arms). After such a change the Linux plugins are built
from the tree before and after and compared: the files must be the same, or differ only in the functions that hold
the new arm.

## Engine symbols

The Windows game has no symbols. The host finds what the plugins need (the engine's allocator, the level managers,
the game state machines) by the Script Extender's own byte patterns: `tools/win/se_mappings.py` resolves its
`BinaryMappings.xml` in a `bg3.exe` and writes the host's table (`plugins/host-win/wowbg3_host_targets.inc`).
