// wowbg3_copy.metal: one picture drawn into another of a different pixel format (macOS only; no twin on Vulkan).
// The layer's wdpostcas shader reads and writes BG3's displayed picture in place (a storage image). BG3's displayed
// picture is RGB10A2, which Metal cannot bind as a read-write texture, so on macOS the shader works on a copy in
// RGBA16F and this draws BG3's picture into that copy first and the result back after.
#include <metal_stdlib>
using namespace metal;

struct V { float4 pos [[position]]; };

vertex V wb_copy_vs(uint vid [[vertex_id]]) {
    V o;
    o.pos = float4(float((vid << 1) & 2u) * 2.0 - 1.0, float(vid & 2u) * 2.0 - 1.0, 0.0, 1.0);
    return o;
}

fragment float4 wb_copy_fs(V in [[stage_in]], texture2d<float> src [[texture(0)]]) {
    return src.read(uint2(in.pos.xy));
}
