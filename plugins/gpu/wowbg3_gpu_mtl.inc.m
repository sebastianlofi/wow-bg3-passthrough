// wowbg3_gpu_mtl.inc.m: the GPU layer's table on Metal (wowbg3_gpu.h), for the Metal plugin. Included by
// plugins/capture/wowbg3_capture.c where the Vulkan backend is included on Linux; the half that needs the layer's
// record of BG3's state is wowbg3_gpu_mtl_host.inc.m, included where the Vulkan host's is.
//
// How the table's terms land on Metal:
//   * A shader is the Metal source tools/gen_msl.py made from the feature's SPIR-V, found by that SPIR-V's sha256
//     (each generated file records it) and compiled at run time. A binding keeps its number as its Metal index
//     (buffers, textures and samplers each count on their own); push constants are buffer MTLB_PUSH; vertex
//     buffer binding b is buffer MTLB_VB + b.
//   * A set is a list of what each binding holds; binding it sets those buffers, textures and samplers on the
//     encoder for the stages its layout names.
//   * A command context is one of BG3's command buffers (with BG3's encoder while BG3 has one open: our draws
//     inside BG3's pass go on that) or a command buffer of ours on BG3's queue. Our passes, compute steps and
//     copies open their own encoder on it and close it when another kind is needed; none can be opened while
//     BG3 has an encoder open on that command buffer.
//   * Metal orders reads and writes itself: barriers and image states do nothing. Timestamps: none (query_make 0).
// Built without ARC, like the plugin.
#import <Metal/Metal.h>
#import <CommonCrypto/CommonDigest.h>
#include <stdatomic.h>
#include <sys/mman.h>

#define MTLB_PUSH 30
#define MTLB_VB 20

// The host gives these before the first table call (mtlb_start): BG3's device, and the generated shaders' sources.
typedef struct { const unsigned char* src; unsigned int len; } MtlbSource;
static id<MTLDevice> g_mtlb_dev;
static const MtlbSource* g_mtlb_src;
static uint32_t g_mtlb_nsrc;
static id<MTLLibrary>* g_mtlb_lib;   // one a source, compiled when first used
static pthread_mutex_t g_mtlb_m = PTHREAD_MUTEX_INITIALIZER;
// Above zero while this backend makes an encoder of its own: the host's hooks on BG3's Metal calls leave those be.
static __thread int t_mtlb_own;
static void mtlb_start(id<MTLDevice> dev, const MtlbSource* src, uint32_t n) {
    g_mtlb_dev = dev; g_mtlb_src = src; g_mtlb_nsrc = n;
    g_mtlb_lib = calloc(n ? n : 1, sizeof *g_mtlb_lib);
}

// ---- BG3's constants given as bytes (setVertexBytes, setFragmentBytes, setBytes)
// Metal copies such bytes into the command buffer and keeps no buffer the layer could read later, where the Vulkan
// game binds a uniform buffer. The host copies each block here as BG3 hands it over and gives the binding a handle of
// this ring (wb_host_slot.res, host_buf): the layer's CPU readers read the copy (buf_cpu), a set of ours that binds
// it gets the same bytes again (setBytes), and BG3's state after a draw of ours is put back from it. A handle is odd
// (an Objective-C object is never at an odd address, so no path takes it for an MTLBuffer) and carries the block's
// sequence number: once the ring has gone round (MTLB_BYTES bytes of later blocks, several frames) the handle reads
// as gone. The ring is mapped once and never unmapped, so a stale handle never reads unmapped memory.
#define MTLB_BYTES (16u << 20)
#define MTLB_BYTES_MAX (64u << 10)   // a block larger than this is not kept (Metal's own limit is 4 KB)
static uint8_t* g_mtlb_bytes;
static _Atomic uint64_t g_mtlb_bytes_at;   // bytes handed out so far (its remainder by MTLB_BYTES: where the next goes)
typedef struct { uint64_t seq; uint32_t n, pad; } MtlbBytesHead;   // before each block, 16 bytes
static uint64_t mtlb_bytes_put(const void* p, NSUInteger n) {
    if (!p || !n || n > MTLB_BYTES_MAX) return 0;
    if (!g_mtlb_bytes) {
        pthread_mutex_lock(&g_mtlb_m);
        if (!g_mtlb_bytes) {
            void* m = mmap(NULL, MTLB_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
            if (m != MAP_FAILED) __atomic_store_n(&g_mtlb_bytes, (uint8_t*)m, __ATOMIC_RELEASE);
        }
        pthread_mutex_unlock(&g_mtlb_m);
        if (!g_mtlb_bytes) return 0;
    }
    const uint64_t need = sizeof(MtlbBytesHead) + ((n + 15) & ~(uint64_t)15);
    uint64_t at = atomic_load(&g_mtlb_bytes_at), off;
    for (;;) {   // a block never wraps: one that would cross the end starts at the ring's start
        off = at % MTLB_BYTES;
        const uint64_t next = off + need > MTLB_BYTES ? at + (MTLB_BYTES - off) + need : at + need;
        if (atomic_compare_exchange_weak(&g_mtlb_bytes_at, &at, next)) { if (off + need > MTLB_BYTES) { at += MTLB_BYTES - off; off = 0; } break; }
    }
    const uint64_t seq = at / 16 + 1;
    MtlbBytesHead* h = (MtlbBytesHead*)(g_mtlb_bytes + off);
    memcpy(h + 1, p, n);
    h->n = (uint32_t)n;
    __atomic_store_n(&h->seq, seq, __ATOMIC_RELEASE);
    return seq << 21 | (off >> 4) << 1 | 1;   // 20 bits of 16-byte place (16 MB), the sequence above them
}
// The bytes of a handle from offset `off` on, and how many there are; NULL when gone or not a handle of the ring.
static const uint8_t* mtlb_bytes_get(uint64_t h, uint64_t off, uint64_t* left) {
    if (!(h & 1) || !g_mtlb_bytes) return NULL;
    const uint64_t place = ((h >> 1) & 0xfffffu) << 4, seq = h >> 21;
    if (place + sizeof(MtlbBytesHead) > MTLB_BYTES) return NULL;
    const MtlbBytesHead* hd = (const MtlbBytesHead*)(g_mtlb_bytes + place);
    if (__atomic_load_n(&hd->seq, __ATOMIC_ACQUIRE) != seq || hd->n > MTLB_BYTES_MAX || off >= hd->n) return NULL;
    if (left) *left = hd->n - off;
    return (const uint8_t*)(hd + 1) + off;
}

// ---- formats
static MTLPixelFormat mtlb_fmt(wb_format f) {
    switch (f) {
    case WB_FMT_RGBA8: return MTLPixelFormatRGBA8Unorm;           case WB_FMT_BGRA8: return MTLPixelFormatBGRA8Unorm;
    case WB_FMT_RGBA8_SRGB: return MTLPixelFormatRGBA8Unorm_sRGB; case WB_FMT_BGRA8_SRGB: return MTLPixelFormatBGRA8Unorm_sRGB;
    case WB_FMT_RGB10A2: return MTLPixelFormatRGB10A2Unorm;       case WB_FMT_RG11B10F: return MTLPixelFormatRG11B10Float;
    case WB_FMT_RGBA16F: return MTLPixelFormatRGBA16Float;        case WB_FMT_RGBA32F: return MTLPixelFormatRGBA32Float;
    case WB_FMT_R32F: return MTLPixelFormatR32Float;              case WB_FMT_RG16F: return MTLPixelFormatRG16Float;
    case WB_FMT_R8: return MTLPixelFormatR8Unorm;                 case WB_FMT_RG8: return MTLPixelFormatRG8Unorm;
    case WB_FMT_R32U: return MTLPixelFormatR32Uint;               case WB_FMT_D32F: return MTLPixelFormatDepth32Float;
    case WB_FMT_D32F_S8: return MTLPixelFormatDepth32Float_Stencil8;
    case WB_FMT_D24_S8: return MTLPixelFormatDepth32Float_Stencil8;   // Apple GPUs have no 24-bit depth
    case WB_FMT_D24X8: return MTLPixelFormatDepth32Float;
    case WB_FMT_D16: return MTLPixelFormatDepth16Unorm;
    default: return MTLPixelFormatInvalid;
    }
}
// The table's name for a pixel format of BG3's (WB_FMT_OTHER: none; the Metal value travels beside it).
static wb_format mtlb_wb_fmt(MTLPixelFormat f) {
    static const wb_format all[] = {WB_FMT_RGBA8, WB_FMT_BGRA8, WB_FMT_RGBA8_SRGB, WB_FMT_BGRA8_SRGB, WB_FMT_RGB10A2, WB_FMT_RG11B10F, WB_FMT_RGBA16F,
        WB_FMT_RGBA32F, WB_FMT_R32F, WB_FMT_RG16F, WB_FMT_R8, WB_FMT_RG8, WB_FMT_R32U, WB_FMT_D32F, WB_FMT_D32F_S8, WB_FMT_D16};
    for (size_t k = 0; k < sizeof all / sizeof all[0]; k++) if (mtlb_fmt(all[k]) == f) return all[k];
    return WB_FMT_OTHER;
}
static int mtlb_is_depth(MTLPixelFormat f) {
    return f == MTLPixelFormatDepth32Float || f == MTLPixelFormatDepth32Float_Stencil8 || f == MTLPixelFormatDepth16Unorm;
}
static int mtlb_has_stencil(MTLPixelFormat f) { return f == MTLPixelFormatDepth32Float_Stencil8 || f == MTLPixelFormatStencil8; }
// Bytes a texel takes in a copy to a buffer (a depth image: its depth).
static uint32_t mtlb_texel_bytes(MTLPixelFormat f) {
    switch (f) {
    case MTLPixelFormatR8Unorm: return 1;
    case MTLPixelFormatRG8Unorm: case MTLPixelFormatDepth16Unorm: case MTLPixelFormatR16Float: return 2;
    case MTLPixelFormatRGBA16Float: case MTLPixelFormatRG32Float: return 8;
    case MTLPixelFormatRGBA32Float: return 16;
    default: return 4;
    }
}
static MTLVertexFormat mtlb_vfmt(wb_format f) {
    switch (f) {
    case WB_FMT_RGBA32F: return MTLVertexFormatFloat4;   case WB_FMT_RGB32F: return MTLVertexFormatFloat3;
    case WB_FMT_R32F: return MTLVertexFormatFloat;       case WB_FMT_RG16F: return MTLVertexFormatHalf2;
    case WB_FMT_RGBA16F: return MTLVertexFormatHalf4;    case WB_FMT_RGBA8: return MTLVertexFormatUCharNormalized;
    case WB_FMT_R32U: return MTLVertexFormatUInt;
    default: return MTLVertexFormatInvalid;
    }
}
static MTLCompareFunction mtlb_cmp(wb_cmp c) { return (MTLCompareFunction)c; }  // same order as MTLCompareFunction
static MTLBlendFactor mtlb_bf(wb_bf f) {
    static const MTLBlendFactor m[] = {MTLBlendFactorZero, MTLBlendFactorOne, MTLBlendFactorSourceAlpha, MTLBlendFactorOneMinusSourceAlpha,
        MTLBlendFactorDestinationAlpha, MTLBlendFactorOneMinusDestinationAlpha, MTLBlendFactorSourceColor, MTLBlendFactorDestinationColor,
        MTLBlendFactorBlendColor, MTLBlendFactorOneMinusBlendColor};
    return m[f];
}
static MTLBlendOperation mtlb_bop(wb_bop o) {
    static const MTLBlendOperation m[] = {MTLBlendOperationAdd, MTLBlendOperationSubtract, MTLBlendOperationReverseSubtract, MTLBlendOperationMin, MTLBlendOperationMax};
    return m[o];
}

// ---- resources
typedef struct { id<MTLBuffer> b; } MtlBuf;
typedef struct { id<MTLTexture> t; wb_img_desc d; } MtlImg;
static wb_buf mtl_buf_make(uint64_t bytes, uint32_t use) {
    if (!g_mtlb_dev || !bytes) return 0;
    MtlBuf* b = calloc(1, sizeof *b); if (!b) return 0;
    // Unified memory: a buffer the CPU reads or writes is shared; one it never touches is the GPU's own.
    t_mtlb_own++;   // ours: the host's record of BG3's buffers leaves it out
    b->b = [g_mtlb_dev newBufferWithLength:bytes options:(use & (WB_BUF_HOST | WB_BUF_HOST_BAR)) ? MTLResourceStorageModeShared : MTLResourceStorageModePrivate];
    t_mtlb_own--;
    if (!b->b) { free(b); return 0; }
    return (wb_buf)(uintptr_t)b;
}
static void* mtl_buf_map(wb_buf h) { MtlBuf* b = (MtlBuf*)(uintptr_t)h; return b && b->b.storageMode == MTLStorageModeShared ? b->b.contents : NULL; }
static void mtl_buf_free(wb_buf h) { MtlBuf* b = (MtlBuf*)(uintptr_t)h; if (!b) return; [b->b release]; free(b); }
static id<MTLBuffer> mtlb_buf(wb_buf h) { return h ? ((MtlBuf*)(uintptr_t)h)->b : nil; }
// Memory the plugin holds (page-aligned, a whole number of pages) as a buffer without a copy.
static wb_buf mtl_buf_wrap(void* p, uint64_t bytes, uint32_t use) {
    (void)use;
    if (!g_mtlb_dev || !p || !bytes) return 0;
    MtlBuf* b = calloc(1, sizeof *b); if (!b) return 0;
    t_mtlb_own++;
    b->b = [g_mtlb_dev newBufferWithBytesNoCopy:p length:bytes options:MTLResourceStorageModeShared deallocator:nil];
    t_mtlb_own--;
    if (!b->b) { free(b); return 0; }
    return (wb_buf)(uintptr_t)b;
}
static wb_img mtl_img_make(const wb_img_desc* x) {
    if (!g_mtlb_dev) return 0;
    MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:mtlb_fmt(x->fmt) width:x->w height:x->h mipmapped:NO];
    if (x->depth > 1) { td.textureType = MTLTextureType3D; td.depth = x->depth; }
    else if (x->layers > 1) { td.textureType = MTLTextureType2DArray; td.arrayLength = x->layers; }
    td.mipmapLevelCount = x->mips ? x->mips : 1;
    td.storageMode = MTLStorageModePrivate;
    td.usage = ((x->usage & (WB_USE_SAMPLED | WB_USE_MIXED | WB_USE_COPY_SRC)) ? MTLTextureUsageShaderRead : 0) |
               ((x->usage & WB_USE_STORAGE) ? MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite : 0) |
               ((x->usage & (WB_USE_COLOR | WB_USE_DEPTH)) ? MTLTextureUsageRenderTarget : 0) | MTLTextureUsagePixelFormatView;
    MtlImg* i = calloc(1, sizeof *i); if (!i) return 0;
    i->t = [g_mtlb_dev newTextureWithDescriptor:td];
    if (!i->t) { free(i); return 0; }
    i->d = *x;
    return (wb_img)(uintptr_t)i;
}
static void mtl_img_free(wb_img h) { MtlImg* i = (MtlImg*)(uintptr_t)h; if (!i) return; [i->t release]; free(i); }
static id<MTLTexture> mtlb_img(wb_img h) { return h ? ((MtlImg*)(uintptr_t)h)->t : nil; }
// A view is a texture: one mip of one layer of the image, seen in `fmt`.
static wb_view mtl_view_make(wb_img h, wb_format fmt, uint32_t mip, uint32_t layer) {
    MtlImg* i = (MtlImg*)(uintptr_t)h; if (!i) return 0;
    id<MTLTexture> v = [i->t newTextureViewWithPixelFormat:mtlb_fmt(fmt) textureType:MTLTextureType2D levels:NSMakeRange(mip, 1) slices:NSMakeRange(layer, 1)];
    return (wb_view)(uintptr_t)v;
}
// A view of BG3's whole texture (mtl_host_view) is that texture itself, not retained and tagged in bit 0 (objects are
// 16-byte aligned): view_free leaves it alone, and anything binding a view strips the tag (mtlb_view_tex).
#define MTLB_HOST_VIEW_TAG 1ull
static id<MTLTexture> mtlb_view_tex(uint64_t v) { return (id<MTLTexture>)(uintptr_t)(v & ~MTLB_HOST_VIEW_TAG); }
static void mtl_view_free(wb_view v) {
    if ((uint64_t)v & MTLB_HOST_VIEW_TAG) return;  // BG3's own texture: not ours to release
    [(id)(uintptr_t)v release];
}
static wb_sampler mtl_sampler_make(int linear, int clamp) {
    if (!g_mtlb_dev) return 0;
    MTLSamplerDescriptor* sd = [[MTLSamplerDescriptor alloc] init];
    sd.minFilter = sd.magFilter = linear ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
    sd.sAddressMode = sd.tAddressMode = sd.rAddressMode = clamp ? MTLSamplerAddressModeClampToEdge : MTLSamplerAddressModeRepeat;
    id<MTLSamplerState> s = [g_mtlb_dev newSamplerStateWithDescriptor:sd];
    [sd release];
    return (wb_sampler)(uintptr_t)s;
}

// ---- shaders: the generated source of a SPIR-V module, by the module's sha256
static id<MTLFunction> mtlb_function(const wb_shader* s) {
    if (!s->spv || !s->spv_bytes || !g_mtlb_dev) return nil;
    unsigned char dg[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(s->spv, (CC_LONG)s->spv_bytes, dg);
    char hex[2 * CC_SHA256_DIGEST_LENGTH + 1];
    for (int k = 0; k < CC_SHA256_DIGEST_LENGTH; k++) snprintf(hex + 2 * k, 3, "%02x", dg[k]);
    for (uint32_t k = 0; k < g_mtlb_nsrc; k++) {
        const char* src = (const char*)g_mtlb_src[k].src;
        const size_t head = g_mtlb_src[k].len < 600 ? g_mtlb_src[k].len : 600;
        const char* at = memmem(src, head, hex, 2 * CC_SHA256_DIGEST_LENGTH);
        if (!at) continue;
        // "Entry point: <name>."
        static const char tag[] = "Entry point: ";
        const char* e = memmem(src, head, tag, sizeof tag - 1);
        char name[96] = {0};
        if (e) { e += sizeof tag - 1; size_t n = 0; while (n < sizeof name - 1 && e + n < src + head && e[n] != '.' && e[n] != '\n') { name[n] = e[n]; n++; } }
        pthread_mutex_lock(&g_mtlb_m);
        if (!g_mtlb_lib[k]) {
            NSError* err = nil;
            NSString* text = [[NSString alloc] initWithBytes:src length:g_mtlb_src[k].len encoding:NSUTF8StringEncoding];
            g_mtlb_lib[k] = [g_mtlb_dev newLibraryWithSource:text options:nil error:&err];
            [text release];
            if (!g_mtlb_lib[k]) logf_("metal: shader %s did not compile: %s", name, err.localizedDescription.UTF8String);
        }
        id<MTLLibrary> lib = g_mtlb_lib[k];
        pthread_mutex_unlock(&g_mtlb_m);
        if (!lib) return nil;
        id<MTLFunction> fn = [lib newFunctionWithName:[NSString stringWithUTF8String:name]];
        if (!fn) logf_("metal: no function %s in its generated source", name);
        return fn;
    }
    logf_("metal: no generated source for a shader (SPIR-V sha256 %s): run tools/gen_msl.py", hex);
    return nil;
}
// A compute shader's local size, from its SPIR-V (OpExecutionMode LocalSize); 1 1 1 when it has none.
static void mtlb_local_size(const wb_shader* s, uint32_t out[3]) {
    out[0] = out[1] = out[2] = 1;
    const uint32_t* w = s->spv; const size_t n = s->spv_bytes / 4;
    for (size_t i = 5; i < n; ) {
        const uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len) break;
        if (op == 16 && len >= 6 && w[i + 2] == 17) { out[0] = w[i + 3]; out[1] = w[i + 4]; out[2] = w[i + 5]; return; }
        i += len;
    }
}

// ---- layouts, pipelines, sets
#define MTLB_SLOTS 32
typedef struct { wb_binding b[MTLB_SLOTS]; uint8_t have[MTLB_SLOTS]; uint32_t push_bytes, push_stages; } MtlLayout;
typedef struct MtlPipe {
    int compute;
    id<MTLRenderPipelineState> rp; id<MTLDepthStencilState> ds; MTLCullMode cull; MTLWinding wind; MTLPrimitiveType prim; uint32_t stencil_ref;
    id<MTLComputePipelineState> cp; uint32_t local[3];
    MtlLayout* l;
    char what[40];   // the fragment (or compute) function's name, for the traced frame's GPU times
} MtlPipe;
// Set by the host: told the name of each pipeline of ours as it is bound.
static void (*g_mtlb_pipe_tap)(const char* what);
typedef struct { MtlLayout* l; wb_write w[MTLB_SLOTS]; uint8_t have[MTLB_SLOTS]; } MtlSet;
static wb_layout mtl_layout_make(const wb_layout_desc* d) {
    MtlLayout* l = calloc(1, sizeof *l); if (!l) return 0;
    for (uint32_t k = 0; k < d->n; k++) {
        if (d->b[k].binding >= MTLB_SLOTS) { logf_("metal: a layout's binding %u is past %d", d->b[k].binding, MTLB_SLOTS); free(l); return 0; }
        l->b[d->b[k].binding] = d->b[k]; l->have[d->b[k].binding] = 1;
    }
    l->push_bytes = d->push_bytes; l->push_stages = d->push_stages;
    return (wb_layout)(uintptr_t)l;
}
static MTLPixelFormat mtlb_sig_color(const wb_target_sig* t, uint32_t k) { return t->color[k] == WB_FMT_OTHER ? (MTLPixelFormat)t->api_color[k] : mtlb_fmt(t->color[k]); }
static MTLPixelFormat mtlb_sig_depth(const wb_target_sig* t) { return t->depth == WB_FMT_OTHER ? (MTLPixelFormat)t->api_depth : mtlb_fmt(t->depth); }
static wb_pipe mtl_pipe_make(const wb_pipe_desc* d) {
    if (!g_mtlb_dev) return 0;
    id<MTLFunction> vs = mtlb_function(&d->vs), fs = d->fs.spv ? mtlb_function(&d->fs) : nil;
    if (!vs || (d->fs.spv && !fs)) { [vs release]; [fs release]; return 0; }
    MTLRenderPipelineDescriptor* pd = [[MTLRenderPipelineDescriptor alloc] init];
    pd.vertexFunction = vs; pd.fragmentFunction = fs;
    if (d->nattrs) {
        MTLVertexDescriptor* vd = [MTLVertexDescriptor vertexDescriptor];
        for (uint32_t k = 0; k < d->nattrs; k++) {
            vd.attributes[d->attrs[k].location].format = mtlb_vfmt(d->attrs[k].fmt);
            vd.attributes[d->attrs[k].location].offset = d->attrs[k].offset;
            vd.attributes[d->attrs[k].location].bufferIndex = MTLB_VB + d->attrs[k].binding;
        }
        for (uint32_t k = 0; k < d->nvbufs; k++) {
            vd.layouts[MTLB_VB + d->vbufs[k].binding].stride = d->vbufs[k].stride;
            vd.layouts[MTLB_VB + d->vbufs[k].binding].stepFunction = d->vbufs[k].per_instance ? MTLVertexStepFunctionPerInstance : MTLVertexStepFunctionPerVertex;
        }
        pd.vertexDescriptor = vd;
    }
    for (uint32_t k = 0; k < d->target.ncolor && k < 8; k++) {
        MTLRenderPipelineColorAttachmentDescriptor* ca = pd.colorAttachments[k];
        ca.pixelFormat = mtlb_sig_color(&d->target, k);
        const wb_color_out* o = k < d->nout ? &d->out[k] : NULL;
        if (!o) { ca.writeMask = MTLColorWriteMaskAll; continue; }
        ca.writeMask = ((o->write_mask & 1) ? MTLColorWriteMaskRed : 0) | ((o->write_mask & 2) ? MTLColorWriteMaskGreen : 0) |
                       ((o->write_mask & 4) ? MTLColorWriteMaskBlue : 0) | ((o->write_mask & 8) ? MTLColorWriteMaskAlpha : 0);
        ca.blendingEnabled = o->blend != 0;
        if (o->blend) {
            ca.sourceRGBBlendFactor = mtlb_bf(o->src_c); ca.destinationRGBBlendFactor = mtlb_bf(o->dst_c); ca.rgbBlendOperation = mtlb_bop(o->op_c);
            ca.sourceAlphaBlendFactor = mtlb_bf(o->src_a); ca.destinationAlphaBlendFactor = mtlb_bf(o->dst_a); ca.alphaBlendOperation = mtlb_bop(o->op_a);
        }
    }
    const MTLPixelFormat df = d->target.depth != WB_FMT_NONE ? mtlb_sig_depth(&d->target) : MTLPixelFormatInvalid;
    if (df != MTLPixelFormatInvalid) { pd.depthAttachmentPixelFormat = df; if (mtlb_has_stencil(df)) pd.stencilAttachmentPixelFormat = df; }
    pd.rasterSampleCount = d->target.samples > 1 ? d->target.samples : 1;
    pd.inputPrimitiveTopology = d->topo == WB_TOPO_LINES ? MTLPrimitiveTopologyClassLine : d->topo == WB_TOPO_POINTS ? MTLPrimitiveTopologyClassPoint : MTLPrimitiveTopologyClassTriangle;
    NSError* err = nil;
    MtlPipe* p = calloc(1, sizeof *p);
    if (p) p->rp = [g_mtlb_dev newRenderPipelineStateWithDescriptor:pd error:&err];
    if (p) snprintf(p->what, sizeof p->what, "%s", (fs ? fs : vs).name.UTF8String);
    [pd release]; [vs release]; [fs release];
    if (!p || !p->rp) { logf_("metal: a pipeline was not made: %s", err ? err.localizedDescription.UTF8String : "no memory"); free(p); return 0; }
    MTLDepthStencilDescriptor* dd = [[MTLDepthStencilDescriptor alloc] init];
    dd.depthCompareFunction = d->depth_test ? mtlb_cmp(d->depth_cmp) : MTLCompareFunctionAlways;
    dd.depthWriteEnabled = d->depth_write != 0;
    if (d->stencil_test) {
        MTLStencilDescriptor* sd = [[MTLStencilDescriptor alloc] init];
        sd.stencilCompareFunction = mtlb_cmp(d->stencil_cmp); sd.readMask = d->stencil_read; sd.writeMask = d->stencil_write;
        dd.frontFaceStencil = sd; dd.backFaceStencil = sd;
        [sd release];
    }
    p->ds = [g_mtlb_dev newDepthStencilStateWithDescriptor:dd];
    [dd release];
    p->cull = d->cull_back ? MTLCullModeBack : MTLCullModeNone;
    // The generated vertex shaders turn clip y over, which turns the winding over with it.
    p->wind = d->front_ccw ? MTLWindingClockwise : MTLWindingCounterClockwise;
    p->prim = d->topo == WB_TOPO_TRIANGLE_STRIP ? MTLPrimitiveTypeTriangleStrip : d->topo == WB_TOPO_LINES ? MTLPrimitiveTypeLine :
              d->topo == WB_TOPO_POINTS ? MTLPrimitiveTypePoint : MTLPrimitiveTypeTriangle;
    p->stencil_ref = d->stencil_ref;
    p->l = (MtlLayout*)(uintptr_t)d->layout;
    return (wb_pipe)(uintptr_t)p;
}
static wb_pipe mtl_compute_make(const wb_compute_desc* d) {
    if (!g_mtlb_dev) return 0;
    id<MTLFunction> cs = mtlb_function(&d->cs);
    if (!cs) return 0;
    NSError* err = nil;
    MtlPipe* p = calloc(1, sizeof *p);
    if (p) p->cp = [g_mtlb_dev newComputePipelineStateWithFunction:cs error:&err];
    if (p) snprintf(p->what, sizeof p->what, "%s", cs.name.UTF8String);
    [cs release];
    if (!p || !p->cp) { logf_("metal: a compute pipeline was not made: %s", err ? err.localizedDescription.UTF8String : "no memory"); free(p); return 0; }
    p->compute = 1;
    mtlb_local_size(&d->cs, p->local);
    p->l = (MtlLayout*)(uintptr_t)d->layout;
    return (wb_pipe)(uintptr_t)p;
}
static void mtl_pipe_free(wb_pipe h) { MtlPipe* p = (MtlPipe*)(uintptr_t)h; if (!p) return; [p->rp release]; [p->ds release]; [p->cp release]; free(p); }
static wb_set mtl_set_make(wb_layout l) {
    MtlSet* s = calloc(1, sizeof *s); if (!s) return 0;
    s->l = (MtlLayout*)(uintptr_t)l;
    return (wb_set)(uintptr_t)s;
}
// What a set holds is kept by reference: our own objects live as long as the feature keeps them, BG3's as long as
// BG3 does (the features forget BG3's images when BG3 destroys them, ev_image_gone).
static void mtl_set_write(wb_set h, const wb_write* w, uint32_t n) {
    MtlSet* s = (MtlSet*)(uintptr_t)h; if (!s) return;
    for (uint32_t k = 0; k < n; k++) if (w[k].binding < MTLB_SLOTS) { s->w[w[k].binding] = w[k]; s->have[w[k].binding] = 1; }
}

// ---- command contexts
// The table's recording calls go through the same Metal methods the host has hooked: while one runs (t_mtlb_own) the
// host takes what is set on an encoder of BG3's as ours, not as BG3's own state.
typedef struct MtlCmd {
    id<MTLCommandBuffer> cb;             // BG3's (not retained: the host keeps this record with it), or ours while it records
    id<MTLCommandQueue> queue;           // ours: the queue it goes to
    int ours;
    int borrowed;                        // ours, recording into the command buffer of the present being hooked (cmd_begin_present)
    struct { id src, dst; uint64_t so, dof, n; } q[8]; int nq;   // buffer copies asked for while BG3 had an encoder open
    id host_enc; int host_kind;          // BG3's open encoder on it (1 render, 2 compute), given by the host
    id<MTLRenderCommandEncoder> r; id<MTLComputeCommandEncoder> c; id<MTLBlitCommandEncoder> b;   // ours, open
    MtlPipe* pipe;
} MtlCmd;
typedef struct { pthread_mutex_t m; pthread_cond_t cv; int signalled; } MtlFence;
static void mtlb_close(MtlCmd* c) {
    if (c->r) { [c->r endEncoding]; c->r = nil; }
    if (c->c) { [c->c endEncoding]; c->c = nil; }
    if (c->b) { [c->b endEncoding]; c->b = nil; }
}
static id<MTLRenderCommandEncoder> mtlb_render(MtlCmd* c) { return c->r ? c->r : c->host_kind == 1 ? (id<MTLRenderCommandEncoder>)c->host_enc : nil; }
// An encoder of ours cannot be opened while BG3 has one open on the command buffer.
static int mtlb_can_open(MtlCmd* c, const char* what) {
    if (!c->host_enc) return 1;
    static atomic_int said;
    if (atomic_fetch_add(&said, 1) < 8) logf_("metal: %s asked for while BG3 has an encoder open on that command buffer: skipped", what);
    return 0;
}
static id<MTLComputeCommandEncoder> mtlb_compute(MtlCmd* c) {
    if (c->c) return c->c;
    if (c->host_kind == 2) return (id<MTLComputeCommandEncoder>)c->host_enc;
    if (!mtlb_can_open(c, "a compute step")) return nil;
    mtlb_close(c);
    t_mtlb_own++;
    c->c = [c->cb computeCommandEncoder];
    t_mtlb_own--;
    return c->c;
}
static id<MTLBlitCommandEncoder> mtlb_blit(MtlCmd* c) {
    if (c->b) return c->b;
    if (!mtlb_can_open(c, "a copy")) return nil;
    mtlb_close(c);
    t_mtlb_own++;
    c->b = [c->cb blitCommandEncoder];
    t_mtlb_own--;
    return c->b;
}
static void mtl_bind_pipe_(wb_cmd h, wb_pipe ph) {
    MtlCmd* c = (MtlCmd*)(uintptr_t)h; MtlPipe* p = (MtlPipe*)(uintptr_t)ph;
    if (!c || !p) return;
    c->pipe = p;
    if (g_mtlb_pipe_tap) g_mtlb_pipe_tap(p->what);
    if (p->compute) { [mtlb_compute(c) setComputePipelineState:p->cp]; return; }
    id<MTLRenderCommandEncoder> e = mtlb_render(c);
    [e setRenderPipelineState:p->rp];
    [e setDepthStencilState:p->ds];
    [e setCullMode:p->cull];
    [e setFrontFacingWinding:p->wind];
    [e setStencilReferenceValue:p->stencil_ref];
}
static void mtl_bind_pipe(wb_cmd h, wb_pipe ph) { t_mtlb_own++; mtl_bind_pipe_(h, ph); t_mtlb_own--; }
static void mtlb_apply(MtlCmd* c, const MtlSet* s, const uint32_t* offs, uint32_t noffs) {
    const MtlLayout* l = s->l;
    // A set is a compute step's when its layout says so (a set may be bound before its pipeline).
    int compute = 0;
    for (uint32_t b = 0; b < MTLB_SLOTS; b++) if (l->have[b] && (l->b[b].stages & WB_STAGE_COMPUTE)) compute = 1;
    id<MTLRenderCommandEncoder> re = compute ? nil : mtlb_render(c);
    id<MTLComputeCommandEncoder> ce = compute ? mtlb_compute(c) : nil;
    uint32_t dyn = 0;
    for (uint32_t b = 0; b < MTLB_SLOTS; b++) {
        if (!l->have[b]) continue;
        const wb_bind_kind kind = l->b[b].kind;
        const uint32_t st = l->b[b].stages;
        uint64_t extra = 0;
        if (kind == WB_BIND_UNIFORM_DYN || kind == WB_BIND_STORAGE_DYN) { if (dyn < noffs) extra = offs[dyn]; dyn++; }
        if (!s->have[b]) continue;
        const wb_write* w = &s->w[b];
        if (kind == WB_BIND_UNIFORM || kind == WB_BIND_STORAGE || kind == WB_BIND_UNIFORM_DYN || kind == WB_BIND_STORAGE_DYN) {
            if (!w->buf && (w->host_buf & 1)) {   // constants BG3 gave as bytes: the same bytes again
                uint64_t n = 0;
                const uint8_t* p = mtlb_bytes_get(w->host_buf, w->off + extra, &n);
                if (!p) { static atomic_int said; if (!atomic_fetch_add(&said, 1)) logf_("metal: a set of ours names BG3's bytes constants that are gone: not bound"); continue; }
                if (ce) [ce setBytes:p length:n atIndex:b];
                if (re && (st & WB_STAGE_VERTEX)) [re setVertexBytes:p length:n atIndex:b];
                if (re && (st & WB_STAGE_FRAGMENT)) [re setFragmentBytes:p length:n atIndex:b];
                continue;
            }
            id<MTLBuffer> buf = w->buf ? mtlb_buf(w->buf) : (id<MTLBuffer>)(uintptr_t)w->host_buf;
            if (!buf) continue;
            if (ce) [ce setBuffer:buf offset:w->off + extra atIndex:b];
            if (re && (st & WB_STAGE_VERTEX)) [re setVertexBuffer:buf offset:w->off + extra atIndex:b];
            if (re && (st & WB_STAGE_FRAGMENT)) [re setFragmentBuffer:buf offset:w->off + extra atIndex:b];
            continue;
        }
        if (kind == WB_BIND_TEXTURE || kind == WB_BIND_STORAGE_IMAGE || kind == WB_BIND_TEXTURE_SAMPLER) {
            id<MTLTexture> t = mtlb_view_tex(w->view ? (uint64_t)w->view : (uint64_t)w->host_view);
            if (t) {
                if (ce) [ce setTexture:t atIndex:b];
                if (re && (st & WB_STAGE_VERTEX)) [re setVertexTexture:t atIndex:b];
                if (re && (st & WB_STAGE_FRAGMENT)) [re setFragmentTexture:t atIndex:b];
            }
        }
        if (kind == WB_BIND_SAMPLER || kind == WB_BIND_TEXTURE_SAMPLER) {
            id<MTLSamplerState> sm = (id<MTLSamplerState>)(uintptr_t)(w->sampler ? w->sampler : w->host_sampler);
            if (sm) {
                if (ce) [ce setSamplerState:sm atIndex:b];
                if (re && (st & WB_STAGE_VERTEX)) [re setVertexSamplerState:sm atIndex:b];
                if (re && (st & WB_STAGE_FRAGMENT)) [re setFragmentSamplerState:sm atIndex:b];
            }
        }
    }
}
static void mtl_bind_set_(wb_cmd h, wb_layout l, uint32_t index, wb_set s) {
    (void)l;
    if (index) { static atomic_int said; if (!atomic_fetch_add(&said, 1)) logf_("metal: a set bound at index %u (the features bind one set, at 0)", index); return; }
    if (h && s) mtlb_apply((MtlCmd*)(uintptr_t)h, (const MtlSet*)(uintptr_t)s, NULL, 0);
}
static void mtl_bind_set(wb_cmd h, wb_layout l, uint32_t index, wb_set s) { t_mtlb_own++; mtl_bind_set_(h, l, index, s); t_mtlb_own--; }
static void mtl_bind_set_dyn_(wb_cmd h, wb_layout l, uint32_t index, wb_set s, const uint32_t* offs, uint32_t n) {
    (void)l; (void)index;
    if (h && s) mtlb_apply((MtlCmd*)(uintptr_t)h, (const MtlSet*)(uintptr_t)s, offs, n);
}
static void mtl_bind_set_dyn(wb_cmd h, wb_layout l, uint32_t index, wb_set s, const uint32_t* offs, uint32_t n) { t_mtlb_own++; mtl_bind_set_dyn_(h, l, index, s, offs, n); t_mtlb_own--; }
static void mtl_push_(wb_cmd h, wb_layout l, uint32_t stages, uint32_t off, uint32_t bytes, const void* data) {
    MtlCmd* c = (MtlCmd*)(uintptr_t)h; (void)l;
    if (!c) return;
    // The generated shaders read the whole push block from one buffer: bytes before `off` are zero unless the
    // feature pushes from 0, as all of them do.
    uint8_t blk[256] = {0};
    if (off + bytes > sizeof blk) return;
    memcpy(blk + off, data, bytes);
    if (stages & WB_STAGE_COMPUTE) { [mtlb_compute(c) setBytes:blk length:off + bytes atIndex:MTLB_PUSH]; return; }
    id<MTLRenderCommandEncoder> e = mtlb_render(c);
    if (stages & WB_STAGE_VERTEX) [e setVertexBytes:blk length:off + bytes atIndex:MTLB_PUSH];
    if (stages & WB_STAGE_FRAGMENT) [e setFragmentBytes:blk length:off + bytes atIndex:MTLB_PUSH];
}
static void mtl_push(wb_cmd h, wb_layout l, uint32_t stages, uint32_t off, uint32_t bytes, const void* data) { t_mtlb_own++; mtl_push_(h, l, stages, off, bytes, data); t_mtlb_own--; }
static void mtl_bind_vbuf_(wb_cmd h, uint32_t binding, wb_buf b, uint64_t off) { MtlCmd* c = (MtlCmd*)(uintptr_t)h; if (c) [mtlb_render(c) setVertexBuffer:mtlb_buf(b) offset:off atIndex:MTLB_VB + binding]; }
static void mtl_bind_vbuf(wb_cmd h, uint32_t binding, wb_buf b, uint64_t off) { t_mtlb_own++; mtl_bind_vbuf_(h, binding, b, off); t_mtlb_own--; }
static void mtl_viewport_(wb_cmd h, float x, float y, float w, float hh) { MtlCmd* c = (MtlCmd*)(uintptr_t)h; if (c) [mtlb_render(c) setViewport:(MTLViewport){x, y, w, hh, 0.0, 1.0}]; }
static void mtl_viewport(wb_cmd h, float x, float y, float w, float hh) { t_mtlb_own++; mtl_viewport_(h, x, y, w, hh); t_mtlb_own--; }
static void mtl_scissor_(wb_cmd h, int32_t x, int32_t y, uint32_t w, uint32_t hh) { MtlCmd* c = (MtlCmd*)(uintptr_t)h; if (c) [mtlb_render(c) setScissorRect:(MTLScissorRect){(NSUInteger)(x < 0 ? 0 : x), (NSUInteger)(y < 0 ? 0 : y), w, hh}]; }
static void mtl_scissor(wb_cmd h, int32_t x, int32_t y, uint32_t w, uint32_t hh) { t_mtlb_own++; mtl_scissor_(h, x, y, w, hh); t_mtlb_own--; }
static void mtl_blend_const_(wb_cmd h, const float v[4]) { MtlCmd* c = (MtlCmd*)(uintptr_t)h; if (c) [mtlb_render(c) setBlendColorRed:v[0] green:v[1] blue:v[2] alpha:v[3]]; }
static void mtl_blend_const(wb_cmd h, const float v[4]) { t_mtlb_own++; mtl_blend_const_(h, v); t_mtlb_own--; }
static void mtl_draw_(wb_cmd h, uint32_t vertices, uint32_t instances, uint32_t first_vertex, uint32_t first_instance) {
    MtlCmd* c = (MtlCmd*)(uintptr_t)h;
    if (!c || !c->pipe || c->pipe->compute) return;
    [mtlb_render(c) drawPrimitives:c->pipe->prim vertexStart:first_vertex vertexCount:vertices instanceCount:instances baseInstance:first_instance];
}
static void mtl_draw(wb_cmd h, uint32_t vertices, uint32_t instances, uint32_t first_vertex, uint32_t first_instance) { t_mtlb_own++; mtl_draw_(h, vertices, instances, first_vertex, first_instance); t_mtlb_own--; }
static void mtl_dispatch_(wb_cmd h, uint32_t x, uint32_t y, uint32_t z) {
    MtlCmd* c = (MtlCmd*)(uintptr_t)h;
    if (!c || !c->pipe || !c->pipe->compute) return;
    [mtlb_compute(c) dispatchThreadgroups:MTLSizeMake(x, y, z) threadsPerThreadgroup:MTLSizeMake(c->pipe->local[0], c->pipe->local[1], c->pipe->local[2])];
}
static void mtl_dispatch(wb_cmd h, uint32_t x, uint32_t y, uint32_t z) { t_mtlb_own++; mtl_dispatch_(h, x, y, z); t_mtlb_own--; }
// An attachment's texture: a view (ours, or one the host handed out for BG3's image), else our image itself.
static id<MTLTexture> mtlb_target(const wb_attach* a) { return a->view ? mtlb_view_tex((uint64_t)a->view) : mtlb_img(a->img); }
static void mtl_pass_begin(wb_cmd h, const wb_attach* color, uint32_t ncolor, const wb_attach* depth) {
    MtlCmd* c = (MtlCmd*)(uintptr_t)h;
    if (!c || !mtlb_can_open(c, "a pass")) return;
    mtlb_close(c);
    MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
    for (uint32_t k = 0; k < ncolor; k++) {
        rp.colorAttachments[k].texture = mtlb_target(&color[k]);
        rp.colorAttachments[k].loadAction = color[k].load == WB_LOAD_CLEAR ? MTLLoadActionClear : color[k].load == WB_LOAD_KEEP ? MTLLoadActionLoad : MTLLoadActionDontCare;
        rp.colorAttachments[k].storeAction = color[k].store == WB_STORE_KEEP ? MTLStoreActionStore : MTLStoreActionDontCare;
        rp.colorAttachments[k].clearColor = MTLClearColorMake(color[k].clear[0], color[k].clear[1], color[k].clear[2], color[k].clear[3]);
    }
    if (depth) {
        id<MTLTexture> t = mtlb_target(depth);
        rp.depthAttachment.texture = t;
        rp.depthAttachment.loadAction = depth->load == WB_LOAD_CLEAR ? MTLLoadActionClear : depth->load == WB_LOAD_KEEP ? MTLLoadActionLoad : MTLLoadActionDontCare;
        rp.depthAttachment.storeAction = depth->store == WB_STORE_KEEP ? MTLStoreActionStore : MTLStoreActionDontCare;
        rp.depthAttachment.clearDepth = depth->clear[0];
        if (mtlb_has_stencil(t.pixelFormat)) {
            rp.stencilAttachment.texture = t;
            rp.stencilAttachment.loadAction = MTLLoadActionLoad;
            rp.stencilAttachment.storeAction = MTLStoreActionStore;
        }
    }
    t_mtlb_own++;
    c->r = [c->cb renderCommandEncoderWithDescriptor:rp];
    t_mtlb_own--;
}
static void mtl_pass_end(wb_cmd h) { MtlCmd* c = (MtlCmd*)(uintptr_t)h; if (c && c->r) { [c->r endEncoding]; c->r = nil; } }
static void mtl_barrier_img(wb_cmd c, wb_img i, wb_state from, wb_state to) { (void)c; (void)i; (void)from; (void)to; }
static void mtl_barrier_buf(wb_cmd c, wb_buf b, wb_state from, wb_state to) { (void)c; (void)b; (void)from; (void)to; }
static void mtl_barrier_all(wb_cmd c, wb_state to) { (void)c; (void)to; }
static void mtl_query_reset(wb_cmd c, wb_query q, uint32_t first, uint32_t n) { (void)c; (void)q; (void)first; (void)n; }
static wb_query mtl_query_make(uint32_t n) { (void)n; return 0; }
static void mtl_timestamp(wb_cmd c, wb_query q, uint32_t slot, int begin) { (void)c; (void)q; (void)slot; (void)begin; }
static int mtl_query_read(wb_query q, uint32_t first, uint32_t n, uint64_t* ns) { (void)q; (void)first; (void)n; (void)ns; return -1; }
static uint32_t mtl_push_limit(void) { return 256; }

// ---- copies
static void mtlb_tex_tex(MtlCmd* c, id<MTLTexture> s, id<MTLTexture> d, uint32_t w, uint32_t hh) {
    if (!s || !d) return;
    [mtlb_blit(c) copyFromTexture:s sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, hh, 1)
                        toTexture:d destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
}
static void mtlb_tex_buf(MtlCmd* c, id<MTLTexture> s, uint32_t mip, uint32_t layer, uint32_t w, uint32_t hh, uint32_t depth, id<MTLBuffer> d, uint64_t off) {
    if (!s || !d) return;
    const MTLPixelFormat f = s.pixelFormat;
    const uint32_t bpp = mtlb_texel_bytes(f);
    [mtlb_blit(c) copyFromTexture:s sourceSlice:layer sourceLevel:mip sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, hh, depth ? depth : 1)
                         toBuffer:d destinationOffset:off destinationBytesPerRow:(NSUInteger)w * bpp destinationBytesPerImage:(NSUInteger)w * bpp * hh
                          options:mtlb_has_stencil(f) ? MTLBlitOptionDepthFromDepthStencil : MTLBlitOptionNone];
}
static void mtlb_buf_tex(MtlCmd* c, id<MTLBuffer> s, id<MTLTexture> d, uint32_t w, uint32_t hh) {
    if (!s || !d) return;
    const uint32_t bpp = mtlb_texel_bytes(d.pixelFormat);
    [mtlb_blit(c) copyFromBuffer:s sourceOffset:0 sourceBytesPerRow:(NSUInteger)w * bpp sourceBytesPerImage:(NSUInteger)w * bpp * hh sourceSize:MTLSizeMake(w, hh, 1)
                       toTexture:d destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
}
static void mtl_copy_img(wb_cmd h, wb_img s, wb_img d, uint32_t w, uint32_t hh) { if (h) mtlb_tex_tex((MtlCmd*)(uintptr_t)h, mtlb_img(s), mtlb_img(d), w, hh); }
static void mtl_copy_img_buf(wb_cmd h, wb_img s, wb_buf d, uint64_t off, uint32_t w, uint32_t hh) { if (h) mtlb_tex_buf((MtlCmd*)(uintptr_t)h, mtlb_img(s), 0, 0, w, hh, 1, mtlb_buf(d), off); }
// Bytes from one buffer to another. While BG3 has an encoder open on the command buffer the copy waits for that
// encoder's end (mtlb_host_ended): it then runs before BG3's next encoder.
static void mtlb_buf_buf(MtlCmd* c, id<MTLBuffer> s, uint64_t so, id<MTLBuffer> d, uint64_t dof, uint64_t n) {
    if (!c || !s || !d) return;
    if (c->host_enc) {
        if (c->nq < 8) { c->q[c->nq].src = [s retain]; c->q[c->nq].dst = [d retain]; c->q[c->nq].so = so; c->q[c->nq].dof = dof; c->q[c->nq].n = n; c->nq++; }
        else { static atomic_int said; if (!atomic_fetch_add(&said, 1)) logf_("metal: more than 8 copies waiting for BG3's encoder to end: dropped"); }
        return;
    }
    [mtlb_blit(c) copyFromBuffer:s sourceOffset:so toBuffer:d destinationOffset:dof size:n];
}
// The host: BG3 ended the encoder it had open on this command buffer.
static void mtlb_host_ended(MtlCmd* c) {
    c->host_enc = nil; c->host_kind = 0;
    if (!c->nq) return;
    id<MTLBlitCommandEncoder> b = mtlb_blit(c);
    for (int k = 0; k < c->nq; k++) {
        [b copyFromBuffer:c->q[k].src sourceOffset:c->q[k].so toBuffer:c->q[k].dst destinationOffset:c->q[k].dof size:c->q[k].n];
        [c->q[k].src release]; [c->q[k].dst release];
    }
    c->nq = 0;
    mtlb_close(c);
}
static void mtl_copy_buf(wb_cmd h, wb_buf s, uint64_t so, wb_buf d, uint64_t dof, uint64_t n) { mtlb_buf_buf((MtlCmd*)(uintptr_t)h, mtlb_buf(s), so, mtlb_buf(d), dof, n); }
static void mtl_copy_buf_img(wb_cmd h, wb_buf s, wb_img d, uint32_t w, uint32_t hh) { if (h) mtlb_buf_tex((MtlCmd*)(uintptr_t)h, mtlb_buf(s), mtlb_img(d), w, hh); }
static void mtl_copy_host_img_buf(wb_cmd h, uint64_t img, uint32_t st, wb_buf d, uint64_t off, uint32_t w, uint32_t hh) { (void)st; if (h) mtlb_tex_buf((MtlCmd*)(uintptr_t)h, (id<MTLTexture>)(uintptr_t)img, 0, 0, w, hh, 1, mtlb_buf(d), off); }
static void mtl_copy_host_img(wb_cmd h, uint64_t img, uint32_t st, wb_img d, uint32_t w, uint32_t hh) { (void)st; if (h) mtlb_tex_tex((MtlCmd*)(uintptr_t)h, (id<MTLTexture>)(uintptr_t)img, mtlb_img(d), w, hh); }
static void mtl_copy_img_host(wb_cmd h, wb_img s, uint64_t img, uint32_t st, uint32_t w, uint32_t hh) { (void)st; if (h) mtlb_tex_tex((MtlCmd*)(uintptr_t)h, mtlb_img(s), (id<MTLTexture>)(uintptr_t)img, w, hh); }
static void mtl_copy_buf_host_img(wb_cmd h, wb_buf s, uint64_t img, uint32_t st, uint32_t w, uint32_t hh) { (void)st; if (h) mtlb_buf_tex((MtlCmd*)(uintptr_t)h, mtlb_buf(s), (id<MTLTexture>)(uintptr_t)img, w, hh); }
// A copy from or to BG3's buffer. Bytes constants (an odd handle) have no buffer: a copy from them is their bytes written
// into ours now (a copy recorded later would see the same bytes), a copy into them is not possible.
static void mtl_copy_host_buf(wb_cmd h, uint64_t s, uint64_t so, wb_buf d, uint64_t dof, uint64_t n) {
    if (s & 1) {
        uint64_t left = 0;
        const uint8_t* p = mtlb_bytes_get(s, so, &left);
        id<MTLBuffer> db = mtlb_buf(d);
        if (p && db && db.storageMode != MTLStorageModePrivate && dof + n <= db.length) memcpy((uint8_t*)db.contents + dof, p, n < left ? n : left);
        else { static atomic_int said; if (!atomic_fetch_add(&said, 1)) logf_("metal: a copy from BG3's bytes constants could not be made"); }
        return;
    }
    mtlb_buf_buf((MtlCmd*)(uintptr_t)h, (id<MTLBuffer>)(uintptr_t)s, so, mtlb_buf(d), dof, n);
}
static void mtl_copy_buf_host(wb_cmd h, wb_buf s, uint64_t so, uint64_t d, uint64_t dof, uint64_t n) {
    if (d & 1) { static atomic_int said; if (!atomic_fetch_add(&said, 1)) logf_("metal: a copy into BG3's bytes constants refused"); return; }
    mtlb_buf_buf((MtlCmd*)(uintptr_t)h, mtlb_buf(s), so, (id<MTLBuffer>)(uintptr_t)d, dof, n);
}
static void mtl_copy_host_img_regions(wb_cmd h, uint64_t img, uint32_t st, wb_buf d, const wb_region* r, uint32_t n) {
    (void)st;
    for (uint32_t k = 0; h && k < n; k++) mtlb_tex_buf((MtlCmd*)(uintptr_t)h, (id<MTLTexture>)(uintptr_t)img, r[k].mip, r[k].layer, r[k].w, r[k].hgt, r[k].depth, mtlb_buf(d), r[k].off);
}
// A fill is a pass that clears and draws nothing.
static void mtlb_clear(MtlCmd* c, id<MTLTexture> t, const float v[4]) {
    if (!t || !mtlb_can_open(c, "a fill")) return;
    mtlb_close(c);
    MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = t;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(v[0], v[1], v[2], v[3]);
    t_mtlb_own++;
    [[c->cb renderCommandEncoderWithDescriptor:rp] endEncoding];
    t_mtlb_own--;
}
static void mtl_clear_img(wb_cmd h, wb_img i, const float v[4]) { if (h) mtlb_clear((MtlCmd*)(uintptr_t)h, mtlb_img(i), v); }
static void mtl_host_state(wb_cmd c, uint64_t img, uint32_t st, wb_state to, int back) { (void)c; (void)img; (void)st; (void)to; (void)back; }
static uint32_t mtl_host_present_state(void) { return 1; }   // any non-zero value: Metal has no image states
static uint32_t mtl_host_sampled_state(void) { return 1; }

// ---- our own command buffers on BG3's queue
static wb_cmd mtl_cmd_make(uint64_t host_queue) {
    if (!host_queue) return 0;
    MtlCmd* c = calloc(1, sizeof *c); if (!c) return 0;
    c->queue = (id<MTLCommandQueue>)(uintptr_t)host_queue;
    c->ours = 1;
    return (wb_cmd)(uintptr_t)c;
}
static void mtl_cmd_begin(wb_cmd h) {
    MtlCmd* c = (MtlCmd*)(uintptr_t)h;
    if (!c || !c->ours) return;
    if (c->cb) { mtlb_close(c); if (!c->borrowed) [c->cb release]; }   // recorded and never submitted
    c->cb = [[c->queue commandBuffer] retain];
    c->borrowed = 0;
    c->pipe = NULL;
}
// Work for the present being hooked. BG3 draws and presents in one command buffer, so that work is recorded into
// that command buffer, ahead of BG3's commit of it (present: the host's MtlCmd of it).
static int mtl_present_waits(void) { return 0; }
static uint64_t mtl_host_img_as_view(uint64_t img) { return img; }
// Apple GPUs let a shader read and write these in one step; not the 10-bit format.
static int mtl_storage_rw_ok(wb_format f) { return f == WB_FMT_RGBA16F || f == WB_FMT_RGBA32F || f == WB_FMT_RGBA8 || f == WB_FMT_R32F || f == WB_FMT_R32U; }
static void mtl_blit_img(wb_cmd c, wb_img src, wb_img dst, uint32_t w, uint32_t hgt);   // wowbg3_gpu_mtl_host.inc.m (the fill's pipeline)
static void mtl_cmd_begin_present(wb_cmd h, uint64_t present) {
    MtlCmd* c = (MtlCmd*)(uintptr_t)h; MtlCmd* host = (MtlCmd*)(uintptr_t)present;
    if (!c || !c->ours) return;
    if (c->cb) { mtlb_close(c); if (!c->borrowed) [c->cb release]; }
    c->cb = host ? host->cb : nil;
    c->borrowed = 1;
    c->pipe = NULL;
}
static int mtlb_commit(MtlCmd* c, wb_fence fh) {
    if (!c || !c->ours || !c->cb) return 0;
    mtlb_close(c);
    MtlFence* f = (MtlFence*)(uintptr_t)fh;
    if (f) [c->cb addCompletedHandler:^(id<MTLCommandBuffer> done) { (void)done; pthread_mutex_lock(&f->m); f->signalled = 1; pthread_cond_broadcast(&f->cv); pthread_mutex_unlock(&f->m); }];
    if (!c->borrowed) { [c->cb commit]; [c->cb release]; }   // a borrowed one is BG3's to commit, right after its present hook
    c->cb = nil;
    c->borrowed = 0;
    return 1;
}
static int mtl_cmd_submit(uint64_t host_queue, wb_cmd h, wb_fence f) { (void)host_queue; return mtlb_commit((MtlCmd*)(uintptr_t)h, f); }
// Work of ours for the picture being presented: committed now, on BG3's queue, ahead of BG3's own commit of the
// command buffer that presents (the host calls ev_present from its hook on that commit).
static int mtl_present_submit(uint64_t present, wb_cmd h, wb_fence f) { (void)present; return mtlb_commit((MtlCmd*)(uintptr_t)h, f); }
static wb_fence mtl_fence_make(int signalled) {
    MtlFence* f = calloc(1, sizeof *f); if (!f) return 0;
    pthread_mutex_init(&f->m, NULL);
    pthread_condattr_t ca; pthread_condattr_init(&ca);
    pthread_cond_init(&f->cv, &ca);
    f->signalled = signalled;
    return (wb_fence)(uintptr_t)f;
}
static int mtl_fence_wait(wb_fence h, uint64_t timeout_ns) {
    MtlFence* f = (MtlFence*)(uintptr_t)h; if (!f) return 0;
    pthread_mutex_lock(&f->m);
    if (!f->signalled && timeout_ns) {
        struct timespec rel = {(time_t)(timeout_ns / 1000000000ull), (long)(timeout_ns % 1000000000ull)};
        while (!f->signalled && pthread_cond_timedwait_relative_np(&f->cv, &f->m, &rel) == 0) {}
    }
    const int ok = f->signalled;
    pthread_mutex_unlock(&f->m);
    return ok;
}
static void mtl_fence_reset(wb_fence h) { MtlFence* f = (MtlFence*)(uintptr_t)h; if (!f) return; pthread_mutex_lock(&f->m); f->signalled = 0; pthread_mutex_unlock(&f->m); }

// ---- the half that reads the layer's record of BG3's state (wowbg3_gpu_mtl_host.inc.m)
static void mtl_host_restore(wb_cmd c);
static void mtl_host_restore_compute(wb_cmd c);
static int mtl_host_img(uint64_t h, wb_host_img* out);
static wb_view mtl_host_view(uint64_t h, uint32_t mip, uint32_t layer);
static void mtl_host_fill(wb_cmd c, uint64_t h, uint32_t st, const float rgba[4], wb_img pic, const int32_t src[4], const int32_t dst[4]);
static int lyr_host_bound(wb_cmd c, int compute);
static uint64_t lyr_host_pipe(int compute);
static uint64_t lyr_host_shader(int compute, wb_stage s);
static uint64_t lyr_host_set(int compute, uint32_t set);
static int lyr_host_slot(int compute, uint32_t set, uint32_t binding, wb_host_slot* out);
static const uint8_t* lyr_host_buf_bytes(uint64_t buf, uint64_t off, uint64_t* left);
static uint64_t lyr_host_view_img(uint64_t view);
static uint32_t lyr_host_view_layer(uint64_t view);
static int mtl_host_state_is(uint32_t api_state, wb_state st) { (void)api_state; (void)st; return 1; }
static int mtl_host_restorable(int compute);
static int lyr_host_cmd_final(wb_cmd c);

static const wb_gpu wb_gpu_metal_tab = {
    "metal", 1,
    mtl_buf_make, mtl_buf_map, mtl_buf_free, mtl_img_make, mtl_img_free, mtl_view_make, mtl_view_free, mtl_sampler_make, mtl_buf_wrap,
    mtl_layout_make, mtl_pipe_make, mtl_compute_make, mtl_pipe_free, mtl_set_make, mtl_set_write,
    mtl_bind_pipe, mtl_bind_set, mtl_push, mtl_bind_vbuf, mtl_viewport, mtl_scissor, mtl_blend_const, mtl_draw, mtl_dispatch, mtl_pass_begin, mtl_pass_end,
    mtl_barrier_img, mtl_barrier_buf, mtl_copy_img, mtl_copy_img_buf, mtl_copy_buf, mtl_host_restore, mtl_query_make, mtl_timestamp, mtl_query_read,
    mtl_cmd_make, mtl_cmd_begin, mtl_cmd_submit, mtl_fence_make, mtl_fence_wait, mtl_fence_reset,
    mtl_host_img, mtl_host_view, mtl_copy_host_img_buf, mtl_query_reset, mtl_barrier_all, mtl_copy_host_img, mtl_push_limit, mtl_copy_buf_img, mtl_host_fill, mtl_copy_buf_host_img, mtl_present_submit, mtl_host_present_state, mtl_bind_set_dyn, mtl_copy_host_buf, mtl_copy_buf_host, mtl_clear_img, mtl_host_state, mtl_host_restore_compute,
    mtl_host_sampled_state, mtl_copy_host_img_regions,
    lyr_host_bound, lyr_host_pipe, lyr_host_shader, lyr_host_set, lyr_host_slot, lyr_host_buf_bytes, lyr_host_view_img, lyr_host_view_layer, mtl_host_state_is, mtl_host_restorable, mtl_cmd_begin_present, mtl_present_waits, mtl_host_img_as_view, mtl_blit_img, mtl_storage_rw_ok, lyr_host_cmd_final, mtl_copy_img_host,
};
#define GPU (&wb_gpu_metal_tab)
