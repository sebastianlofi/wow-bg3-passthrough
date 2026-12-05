# bg3le on macOS

One patch on top of `patches/bg3le`: bg3le, the Linux Script Extender, built for the Mac game on Apple
silicon as `libbg3le.dylib`. It is the same codebase. The patch adds what differs between the two systems
and leaves every Linux line as it is (each Linux-only file is still built on Linux, each macOS-only file only
on macOS), so a change to the Linux side is a change to the Mac side too.

Build: `build.sh` (abseil and protobuf-lite against the system's libc++, Dobby at a pinned commit, then
bg3le's CMake build). Loaded into the game by `release/mac/wowbg3-steam-launch.sh`.

## What differs, and where it is

| Seam | Linux | macOS |
|---|---|---|
| Finding the game's code and data | byte patterns (`src/targets.cpp`), the ELF symbol table | the game's own symbol names: `src/targets_macos.cpp`, `src/macho_symbols.cpp` (the Mac game keeps its symbols) |
| Hooks | call sites patched (`src/hook.cpp`) | an inline hook at the function's entry through Dobby (`src/hook_macos.cpp`) |
| Start | `LD_PRELOAD`, and the Osiris entry points interposed by name | `DYLD_INSERT_LIBRARIES`, and the same entry points hooked in place (`src/preload.cpp`) |
| The process's own map, loader and folders | `/proc`, `dl_iterate_phdr`, `~/.local/share` | `src/platform.h` + `src/platform_macos.cpp` (the same answers from dyld and Mach), `vendor/compat/macos/link.h`, `~/Documents` and `~/Library/Application Support` |
| The engine's locks | pthread types | the engine's own `ls::SRWKernelLock` (12 bytes) and `ls::CriticalSection` (20 bytes), locked through the game's functions (`vendor/compat/msvc_compat.h`, `src/win_compat.cpp`, `src/engine_lock.h`) |
| Layouts | the game is built against libc++'s ABI 2 | the system's libc++ (ABI 1); the engine's lock-free queues are aligned to 128 bytes on Apple silicon (`BG3LE_QUEUE_ALIGN`), which moves `ecs::EntityWorld`'s members |
| Input | SDL's event queue (`src/sdl_forward.cpp`) | the game's AppKit events (`src/input_macos.mm`) |
| The Ext.IMGUI overlay, stack dumps, the Vulkan and thread-affinity workarounds | built | not built; what other code calls of them answers in `src/absent_macos.cpp` and `src/vendor/absent_macos.cpp` |
| Native plugins | `name.so` | `name.dylib`: a mod's Config.json lists the `.so` names once, the file beside the archive ends as the system's libraries do |

Where the Linux code reads an offset out of the game's x86 instructions, the Mac code reads the same fact out
of the arm64 ones (`src/arm64_code.h`) or takes it from a symbol; where it only checks that a function is
the expected one, the symbol's name is that check (`is_function` in `src/resolve.h`).

## Not there yet

Listed at the end of `src/targets_macos.cpp` (targets that return 0, so their features stay off) and in
`src/absent_macos.cpp`. Among them: `Ext.Net` between machines, the status, interrupt and passive rebuilds of
`Sync` (spells have theirs), texture loads through the engine's texture manager, and the achievements switch.

The stats functor parsing (`SetRawAttribute` on `SpellSuccess` and the other functor attributes, `SpellRoll`'s
split), the functor executors, the string keys and `Ext.StaticData.LoadIconAtlas` take the game's own functions by
name; where a function is local to the game (its arguments are the linker's to place), it is used only if its first
instructions still take them as read here.
