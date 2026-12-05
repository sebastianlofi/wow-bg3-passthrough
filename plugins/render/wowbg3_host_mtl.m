// wowbg3_host_mtl.m: the render plugin on macOS. BG3 for the Mac draws with Metal; this is the Metal host of the
// layer's code: it includes plugins/capture/wowbg3_capture.c (every feature, as the Linux render plugin does) with
// the GPU layer's table on Metal (plugins/gpu/wowbg3_gpu_mtl.inc.m), and does what only a host can do:
//   * hooks BG3's Metal calls (replaced methods on the device's, command buffer's and encoders' classes),
//   * fills the layer's records of BG3's objects from them (images, views, buffers, a recipe a pipeline, what is
//     bound on the thread, a set's slots),
//   * calls the layer's functions for BG3's calls (ev_pass_begin, ev_draw, ev_present, ...), and
//   * puts BG3's own state back on its encoder after a draw of ours (host_restore).
// Nothing here draws or decides anything: that is the shared code's.
//
// How Metal's terms become the layer's:
//   * A command context is one of BG3's command buffers (an MtlCmd kept with it). An image is a texture, a view is a
//     texture or a texture view, a buffer is an MTLBuffer: the handles are the objects' addresses. A format is
//     recorded by its wire number (Vulkan's, as benilla's files carry it) and its MTLPixelFormat (ImgInfo.api_fmt).
//     Every image's state number is 1 (Metal has none; the layer takes 0 and below as "not known").
//   * A pipeline for the layer is BG3's pipeline state together with the depth-stencil state it draws with (Metal
//     keeps depth test and write on the encoder): one Recipe a pair, made at the pair's first draw.
//   * The layer knows BG3's shaders by keys (hashes of the Linux game's SPIR-V) and BG3's constants by set and
//     binding. BG3's Mac shaders have names for both: a function's name gives the key (g_keys), and an argument's
//     name gives the set and binding (g_rows); Metal's reflection, asked for when BG3 makes a pipeline, gives the
//     index each name is bound at. Before a draw or a dispatch the thread's sets are filled from what the encoder
//     has bound.
// Built without ARC.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <objc/message.h>
#import <objc/runtime.h>

#define WOWBG3_METAL 1
#define WOWBG3_PLUGIN 1
#include "wowbg3_msl.h"            // plugins/capture/msl/*.metal as bytes (build.sh)
#include "../capture/wowbg3_capture.c"
#include "wowbg3_msl_index.h"      // g_msl_all: every generated source (build.sh)
#include "bg3le_plugin.h"

#define RENDER_VERSION "0.1.0-metal-shared"
static const bg3le_host* H;
static bg3le_plugin* S;

// ---------------------------------------------------------------- formats: Metal's values and the wire's
static VkFormat mh_wire(MTLPixelFormat f) {
    switch (f) {
    case MTLPixelFormatR8Unorm: return VK_FORMAT_R8_UNORM;                    case MTLPixelFormatRG8Unorm: return VK_FORMAT_R8G8_UNORM;
    case MTLPixelFormatRGBA8Unorm: return VK_FORMAT_R8G8B8A8_UNORM;           case MTLPixelFormatRGBA8Unorm_sRGB: return VK_FORMAT_R8G8B8A8_SRGB;
    case MTLPixelFormatBGRA8Unorm: return VK_FORMAT_B8G8R8A8_UNORM;           case MTLPixelFormatBGRA8Unorm_sRGB: return VK_FORMAT_B8G8R8A8_SRGB;
    case MTLPixelFormatRGB10A2Unorm: return VK_FORMAT_A2B10G10R10_UNORM_PACK32; case MTLPixelFormatRG11B10Float: return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    case MTLPixelFormatRG16Float: return VK_FORMAT_R16G16_SFLOAT;             case MTLPixelFormatRGBA16Float: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case MTLPixelFormatR32Uint: return VK_FORMAT_R32_UINT;                    case MTLPixelFormatR32Float: return VK_FORMAT_R32_SFLOAT;
    case MTLPixelFormatRGBA32Float: return VK_FORMAT_R32G32B32A32_SFLOAT;     case MTLPixelFormatDepth16Unorm: return VK_FORMAT_D16_UNORM;
    case MTLPixelFormatDepth32Float: return VK_FORMAT_D32_SFLOAT;             case MTLPixelFormatStencil8: return VK_FORMAT_S8_UINT;
    case MTLPixelFormatDepth32Float_Stencil8: return VK_FORMAT_D32_SFLOAT_S8_UINT;
    default: return VK_FORMAT_UNDEFINED;
    }
}
// The table's name for a wire format (the Vulkan backend has its own).
static wb_format vkb_wb_fmt(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R8G8B8A8_UNORM: return WB_FMT_RGBA8;        case VK_FORMAT_B8G8R8A8_UNORM: return WB_FMT_BGRA8;
    case VK_FORMAT_R8G8B8A8_SRGB: return WB_FMT_RGBA8_SRGB;    case VK_FORMAT_B8G8R8A8_SRGB: return WB_FMT_BGRA8_SRGB;
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return WB_FMT_RGB10A2; case VK_FORMAT_B10G11R11_UFLOAT_PACK32: return WB_FMT_RG11B10F;
    case VK_FORMAT_R16G16B16A16_SFLOAT: return WB_FMT_RGBA16F; case VK_FORMAT_R32G32B32A32_SFLOAT: return WB_FMT_RGBA32F;
    case VK_FORMAT_R32_SFLOAT: return WB_FMT_R32F;             case VK_FORMAT_R16G16_SFLOAT: return WB_FMT_RG16F;
    case VK_FORMAT_R8_UNORM: return WB_FMT_R8;                 case VK_FORMAT_R8G8_UNORM: return WB_FMT_RG8;
    case VK_FORMAT_R32_UINT: return WB_FMT_R32U;               case VK_FORMAT_D32_SFLOAT: return WB_FMT_D32F;
    case VK_FORMAT_D32_SFLOAT_S8_UINT: return WB_FMT_D32F_S8;  case VK_FORMAT_D24_UNORM_S8_UINT: return WB_FMT_D24_S8;
    case VK_FORMAT_D16_UNORM: return WB_FMT_D16;               case VK_FORMAT_X8_D24_UNORM_PACK32: return WB_FMT_D24X8;
    case VK_FORMAT_R32G32B32_SFLOAT: return WB_FMT_RGB32F;     case VK_FORMAT_UNDEFINED: return WB_FMT_NONE;
    default: return WB_FMT_OTHER;
    }
}
static uint32_t mh_wire_vfmt(MTLVertexFormat f) {
    switch (f) {
    case MTLVertexFormatFloat4: return VK_FORMAT_R32G32B32A32_SFLOAT; case MTLVertexFormatFloat3: return VK_FORMAT_R32G32B32_SFLOAT;
    case MTLVertexFormatFloat: return VK_FORMAT_R32_SFLOAT;           case MTLVertexFormatHalf4: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case MTLVertexFormatHalf2: return VK_FORMAT_R16G16_SFLOAT;        case MTLVertexFormatUChar4Normalized: return VK_FORMAT_R8G8B8A8_UNORM;
    default: return 1000 + (uint32_t)f;   // no wire name: a number no wire format has
    }
}

// ---------------------------------------------------------------- the originals, and whose a call is
static IMP swap(Class c, const char* sel, IMP repl) {
    SEL s = sel_registerName(sel);
    Method m = class_getInstanceMethod(c, s);
    if (!m) { logf_("metal host: %s has no %s", class_getName(c), sel); return NULL; }
    IMP orig = method_getImplementation(m);
    class_replaceMethod(c, s, repl, method_getTypeEncoding(m));  // an inherited method gets an override on c itself
    return orig;
}
#define MH_BUFS 31
#define MH_TEXS 96
#define MH_SMPS 16
static char kCmd, kEnc, kPipe, kDss, kPresented;

// What is known of one of BG3's pipelines: its descriptor's fixed state as a Recipe needs it, its stages' keys,
// and where the arguments the layer reads are bound (rows of g_rows that this pipeline has, with their indices).
typedef struct { uint8_t set, binding, stage, kind; uint16_t index; uint32_t size; } MhArg;   // kind: 0 buffer, 1 texture, 2 sampler; size: a buffer's bytes the shader reads (0 unknown)
@interface WBPipe : NSObject {
@public
    int compute, skinned;
    uint64_t key[3];                    // vertex, fragment, compute (0 none)
    uint32_t ncolor; uint32_t blend[8][9]; uint32_t depth_format;
    uint32_t nbind; uint32_t bind[8][3]; uint32_t nattr; uint32_t attr[16][4];
    MhArg arg[48]; uint32_t narg;
    uint16_t ftex[32]; uint32_t nftex;  // every texture the fragment (or compute) stage reads, by index
}
@end
@implementation WBPipe
@end
// One of BG3's depth-stencil states, as a Recipe needs it.
@interface WBDss : NSObject {
@public
    uint32_t ztest, zwrite, zcmp;
}
@end
@implementation WBDss
@end
// A command buffer of BG3's: the backend's command context for it.
@interface WBCmd : NSObject {
@public
    MtlCmd c;
}
@end
@implementation WBCmd
@end
// An encoder of BG3's: what BG3 has set on it.
@interface WBEnc : NSObject {
@public
    MtlCmd* cmd;
    int kind;                           // 1 render, 2 compute
    id pipe, dss;                       // not retained: BG3 keeps them while it draws with them
    WBPipe* pi;
    uint64_t pair;                      // the layer's handle for (pipe, dss); 0 until a draw needs it
    id buf[3][MH_BUFS]; NSUInteger off[3][MH_BUFS];   // by stage: 0 vertex, 1 fragment, 2 compute
    uint64_t byt[3][MH_BUFS];                         // constants given as bytes there instead: their copy (mtlb_bytes_put)
    id tex[3][MH_TEXS]; id smp[3][MH_SMPS];
    MTLViewport vp; MTLScissorRect sc; MTLCullMode cull; MTLWinding wind; uint32_t sref;
    uint8_t have_vp, have_sc, have_cull, have_wind, have_sref;
    int dirty;                          // bound things changed since the thread's sets were filled
    int passed;                         // ev_pass_begin ran for it
}
@end
@implementation WBEnc
@end
// BG3's record of an encoder; none while the table's backend is the caller (its draws on BG3's encoder are ours).
static WBEnc* enc_of(id e) { return t_mtlb_own ? nil : objc_getAssociatedObject(e, &kEnc); }
static WBEnc* enc_rec(id e) { return objc_getAssociatedObject(e, &kEnc); }
static MtlCmd* cmd_of(id cb) {
    WBCmd* b = objc_getAssociatedObject(cb, &kCmd);
    if (!b) {
        b = [[WBCmd alloc] init];
        b->c.cb = cb;   // not retained: this record lives and dies with the command buffer
        objc_setAssociatedObject(cb, &kCmd, b, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        [b release];
    }
    return &b->c;
}
#define VKCB(cmd) ((VkCommandBuffer)(uintptr_t)(cmd))

// ---------------------------------------------------------------- the layer's tables, filled from Metal
static _Atomic(uint64_t) g_mh_drawable[4];   // the layer's drawables' textures seen lately
static int is_swapchain_image(uint64_t img) {
    for (int k = 0; k < 4; k++) if (atomic_load_explicit(&g_mh_drawable[k], memory_order_relaxed) == img) return 1;
    return 0;
}
// A texture of BG3's seen at a pass or bound for a draw: its record, made or brought up to date.
static void mh_img_note(id<MTLTexture> t) {
    if (!t || !trace_tables()) return;
    const uint64_t h = (uint64_t)(uintptr_t)t;
    if (is_swapchain_image(h)) return;   // the layer knows those by not finding them among BG3's images
    ImgInfo* have = TABLE_FIND(g_img, IMG_CAP, h, 0);
    if (have && have->api_fmt == (uint32_t)t.pixelFormat && have->w == t.width && have->hgt == t.height) return;
    pthread_mutex_lock(&g_trace_lock);
    {   // an address BG3 had a texture view at before: this texture is its own image unless it is a view again (below)
        ViewInfo* old = g_view ? TABLE_FIND(g_view, VIEW_CAP, h, 0) : NULL;
        if (old) { old->image = h; old->layer = 0; }
    }
    ImgInfo* i = TABLE_FIND(g_img, IMG_CAP, h, 1);
    if (i) {
        const MTLTextureUsage u = t.usage;
        i->id = ++g_img_ids; i->fmt = mh_wire(t.pixelFormat); i->api_fmt = (uint32_t)t.pixelFormat;
        i->w = (uint32_t)t.width; i->hgt = (uint32_t)t.height; i->depth = (uint32_t)t.depth; i->layers = (uint32_t)t.arrayLength;
        i->mips = (uint32_t)t.mipmapLevelCount; i->samples = (VkSampleCountFlagBits)t.sampleCount;
        i->type = t.textureType == MTLTextureType3D ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
        const int depth = is_depth_format(i->fmt);
        i->usage = ((u & MTLTextureUsageShaderRead) ? VK_IMAGE_USAGE_SAMPLED_BIT : 0) | ((u & MTLTextureUsageShaderWrite) ? VK_IMAGE_USAGE_STORAGE_BIT : 0) |
                   ((u & MTLTextureUsageRenderTarget) ? (depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) : 0) |
                   VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        __atomic_store_n(&i->copy_src, 0, __ATOMIC_RELAXED);
    }
    // A texture view: the layer asks which image a view is of.
    id<MTLTexture> parent = t.parentTexture;
    if (parent && g_view) {
        ViewInfo* v = TABLE_FIND(g_view, VIEW_CAP, h, 1);
        if (v) { v->image = (uint64_t)(uintptr_t)parent; v->layer = (uint32_t)t.parentRelativeSlice; }
    }
    pthread_mutex_unlock(&g_trace_lock);
    if (parent) mh_img_note(parent);
}
// A view is its own image unless it is a texture view BG3 made of another texture.
static uint64_t view_image(uint64_t view) {
    const ViewInfo* v = view && g_view ? TABLE_FIND(g_view, VIEW_CAP, view, 0) : NULL;
    return v ? v->image : view;
}
static uint32_t view_layer(uint64_t view) {
    const ViewInfo* v = view && g_view ? TABLE_FIND(g_view, VIEW_CAP, view, 0) : NULL;
    return v ? v->layer : 0;
}
// A buffer of BG3's seen bound: its size, and its bytes where the CPU can see them (BufInfo.mem holds the address).
static void mh_buf_note(id<MTLBuffer> b) {
    if (!b || !trace_tables()) return;
    const uint64_t h = (uint64_t)(uintptr_t)b;
    const BufInfo* have = TABLE_FIND(g_buf, BUF_CAP, h, 0);
    if (have && have->size == b.length) return;
    pthread_mutex_lock(&g_trace_lock);
    static uint64_t gen;
    BufInfo* i = TABLE_FIND(g_buf, BUF_CAP, h, 1);
    if (i) {
        i->size = b.length; i->usage = 0; i->offset = 0; i->gen = ++gen;
        i->mem = b.storageMode == MTLStorageModePrivate ? 0 : (uint64_t)(uintptr_t)b.contents;
    }
    pthread_mutex_unlock(&g_trace_lock);
}
static const uint8_t* buf_cpu(uint64_t buffer, uint64_t off, uint64_t* left) {
    if (buffer & 1) return mtlb_bytes_get(buffer, off, left);   // constants BG3 gave as bytes
    const BufInfo* b = buffer && g_buf ? TABLE_FIND(g_buf, BUF_CAP, buffer, 0) : NULL;
    if (!b || !b->size || off >= b->size || !b->mem) return NULL;
    if (left) *left = b->size - off;
    return (const uint8_t*)(uintptr_t)b->mem + off;
}
// BG3 lets go of a buffer or a texture for good (its dealloc): the layer's record of it ends.
static IMP o_bufDealloc, o_texDealloc;
static void h_bufDealloc(id self, SEL _cmd) {
    const uint64_t h = (uint64_t)(uintptr_t)self;
    if (g_buf && TABLE_FIND(g_buf, BUF_CAP, h, 0)) {
        pthread_mutex_lock(&g_trace_lock);
        BufInfo* b = TABLE_FIND(g_buf, BUF_CAP, h, 0);
        if (b) { b->size = 0; b->mem = 0; }   // kept in the open-addressed table, marked gone
        pthread_mutex_unlock(&g_trace_lock);
        ev_buffer_gone(h);
    }
    ((void (*)(id, SEL))o_bufDealloc)(self, _cmd);
}
// BG3 makes a buffer: the layer's record of it starts here, as the Vulkan host's does at vkCreateBuffer (a
// character's vertex source and blend weights are read by a copy of ours without the layer ever seeing them bound).
static IMP o_newBufLen, o_newBufBytes, o_newBufNoCopy;
static id h_newBufLen(id self, SEL _cmd, NSUInteger len, MTLResourceOptions opt) {
    id b = ((id (*)(id, SEL, NSUInteger, MTLResourceOptions))o_newBufLen)(self, _cmd, len, opt);
    if (!t_mtlb_own) mh_buf_note(b);
    return b;
}
static id h_newBufBytes(id self, SEL _cmd, const void* bytes, NSUInteger len, MTLResourceOptions opt) {
    t_mtlb_own++;   // some drivers make this one through newBufferWithLength: one note, below
    id b = ((id (*)(id, SEL, const void*, NSUInteger, MTLResourceOptions))o_newBufBytes)(self, _cmd, bytes, len, opt);
    t_mtlb_own--;
    if (!t_mtlb_own) mh_buf_note(b);
    return b;
}
static id h_newBufNoCopy(id self, SEL _cmd, void* bytes, NSUInteger len, MTLResourceOptions opt, id dealloc) {
    t_mtlb_own++;
    id b = ((id (*)(id, SEL, void*, NSUInteger, MTLResourceOptions, id))o_newBufNoCopy)(self, _cmd, bytes, len, opt, dealloc);
    t_mtlb_own--;
    if (!t_mtlb_own) mh_buf_note(b);
    return b;
}
static void h_texDealloc(id self, SEL _cmd) {
    const uint64_t h = (uint64_t)(uintptr_t)self;
    // A drawable's texture that goes (a new drawable size or count) leaves the picture's ring: a texture of BG3's made at
    // its address next would be taken for the picture (no record made, its passes judged as the present's).
    for (int k = 0; k < 4; k++) {
        uint64_t want = h;
        if (atomic_compare_exchange_strong_explicit(&g_mh_drawable[k], &want, 0, memory_order_relaxed, memory_order_relaxed)) {
            static atomic_ullong gone;
            const unsigned long long n = atomic_fetch_add(&gone, 1) + 1;
            if (n <= 8 || n % 100 == 0) logf_("metal host: a drawable texture of BG3's picture went (%llu so far): out of the ring", n);
        }
    }
    if (g_img && TABLE_FIND(g_img, IMG_CAP, h, 0)) {
        ev_image_gone(h);
        pthread_mutex_lock(&g_trace_lock);
        // The address may be another texture's next: nothing of this one is kept (the record's size goes, so the
        // next texture seen there is noted afresh; a view's parent with it).
        ImgInfo* i = TABLE_FIND(g_img, IMG_CAP, h, 0);
        if (i) { i->w = i->hgt = 0; i->api_fmt = 0; }
        ViewInfo* v = g_view ? TABLE_FIND(g_view, VIEW_CAP, h, 0) : NULL;
        if (v) { v->image = h; v->layer = 0; }
        pthread_mutex_unlock(&g_trace_lock);
    }
    ((void (*)(id, SEL))o_texDealloc)(self, _cmd);
}

// ---------------------------------------------------------------- BG3's shaders by name
// The layer's key for a function of BG3's (the Linux game's SPIR-V hash the layer's files name), by the function's
// name or the start of it. A function not listed gets a hash of its name: a key of its own.
static const struct { const char* name; uint64_t key; } g_keys[] = {
    {"DeferredFog_", 0x54fb164bcf9f7fe8ull},                        // FOG_FS: the lighting composite
    {"PPSSSS_V", 0x11129c8f138629e1ull},                            // BARE_FS: the last pass on the lighting buffer
    {"PPTAA_PS", 0x415d66f480407a17ull},                            // TAA_FS
    {"EoCSight", 0xf9ac3c52a928d4f4ull},                            // SIGHT_FS / OVL_FS_A
    {"EoCOutlineCombinePS", 0x4571b5640092d8cbull},                 // OVL_FS_B
    {"CAS", 0xe2ffaef855eba087ull},                                 // CAS_CS
    {"OldPPCalculateEV64x64ComputeCS", 0x7387a4a6b28ed0d9ull},      // WDX_METER: reads the scene before the adaptation
    {"PPExposure", 0x1f20b342cda3d311ull},                          // WDX_ADAPT (seen in a frame: after the meter)
    {"OldPPExposureCompute_", 0x1f20b342cda3d311ull},               // WDX_ADAPT (the other path the game has)
    {"VolumetricClouds_PSUpsampleAndBlend", 0x2ae2e7a50880c0bbull}, // CLD_FS: the clouds into the forward target
    {"ClusteredLighting_", 0x4c49474854494e47ull},                  // LIGHT_CS: the lighting step (no pass of BG3's follows it on the lighting buffer)
    {"PPRexpose_PS", 0xe7a0be45256eff51ull},                        // POST_EXPOSURE
    {"PPBloomScaleBiasDownsampleAndBlur_PS", 0xa36299ac206b341bull},  // POST_BLOOM_IN
    {"PPBloomUpsampleBlurAndCombine_PS", 0x607c487692650814ull},    // POST_BLOOM_UP
    {"PPColorGradingApplyLUTPS", 0xd58487d054d6d0b9ull},            // POST_GRADE
    {"AiPathVS", 0xacc03298eae8ab7eull},                            // ROUTE_VS
    {"PPToneMap_LUT", 0x35d9685ac5afceceull},                       // DISPLAY_FS: the display transform, a fragment pass here
    // PV_FS (wowbg3_preview.inc.c): the last pass of a character preview, into the RGBA8 image the UI samples. The Linux
    // game's preview tonemap writes that image itself; the Mac game tonemaps the preview with PPToneMap_LUT into a 10-bit
    // image of the preview's size and then draws CombineUI_NoUI from it into the RGBA8 one (preview-trade, 2026-11-27:
    // 466x460, format RGB10A2 then RGBA8). The main picture's own combine is CombineUI, into the drawable.
    {"CombineUI_NoUI", 0x0f97d588b1d4bf83ull},
};
// Research (env WOW_BG3_REFLECT=1): every function's name with the key the layer knows it by, to OUT/shader-names.txt
// (a trace names shaders by key).
static void mh_key_note(const char* n, uint64_t key) {
    static int on = -1;
    if (on < 0) { const char* e = getenv("WOW_BG3_REFLECT"); on = e && *e == '1'; }
    if (!on) return;
    static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&m);
    FILE* f = fopen(outp("/shader-names.txt"), "a");
    if (f) { fprintf(f, "%016llx %s\n", (unsigned long long)key, n); fclose(f); }
    pthread_mutex_unlock(&m);
}
static uint64_t mh_key_(const char* n);
static uint64_t mh_key(NSString* name) {
    if (!name.length) return 0;
    const uint64_t k = mh_key_(name.UTF8String);
    mh_key_note(name.UTF8String, k);
    return k;
}
// BG3's ground surfaces (blood, water, grease, ...) are materials on the Mac: one Metal function per surface kind and
// per pass (Shared_Surface_VFX_Surface_<kind>_ST_<pass>_vertexMain), where the Linux game draws every kind with the
// same two vertex shaders. The deferred variant (_DEF_) is the layer's SF_VS_DECAL, the forward one (_EMI_, into
// BG3's pre-lighting target: seen with blood, 2026-11-20) SF_VS_FWD (wowbg3_surf.inc.c).
// The game's Materials.metallib has 20 surface materials (Base_AlphaBlend, Base_GM_AlphaBlend, Base_Water,
// Base_Burning, AlphaBlend_Fluid, ...), each in an ST and an instanced STI form, each with seven passes (DEF, DEP, DEPS,
// DEPST, EMI, FOR, VEL). Every surface vertex function BG3 makes a pipeline with is logged once ("surf: BG3's surface
// function ..."), keyed or not, so a log names the material a surface (Grease: the maintainer's 11-20 report, black)
// is drawn with and whether it reached the layer as a decal or forward layer.
static void mh_surface_note(const char* n, uint64_t key) {
    static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    static uint64_t seen[128];
    static uint32_t nseen;
    const uint64_t h = fnv64(n, strlen(n), FNV0);
    pthread_mutex_lock(&m);
    int known = 0;
    for (uint32_t i = 0; i < nseen && !known; i++) known = seen[i] == h;
    if (!known && nseen < sizeof seen / sizeof seen[0]) seen[nseen++] = h;
    pthread_mutex_unlock(&m);
    if (known) return;
    logf_("surf: BG3's surface function %s: %s", n,
          key == 0x36d714a019831c05ull ? "the surface decal (SF_VS_DECAL)" : key == 0xe0eca4a6adff9a7aull ? "the surface forward layer (SF_VS_FWD)"
                                                                              : "not a pass the layer keys");
}
static uint64_t mh_surface_key(const char* n) {
    static const char pre[] = "Shared_Surface_VFX_Surface_";
    if (strncmp(n, pre, sizeof pre - 1)) return 0;
    const size_t len = strlen(n);
    static const char dec[] = "_DEF_vertexMain", fwd[] = "_EMI_vertexMain", vtx[] = "_vertexMain";
    uint64_t k = 0;
    if (len > sizeof dec - 1 && !strcmp(n + len - (sizeof dec - 1), dec)) k = 0x36d714a019831c05ull;       // SF_VS_DECAL
    else if (len > sizeof fwd - 1 && !strcmp(n + len - (sizeof fwd - 1), fwd)) k = 0xe0eca4a6adff9a7aull;  // SF_VS_FWD
    if (k || (len > sizeof vtx - 1 && !strcmp(n + len - (sizeof vtx - 1), vtx))) mh_surface_note(n, k);
    return k;
}
static uint64_t mh_key_(const char* n) {
    const uint64_t sk = mh_surface_key(n);
    if (sk) return sk;
    for (size_t k = 0; k < sizeof g_keys / sizeof g_keys[0]; k++) {
        const size_t len = strlen(g_keys[k].name);
        if (!strncmp(n, g_keys[k].name, len) && (g_keys[k].name[len - 1] == '_' || n[len] == 0)) return g_keys[k].key;
    }
    return fnv64(n, strlen(n), FNV0) | 1;
}
// The layer's set and binding for an argument of BG3's shaders, by the argument's name; fn: only in functions whose
// name starts so (NULL: in any). Where two rows name the same set and binding, the first one a pipeline has wins.
static const struct { uint8_t set, binding, kind; const char* name; const char* fn; } g_rows[] = {
    {0, 1, 0, "PerView", NULL},                 // the view constants: the eye at float 24 (g_MainInvViewMatrix)
    {0, 2, 0, "PerCamera", NULL},               // the view block: view, projection, offset view-projection, near, far, eye
    {1, 0, 0, "CB_EngineParams", NULL},         // the object constants: WorldOffsetMatrix first
    // the lighting composite
    {1, 0, 1, "LinearDepth", "DeferredFog_"}, {1, 1, 1, "EmissiveBuffer", "DeferredFog_"}, {1, 2, 1, "DiffuseBuffer", "DeferredFog_"},
    {1, 3, 1, "SpecularBuffer", "DeferredFog_"}, {1, 21, 1, "VolumetricFog", "DeferredFog_"}, {1, 23, 2, "LinearClampSampler", "DeferredFog_"},
    {1, 30, 0, "ForwardLightingConstants", "DeferredFog_"}, {0, 4, 0, "ClusterInfoBuffer", "DeferredFog_"},
    // TAA: its input
    {1, 2, 1, "Current", "PPTAA_PS"},
    // the sight overlay's constants; the bloom prefilter's constants and input
    {1, 0, 0, "Sight", "EoCSight"}, {1, 0, 0, "BloomProperties", "PPBloomScaleBias"}, {1, 1, 1, "Base", "PPBloomScaleBias"},
    // exposure: the pass that applies it, the meter, the adaptation
    {1, 0, 0, "CurrentFrameExposure", "PPRexpose_PS"}, {1, 1, 0, "NextFrameExposure", "PPRexpose_PS"},
    {1, 1, 1, "Scene", "OldPPCalculateEV64x64ComputeCS"}, {1, 2, 0, "CurrentExposure", "OldPPCalculateEV64x64ComputeCS"},
    {1, 1, 0, "NextExposure", "PPExposure"}, {1, 2, 0, "CurrentExposure", "PPExposure"}, {1, 3, 0, "ExposureProps", "PPExposure"},
    {1, 1, 0, "NextExposure", "OldPPExposureCompute_"}, {1, 2, 0, "CurrentExposure", "OldPPExposureCompute_"}, {1, 3, 0, "ExposureProps", "OldPPExposureCompute_"},
    // the lighting step: where its diffuse light goes
    {1, 7, 1, "OutDiffuse", "ClusteredLighting_"},
    // CAS
    {1, 1, 1, "InputTexture", "CAS"}, {1, 2, 1, "OutputTexture", "CAS"},
};
static void mh_args(WBPipe* p, int stage, NSArray<id<MTLBinding>>* bs, NSString* fn_name) {
    const char* fn = fn_name.UTF8String ?: "";
    for (id<MTLBinding> b in bs) {
        const int kind = b.type == MTLBindingTypeBuffer ? 0 : b.type == MTLBindingTypeTexture ? 1 : b.type == MTLBindingTypeSampler ? 2 : -1;
        if (kind < 0) continue;
        if (kind == 0 && stage == 0 && [b.name isEqualToString:@"TransformedVertices"]) p->skinned = 1;
        if (kind == 1 && stage != 0 && p->nftex < 32 && b.index < MH_TEXS) p->ftex[p->nftex++] = (uint16_t)b.index;
        const char* n = b.name.UTF8String;
        for (size_t k = 0; n && k < sizeof g_rows / sizeof g_rows[0]; k++) {
            if (g_rows[k].kind != kind || strcmp(g_rows[k].name, n)) continue;
            if (g_rows[k].fn && strncmp(fn, g_rows[k].fn, strlen(g_rows[k].fn))) continue;
            int taken = 0;   // a row for the same set and binding found earlier in the table, or in the vertex stage
            for (uint32_t a = 0; a < p->narg; a++) taken |= p->arg[a].set == g_rows[k].set && p->arg[a].binding == g_rows[k].binding;
            // A buffer's range is what the shader declares it reads (bufferDataSize), as a Vulkan descriptor's range is the
            // uniform block's size: readers tell a block's layout by it (fxc_place: an object matrix only in a bound range).
            const uint32_t size = kind == 0 && [(id)b respondsToSelector:@selector(bufferDataSize)] ? (uint32_t)((id<MTLBufferBinding>)b).bufferDataSize : 0;
            if (!taken && p->narg < 48) p->arg[p->narg++] = (MhArg){g_rows[k].set, g_rows[k].binding, (uint8_t)stage, (uint8_t)kind, (uint16_t)b.index, size};
        }
    }
}
static uint32_t mh_bf(MTLBlendFactor f) {   // Vulkan's number for a blend factor (the recipe's wire value)
    switch (f) {
    case MTLBlendFactorZero: return 0; case MTLBlendFactorOne: return 1; case MTLBlendFactorSourceColor: return 2; case MTLBlendFactorOneMinusSourceColor: return 3;
    case MTLBlendFactorDestinationColor: return 4; case MTLBlendFactorOneMinusDestinationColor: return 5; case MTLBlendFactorSourceAlpha: return 6;
    case MTLBlendFactorOneMinusSourceAlpha: return 7; case MTLBlendFactorDestinationAlpha: return 8; case MTLBlendFactorOneMinusDestinationAlpha: return 9;
    case MTLBlendFactorBlendColor: return 10; case MTLBlendFactorOneMinusBlendColor: return 11; case MTLBlendFactorBlendAlpha: return 12;
    case MTLBlendFactorOneMinusBlendAlpha: return 13; case MTLBlendFactorSourceAlphaSaturated: return 14;
    default: return 0;
    }
}
static void note_rps(id ps, MTLRenderPipelineDescriptor* d, MTLRenderPipelineReflection* refl) {
    if (!ps || objc_getAssociatedObject(ps, &kPipe)) return;
    WBPipe* p = [[WBPipe alloc] init];
    p->key[0] = mh_key(d.vertexFunction.name);
    p->key[1] = mh_key(d.fragmentFunction.name);
    for (int k = 0; k < 8; k++) {
        MTLRenderPipelineColorAttachmentDescriptor* a = d.colorAttachments[k];
        if (a.pixelFormat == MTLPixelFormatInvalid) continue;
        p->ncolor = (uint32_t)k + 1;
        p->blend[k][0] = a.blendingEnabled;
        p->blend[k][1] = mh_bf(a.sourceRGBBlendFactor); p->blend[k][2] = mh_bf(a.destinationRGBBlendFactor); p->blend[k][3] = (uint32_t)a.rgbBlendOperation;
        p->blend[k][4] = mh_bf(a.sourceAlphaBlendFactor); p->blend[k][5] = mh_bf(a.destinationAlphaBlendFactor); p->blend[k][6] = (uint32_t)a.alphaBlendOperation;
        p->blend[k][7] = (uint32_t)a.writeMask; p->blend[k][8] = (uint32_t)mh_wire(a.pixelFormat);
    }
    p->depth_format = (uint32_t)mh_wire(d.depthAttachmentPixelFormat);
    MTLVertexDescriptor* vd = d.vertexDescriptor;
    for (uint32_t i = 0; vd && i < 31; i++) {
        if (!vd.layouts[i].stride || p->nbind >= 8) continue;
        p->bind[p->nbind][0] = i; p->bind[p->nbind][1] = (uint32_t)vd.layouts[i].stride;
        p->bind[p->nbind][2] = vd.layouts[i].stepFunction == MTLVertexStepFunctionPerInstance ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX;
        p->nbind++;
    }
    for (uint32_t i = 0; vd && i < 31; i++) {
        if (vd.attributes[i].format == MTLVertexFormatInvalid || p->nattr >= 16) continue;
        p->attr[p->nattr][0] = i; p->attr[p->nattr][1] = (uint32_t)vd.attributes[i].bufferIndex;
        p->attr[p->nattr][2] = mh_wire_vfmt(vd.attributes[i].format); p->attr[p->nattr][3] = (uint32_t)vd.attributes[i].offset;
        p->nattr++;
    }
    // The fragment function names the pipeline for the rows (a full-screen pass's vertex function is shared).
    if (refl) { mh_args(p, 0, refl.vertexBindings, d.fragmentFunction.name ?: d.vertexFunction.name); mh_args(p, 1, refl.fragmentBindings, d.fragmentFunction.name); }
    objc_setAssociatedObject(ps, &kPipe, p, OBJC_ASSOCIATION_RETAIN);
    [p release];
}
static void note_cps(id ps, id<MTLFunction> fn, MTLComputePipelineReflection* refl) {
    if (!ps || objc_getAssociatedObject(ps, &kPipe)) return;
    WBPipe* p = [[WBPipe alloc] init];
    p->compute = 1;
    p->key[2] = mh_key(fn.name);
    if (refl) mh_args(p, 2, refl.bindings, fn.name);
    objc_setAssociatedObject(ps, &kPipe, p, OBJC_ASSOCIATION_RETAIN);
    [p release];
    // The layer's record of a compute pipeline is its shader's key.
    pthread_mutex_lock(&g_fxl_lock);
    if (!g_cpipe) g_cpipe = calloc(CPIPE_CAP, sizeof *g_cpipe);
    CPipeInfo* ci = g_cpipe ? TABLE_FIND(g_cpipe, CPIPE_CAP, (uint64_t)(uintptr_t)ps, 1) : NULL;
    if (ci) ci->spv = p->key[2];
    pthread_mutex_unlock(&g_fxl_lock);
}
// BG3 makes a pipeline: the same call with Metal's reflection asked for, so the arguments' indices are known.
#define REFL (MTLPipelineOptionBindingInfo)
static IMP o_newRPS, o_newRPSr, o_newRPSa, o_newRPSoa, o_newCPSf, o_newCPSfr, o_newCPSd, o_newCPSfa, o_newCPSfoa, o_newCPSda, o_newDSS;
static id h_newRPSr(id self, SEL _cmd, MTLRenderPipelineDescriptor* d, MTLPipelineOption o, MTLAutoreleasedRenderPipelineReflection* r, NSError** e) {
    MTLAutoreleasedRenderPipelineReflection mine = nil;
    id ps = ((id (*)(id, SEL, id, MTLPipelineOption, MTLAutoreleasedRenderPipelineReflection*, NSError**))o_newRPSr)(self, _cmd, d, o | REFL, &mine, e);
    if (r) *r = mine;
    if (ps && !t_mtlb_own) note_rps(ps, d, mine);
    return ps;
}
static id h_newRPS(id self, SEL _cmd, MTLRenderPipelineDescriptor* d, NSError** e) {
    if (t_mtlb_own) return ((id (*)(id, SEL, id, NSError**))o_newRPS)(self, _cmd, d, e);
    return h_newRPSr(self, @selector(newRenderPipelineStateWithDescriptor:options:reflection:error:), d, MTLPipelineOptionNone, NULL, e);
}
static void h_newRPSoa(id self, SEL _cmd, MTLRenderPipelineDescriptor* d, MTLPipelineOption o, void (^h)(id, id, NSError*)) {
    MTLRenderPipelineDescriptor* dc = [d copy];
    ((void (*)(id, SEL, id, MTLPipelineOption, id))o_newRPSoa)(self, _cmd, d, o | REFL, ^(id ps, id refl, NSError* e) {
        note_rps(ps, dc, refl);
        [dc release];
        h(ps, refl, e);
    });
}
static void h_newRPSa(id self, SEL _cmd, MTLRenderPipelineDescriptor* d, void (^h)(id, NSError*)) {
    h_newRPSoa(self, @selector(newRenderPipelineStateWithDescriptor:options:completionHandler:), d, MTLPipelineOptionNone, ^(id ps, id refl, NSError* e) { (void)refl; h(ps, e); });
}
static id h_newCPSfr(id self, SEL _cmd, id<MTLFunction> f, MTLPipelineOption o, MTLAutoreleasedComputePipelineReflection* r, NSError** e) {
    MTLAutoreleasedComputePipelineReflection mine = nil;
    id ps = ((id (*)(id, SEL, id, MTLPipelineOption, MTLAutoreleasedComputePipelineReflection*, NSError**))o_newCPSfr)(self, _cmd, f, o | REFL, &mine, e);
    if (r) *r = mine;
    if (ps && !t_mtlb_own) note_cps(ps, f, mine);
    return ps;
}
static id h_newCPSf(id self, SEL _cmd, id<MTLFunction> f, NSError** e) {
    if (t_mtlb_own) return ((id (*)(id, SEL, id, NSError**))o_newCPSf)(self, _cmd, f, e);
    return h_newCPSfr(self, @selector(newComputePipelineStateWithFunction:options:reflection:error:), f, MTLPipelineOptionNone, NULL, e);
}
static id h_newCPSd(id self, SEL _cmd, MTLComputePipelineDescriptor* d, MTLPipelineOption o, MTLAutoreleasedComputePipelineReflection* r, NSError** e) {
    MTLAutoreleasedComputePipelineReflection mine = nil;
    id ps = ((id (*)(id, SEL, id, MTLPipelineOption, MTLAutoreleasedComputePipelineReflection*, NSError**))o_newCPSd)(self, _cmd, d, o | REFL, &mine, e);
    if (r) *r = mine;
    if (ps && !t_mtlb_own) note_cps(ps, d.computeFunction, mine);
    return ps;
}
static void h_newCPSfoa(id self, SEL _cmd, id<MTLFunction> f, MTLPipelineOption o, void (^h)(id, id, NSError*)) {
    ((void (*)(id, SEL, id, MTLPipelineOption, id))o_newCPSfoa)(self, _cmd, f, o | REFL, ^(id ps, id refl, NSError* e) { note_cps(ps, f, refl); h(ps, refl, e); });
}
static void h_newCPSfa(id self, SEL _cmd, id<MTLFunction> f, void (^h)(id, NSError*)) {
    h_newCPSfoa(self, @selector(newComputePipelineStateWithFunction:options:completionHandler:), f, MTLPipelineOptionNone, ^(id ps, id refl, NSError* e) { (void)refl; h(ps, e); });
}
static void h_newCPSda(id self, SEL _cmd, MTLComputePipelineDescriptor* d, MTLPipelineOption o, void (^h)(id, id, NSError*)) {
    id<MTLFunction> f = d.computeFunction;
    ((void (*)(id, SEL, id, MTLPipelineOption, id))o_newCPSda)(self, _cmd, d, o | REFL, ^(id ps, id refl, NSError* e) { note_cps(ps, f, refl); h(ps, refl, e); });
}
static id h_newDSS(id self, SEL _cmd, MTLDepthStencilDescriptor* d) {
    id s = ((id (*)(id, SEL, id))o_newDSS)(self, _cmd, d);
    if (s && !t_mtlb_own && !objc_getAssociatedObject(s, &kDss)) {
        WBDss* w = [[WBDss alloc] init];
        // Metal has no switch for the depth test: a compare that always passes is "off".
        w->ztest = d.depthCompareFunction != MTLCompareFunctionAlways;
        w->zwrite = d.depthWriteEnabled;
        w->zcmp = (uint32_t)d.depthCompareFunction;   // the same order as Vulkan's compare ops
        objc_setAssociatedObject(s, &kDss, w, OBJC_ASSOCIATION_RETAIN);
        [w release];
    }
    return s;
}

// ---------------------------------------------------------------- the thread's record of what BG3 has bound
// The layer keeps what BG3 bound per thread (t_bind_cb, t_pipe, t_vb, ...); a host of Metal has it per encoder. When
// one of BG3's calls on an encoder reaches a hook, the thread's record is that encoder's.
static __thread WBEnc* t_mh_enc;
static __thread uint64_t t_mh_set[2][3];   // the thread's own sets, [compute][set]: handles the layer's set table knows
static uint64_t mh_set_handle(int compute, uint32_t s) {
    if (!t_mh_set[compute][s]) {
        t_mh_set[compute][s] = (uint64_t)(uintptr_t)&t_mh_set[compute][s];   // an address no object of BG3's has
        pthread_mutex_lock(&g_fxl_lock);
        set_get(t_mh_set[compute][s]);
        pthread_mutex_unlock(&g_fxl_lock);
    }
    return t_mh_set[compute][s];
}
// The Recipe of the pipeline and depth-stencil state BG3 draws with, made when the pair is first drawn with.
static uint64_t mh_pair(WBEnc* e) {
    if (e->pair || !e->pipe) return e->pair;
    const uint64_t pp[2] = {(uint64_t)(uintptr_t)e->pipe, (uint64_t)(uintptr_t)e->dss};
    const uint64_t h = fnv64(pp, sizeof pp, FNV0) | 1;
    e->pair = h;
    if (g_rec && TABLE_FIND(g_rec, REC_CAP, h, 0)) return h;
    const WBPipe* p = e->pi;
    const WBDss* z = e->dss ? objc_getAssociatedObject(e->dss, &kDss) : nil;
    Recipe* r = calloc(1, sizeof *r);
    if (!r || !p) { free(r); return h; }
    r->have = 15;
    r->topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    r->ztest = z ? z->ztest : 0; r->zwrite = z ? z->zwrite : 0; r->zcmp = z ? z->zcmp : VK_COMPARE_OP_ALWAYS;
    r->ncolor = p->ncolor; memcpy(r->blend, p->blend, sizeof r->blend);
    r->depth_format = p->depth_format;
    if (p->key[0]) { r->st[r->nstages].stage = VK_SHADER_STAGE_VERTEX_BIT; r->st[r->nstages].key = p->key[0]; r->nstages++; }
    if (p->key[1]) { r->st[r->nstages].stage = VK_SHADER_STAGE_FRAGMENT_BIT; r->st[r->nstages].key = p->key[1]; r->nstages++; }
    r->nbind = p->nbind; memcpy(r->bind, p->bind, sizeof r->bind);
    r->nattr = p->nattr; memcpy(r->attr, p->attr, sizeof r->attr);
    r->nskin = p->skinned ? 1 : 0;
    pthread_mutex_lock(&g_fxl_lock);
    if (!g_rec) g_rec = calloc(REC_CAP, sizeof *g_rec);
    RecInfo* ri = g_rec ? TABLE_FIND(g_rec, REC_CAP, h, 1) : NULL;
    if (ri && !ri->r) ri->r = r; else free(r);
    pthread_mutex_unlock(&g_fxl_lock);
    return h;
}
// The thread's sets, from what the encoder has bound: the rows its pipeline has, and (set 2) every texture its
// fragment or compute stage reads, at the texture's own index.
static void mh_sets(WBEnc* e) {
    if (!e->dirty) return;
    e->dirty = 0;
    const int compute = e->kind == 2;
    SetInfo* si[3];
    for (uint32_t s = 0; s < 3; s++) {
        si[s] = set_find(mh_set_handle(compute, s));
        if (si[s]) memset(si[s]->slot, 0, sizeof si[s]->slot);
    }
    const WBPipe* p = e->pi;
    if (!p) return;
    for (uint32_t a = 0; a < p->narg; a++) {
        const MhArg* g = &p->arg[a];
        if (g->set >= 3 || g->binding >= DESC_SLOTS || !si[g->set]) continue;
        DescSlot* sl = &si[g->set]->slot[g->binding];
        if (g->kind == 0 && g->index < MH_BUFS) {
            id<MTLBuffer> b = e->buf[g->stage][g->index];
            if (!b) {   // constants given as bytes: the slot names their copy
                const uint64_t h = e->byt[g->stage][g->index];
                if (h) *sl = (DescSlot){VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 0, h, 0, g->size ? g->size : VK_WHOLE_SIZE, 0};
                continue;
            }
            mh_buf_note(b);
            *sl = (DescSlot){VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 0, (uint64_t)(uintptr_t)b, e->off[g->stage][g->index], g->size ? g->size : VK_WHOLE_SIZE, 0};
        } else if (g->kind == 1 && g->index < MH_TEXS) {
            id<MTLTexture> t = e->tex[g->stage][g->index];
            if (!t) continue;
            mh_img_note(t);
            *sl = (DescSlot){VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, (uint64_t)(uintptr_t)t, 0, 0, 0};
        } else if (g->kind == 2 && g->index < MH_SMPS) {
            id s = e->smp[g->stage][g->index];
            if (s) *sl = (DescSlot){VK_DESCRIPTOR_TYPE_SAMPLER, 0, 0, 0, 0, (uint64_t)(uintptr_t)s};
        }
    }
    const int st = compute ? 2 : 1;
    for (uint32_t k = 0; si[2] && k < p->nftex; k++) {
        const uint32_t idx = p->ftex[k];
        id<MTLTexture> t = idx < MH_TEXS ? e->tex[st][idx] : nil;
        if (!t || idx >= DESC_SLOTS) continue;
        mh_img_note(t);
        si[2]->slot[idx] = (DescSlot){VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, (uint64_t)(uintptr_t)t, 0, 0, 0};
    }
}
// Before the layer looks at a draw or a dispatch of BG3's on this encoder.
static void mh_load(WBEnc* e) {
    const wb_cmd c = (wb_cmd)(uintptr_t)e->cmd;
    if (e->kind == 1) {
        t_bind_cb = c;
        t_pipe = mh_pair(e);
        for (int k = 0; k < 8; k++) { t_vb[k] = (uint64_t)(uintptr_t)e->buf[0][k]; t_vbo[k] = e->off[0][k]; }
        for (uint32_t s = 0; s < 3; s++) { t_set[s] = mh_set_handle(0, s); t_ndyn[s] = 0; }
    } else {
        t_cbind_cb = c;
        t_cpipe = (uint64_t)(uintptr_t)e->pipe;
        for (uint32_t s = 0; s < 3; s++) { t_cset[s] = mh_set_handle(1, s); t_cndyn[s] = 0; }
    }
    if (t_mh_enc != e) { t_mh_enc = e; e->dirty = 1; }
    mh_sets(e);
}

// ---------------------------------------------------------------- BG3's state back after a draw of ours
static IMP o_rPipe, o_rDss, o_rBuf[2], o_rBufs[2], o_rBufOff[2], o_rBytes[2], o_rTex[2], o_rTexs[2], o_rSmp[2], o_rVp, o_rSc, o_rCull, o_rWind, o_rSref, o_rEnd;
static IMP o_d1, o_d2, o_d3, o_di1, o_di2, o_di3, o_dind, o_diind;
static IMP o_cPipe, o_cBuf, o_cBufs, o_cBufOff, o_cBytes, o_cTex, o_cTexs, o_cSmp, o_cDisp, o_cDispT, o_cDispI, o_cEnd;
// The first block BG3 hands over as bytes on each stage, said once (proof that the copies are taken: their slots then
// read through buf_cpu).
static atomic_int g_mh_bytes_said[3];
static void mh_bytes_say(int st, NSUInteger i, NSUInteger n, uint64_t h) {
    if (atomic_fetch_add(&g_mh_bytes_said[st], 1)) return;
    logf_("metal host: BG3 hands constants over as bytes on the %s stage (first at index %u, %u bytes): %s", st == 0 ? "vertex" : st == 1 ? "fragment" : "compute",
          (unsigned)i, (unsigned)n, h ? "copied for the layer" : "not copied (too large)");
}
// BG3's bytes constants at index i put back from their copy (a copy gone with the ring is counted, never guessed).
static atomic_ullong g_mh_bytes_lost;
static void mh_bytes_restore(id enc, IMP set, SEL sel, uint64_t h, NSUInteger i) {
    uint64_t n = 0;
    const uint8_t* p = mtlb_bytes_get(h, 0, &n);
    if (!p) {
        if (!atomic_fetch_add(&g_mh_bytes_lost, 1)) logf_("metal host: BG3's bytes constants at index %u were gone when a draw of ours ended: not put back", (unsigned)i);
        return;
    }
    ((void (*)(id, SEL, const void*, NSUInteger, NSUInteger))set)(enc, sel, p, (NSUInteger)n, i);
}
static void mtl_host_restore(wb_cmd h) {
    MtlCmd* c = (MtlCmd*)(uintptr_t)h;
    if (!c || c->host_kind != 1) return;
    id enc = c->host_enc;
    WBEnc* e = enc_rec(enc);
    if (!e) return;
    if (e->pipe) ((void (*)(id, SEL, id))o_rPipe)(enc, @selector(setRenderPipelineState:), e->pipe);
    if (e->dss) ((void (*)(id, SEL, id))o_rDss)(enc, @selector(setDepthStencilState:), e->dss);
    if (e->have_cull) ((void (*)(id, SEL, MTLCullMode))o_rCull)(enc, @selector(setCullMode:), e->cull);
    if (e->have_wind) ((void (*)(id, SEL, MTLWinding))o_rWind)(enc, @selector(setFrontFacingWinding:), e->wind);
    if (e->have_sref) ((void (*)(id, SEL, uint32_t))o_rSref)(enc, @selector(setStencilReferenceValue:), e->sref);
    if (e->have_vp) ((void (*)(id, SEL, MTLViewport))o_rVp)(enc, @selector(setViewport:), e->vp);
    if (e->have_sc) ((void (*)(id, SEL, MTLScissorRect))o_rSc)(enc, @selector(setScissorRect:), e->sc);
    for (int st = 0; st < 2; st++) {
        const SEL sb = st ? @selector(setFragmentBuffer:offset:atIndex:) : @selector(setVertexBuffer:offset:atIndex:);
        const SEL sx = st ? @selector(setFragmentTexture:atIndex:) : @selector(setVertexTexture:atIndex:);
        const SEL ss = st ? @selector(setFragmentSamplerState:atIndex:) : @selector(setVertexSamplerState:atIndex:);
        const SEL sy = st ? @selector(setFragmentBytes:length:atIndex:) : @selector(setVertexBytes:length:atIndex:);
        for (NSUInteger i = 0; i < MH_BUFS; i++) {
            if (e->buf[st][i]) ((void (*)(id, SEL, id, NSUInteger, NSUInteger))o_rBuf[st])(enc, sb, e->buf[st][i], e->off[st][i], i);
            else if (e->byt[st][i]) mh_bytes_restore(enc, o_rBytes[st], sy, e->byt[st][i], i);
        }
        for (NSUInteger i = 0; i < 32; i++) if (e->tex[st][i]) ((void (*)(id, SEL, id, NSUInteger))o_rTex[st])(enc, sx, e->tex[st][i], i);
        for (NSUInteger i = 0; i < MH_SMPS; i++) if (e->smp[st][i]) ((void (*)(id, SEL, id, NSUInteger))o_rSmp[st])(enc, ss, e->smp[st][i], i);
    }
}
static void mtl_host_restore_compute(wb_cmd h) {
    MtlCmd* c = (MtlCmd*)(uintptr_t)h;
    if (!c || c->host_kind != 2) return;
    id enc = c->host_enc;
    WBEnc* e = enc_rec(enc);
    if (!e) return;
    if (e->pipe) ((void (*)(id, SEL, id))o_cPipe)(enc, @selector(setComputePipelineState:), e->pipe);
    for (NSUInteger i = 0; i < MH_BUFS; i++) {
        if (e->buf[2][i]) ((void (*)(id, SEL, id, NSUInteger, NSUInteger))o_cBuf)(enc, @selector(setBuffer:offset:atIndex:), e->buf[2][i], e->off[2][i], i);
        else if (e->byt[2][i]) mh_bytes_restore(enc, o_cBytes, @selector(setBytes:length:atIndex:), e->byt[2][i], i);
    }
    for (NSUInteger i = 0; i < 32; i++) if (e->tex[2][i]) ((void (*)(id, SEL, id, NSUInteger))o_cTex)(enc, @selector(setTexture:atIndex:), e->tex[2][i], i);
    for (NSUInteger i = 0; i < MH_SMPS; i++) if (e->smp[2][i]) ((void (*)(id, SEL, id, NSUInteger))o_cSmp)(enc, @selector(setSamplerState:atIndex:), e->smp[2][i], i);
}

// ---------------------------------------------------------------- BG3's passes
static IMP o_rce, o_prce, o_cce, o_cced, o_ccet, o_present, o_presentAt, o_presentAfter, o_commit, o_nextDrawable;
static WBEnc* enc_new(id enc, id cb, int kind) {
    WBEnc* e = [[WBEnc alloc] init];
    e->cmd = cmd_of(cb);
    e->kind = kind;
    e->dirty = 1;
    objc_setAssociatedObject(enc, &kEnc, e, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    [e release];
    return e;
}
static uint8_t mh_load_op(MTLLoadAction a) { return a == MTLLoadActionLoad ? VK_ATTACHMENT_LOAD_OP_LOAD : a == MTLLoadActionClear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE; }
static void mh_pass(HostPass* hp, MTLRenderPassDescriptor* d) {
    memset(hp, 0, sizeof *hp);
    hp->fin0 = -1;
    // Colours first, then the depth, as BG3's Vulkan passes list them.
    for (int k = 0; k < 8 && hp->n < 8; k++) {
        id<MTLTexture> t = d.colorAttachments[k].texture;
        if (!t) continue;
        mh_img_note(t);
        if (!hp->w) { hp->w = (uint32_t)t.width; hp->h = (uint32_t)t.height; }
        hp->imgs[hp->n] = view_image((uint64_t)(uintptr_t)t);
        hp->layers[hp->n] = (uint32_t)d.colorAttachments[k].slice;
        hp->load[hp->n] = mh_load_op(d.colorAttachments[k].loadAction);
        hp->ini[hp->n] = hp->fin[hp->n] = 1;
        hp->n++;
    }
    id<MTLTexture> z = d.depthAttachment.texture;
    if (z && hp->n < 8) {
        mh_img_note(z);
        if (!hp->w) { hp->w = (uint32_t)z.width; hp->h = (uint32_t)z.height; }
        hp->imgs[hp->n] = view_image((uint64_t)(uintptr_t)z);
        hp->layers[hp->n] = (uint32_t)d.depthAttachment.slice;
        hp->load[hp->n] = mh_load_op(d.depthAttachment.loadAction);
        hp->ini[hp->n] = hp->fin[hp->n] = 1;
        hp->n++;
    }
    // A stencil image of its own (BG3's HUD pass has one beside its colour target).
    id<MTLTexture> st = d.stencilAttachment.texture;
    if (st && st != z && hp->n < 8) {
        mh_img_note(st);
        hp->imgs[hp->n] = view_image((uint64_t)(uintptr_t)st);
        hp->layers[hp->n] = (uint32_t)d.stencilAttachment.slice;
        hp->load[hp->n] = mh_load_op(d.stencilAttachment.loadAction);
        hp->ini[hp->n] = hp->fin[hp->n] = 1;
        hp->n++;
    }
    if (hp->n) { hp->img0 = hp->imgs[0]; hp->fin0 = 1; }
    // The layer's handle for a pass's set of targets: one value a set of images.
    hp->fb = fnv64(hp->imgs, sizeof hp->imgs, FNV0) | 1;
}
// ---------------------------------------------------------------- GPU time per pass, for a traced frame
// Metal has no timestamp inside a pass, but a pass can sample the GPU's clock at its stage boundaries (Apple GPUs:
// the start and end of its vertex and fragment stages; a compute encoder's start and end). While the layer's frame
// trace is armed each of BG3's passes gets four samples (two for compute), and its trace line the tag "g<n>"; three
// presents after the trace the samples are resolved and written to OUT/<trace name>-gpu.txt as
// "g<n> <kind> <start ms> v <ms> f <ms>" (start counted from the first sample). The Vulkan host's timestamp
// queries answer the same question there.
#define GS_MAX 4096
static struct { id<MTLCounterSampleBuffer> buf; int tried; uint32_t n, e; uint32_t at[GS_MAX / 2]; uint8_t kind[GS_MAX / 2]; char what[GS_MAX / 2][28]; int wait; pthread_mutex_t m; } g_gs = {.m = PTHREAD_MUTEX_INITIALIZER};
static int gs_ready(void) {
    if (g_gs.tried) return g_gs.buf != nil;
    g_gs.tried = 1;
    if (![g_mtlb_dev supportsCounterSampling:MTLCounterSamplingPointAtStageBoundary]) { logf_("gpu times: this GPU samples no counters at stage boundaries"); return 0; }
    id<MTLCounterSet> set = nil;
    for (id<MTLCounterSet> c in g_mtlb_dev.counterSets) if ([c.name isEqualToString:MTLCommonCounterSetTimestamp]) set = c;
    if (!set) { logf_("gpu times: no timestamp counter set"); return 0; }
    MTLCounterSampleBufferDescriptor* d = [[MTLCounterSampleBufferDescriptor alloc] init];
    d.counterSet = set; d.storageMode = MTLStorageModeShared; d.sampleCount = GS_MAX;
    NSError* err = nil;
    g_gs.buf = [g_mtlb_dev newCounterSampleBufferWithDescriptor:d error:&err];
    [d release];
    if (!g_gs.buf) logf_("gpu times: no sample buffer (%s)", err ? err.localizedDescription.UTF8String : "?");
    return g_gs.buf != nil;
}
// Entry for a pass of `kind` (1 render: 4 samples, 2 compute: 2), named `what` in the file; -1 none.
static int gs_take(int kind, const char* what) {
    if (!g_trace_armed || !gs_ready()) return -1;
    const uint32_t need = kind == 1 ? 4 : 2;
    pthread_mutex_lock(&g_gs.m);
    int e = -1;
    if (g_gs.n + need <= GS_MAX && g_gs.e < GS_MAX / 2) {
        e = (int)g_gs.e++;
        g_gs.at[e] = g_gs.n; g_gs.kind[e] = (uint8_t)kind; g_gs.n += need;
        snprintf(g_gs.what[e], sizeof g_gs.what[e], "%s", what);
        g_gs.wait = 3;
    }
    pthread_mutex_unlock(&g_gs.m);
    return e;
}
// A pass of the layer's own in a traced frame: timed like BG3's, named "own ..." and then by the first pipeline
// bound in it.
static __thread int t_gs_own = -1;
static void gs_own_pipe(const char* what) {
    if (t_gs_own < 0 || !g_trace_armed) return;
    pthread_mutex_lock(&g_gs.m);
    if ((uint32_t)t_gs_own < g_gs.e && (!strncmp(g_gs.what[t_gs_own], "own RP", 6) || !strcmp(g_gs.what[t_gs_own], "own CE"))) snprintf(g_gs.what[t_gs_own], sizeof g_gs.what[0], "own %s", strncmp(what, "wowbg3_", 7) ? what : what + 7);
    pthread_mutex_unlock(&g_gs.m);
    t_gs_own = -1;
}
static MTLRenderPassDescriptor* gs_own_render(MTLRenderPassDescriptor* d) {
    if (!g_trace_armed) return d;
    char what[28];
    id<MTLTexture> t = d.colorAttachments[0].texture ? d.colorAttachments[0].texture : d.depthAttachment.texture;
    snprintf(what, sizeof what, "own RP %ux%u", (unsigned)t.width, (unsigned)t.height);
    const int ge = gs_take(1, what);
    t_gs_own = ge;
    if (ge < 0) return d;
    d = [[d copy] autorelease];
    MTLRenderPassSampleBufferAttachmentDescriptor* sa = d.sampleBufferAttachments[0];
    sa.sampleBuffer = g_gs.buf;
    sa.startOfVertexSampleIndex = g_gs.at[ge]; sa.endOfVertexSampleIndex = g_gs.at[ge] + 1;
    sa.startOfFragmentSampleIndex = g_gs.at[ge] + 2; sa.endOfFragmentSampleIndex = g_gs.at[ge] + 3;
    return d;
}
static MTLComputePassDescriptor* gs_own_compute(void) {
    const int ge = g_trace_armed ? gs_take(2, "own CE") : -1;
    t_gs_own = ge;
    if (ge < 0) return nil;
    MTLComputePassDescriptor* d = [MTLComputePassDescriptor computePassDescriptor];
    MTLComputePassSampleBufferAttachmentDescriptor* sa = d.sampleBufferAttachments[0];
    sa.sampleBuffer = g_gs.buf;
    sa.startOfEncoderSampleIndex = g_gs.at[ge]; sa.endOfEncoderSampleIndex = g_gs.at[ge] + 1;
    return d;
}
// Called at each present's GPU end: once the traced frames are surely through, write the times.
static void gs_flush(void) {
    if (!g_gs.e || g_trace_armed || --g_gs.wait > 0) return;
    pthread_mutex_lock(&g_gs.m);
    NSData* data = [g_gs.buf resolveCounterRange:NSMakeRange(0, g_gs.n)];
    char path[1024];
    snprintf(path, sizeof path, "%s", outp("/trace-gpu.txt"));
    FILE* f = data ? fopen(path, "w") : NULL;
    if (f) {
        const MTLCounterResultTimestamp* t = data.bytes;
        uint64_t t0 = 0;
        for (uint32_t i = 0; i < g_gs.n; i++) if (t[i].timestamp != MTLCounterErrorValue && t[i].timestamp && (!t0 || t[i].timestamp < t0)) t0 = t[i].timestamp;
        for (uint32_t e = 0; e < g_gs.e; e++) {
            const MTLCounterResultTimestamp* q = t + g_gs.at[e];
            const int n = g_gs.kind[e] == 1 ? 4 : 2;
            int ok = 1;
            for (int k = 0; k < n; k++) ok = ok && q[k].timestamp != MTLCounterErrorValue && q[k].timestamp;
            if (!ok) { fprintf(f, "g%u %s none\n", e, g_gs.what[e]); continue; }
            if (n == 4) fprintf(f, "g%u [%s] at %.3f v %.3f f %.3f fstart %.3f\n", e, g_gs.what[e], (q[0].timestamp - t0) / 1e6, (q[1].timestamp - q[0].timestamp) / 1e6,
                                (q[3].timestamp - q[2].timestamp) / 1e6, (q[2].timestamp - t0) / 1e6);
            else fprintf(f, "g%u [%s] at %.3f c %.3f\n", e, g_gs.what[e], (q[0].timestamp - t0) / 1e6, (q[1].timestamp - q[0].timestamp) / 1e6);
        }
        fclose(f);
        logf_("gpu times: %u passes written to %s", g_gs.e, path);
    } else logf_("gpu times: the samples could not be resolved");
    g_gs.n = 0; g_gs.e = 0;
    pthread_mutex_unlock(&g_gs.m);
}

static id h_rce(id self, SEL _cmd, MTLRenderPassDescriptor* d) {
    if (t_mtlb_own) return ((id (*)(id, SEL, id))o_rce)(self, _cmd, gs_own_render(d));
    MtlCmd* c = cmd_of(self);
    HostPass hp;
    mh_pass(&hp, d);
    ev_pass_begin(VKCB(c), &hp);
    mtlb_close(c);   // a copy of ours made at the pass's begin ends before BG3's encoder starts
    if (g_trace_armed) {   // the layer's frame trace: this pass's line (trace_cb returns with the trace lock held)
        CbLog* l = trace_cb(VKCB(c));
        if (l) {
            cb_flush_pass(l);
            int n = snprintf(l->pass, sizeof l->pass, "RP %ux%u", hp.w, hp.h);
            for (uint32_t k = 0; k < hp.n && n < (int)sizeof l->pass - 80; k++) {
                char ds[96];
                img_desc(ds, sizeof ds, hp.imgs[k]);
                n += snprintf(l->pass + n, sizeof l->pass - (size_t)n, " [%s L%d]", ds, (int)hp.load[k]);
            }
            char gw[28];
            snprintf(gw, sizeof gw, "RP %ux%u", hp.w, hp.h);
            const int ge = gs_take(1, gw);
            if (ge >= 0) {
                d = [[d copy] autorelease];
                MTLRenderPassSampleBufferAttachmentDescriptor* sa = d.sampleBufferAttachments[0];
                sa.sampleBuffer = g_gs.buf;
                sa.startOfVertexSampleIndex = g_gs.at[ge]; sa.endOfVertexSampleIndex = g_gs.at[ge] + 1;
                sa.startOfFragmentSampleIndex = g_gs.at[ge] + 2; sa.endOfFragmentSampleIndex = g_gs.at[ge] + 3;
                snprintf(l->pass + n, sizeof l->pass - (size_t)n, " g%d", ge);
            }
            l->in_pass = 1;
            pthread_mutex_unlock(&g_trace_lock);
        }
    }
    id enc = ((id (*)(id, SEL, id))o_rce)(self, _cmd, d);
    if (enc) {
        WBEnc* e = enc_new(enc, self, 1);
        e->passed = 1;
        c->host_enc = enc; c->host_kind = 1;
    }
    return enc;
}
static void h_rEnd(id self, SEL _cmd) {
    WBEnc* e = enc_of(self);
    if (!e) { ((void (*)(id, SEL))o_rEnd)(self, _cmd); return; }
    MtlCmd* c = e->cmd;
    if (e->passed) ev_pass_ending(VKCB(c));
    ((void (*)(id, SEL))o_rEnd)(self, _cmd);
    if (t_mh_enc == e) t_mh_enc = nil;
    if (c->host_enc == self) mtlb_host_ended(c);
    if (e->passed) ev_pass_ended(VKCB(c));
    mtlb_close(c);
    objc_setAssociatedObject(self, &kEnc, nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}
// A parallel encoder's sub-encoders draw on other threads into one pass: the layer does not look into those (BG3
// for the Mac has shown none in a trace); the pass itself is still told.
static id h_prce(id self, SEL _cmd, MTLRenderPassDescriptor* d) {
    if (!t_mtlb_own) { static int said; if (!said++) logf_("metal host: BG3 made a parallel render encoder: its draws are not looked at"); }
    return ((id (*)(id, SEL, id))o_prce)(self, _cmd, d);
}

// ---------------------------------------------------------------- what BG3 sets on a render encoder
static void h_rPipe(id self, SEL _cmd, id ps) {
    WBEnc* e = enc_of(self);
    if (e && e->pipe != ps) { e->pipe = ps; e->pi = objc_getAssociatedObject(ps, &kPipe); e->pair = 0; e->dirty = 1; }
    ((void (*)(id, SEL, id))o_rPipe)(self, _cmd, ps);
}
static void h_rDss(id self, SEL _cmd, id s) {
    WBEnc* e = enc_of(self);
    if (e && e->dss != s) { e->dss = s; e->pair = 0; }
    ((void (*)(id, SEL, id))o_rDss)(self, _cmd, s);
}
#define BUF_HOOKS(V, st) \
static void h_r##V##Buf(id self, SEL _cmd, id b, NSUInteger off, NSUInteger i) { \
    WBEnc* e = i < MH_BUFS ? enc_of(self) : nil; \
    if (e) { e->buf[st][i] = b; e->off[st][i] = off; e->byt[st][i] = 0; e->dirty = 1; mh_buf_note(b); } \
    ((void (*)(id, SEL, id, NSUInteger, NSUInteger))o_rBuf[st])(self, _cmd, b, off, i); \
} \
static void h_r##V##Bufs(id self, SEL _cmd, const id* b, const NSUInteger* off, NSRange r) { \
    WBEnc* e = enc_of(self); \
    for (NSUInteger k = 0; e && k < r.length && r.location + k < MH_BUFS; k++) { e->buf[st][r.location + k] = b[k]; e->off[st][r.location + k] = off[k]; e->byt[st][r.location + k] = 0; e->dirty = 1; mh_buf_note(b[k]); } \
    ((void (*)(id, SEL, const id*, const NSUInteger*, NSRange))o_rBufs[st])(self, _cmd, b, off, r); \
} \
static void h_r##V##BufOff(id self, SEL _cmd, NSUInteger off, NSUInteger i) { \
    WBEnc* e = i < MH_BUFS ? enc_of(self) : nil; \
    if (e) { e->off[st][i] = off; e->dirty = 1; } \
    ((void (*)(id, SEL, NSUInteger, NSUInteger))o_rBufOff[st])(self, _cmd, off, i); \
} \
static void h_r##V##Bytes(id self, SEL _cmd, const void* bytes, NSUInteger n, NSUInteger i) { \
    WBEnc* e = i < MH_BUFS ? enc_of(self) : nil; \
    if (e) { e->buf[st][i] = nil; e->off[st][i] = 0; e->byt[st][i] = mtlb_bytes_put(bytes, n); e->dirty = 1; mh_bytes_say(st, i, n, e->byt[st][i]); }   /* constants handed over as bytes: a copy (Metal keeps none the layer could read) */ \
    ((void (*)(id, SEL, const void*, NSUInteger, NSUInteger))o_rBytes[st])(self, _cmd, bytes, n, i); \
} \
static void h_r##V##Tex(id self, SEL _cmd, id t, NSUInteger i) { \
    WBEnc* e = i < MH_TEXS ? enc_of(self) : nil; \
    if (e) { e->tex[st][i] = t; e->dirty = 1; } \
    ((void (*)(id, SEL, id, NSUInteger))o_rTex[st])(self, _cmd, t, i); \
} \
static void h_r##V##Texs(id self, SEL _cmd, const id* t, NSRange r) { \
    WBEnc* e = enc_of(self); \
    for (NSUInteger k = 0; e && k < r.length && r.location + k < MH_TEXS; k++) { e->tex[st][r.location + k] = t[k]; e->dirty = 1; } \
    ((void (*)(id, SEL, const id*, NSRange))o_rTexs[st])(self, _cmd, t, r); \
} \
static void h_r##V##Smp(id self, SEL _cmd, id s, NSUInteger i) { \
    WBEnc* e = i < MH_SMPS ? enc_of(self) : nil; \
    if (e) { e->smp[st][i] = s; e->dirty = 1; } \
    ((void (*)(id, SEL, id, NSUInteger))o_rSmp[st])(self, _cmd, s, i); \
}
BUF_HOOKS(V, 0)
BUF_HOOKS(F, 1)
static void h_rVp(id self, SEL _cmd, MTLViewport v) { WBEnc* e = enc_of(self); if (e) { e->vp = v; e->have_vp = 1; } ((void (*)(id, SEL, MTLViewport))o_rVp)(self, _cmd, v); }
static void h_rSc(id self, SEL _cmd, MTLScissorRect r) { WBEnc* e = enc_of(self); if (e) { e->sc = r; e->have_sc = 1; } ((void (*)(id, SEL, MTLScissorRect))o_rSc)(self, _cmd, r); }
static void h_rCull(id self, SEL _cmd, MTLCullMode m) { WBEnc* e = enc_of(self); if (e) { e->cull = m; e->have_cull = 1; } ((void (*)(id, SEL, MTLCullMode))o_rCull)(self, _cmd, m); }
static void h_rWind(id self, SEL _cmd, MTLWinding w) { WBEnc* e = enc_of(self); if (e) { e->wind = w; e->have_wind = 1; } ((void (*)(id, SEL, MTLWinding))o_rWind)(self, _cmd, w); }
static void h_rSref(id self, SEL _cmd, uint32_t v) { WBEnc* e = enc_of(self); if (e) { e->sref = v; e->have_sref = 1; } ((void (*)(id, SEL, uint32_t))o_rSref)(self, _cmd, v); }

// ---------------------------------------------------------------- BG3's draws
// Every draw through the hooks, counted for the gpu line: BG3's on an encoder the host has a record of, BG3's on one it
// has none of (its draws reach no part of the layer), the layer's own, and BG3's indexed draws the layer dropped (a
// hidden figure's, or one the void takes out). Mac 0.2.0.4: after each ~500 m jump the G-buffer pass had no bind and
// no figure or surface draw was seen, while the scene before the first jump had 19 binds a pass; these say whether
// BG3 stopped drawing or its draws stopped reaching the layer.
static atomic_ullong g_mh_draws[4];   // 0 BG3's with a record, 1 BG3's without, 2 ours, 3 BG3's indexed ones dropped
static inline WBEnc* enc_draw(id self) {
    if (t_mtlb_own) { atomic_fetch_add_explicit(&g_mh_draws[2], 1, memory_order_relaxed); return nil; }
    WBEnc* e = objc_getAssociatedObject(self, &kEnc);
    atomic_fetch_add_explicit(&g_mh_draws[e ? 0 : 1], 1, memory_order_relaxed);
    return e;
}
// The constants a draw reads may have been bound since the last one: the layer is told once a change.
static inline void mh_bound(WBEnc* e, int was_dirty) { if (was_dirty) ev_bound(VKCB(e->cmd)); }
#define DRAW_PLAIN(e, v, i, fv, fi) do { if (e) { const int wd = e->dirty; mh_load(e); mh_bound(e, wd); ev_draw(VKCB(e->cmd), (uint32_t)(v), (uint32_t)(i), (uint32_t)(fv), (uint32_t)(fi)); } } while (0)
static void h_d1(id self, SEL _cmd, MTLPrimitiveType p, NSUInteger a, NSUInteger n) {
    WBEnc* e = enc_draw(self); DRAW_PLAIN(e, n, 1, a, 0);
    ((void (*)(id, SEL, MTLPrimitiveType, NSUInteger, NSUInteger))o_d1)(self, _cmd, p, a, n);
}
static void h_d2(id self, SEL _cmd, MTLPrimitiveType p, NSUInteger a, NSUInteger n, NSUInteger ic) {
    WBEnc* e = enc_draw(self); DRAW_PLAIN(e, n, ic, a, 0);
    ((void (*)(id, SEL, MTLPrimitiveType, NSUInteger, NSUInteger, NSUInteger))o_d2)(self, _cmd, p, a, n, ic);
}
static void h_d3(id self, SEL _cmd, MTLPrimitiveType p, NSUInteger a, NSUInteger n, NSUInteger ic, NSUInteger bi) {
    WBEnc* e = enc_draw(self); DRAW_PLAIN(e, n, ic, a, bi);
    ((void (*)(id, SEL, MTLPrimitiveType, NSUInteger, NSUInteger, NSUInteger, NSUInteger))o_d3)(self, _cmd, p, a, n, ic, bi);
}
// An indexed draw: 1 when BG3's draw goes ahead. The index buffer is the thread's (t_ib) at the offset BG3 gives,
// so the first index is 0.
static int mh_indexed(id self, NSUInteger n, MTLIndexType t, id ib, NSUInteger off, NSUInteger ic, NSInteger bv, NSUInteger bi) {
    WBEnc* e = enc_draw(self);
    if (!e) return 1;
    const int wd = e->dirty;
    mh_load(e);
    mh_buf_note(ib);
    t_ib_cb = (wb_cmd)(uintptr_t)e->cmd; t_ib = (uint64_t)(uintptr_t)ib; t_ibo = off; t_ibt = t == MTLIndexTypeUInt32 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
    mh_bound(e, wd);
    const int go = ev_draw_indexed(VKCB(e->cmd), (uint32_t)n, (uint32_t)ic, 0, (int32_t)bv, (uint32_t)bi);
    if (!go) atomic_fetch_add_explicit(&g_mh_draws[3], 1, memory_order_relaxed);
    return go;
}
static void h_di1(id self, SEL _cmd, MTLPrimitiveType p, NSUInteger n, MTLIndexType t, id ib, NSUInteger off) {
    if (!mh_indexed(self, n, t, ib, off, 1, 0, 0)) return;
    ((void (*)(id, SEL, MTLPrimitiveType, NSUInteger, MTLIndexType, id, NSUInteger))o_di1)(self, _cmd, p, n, t, ib, off);
}
static void h_di2(id self, SEL _cmd, MTLPrimitiveType p, NSUInteger n, MTLIndexType t, id ib, NSUInteger off, NSUInteger ic) {
    if (!mh_indexed(self, n, t, ib, off, ic, 0, 0)) return;
    ((void (*)(id, SEL, MTLPrimitiveType, NSUInteger, MTLIndexType, id, NSUInteger, NSUInteger))o_di2)(self, _cmd, p, n, t, ib, off, ic);
}
static void h_di3(id self, SEL _cmd, MTLPrimitiveType p, NSUInteger n, MTLIndexType t, id ib, NSUInteger off, NSUInteger ic, NSInteger bv, NSUInteger bi) {
    if (!mh_indexed(self, n, t, ib, off, ic, bv, bi)) return;
    ((void (*)(id, SEL, MTLPrimitiveType, NSUInteger, MTLIndexType, id, NSUInteger, NSUInteger, NSInteger, NSUInteger))o_di3)(self, _cmd, p, n, t, ib, off, ic, bv, bi);
}
static void h_dind(id self, SEL _cmd, MTLPrimitiveType p, id buf, NSUInteger off) {
    WBEnc* e = enc_draw(self);
    if (e) { mh_load(e); ev_draw_indirect(VKCB(e->cmd), 1, 0); }
    ((void (*)(id, SEL, MTLPrimitiveType, id, NSUInteger))o_dind)(self, _cmd, p, buf, off);
}
static void h_diind(id self, SEL _cmd, MTLPrimitiveType p, MTLIndexType t, id ib, NSUInteger ioff, id buf, NSUInteger off) {
    WBEnc* e = enc_draw(self);
    if (e) {
        mh_load(e);
        mh_buf_note(ib);
        t_ib_cb = (wb_cmd)(uintptr_t)e->cmd; t_ib = (uint64_t)(uintptr_t)ib; t_ibo = ioff; t_ibt = t == MTLIndexTypeUInt32 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
        if (!ev_draw_indirect(VKCB(e->cmd), 1, 1)) return;
    }
    ((void (*)(id, SEL, MTLPrimitiveType, MTLIndexType, id, NSUInteger, id, NSUInteger))o_diind)(self, _cmd, p, t, ib, ioff, buf, off);
}

// ---------------------------------------------------------------- BG3's compute
static id mh_cce(id self, id enc) {
    if (enc && !t_mtlb_own) {
        MtlCmd* c = cmd_of(self);
        mtlb_close(c);
        enc_new(enc, self, 2);
        c->host_enc = enc; c->host_kind = 2;
    }
    return enc;
}
// A traced frame's compute encoder is made through a descriptor that carries its two GPU clock samples.
static MTLComputePassDescriptor* mh_cce_timed(id self, MTLComputePassDescriptor* d, MTLDispatchType t) {
    if (t_mtlb_own || !g_trace_armed) return nil;
    CbLog* l = trace_cb(VKCB(cmd_of(self)));
    if (!l) return nil;
    const int ge = gs_take(2, "CE");
    if (ge >= 0) {
        cb_flush_pass(l);
        cb_printf(l, "  CE g%d\n", ge);
        if (d) d = [[d copy] autorelease];
        else { d = [MTLComputePassDescriptor computePassDescriptor]; d.dispatchType = t; }
        MTLComputePassSampleBufferAttachmentDescriptor* sa = d.sampleBufferAttachments[0];
        sa.sampleBuffer = g_gs.buf;
        sa.startOfEncoderSampleIndex = g_gs.at[ge]; sa.endOfEncoderSampleIndex = g_gs.at[ge] + 1;
    } else d = nil;
    pthread_mutex_unlock(&g_trace_lock);
    return d;
}
static id h_cce(id self, SEL _cmd) {
    MTLComputePassDescriptor* td = t_mtlb_own ? gs_own_compute() : mh_cce_timed(self, nil, MTLDispatchTypeSerial);
    if (td) return mh_cce(self, ((id (*)(id, SEL, id))o_cced)(self, sel_registerName("computeCommandEncoderWithDescriptor:"), td));
    return mh_cce(self, ((id (*)(id, SEL))o_cce)(self, _cmd));
}
static id h_cced(id self, SEL _cmd, id d) {
    MTLComputePassDescriptor* td = mh_cce_timed(self, d, MTLDispatchTypeSerial);
    return mh_cce(self, ((id (*)(id, SEL, id))o_cced)(self, _cmd, td ? td : d));
}
static id h_ccet(id self, SEL _cmd, MTLDispatchType t) {
    MTLComputePassDescriptor* td = mh_cce_timed(self, nil, t);
    if (td) return mh_cce(self, ((id (*)(id, SEL, id))o_cced)(self, sel_registerName("computeCommandEncoderWithDescriptor:"), td));
    return mh_cce(self, ((id (*)(id, SEL, MTLDispatchType))o_ccet)(self, _cmd, t));
}
static void h_cEnd(id self, SEL _cmd) {
    WBEnc* e = enc_of(self);
    ((void (*)(id, SEL))o_cEnd)(self, _cmd);
    if (!e) return;
    if (t_mh_enc == e) t_mh_enc = nil;
    MtlCmd* c = e->cmd;
    if (c->host_enc == self) mtlb_host_ended(c);
    ev_compute_ended(VKCB(c));
    mtlb_close(c);
    objc_setAssociatedObject(self, &kEnc, nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}
static void h_cPipe(id self, SEL _cmd, id ps) {
    WBEnc* e = enc_of(self);
    if (e && e->pipe != ps) { e->pipe = ps; e->pi = objc_getAssociatedObject(ps, &kPipe); e->dirty = 1; }
    ((void (*)(id, SEL, id))o_cPipe)(self, _cmd, ps);
}
static void h_cBuf(id self, SEL _cmd, id b, NSUInteger off, NSUInteger i) {
    WBEnc* e = i < MH_BUFS ? enc_of(self) : nil;
    if (e) { e->buf[2][i] = b; e->off[2][i] = off; e->byt[2][i] = 0; e->dirty = 1; mh_buf_note(b); }
    ((void (*)(id, SEL, id, NSUInteger, NSUInteger))o_cBuf)(self, _cmd, b, off, i);
}
static void h_cBufs(id self, SEL _cmd, const id* b, const NSUInteger* off, NSRange r) {
    WBEnc* e = enc_of(self);
    for (NSUInteger k = 0; e && k < r.length && r.location + k < MH_BUFS; k++) { e->buf[2][r.location + k] = b[k]; e->off[2][r.location + k] = off[k]; e->byt[2][r.location + k] = 0; e->dirty = 1; mh_buf_note(b[k]); }
    ((void (*)(id, SEL, const id*, const NSUInteger*, NSRange))o_cBufs)(self, _cmd, b, off, r);
}
static void h_cBufOff(id self, SEL _cmd, NSUInteger off, NSUInteger i) {
    WBEnc* e = i < MH_BUFS ? enc_of(self) : nil;
    if (e) { e->off[2][i] = off; e->dirty = 1; }
    ((void (*)(id, SEL, NSUInteger, NSUInteger))o_cBufOff)(self, _cmd, off, i);
}
static void h_cBytes(id self, SEL _cmd, const void* bytes, NSUInteger n, NSUInteger i) {
    WBEnc* e = i < MH_BUFS ? enc_of(self) : nil;
    if (e) { e->buf[2][i] = nil; e->off[2][i] = 0; e->byt[2][i] = mtlb_bytes_put(bytes, n); e->dirty = 1; mh_bytes_say(2, i, n, e->byt[2][i]); }
    ((void (*)(id, SEL, const void*, NSUInteger, NSUInteger))o_cBytes)(self, _cmd, bytes, n, i);
}
static void h_cTex(id self, SEL _cmd, id t, NSUInteger i) {
    WBEnc* e = i < MH_TEXS ? enc_of(self) : nil;
    if (e) { e->tex[2][i] = t; e->dirty = 1; }
    ((void (*)(id, SEL, id, NSUInteger))o_cTex)(self, _cmd, t, i);
}
static void h_cTexs(id self, SEL _cmd, const id* t, NSRange r) {
    WBEnc* e = enc_of(self);
    for (NSUInteger k = 0; e && k < r.length && r.location + k < MH_TEXS; k++) { e->tex[2][r.location + k] = t[k]; e->dirty = 1; }
    ((void (*)(id, SEL, const id*, NSRange))o_cTexs)(self, _cmd, t, r);
}
static void h_cSmp(id self, SEL _cmd, id s, NSUInteger i) {
    WBEnc* e = i < MH_SMPS ? enc_of(self) : nil;
    if (e) { e->smp[2][i] = s; e->dirty = 1; }
    ((void (*)(id, SEL, id, NSUInteger))o_cSmp)(self, _cmd, s, i);
}
static void h_cDisp(id self, SEL _cmd, MTLSize g, MTLSize l) {
    WBEnc* e = enc_of(self);
    if (e) {
        mh_load(e);
        if (g_trace_armed) { CbLog* tl = trace_cb(VKCB(e->cmd)); if (tl) { tl->dispatches++; trace_dispatch_reads(tl, VKCB(e->cmd), (uint32_t)g.width, (uint32_t)g.height, (uint32_t)g.depth); pthread_mutex_unlock(&g_trace_lock); } }
        if (!ev_dispatch(VKCB(e->cmd))) return;
    }
    ((void (*)(id, SEL, MTLSize, MTLSize))o_cDisp)(self, _cmd, g, l);
    if (e) ev_dispatched(VKCB(e->cmd));
}
static void h_cDispT(id self, SEL _cmd, MTLSize t, MTLSize l) {
    WBEnc* e = enc_of(self);
    if (e) { mh_load(e); if (!ev_dispatch(VKCB(e->cmd))) return; }
    ((void (*)(id, SEL, MTLSize, MTLSize))o_cDispT)(self, _cmd, t, l);
    if (e) ev_dispatched(VKCB(e->cmd));
}
static void h_cDispI(id self, SEL _cmd, id buf, NSUInteger off, MTLSize l) {
    WBEnc* e = enc_of(self);
    if (e) {
        mh_load(e);
        if (g_trace_armed) { CbLog* tl = trace_cb(VKCB(e->cmd)); if (tl) { tl->dispatches++; trace_dispatch_reads(tl, VKCB(e->cmd), 0, 0, 0); pthread_mutex_unlock(&g_trace_lock); } }
        ev_dispatch_indirect(VKCB(e->cmd), off);
    }
    ((void (*)(id, SEL, id, NSUInteger, MTLSize))o_cDispI)(self, _cmd, buf, off, l);
}

// ---------------------------------------------------------------- BG3's submits and its present
// BG3 draws a frame and presents it on one command buffer: its commit is the layer's submit and, where the buffer
// presents a drawable, its present. The compositor's work for that picture is recorded into the same command
// buffer before the commit (cmd_begin_present).
// The layer BG3 presents its picture from (the first whose drawable a command buffer of BG3's presents; again if BG3
// presents another one). Only its drawables are the picture's (is_swapchain_image) and only its size goes to the WoW
// side: any other CAMetalLayer in the process (an overlay, a system view) at another size had both.
static _Atomic(uintptr_t) g_mh_layer;
static void mh_presented(id cb, id<MTLDrawable> d) {
    id<MTLTexture> t = [(id<CAMetalDrawable>)d texture];
    if (t) objc_setAssociatedObject(cb, &kPresented, t, OBJC_ASSOCIATION_RETAIN);
    CAMetalLayer* l = [(id<CAMetalDrawable>)d layer];
    const uintptr_t was = atomic_exchange(&g_mh_layer, (uintptr_t)l);
    if (was != (uintptr_t)l) logf_("metal host: BG3's picture layer is %p (%.0fx%.0f)", (void*)l, l.drawableSize.width, l.drawableSize.height);
}
static void h_present(id self, SEL _cmd, id<MTLDrawable> d) { if (!t_mtlb_own) mh_presented(self, d); ((void (*)(id, SEL, id))o_present)(self, _cmd, d); }
static void h_presentAt(id self, SEL _cmd, id<MTLDrawable> d, CFTimeInterval t) { if (!t_mtlb_own) mh_presented(self, d); ((void (*)(id, SEL, id, CFTimeInterval))o_presentAt)(self, _cmd, d, t); }
static void h_presentAfter(id self, SEL _cmd, id<MTLDrawable> d, CFTimeInterval t) { if (!t_mtlb_own) mh_presented(self, d); ((void (*)(id, SEL, id, CFTimeInterval))o_presentAfter)(self, _cmd, d, t); }
// A request's capture of the presented picture (the layer's request file, as on Linux): copied on the command
// buffer that presents it and written when that buffer has run.
static void mh_capture(MtlCmd* c, id<MTLTexture> t) {
    if (!g_req.active) return;
    if (g_req.index++ % g_req.every != 0) return;
    const uint32_t w = (uint32_t)t.width, h = (uint32_t)t.height;
    t_mtlb_own++;
    id<MTLBuffer> b = [g_mtlb_dev newBufferWithLength:(NSUInteger)w * h * 4 options:MTLResourceStorageModeShared];
    t_mtlb_own--;
    if (!b) return;
    mtlb_tex_buf(c, t, 0, 0, w, h, 1, b, 0);
    mtlb_close(c);
    const int k = g_req.frames_written++;
    const int last = --g_req.remaining <= 0;
    if (last) g_req.active = 0;
    char path[200], json[200];
    snprintf(path, sizeof path, "%s/%s-%04d.raw", out_dir(), g_req.tag, k);
    snprintf(json, sizeof json, "%s/%s.json", out_dir(), g_req.tag);
    NSString* p = [NSString stringWithUTF8String:path]; NSString* j = [NSString stringWithUTF8String:json];
    const unsigned long long present = g_req.presents;
    const int fmt = (int)mh_wire(t.pixelFormat);
    const double when = now_s();
    [c->cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
        (void)done;
        FILE* f = fopen(p.UTF8String, "wb");
        if (f) { fwrite(b.contents, (size_t)w * h * 4, 1, f); fclose(f); }
        FILE* jf = fopen(j.UTF8String, k == 0 ? "w" : "a");
        if (jf) { fprintf(jf, "{\"frame\":%d,\"present\":%llu,\"time\":%.6f,\"width\":%u,\"height\":%u,\"format\":%d}\n", k, present, when, w, h, fmt); fclose(jf); }
        [b release];
        if (last) logf_("request done: %d frames", k + 1);
    }];
}
// BG3's time on the GPU, from each of its command buffers' own start and end (Metal's clock): the sum per present,
// and the span from one present's end to the next. Logged every 300 presents beside the layer's perf line; the
// Vulkan host has timestamp queries for this, Metal has none inside a buffer.
static struct { pthread_mutex_t m; double busy, last_end, span, span_max, busy_cur, busy_max; uint64_t bufs, frames; } g_mh_gpu = {PTHREAD_MUTEX_INITIALIZER, 0, 0, 0, 0, 0, 0, 0, 0};
static void mh_gpu_done(double start, double end, int present) {
    if (!(end > start)) return;
    pthread_mutex_lock(&g_mh_gpu.m);
    g_mh_gpu.busy += end - start; g_mh_gpu.busy_cur += end - start; g_mh_gpu.bufs++;
    if (present) {
        if (g_mh_gpu.last_end > 0) { const double d = end - g_mh_gpu.last_end; g_mh_gpu.span += d; if (d > g_mh_gpu.span_max) g_mh_gpu.span_max = d; }
        if (g_mh_gpu.busy_cur > g_mh_gpu.busy_max) g_mh_gpu.busy_max = g_mh_gpu.busy_cur;
        g_mh_gpu.busy_cur = 0;
        g_mh_gpu.last_end = end;
        gs_flush();
        if (++g_mh_gpu.frames % 300 == 0) {
            unsigned long long dr[4];
            for (int k = 0; k < 4; k++) dr[k] = atomic_exchange_explicit(&g_mh_draws[k], 0, memory_order_relaxed);
            logf_("gpu: BG3's command buffers, 300 presents: %.1f per present, on the GPU %.2f ms per present (max %.2f), GPU end of one present to the next %.2f ms (max %.2f);"
                  " BG3's draws %.1f per present (%llu on an encoder the host has no record of, %llu indexed ones dropped by the layer), the layer's own %.1f",
                  g_mh_gpu.bufs / 300.0, g_mh_gpu.busy / 300.0 * 1e3, g_mh_gpu.busy_max * 1e3, g_mh_gpu.span / 300.0 * 1e3, g_mh_gpu.span_max * 1e3,
                  (dr[0] + dr[1]) / 300.0, dr[1], dr[3], dr[2] / 300.0);
            g_mh_gpu.busy = g_mh_gpu.span = g_mh_gpu.span_max = g_mh_gpu.busy_max = 0; g_mh_gpu.bufs = 0;
        }
    }
    pthread_mutex_unlock(&g_mh_gpu.m);
}
static void h_commit(id self, SEL _cmd) {
    WBCmd* box = t_mtlb_own ? nil : objc_getAssociatedObject(self, &kCmd);
    if (!box) { ((void (*)(id, SEL))o_commit)(self, _cmd); return; }   // a command buffer of ours, or one BG3 made no encoder on
    MtlCmd* c = &box->c;
    const uint64_t t_in = now_ns();
    const uint64_t hq = (uint64_t)(uintptr_t)[(id<MTLCommandBuffer>)self commandQueue];
    VkCommandBuffer one = VKCB(c);
    // The end of BG3's recording into this buffer (Vulkan: EndCommandBuffer): the surfaces' albedo pass the G-buffer's
    // buffer owes (wowbg3_surf.inc.c). Without it no slot had an albedo pass and every frame's surfaces were "stale"
    // (2026-11-20: blood drew as a black hole, then as BG3's own pixels).
    surf_end_cb(WC(one));
    ev_submit_queue(hq);
    ev_submit(1, &one);
    if (g_trace_armed && g_trace_out) {
        pthread_mutex_lock(&g_trace_lock);
        fprintf(g_trace_out, "SUBMIT %llu queue %llx: 1 cbs\n", (unsigned long long)++g_trace_submits, (unsigned long long)hq);
        trace_submit_cbs(1, &one);
        pthread_mutex_unlock(&g_trace_lock);
    }
    id<MTLTexture> presented = objc_getAssociatedObject(self, &kPresented);
    if (presented) {
        pthread_mutex_lock(&g_lock);
        const uint64_t t_locked = now_ns();
        uint64_t times[3] = {0, 0, 0};
        g_req.presents++;
        if (g_trace_armed && g_trace_out) {
            pthread_mutex_lock(&g_trace_lock);
            fprintf(g_trace_out, "PRESENT %ux%u (format %d)\n", (uint32_t)presented.width, (uint32_t)presented.height, (int)mh_wire(presented.pixelFormat));
            if (--g_trace_armed == 0) { fclose(g_trace_out); g_trace_out = NULL; logf_("trace done"); }
            pthread_mutex_unlock(&g_trace_lock);
        }
        const wb_present pr = {hq, (uint64_t)(uintptr_t)presented, (uint32_t)presented.width, (uint32_t)presented.height, mtlb_wb_fmt(presented.pixelFormat), (uint64_t)(uintptr_t)c};
        ev_present(hq, &pr, t_in, times);
        mh_capture(c, presented);
        perf_present(now_ns() - t_in, t_locked - t_in, times[0], times[1], times[2]);
        pthread_mutex_unlock(&g_lock);
        objc_setAssociatedObject(self, &kPresented, nil, OBJC_ASSOCIATION_RETAIN);
    }
    mtlb_close(c);
    const int is_present = presented != nil;
    [(id<MTLCommandBuffer>)self addCompletedHandler:^(id<MTLCommandBuffer> done) { mh_gpu_done(done.GPUStartTime, done.GPUEndTime, is_present); }];
    const uint64_t t = now_ns();
    ((void (*)(id, SEL))o_commit)(self, _cmd);
    if (presented) perf_next(now_ns() - t);
}
// The layer's drawables can be copied and drawn over (the Linux layer adds the copy usage to BG3's swapchain the
// same way), and their textures are known as the picture's.
static id h_nextDrawable(CAMetalLayer* self, SEL _cmd) {
    if (self.framebufferOnly) {
        self.framebufferOnly = NO;
        logf_("metal host: BG3's layer is %.0fx%.0f; its drawables can now be copied", self.drawableSize.width, self.drawableSize.height);
    }
    // BG3's picture size for the WoW side (link/bg3size.txt, as the Vulkan layer writes it at swapchain creation):
    // written when it changes, so benilla follows a resolution set in BG3's options (benilla 0143). Only from the layer
    // BG3 presents (or any layer until one has presented).
    const uintptr_t pic = atomic_load(&g_mh_layer);
    const int ours = !pic || pic == (uintptr_t)self;
    if (ours) bg3_size_note((uint32_t)self.drawableSize.width, (uint32_t)self.drawableSize.height);
    else {
        static _Atomic(uintptr_t) said;
        if (atomic_exchange(&said, (uintptr_t)self) != (uintptr_t)self)
            logf_("metal host: layer %p (%.0fx%.0f) is not BG3's picture: its size not sent, its drawables not the picture's", (void*)self, self.drawableSize.width, self.drawableSize.height);
    }
    id d = ((id (*)(id, SEL))o_nextDrawable)(self, _cmd);
    if (d && ours) {
        static atomic_uint next;
        const uint64_t t = (uint64_t)(uintptr_t)[(id<CAMetalDrawable>)d texture];
        if (!is_swapchain_image(t)) atomic_store_explicit(&g_mh_drawable[atomic_fetch_add(&next, 1) % 4], t, memory_order_relaxed);
    }
    return d;
}

// ---------------------------------------------------------------- start
static int hooks_install(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) { logf_("metal host: no Metal device"); return 0; }
        mtlb_start(dev, g_msl_all, (uint32_t)(sizeof g_msl_all / sizeof g_msl_all[0]));
        // One object of each kind, for its class.
        t_mtlb_own++;
        id<MTLCommandQueue> q = [dev newCommandQueue];
        id<MTLCommandBuffer> cb = [q commandBuffer];
        MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:4 height:4 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget;
        td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLBuffer> buf = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = tex;
        rp.colorAttachments[0].loadAction = MTLLoadActionDontCare;
        rp.colorAttachments[0].storeAction = MTLStoreActionDontCare;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        Class cRender = object_getClass(re);
        [re endEncoding];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        Class cCompute = object_getClass(ce);
        [ce endEncoding];
        Class cDev = object_getClass(dev), cCb = object_getClass(cb), cTex = object_getClass(tex), cBuf = object_getClass(buf);
        [cb commit];
        [tex release]; [buf release]; [q release];
        t_mtlb_own--;
        logf_("metal host: classes: device %s, command buffer %s, encoders %s / %s, texture %s, buffer %s", class_getName(cDev), class_getName(cCb),
              class_getName(cRender), class_getName(cCompute), class_getName(cTex), class_getName(cBuf));

        o_newRPSr = swap(cDev, "newRenderPipelineStateWithDescriptor:options:reflection:error:", (IMP)h_newRPSr);
        o_newRPS = swap(cDev, "newRenderPipelineStateWithDescriptor:error:", (IMP)h_newRPS);
        o_newRPSoa = swap(cDev, "newRenderPipelineStateWithDescriptor:options:completionHandler:", (IMP)h_newRPSoa);
        o_newRPSa = swap(cDev, "newRenderPipelineStateWithDescriptor:completionHandler:", (IMP)h_newRPSa);
        o_newCPSfr = swap(cDev, "newComputePipelineStateWithFunction:options:reflection:error:", (IMP)h_newCPSfr);
        o_newCPSf = swap(cDev, "newComputePipelineStateWithFunction:error:", (IMP)h_newCPSf);
        o_newCPSd = swap(cDev, "newComputePipelineStateWithDescriptor:options:reflection:error:", (IMP)h_newCPSd);
        o_newCPSfoa = swap(cDev, "newComputePipelineStateWithFunction:options:completionHandler:", (IMP)h_newCPSfoa);
        o_newCPSfa = swap(cDev, "newComputePipelineStateWithFunction:completionHandler:", (IMP)h_newCPSfa);
        o_newCPSda = swap(cDev, "newComputePipelineStateWithDescriptor:options:completionHandler:", (IMP)h_newCPSda);
        o_newDSS = swap(cDev, "newDepthStencilStateWithDescriptor:", (IMP)h_newDSS);
        o_newBufLen = swap(cDev, "newBufferWithLength:options:", (IMP)h_newBufLen);
        o_newBufBytes = swap(cDev, "newBufferWithBytes:length:options:", (IMP)h_newBufBytes);
        o_newBufNoCopy = swap(cDev, "newBufferWithBytesNoCopy:length:options:deallocator:", (IMP)h_newBufNoCopy);

        o_rPipe = swap(cRender, "setRenderPipelineState:", (IMP)h_rPipe);
        o_rDss = swap(cRender, "setDepthStencilState:", (IMP)h_rDss);
        o_rBuf[0] = swap(cRender, "setVertexBuffer:offset:atIndex:", (IMP)h_rVBuf);
        o_rBuf[1] = swap(cRender, "setFragmentBuffer:offset:atIndex:", (IMP)h_rFBuf);
        o_rBufs[0] = swap(cRender, "setVertexBuffers:offsets:withRange:", (IMP)h_rVBufs);
        o_rBufs[1] = swap(cRender, "setFragmentBuffers:offsets:withRange:", (IMP)h_rFBufs);
        o_rBufOff[0] = swap(cRender, "setVertexBufferOffset:atIndex:", (IMP)h_rVBufOff);
        o_rBufOff[1] = swap(cRender, "setFragmentBufferOffset:atIndex:", (IMP)h_rFBufOff);
        o_rBytes[0] = swap(cRender, "setVertexBytes:length:atIndex:", (IMP)h_rVBytes);
        o_rBytes[1] = swap(cRender, "setFragmentBytes:length:atIndex:", (IMP)h_rFBytes);
        o_rTex[0] = swap(cRender, "setVertexTexture:atIndex:", (IMP)h_rVTex);
        o_rTex[1] = swap(cRender, "setFragmentTexture:atIndex:", (IMP)h_rFTex);
        o_rTexs[0] = swap(cRender, "setVertexTextures:withRange:", (IMP)h_rVTexs);
        o_rTexs[1] = swap(cRender, "setFragmentTextures:withRange:", (IMP)h_rFTexs);
        o_rSmp[0] = swap(cRender, "setVertexSamplerState:atIndex:", (IMP)h_rVSmp);
        o_rSmp[1] = swap(cRender, "setFragmentSamplerState:atIndex:", (IMP)h_rFSmp);
        o_rVp = swap(cRender, "setViewport:", (IMP)h_rVp);
        o_rSc = swap(cRender, "setScissorRect:", (IMP)h_rSc);
        o_rCull = swap(cRender, "setCullMode:", (IMP)h_rCull);
        o_rWind = swap(cRender, "setFrontFacingWinding:", (IMP)h_rWind);
        o_rSref = swap(cRender, "setStencilReferenceValue:", (IMP)h_rSref);
        o_rEnd = swap(cRender, "endEncoding", (IMP)h_rEnd);
        o_d1 = swap(cRender, "drawPrimitives:vertexStart:vertexCount:", (IMP)h_d1);
        o_d2 = swap(cRender, "drawPrimitives:vertexStart:vertexCount:instanceCount:", (IMP)h_d2);
        o_d3 = swap(cRender, "drawPrimitives:vertexStart:vertexCount:instanceCount:baseInstance:", (IMP)h_d3);
        o_di1 = swap(cRender, "drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:", (IMP)h_di1);
        o_di2 = swap(cRender, "drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:instanceCount:", (IMP)h_di2);
        o_di3 = swap(cRender, "drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:instanceCount:baseVertex:baseInstance:", (IMP)h_di3);
        o_dind = swap(cRender, "drawPrimitives:indirectBuffer:indirectBufferOffset:", (IMP)h_dind);
        o_diind = swap(cRender, "drawIndexedPrimitives:indexType:indexBuffer:indexBufferOffset:indirectBuffer:indirectBufferOffset:", (IMP)h_diind);

        o_cPipe = swap(cCompute, "setComputePipelineState:", (IMP)h_cPipe);
        o_cBuf = swap(cCompute, "setBuffer:offset:atIndex:", (IMP)h_cBuf);
        o_cBufs = swap(cCompute, "setBuffers:offsets:withRange:", (IMP)h_cBufs);
        o_cBufOff = swap(cCompute, "setBufferOffset:atIndex:", (IMP)h_cBufOff);
        o_cBytes = swap(cCompute, "setBytes:length:atIndex:", (IMP)h_cBytes);
        o_cTex = swap(cCompute, "setTexture:atIndex:", (IMP)h_cTex);
        o_cTexs = swap(cCompute, "setTextures:withRange:", (IMP)h_cTexs);
        o_cSmp = swap(cCompute, "setSamplerState:atIndex:", (IMP)h_cSmp);
        o_cDisp = swap(cCompute, "dispatchThreadgroups:threadsPerThreadgroup:", (IMP)h_cDisp);
        o_cDispT = swap(cCompute, "dispatchThreads:threadsPerThreadgroup:", (IMP)h_cDispT);
        o_cDispI = swap(cCompute, "dispatchThreadgroupsWithIndirectBuffer:indirectBufferOffset:threadsPerThreadgroup:", (IMP)h_cDispI);
        o_cEnd = swap(cCompute, "endEncoding", (IMP)h_cEnd);

        o_rce = swap(cCb, "renderCommandEncoderWithDescriptor:", (IMP)h_rce);
        o_prce = swap(cCb, "parallelRenderCommandEncoderWithDescriptor:", (IMP)h_prce);
        o_cce = swap(cCb, "computeCommandEncoder", (IMP)h_cce);
        o_cced = swap(cCb, "computeCommandEncoderWithDescriptor:", (IMP)h_cced);
        o_ccet = swap(cCb, "computeCommandEncoderWithDispatchType:", (IMP)h_ccet);
        o_present = swap(cCb, "presentDrawable:", (IMP)h_present);
        o_presentAt = swap(cCb, "presentDrawable:atTime:", (IMP)h_presentAt);
        o_presentAfter = swap(cCb, "presentDrawable:afterMinimumDuration:", (IMP)h_presentAfter);
        o_commit = swap(cCb, "commit", (IMP)h_commit);

        o_bufDealloc = swap(cBuf, "dealloc", (IMP)h_bufDealloc);
        o_texDealloc = swap(cTex, "dealloc", (IMP)h_texDealloc);
        o_nextDrawable = swap([CAMetalLayer class], "nextDrawable", (IMP)h_nextDrawable);
        return o_rce && o_rEnd && o_commit && o_present && o_rPipe && o_di3 && o_nextDrawable && o_newRPSr && o_bufDealloc && o_texDealloc;
    }
}

BG3LE_PLUGIN_EXPORT int bg3le_plugin_init(const bg3le_host* host, bg3le_plugin* self) {
    H = host;
    S = self;
    host->describe(self, "wowbg3-render", RENDER_VERSION);
    g_mtlb_pipe_tap = gs_own_pipe;
    if (!hooks_install()) { logf_("metal host: the Metal hooks are not in: this plugin stays out"); return 1; }
    logf_("wowbg3-render %s: the layer's code on Metal, hooks in, requests in %s/request", RENDER_VERSION, out_dir());
    return 0;
}
