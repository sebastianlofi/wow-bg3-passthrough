# wbtest: the test bench

The same command on Linux, macOS and Windows. A scene is judged by code: every check is a number or a log line,
a failure is one line of text plus the path of a small difference crop, and a picture is opened by a person or an
agent only when a check fails.

```
python3 tools/wbtest run --tier 0             tests and builds, no game (under a minute)
python3 tools/wbtest run --tier 1             frame replay: recorded frames through the GPU table on this system's backend
python3 tools/wbtest run --tier 2             live scenes in one warm session
python3 tools/wbtest run --tier 2 --scenes 'party-*,room-day'   only those (globs and names, comma-separated)
python3 tools/wbtest run --tier 3             the cold proofs (New Game, clean install offline, a fight, save and load)
python3 tools/wbtest gate linux|mac|win       all of it; prints "GATE PASS <line>" or every failing line
python3 tools/wbtest record t2 --as run1      (Linux) record live scenes as a reference run
python3 tools/wbtest thresholds               per-scene thresholds from the spread of the Linux runs
python3 tools/wbtest compare REF GOT          two scene folders by hand
python3 tools/wbtest run --tier 2 --no-judge  live scenes held to their own rules only (where the reference is not)
python3 tools/wbtest judge RUN --on mac|win   a recorded run's live scenes against the reference, on any machine
```

Needs Python 3.9 or newer with numpy and Pillow (the release's own Python has both; for development make a
virtualenv). Exit code 0 only when nothing failed. A check that could not run (no driver, no reference, no
recording) is a failure, never a silent pass.

| Tier | What | Needs the games |
|---|---|---|
| T0 | every `tools/test_*.py`, the bench's own tests, the release-contents tests on the built folder, this machine's cross-builds and shader builds (`T0_EXTRA`) | no |
| T1 | each recording in `REF/t1/` replayed by `wbreplay` on this system's backend; every tap against the Vulkan replay of the same recording ([RECORDING.md](RECORDING.md)) | no |
| T2 | the scenes in `scenes/` run by this system's driver, against the Linux reference of each | yes |
| T3 | New Game, a clean install from the zip with the network off, one fight to its end with XP and loot, save and load; the frame-rate run | yes |

## What is measured

- **Pictures** (the final frame and each of the layer's passes): mean and 99th-percentile colour difference in
  Oklab (times 100: one unit is about one noticeable step) after a 2-pixel blur, the share of pixels over the
  tolerance, SSIM. Depth, ids and vectors: the same on plain values, in percent of the reference's range.
- **Regions**: masks the layer makes from its own data (`region-characters`, `-ground`, `-surfaces`, `-effects`,
  `-hud`), each giving coverage, lightness and colour, so a failure reads `surfaces.coverage 0.0 (want 0.031)`.
- **Structure** (`structure.json`, from traces and logs): which passes ran in what order, draw counts by role,
  stand-ins hidden, cones drawn, the frame lock's hit rate, frame times, HUD rectangles from BG3's UI tree and
  WoW's frame list.
- **Logs**: lines that must or must not be there.

`structure.json` comes from the layer's own log (`layer.log`) by one parser for every system (`layerlog.py`), so a
difference between two systems is a difference in what the layer did, not in how a driver read it.

## Across systems

A scene run on another system or PC draws at another pace, so its structure is held to the Linux reference by class
(`crosscheck.py`):

| Class | Fields | Rule |
|---|---|---|
| passes | which of the layer's passes drew | the same set |
| content | `shade.figures`, `standins`, `standins_hidden`, `compose_line`; `compose.wow_percent`; the compose line's words (`scene-run.json`) | the same (within the Linux runs' own spread); a feature word on one side only is named |
| share | per-frame rates and parts of a whole from two counts of one scene: ground drawn per G-buffer pass, post passes, feeds, depth draws and lock frames per composited frame, surface copies per injection | within the spread |
| error | refused, without a WoW frame or camera, late, black, skipped shares; `crash_lines`, `bg3_crash` | not above the reference plus the spread |
| system | `fps`, `frame_ms`, every raw count (frames, passes, feeds, injections) | reported beside the reference, never judged against it |

A scene's own absolute rules (`passes_include`, `lock_hit_min`, `frame_ms` limits) and log rules hold on every
system. The tolerances are `thresholds.json`'s `_structure` entry (made by `wbtest thresholds`: each spread times 1.5,
never under a floor per field), else the spread of the runs beside the reference, else the floors. A share whose counts
one side never logged is a failure by name. With `T2_PICTURES=report` in the env file pictures are measured and
listed but not judged: across GPUs and picture sizes the structure is the judge.

Thresholds are per scene: `REF/thresholds.json`, made by `wbtest thresholds` from the spread of several Linux runs
of the same scene (each number times 1.5), so a pass means "inside Linux's own noise". The built-in defaults
(`compare.py`) apply only where no spread was measured. A threshold changes only with a line in the port's notes
saying why and the spread it came from.

## Scenes

`scenes/<name>.json`: `setup` (place as `/wowbg3 tp` takes it, time of day, faction, party, camera, action, graphics
options, keys held), `capture` (final frame, passes, regions), `structure` and `logs` rules, optional `thresholds`.
`look` says in words what the scene is for. `tiers` [1, 2]: the scene is also recorded for replay.
`skip_on` lists systems the scene does not run on; `reference: "own"` (HDR, which the Linux slot has not) holds it to
its own rules only, with no Linux reference.

### Live steps

A video setting changed mid-game takes paths a restart never does (images made again at a new size, a swapchain of
another format). `options` set at the start (BG3 restarted with them) miss those, so a scene can change settings
while it runs: `setup.display` "WxH" is the size BG3 starts at (default the slot's 1280x720), `setup.words` are
render-layer words added to the compose line for the scene, and `setup.live` is a list of steps, run in order after
the scene is set, each one of

| Step | What the driver does |
|---|---|
| `{"options": {"upscaler": "off|fsr1|fsr2-quality|fsr2-balanced|fsr2-performance|fsr2-ultraperformance"}}` | BG3's own options screen, as a player clicks it |
| `{"options": {"shadows": "low|medium|high|ultra"}}`, `{"options": {"hdr": "on|off"}}` | the same |
| `{"resolution": "WxH"}`, `{"window": "fullscreen|borderless|windowed"}` | the same (resolution, display mode) |
| `{"place": "ZONE X Y"}` | `/wowbg3 tp`, as at the start |
| `{"hold": ["shift"], "s": 20}` | the key held for s seconds |

followed by its `wait_s` (default 20). `setup.options` (BG3 restarted with them) take the same names and values
(`shadows-low` to `shadows-ultra`, `hdr-load`; and `upscaler: fsr2`, BG3's default FSR 2.2 mode). The scene's log window runs from before the first step to the frame, so its
rules see every step: `roles.scene_sizes` and `swapchains` (how many times BG3's scene or swapchain size changed:
proof the steps took), and the fault lines named below at 0. The driver puts every live setting back after the frame,
as it turns the camera back. A step a driver cannot take fails the scene by name; none is skipped.

What layerlog reads besides the passes' counts (2026-11-26, the video-settings research of the Mac line):
`ground.no_framebuffer` (BG3's G-buffer passes the ground had no framebuffer for: the plugin's view tables full after
size changes), `wdbloom.refused`, `shade.disc_passes` and `shade.refused` (figure shadows with their shade discs),
`wdlock.wait_mean` and `wait_max` (ms a BG3 frame waited for WoW's), and lines counted: `fxbg.retire_full` ("no room to
retire an image": a leak), `compose.not_composited` ("WoW's picture not composited", e.g. an HDR swapchain format),
`wdexp.skipped` (an exposure adaptation skipped: needs the `wdexplog` word), with what they said in `said`. crosscheck
holds the shares of the first four and the counted lines as errors (not above the reference).

## The env file

`--env FILE`, else `$WBTEST_ENV`, else `build/wbtest.env`. KEY=VALUE lines; a path with spaces is quoted as a shell
would. Nothing about a machine is in this repository, and references and recordings (game-derived pictures) never
are.

| Key | What |
|---|---|
| `REF` | the reference folder: `t1/<scene>/` recordings, `t2/<scene>/ref` and `run1..3`, `thresholds.json`, `fps-linux/` |
| `WORK` | where runs go: `<run>/t<tier>/<scene>/`, `crops/`, `results.json`, `report.html` |
| `PYTHON` | the Python for the repository's tests (default: the one running wbtest) |
| `T0_EXTRA` | more T0 commands, separated by ` ;; ` |
| `REPLAY` | this system's `wbreplay` (called as `REPLAY <recording> <out>`) |
| `DRIVER` | this system's live driver (`start`, `stop`, `scene <scene.json> <out>`, `proof <name> <out>`, `fps <out>`) |
| `DRIVER_PREPARE` | `1`: the driver has `prepare <scene.json>`, run before each scene under `PREPARE_LIMIT` seconds (default 2400): BG3 brought to the state the scene needs (started again for other options, a fight left over, a halted server), so a scene's own limit (`timeout_s`, default 300) is its own work. A timed-out step keeps the tail of what it said |
| `ZIP` | the built release folder the release-contents tests check |
| `T2_PICTURES` | `judge` (default) or `report`: a live scene's pictures against the reference as failures, or as numbers only |

## The driver

One program per system, outside this repository where it names machines. It writes a scene folder in the layout
`compare.py` documents: `final.wbi` (or `.png`), `pass-<name>.wbi`, `region-<name>.wbi`, `structure.json`,
`logs/`, `scene-run.json`. Every system's driver takes the same steps: the mod's own channels (the `/wowbg3` chat
commands for faction, party, travel, time and level; the menu driver for message boxes; the server research hook for
casts, fights and trade), the frame through the plugin's capture, and real input where a player would use the mouse
and keyboard (zoom by the wheel, the camera turned by a middle-button drag, Shift held, hotbar clicks): XTest in a
Linux slot, the desktop's input on Windows, events posted to the test game's process only on macOS. The macOS driver
also proves a wheel or a drag took by the game camera's own record (`link/campose.bin`): one that moved nothing fails
the scene. Default video options (TAA, CAS, the layer's `wdpost`) unless the scene's `options` say otherwise; a
picture taken with other options does not count.
