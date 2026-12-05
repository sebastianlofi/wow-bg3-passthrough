// wowbg3_gpu_mtl_host.inc.m: the Metal backend's half that reads the layer's record of BG3's state. Included by
// plugins/capture/wowbg3_capture.c where the Vulkan host's half is included on Linux.
//
// On Metal an image of BG3's is its texture, a view of it is that texture or a texture view of it, a buffer is its
// MTLBuffer: the handles the Metal host puts in the layer's tables are those objects' addresses.
#include "wowbg3_gpu_host.inc.c"

// The Metal host (plugins/render/wowbg3_render_mtl.m) keeps what BG3 set on each of its encoders and puts it back.
static void mtl_host_restore(wb_cmd c);
static void mtl_host_restore_compute(wb_cmd c);
static int mtl_host_restorable(int compute) { (void)compute; return 1; }

static int mtl_host_img(uint64_t h, wb_host_img* o) {
    const ImgInfo* i = h && g_img ? TABLE_FIND(g_img, IMG_CAP, h, 0) : NULL;
    if (!i) return 0;
    const MTLPixelFormat pf = (MTLPixelFormat)i->api_fmt;
    // Any texture may be copied into on Metal.
    *o = (wb_host_img){h, mtlb_wb_fmt(pf), (uint32_t)pf, i->w, i->hgt, i->depth, i->layers, i->mips, (uint32_t)i->samples, mtlb_is_depth(pf), i->id, 1};
    return 1;
}
// One mip of one layer of an image of BG3's. The whole of a single-mip 2D texture is the texture itself, NOT retained
// (tagged, see mtlb_view_tex): the layer's contract, as on Vulkan, is that a view does not keep BG3's image alive, and
// every table of views frees its entry when BG3's image goes (ev_image_gone, from the texture's -dealloc here). With a
// retain, no texture BG3 let go ever reached -dealloc, nothing was freed, and every table of views filled after a few
// scene sizes (his 11-21 log after the third: "ground: ... 100 without a framebuffer", "wdbloom: ... 195 refused", and
// no "BG3 destroyed its image" line in the whole session). Work of ours on it is in BG3's own command buffers (BG3 keeps
// its texture for those) or in ours (Metal's retained references). Any other subresource needs a texture view, which
// holds its parent while it lives: counted and named (the first few), so a leak of that kind shows in the log.
static wb_view mtl_host_view(uint64_t h, uint32_t mip, uint32_t layer) {
    const ImgInfo* i = h && g_img ? TABLE_FIND(g_img, IMG_CAP, h, 0) : NULL;
    if (!i) return 0;
    id<MTLTexture> t = (id<MTLTexture>)(uintptr_t)h;
    if (!mip && !layer && t.textureType == MTLTextureType2D && t.mipmapLevelCount == 1) return (wb_view)(h | MTLB_HOST_VIEW_TAG);
    static uint64_t pinning;
    const uint64_t n = __atomic_add_fetch(&pinning, 1, __ATOMIC_RELAXED);
    if (n <= 8 || n % 1000 == 0)
        logf_("metal host: view %llu of a subresource of BG3's texture %llx (%ux%u, type %lu, %lu mips, mip %u layer %u): a texture view, "
              "which keeps BG3's texture alive until the view is freed", (unsigned long long)n, (unsigned long long)h, i->w, i->hgt,
              (unsigned long)t.textureType, (unsigned long)t.mipmapLevelCount, mip, layer);
    return (wb_view)(uintptr_t)[t newTextureViewWithPixelFormat:t.pixelFormat textureType:MTLTextureType2D levels:NSMakeRange(mip, 1) slices:NSMakeRange(layer, 1)];
}
// An image of BG3's filled with a colour and then, with pic, a box of an image of ours drawn into a box of it with
// linear filtering: a pass on BG3's image that clears it and draws one textured triangle pair.
static struct { id<MTLRenderPipelineState> rp[2]; MTLPixelFormat fmt[2]; id<MTLSamplerState> smp; int failed; } g_mtlb_fill;
static const char g_mtlb_fill_src[] =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct FillV { float4 pos [[position]]; float2 uv; };\n"
    "struct FillBox { float4 dst; float4 src; };\n"   // each: x0 y0 x1 y1, dst in clip space, src in texture coordinates
    "vertex FillV wowbg3_fill_vert(uint vid [[vertex_id]], constant FillBox& b [[buffer(0)]]) {\n"
    "    const float2 c = float2(float(vid & 1u), float((vid >> 1) & 1u));\n"
    "    FillV o;\n"
    "    o.pos = float4(mix(b.dst.xy, b.dst.zw, c), 0.0, 1.0);\n"
    "    o.uv = mix(b.src.xy, b.src.zw, c);\n"
    "    return o;\n"
    "}\n"
    "fragment float4 wowbg3_fill_frag(FillV in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) { return t.sample(s, in.uv); }\n";
static id<MTLRenderPipelineState> mtlb_fill_pipe(MTLPixelFormat f) {
    for (int k = 0; k < 2; k++) if (g_mtlb_fill.rp[k] && g_mtlb_fill.fmt[k] == f) return g_mtlb_fill.rp[k];
    if (g_mtlb_fill.failed) return nil;
    NSError* err = nil;
    id<MTLLibrary> lib = [g_mtlb_dev newLibraryWithSource:[NSString stringWithUTF8String:g_mtlb_fill_src] options:nil error:&err];
    if (!lib) { g_mtlb_fill.failed = 1; logf_("metal: the fill's shader did not compile: %s", err.localizedDescription.UTF8String); return nil; }
    MTLRenderPipelineDescriptor* pd = [[MTLRenderPipelineDescriptor alloc] init];
    id<MTLFunction> vs = [lib newFunctionWithName:@"wowbg3_fill_vert"], fs = [lib newFunctionWithName:@"wowbg3_fill_frag"];
    pd.vertexFunction = vs; pd.fragmentFunction = fs;
    pd.colorAttachments[0].pixelFormat = f;
    id<MTLRenderPipelineState> rp = [g_mtlb_dev newRenderPipelineStateWithDescriptor:pd error:&err];
    [pd release]; [vs release]; [fs release]; [lib release];
    if (!rp) { g_mtlb_fill.failed = 1; logf_("metal: the fill's pipeline was not made: %s", err.localizedDescription.UTF8String); return nil; }
    const int slot = g_mtlb_fill.rp[0] ? 1 : 0;
    [g_mtlb_fill.rp[slot] release];
    g_mtlb_fill.rp[slot] = rp; g_mtlb_fill.fmt[slot] = f;
    if (!g_mtlb_fill.smp) g_mtlb_fill.smp = (id<MTLSamplerState>)(uintptr_t)mtl_sampler_make(1, 1);
    return rp;
}
static void mtl_host_fill(wb_cmd h, uint64_t img, uint32_t st, const float rgba[4], wb_img pic, const int32_t src[4], const int32_t dst[4]) {
    (void)st;
    MtlCmd* c = (MtlCmd*)(uintptr_t)h;
    id<MTLTexture> t = (id<MTLTexture>)(uintptr_t)img;
    if (!c || !t || !mtlb_can_open(c, "a fill")) return;
    mtlb_close(c);
    MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = t;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(rgba[0], rgba[1], rgba[2], rgba[3]);
    t_mtlb_own++;
    id<MTLRenderCommandEncoder> e = [c->cb renderCommandEncoderWithDescriptor:rp];
    t_mtlb_own--;
    id<MTLTexture> p = mtlb_img(pic);
    id<MTLRenderPipelineState> pipe = p ? mtlb_fill_pipe(t.pixelFormat) : nil;
    if (pipe) {
        const float tw = (float)t.width, th = (float)t.height, pw = (float)p.width, ph = (float)p.height;
        // Clip space: x right, y up; a picture's rows go down.
        const float box[8] = {2.0f * dst[0] / tw - 1.0f, 1.0f - 2.0f * dst[1] / th, 2.0f * dst[2] / tw - 1.0f, 1.0f - 2.0f * dst[3] / th,
                              src[0] / pw, src[1] / ph, src[2] / pw, src[3] / ph};
        [e setRenderPipelineState:pipe];
        [e setVertexBytes:box length:sizeof box atIndex:0];
        [e setFragmentTexture:p atIndex:0];
        [e setFragmentSamplerState:g_mtlb_fill.smp atIndex:0];
        [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    }
    [e endEncoding];
}
// An image of ours drawn over the whole of another of ours: the fill's pipeline on a pass of our own.
static void mtl_blit_img(wb_cmd h, wb_img src, wb_img dst, uint32_t w, uint32_t hgt) {
    (void)w; (void)hgt;
    MtlCmd* c = (MtlCmd*)(uintptr_t)h;
    id<MTLTexture> s = mtlb_img(src), t = mtlb_img(dst);
    if (!c || !s || !t || !mtlb_can_open(c, "a draw of one image into another")) return;
    id<MTLRenderPipelineState> pipe = mtlb_fill_pipe(t.pixelFormat);
    if (!pipe) return;
    mtlb_close(c);
    MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = t;
    rp.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    t_mtlb_own++;
    id<MTLRenderCommandEncoder> e = [c->cb renderCommandEncoderWithDescriptor:rp];
    static const float box[8] = {-1.0f, 1.0f, 1.0f, -1.0f, 0.0f, 0.0f, 1.0f, 1.0f};
    [e setRenderPipelineState:pipe];
    [e setVertexBytes:box length:sizeof box atIndex:0];
    [e setFragmentTexture:s atIndex:0];
    [e setFragmentSamplerState:g_mtlb_fill.smp atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    [e endEncoding];
    t_mtlb_own--;
}
