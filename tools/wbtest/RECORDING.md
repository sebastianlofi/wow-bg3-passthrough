# wbtest frame recordings (format WBREC 1)

A recording is one frame of the render plugin's own GPU work, taken at the GPU table (`plugins/gpu/wowbg3_gpu.h`):
every call the shared layer files make through `GPU->...` between two presents, plus the content of everything
those calls read that the layer did not make in that frame (BG3's images and buffers, the layer's own images and
mapped buffers as they stood). `wbreplay` runs the same calls through the table on any backend, with images of its
own in the place of BG3's, and writes what each pass produced. The same recording replayed on two backends must
give the same pictures: that is tier T1.

What it tests: a backend of the table (Vulkan on Linux and Windows, Metal on macOS) and the shared shaders as that
backend compiles them (SPIR-V, generated MSL). What it does not test: where the shared code decides to draw, which
depends on the game's own passes on that system; tier T2 covers that with the live game.

Recordings hold game-derived pictures. They live under `tmp/` and on the test machines, never in git.

## Folder

```
<scene>/
  scene.json        build, backend, driver, size, compose words, record counts, the taps with their labels
  frame.wbrec       the call stream
  blobs/<sha1>      content by hash: shaders, buffer bytes, image texels, push data over 64 bytes
  live/<tap>.wbi    what the live game's GPU produced at each tap (recorder side)
  out-<backend>/<tap>.wbi   what a replay produced (wbreplay side)
```

## frame.wbrec

Little-endian. Header (32 bytes): magic `WBREC1\0\0`, u32 version (1), u32 table entries known to the writer,
u32 width, u32 height, u64 reserved. Then records until end of file:

```
u32 op        index of the entry in wb_gpu, in declaration order (0 = buf_make), or 0x1000 + n for a recorder record
u32 bytes     payload bytes that follow
u64 thread    the recording thread (order between threads is the file's order; per command context it is exact)
payload
```

Payloads are the call's arguments in order, each as: handles u64, integers u32 (u64 where the table has u64), floats
f32, structs field by field in declaration order, arrays as u32 count then elements (the count argument itself is not
written again), shader bytes as a blob reference (20 bytes of SHA-1, all zero for none, then u64 length), push data
as u32 length then the bytes. A call that returns a handle writes the new id first. Questions the layer asks the
backend (`host_img`, `host_slot`, `query_read`, ...) are not recorded. The one list both directions are generated
from is `tools/wbtest/gen_rec.py`; the structs' fields are in `plugins/gpu/wowbg3_gpu_wbrec.h`, writer and reader
side by side.

Handles are ids of the recording, not the API's: bit 63 clear for an object the layer made (ids count from 1 in the
order of making), bit 63 set for one of BG3's (host) objects. A command context is a host object when BG3 recorded
on it and the layer's own when `cmd_make` returned it.

The file begins with a preamble: the making calls of every object of the layer's that is alive when the recording
starts (buffers, images, views, samplers, layouts, pipelines, sets and each set's current writes), in the order they
were first made, so a replay has them before the frame's first call.

Recorder records (0x1000 + n):

| n | Name | Payload | Meaning |
|---|---|---|---|
| 0 | HOST_IMG | id, wb_host_img fields, blob | an image of BG3's as it stood when the layer first read it in the frame |
| 1 | HOST_BUF | id, u64 off, u64 bytes, blob | bytes of a buffer of BG3's a set of the layer's reads |
| 2 | OWN_IMG | id, blob | an image of the layer's as it stood at the start of the frame |
| 3 | OWN_BUF | id, u64 off, blob | a mapped buffer's bytes as the layer left them when a draw or dispatch that reads them was recorded |
| 4 | HOST_PASS | cmd id, u32 count, per target (image id, u32 api_state after the pass), u32 w, u32 h | BG3 began a pass on a command context |
| 5 | HOST_PASS_END | cmd id | that pass ended |
| 6 | TAP | u32 tap, id, u32 mip, u32 layer, label (u32 length, bytes) | read this image here: an output of the pass that just ended |
| 7 | HOST_STATE | cmd id, pipeline shader keys, viewport, scissor | what BG3 had bound where `keep_host_state` matters |
| 8 | SUBMIT | cmd id | BG3 submitted that command context (order of execution between contexts) |
| 9 | PRESENT | image id | the frame's present; the recording ends here |
| 10 | HOST_VIEW | view id, image id, u32 layer | a view of BG3's a set of the layer's reads, and the image it is of |

A tap's label is `<nnn>-<shader>`, `<nnn>` counting taps in the frame and shader identifying the pass's fragment or
compute shader (see "What the recorder writes today").

## Images: .wbi and image blobs

24-byte header: magic `WBI1`, u32 wb_format, u32 api_format (the Vulkan number where wb_format is OTHER), u16 w,
u16 h, u16 depth, u16 layers, u16 mips, u16 samples; then the texels, mip by mip, layer by layer, tightly
packed in the format's own layout (depth formats: the depth as f32; stencil as a second plane of u8 when present).
`wbtest` converts by format: 8-bit and 10-bit UNORM as they are, float formats to linear float, depth to f32.

## What the recorder writes today

- The call stream with its preamble, the shaders' bytes, BG3's passes (HOST_PASS, HOST_PASS_END), and a tap after
  each pass of the layer's own, after each compute step (the storage images of the layer's in the sets bound) and
  after each pass of BG3's the layer drew in (that pass's targets). A tap's label is `<nnn>-<first 12 hex
  digits of the SHA-1 of the pass's fragment, else vertex or compute, shader>`; `wbtest` names it from the
  generated `*_spv.h` headers.
- Not yet: HOST_IMG, HOST_BUF, OWN_IMG, OWN_BUF, HOST_VIEW and HOST_STATE records (what the calls read) and
  SUBMIT. Until then a recording
  cannot be replayed to pictures; its taps are the live game's own pass outputs, which tier T2 compares.

## Replay rules

- A host image becomes an image of the replay's own with the recorded format and content; `host_view`, `host_img`,
  `copy_host_*`, `host_state` and the `api_state` fields act on that image. A format the backend has no name for
  fails the scene with one line naming it.
- A draw inside a pass of BG3's (HOST_PASS) is replayed in a pass of the replay's own over the recorded attachment
  images (content as at BG3's pass begin), with the pipeline made for those formats.
- Shaders: the replay uses the build's own shader when one with the recorded name exists (so a rebuilt shader is
  tested), else the recorded bytes; scene.json of the output says which.
- Each TAP is read back after its pass and written to `out-<backend>/`.
- `present_submit`, fences and timestamps are executed in order; timings are not compared.
