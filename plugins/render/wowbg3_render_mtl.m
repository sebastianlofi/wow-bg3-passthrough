// wowbg3_render_mtl.m: the render plugin on macOS, the Metal twin of wowbg3_render.c.
//
// Mac BG3 draws with Metal itself (its view is an LSMTLView over a CAMetalLayer), so there is no layer chain and
// no function table to get into: the way in is the Objective-C runtime. The concrete classes behind BG3's
// device, command buffers and encoders are found at start from objects of our own (the system's default
// device, one command buffer, one encoder of each kind), and the methods this plugin needs are replaced on
// those classes. BG3 starts this plugin before its first frame (bg3le: EarlyNativePlugins), so every pipeline
// BG3 makes is seen with its descriptor: its label and its functions' names.
//
// This file: the hooks and what the Linux layer calls its frame trace and its captures.
//   <capture>/request   "<count> <every> <tag>", noticed by its modification time every 15 presents, as on Linux:
//       tag "trace..."      <tag>.mtl.txt: BG3's command stream of <count> frames (passes with their attachments,
//                           pipelines with their draw counts, compute passes, copies, presents, commits)
//       tag "tracedump..."  the same, and every pass's attachments as <tag>-f<frame>-p<pass>-<c0..|d>.raw
//                           (at most 960 wide, the texture's own pixel format; sizes in the trace's DUMP lines)
//       any other tag       <tag>-<NNNN>.raw: the presented picture (BGRA8), <tag>.json: format, size, frame times
// Folders, the log and the compose words are the Vulkan layer's own code (plugins/capture/wowbg3_base.inc.c).
//
// The compositor (compose_frame below): while <capture>/compose exists, WoW's world goes behind BG3's characters
// in the picture BG3 presents, by the Vulkan layer's own compose shader (plugins/capture/wowbg3_compose.comp, as
// the Metal source tools/gen_msl.py makes from its SPIR-V) run the way wowbg3_compose_gpu.inc.c runs it: BG3's
// final picture, its scene depth and its HUD copied into buffers, the shader over them, the result copied back.
// Its inputs are found from BG3's own command stream: the scene depth is the depth of the G-buffer pass (five
// colour targets cleared, the first RG16F), the HUD is the RGBA8 target the pipeline whose fragment function is
// CombineUI reads. WoW's frame comes from benilla's two slot files through a reader thread, BG3's projection
// from the plugin's camera record (link/bg3cam.bin).
// The compose words that put WoW into BG3's own scene before its lighting and post (wdepth, wdfeed and the
// rest of that family, ground, surf, the effects words) have no Metal twin yet: with them or without, the
// picture is composited at the present.
// Build: plugins/render/build.sh macos.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <math.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "bg3le_plugin.h"
#include "wowbg3_msl.h"  // plugins/capture/msl/*.metal as bytes (build.sh): <array name>_metal, <array name>_metal_len

#define RENDER_VERSION "0.1.0"

static const bg3le_host* H;
static bg3le_plugin* S;
static time_t g_born;  // when this plugin started: BG3 itself had just started (it is an early plugin)

// ---------------------------------------------------------------- folders, log, compose words (shared with the Vulkan layer)
#include "../capture/wowbg3_base.inc.c"

static void rlog(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void rlog(const char* fmt, ...) {
    char b[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    logf_("render: %s", b);
    if (H) H->log(S, "render: %s", b);
}
static uint64_t now_ns(void) { return clock_gettime_nsec_np(CLOCK_MONOTONIC); }

// ---------------------------------------------------------------- pixel formats
typedef struct { MTLPixelFormat f; const char* name; uint32_t bpp; } Fmt;
static const Fmt FMTS[] = {
    {MTLPixelFormatR8Unorm, "R8", 1}, {MTLPixelFormatR16Unorm, "R16", 2}, {MTLPixelFormatR16Float, "R16F", 2},
    {MTLPixelFormatRG8Unorm, "RG8", 2}, {MTLPixelFormatR32Uint, "R32U", 4}, {MTLPixelFormatR32Float, "R32F", 4},
    {MTLPixelFormatRG16Unorm, "RG16", 4}, {MTLPixelFormatRG16Float, "RG16F", 4}, {MTLPixelFormatRGBA8Unorm, "RGBA8", 4},
    {MTLPixelFormatRGBA8Unorm_sRGB, "RGBA8s", 4}, {MTLPixelFormatBGRA8Unorm, "BGRA8", 4},
    {MTLPixelFormatBGRA8Unorm_sRGB, "BGRA8s", 4}, {MTLPixelFormatRGB10A2Unorm, "RGB10A2", 4},
    {MTLPixelFormatBGR10A2Unorm, "BGR10A2", 4}, {MTLPixelFormatRG11B10Float, "RG11B10F", 4},
    {MTLPixelFormatRGB9E5Float, "RGB9E5", 4}, {MTLPixelFormatRG32Float, "RG32F", 8},
    {MTLPixelFormatRGBA16Unorm, "RGBA16", 8}, {MTLPixelFormatRGBA16Float, "RGBA16F", 8},
    {MTLPixelFormatRGBA32Float, "RGBA32F", 16}, {MTLPixelFormatDepth16Unorm, "D16", 2},
    {MTLPixelFormatDepth32Float, "D32F", 4}, {MTLPixelFormatStencil8, "S8", 1},
    {MTLPixelFormatDepth32Float_Stencil8, "D32FS8", 4}, {MTLPixelFormatR8Uint, "R8U", 1},
    {MTLPixelFormatR16Uint, "R16U", 2}, {MTLPixelFormatRG8Uint, "RG8U", 2}, {MTLPixelFormatRGBA8Uint, "RGBA8U", 4},
    {MTLPixelFormatRG16Uint, "RG16U", 4}, {MTLPixelFormatRGBA16Uint, "RGBA16U", 8}, {MTLPixelFormatRG8Snorm, "RG8S", 2},
    {MTLPixelFormatRGBA8Snorm, "RGBA8S", 4}, {MTLPixelFormatRG16Snorm, "RG16S", 4}, {MTLPixelFormatRGBA16Snorm, "RGBA16S", 8},
};
static const Fmt* fmt_of(MTLPixelFormat f) {
    static __thread Fmt other;
    static __thread char name[4][16];
    static __thread unsigned k;
    for (size_t i = 0; i < sizeof FMTS / sizeof *FMTS; i++)
        if (FMTS[i].f == f) return &FMTS[i];
    char* n = name[k++ & 3];
    snprintf(n, 16, "fmt%lu", (unsigned long)f);
    other = (Fmt){f, n, 0};
    return &other;
}
static const char* tex_str(id<MTLTexture> t, char* b, size_t n) {
    if (!t) { snprintf(b, n, "-"); return b; }
    snprintf(b, n, "%s %lux%lu%s%s mips%lu use%lx %p \"%s\"", fmt_of(t.pixelFormat)->name, (unsigned long)t.width, (unsigned long)t.height,
             t.sampleCount > 1 ? " msaa" : "", t.textureType == MTLTextureType2D || t.textureType == MTLTextureType2DMultisample ? "" : " (not 2D)",
             (unsigned long)t.mipmapLevelCount, (unsigned long)t.usage, (void*)t, t.label ? t.label.UTF8String : "");
    return b;
}

// ---------------------------------------------------------------- the trace
static struct {
    pthread_mutex_t m;
    FILE* f;
    atomic_int on;        // frames left
    int dump, every;
    char tag[64];
    uint64_t frame, pass;
    struct timespec seen;
} g_tr = {.m = PTHREAD_MUTEX_INITIALIZER};
// A picture request (any other tag).
static struct {
    atomic_int left;
    int every, n;
    char tag[64];
    uint32_t w, h;
    MTLPixelFormat fmt;
    uint64_t t0, times[4096];
} g_cap;
static atomic_ullong g_presents;
static atomic_uint g_layer_w, g_layer_h;  // BG3's drawables' size (h_nextDrawable)

static void tr(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void tr(const char* fmt, ...) {
    if (!atomic_load_explicit(&g_tr.on, memory_order_relaxed)) return;
    pthread_mutex_lock(&g_tr.m);
    if (g_tr.f) {
        va_list ap;
        va_start(ap, fmt);
        vfprintf(g_tr.f, fmt, ap);
        va_end(ap);
        fputc('\n', g_tr.f);
    }
    pthread_mutex_unlock(&g_tr.m);
}
#define TR_ON() (atomic_load_explicit(&g_tr.on, memory_order_relaxed) != 0)

static void cap_json(void) {
    char name[160];
    snprintf(name, sizeof name, "/%s.json", g_cap.tag);
    FILE* f = fopen(outp(name), "w");
    if (!f) return;
    fprintf(f, "{\"format\": \"%s\", \"width\": %u, \"height\": %u, \"frames\": %d, \"times_ms\": [", fmt_of(g_cap.fmt)->name, g_cap.w, g_cap.h, g_cap.n);
    for (int i = 0; i < g_cap.n && i < 4096; i++) fprintf(f, "%s%.3f", i ? ", " : "", (double)(g_cap.times[i] - g_cap.t0) / 1e6);
    fprintf(f, "]}\n");
    fclose(f);
}
static void request_check(void) {
    struct stat st;
    if (stat(outp("/request"), &st) != 0) return;
    if (st.st_mtimespec.tv_sec == g_tr.seen.tv_sec && st.st_mtimespec.tv_nsec == g_tr.seen.tv_nsec) return;
    g_tr.seen = st.st_mtimespec;
    FILE* f = fopen(outp("/request"), "r");
    if (!f) return;
    int count = 0, every = 1;
    char tag[64] = {0};
    const int got = fscanf(f, "%d %d %63s", &count, &every, tag);
    fclose(f);
    if (got < 3 || count <= 0) return;
    if (every < 1) every = 1;
    for (char* p = tag; *p; p++)
        if (*p == '/' || *p == '.') *p = '_';
    if (!strncmp(tag, "trace", 5)) {
        pthread_mutex_lock(&g_tr.m);
        if (g_tr.f) fclose(g_tr.f);
        char name[160];
        snprintf(name, sizeof name, "/%s.mtl.txt", tag);
        g_tr.f = fopen(outp(name), "w");
        snprintf(g_tr.tag, sizeof g_tr.tag, "%s", tag);
        g_tr.dump = !strncmp(tag, "tracedump", 9);
        g_tr.pass = 0;
        g_tr.frame = 0;
        pthread_mutex_unlock(&g_tr.m);
        atomic_store(&g_tr.on, g_tr.f ? count : 0);
        rlog("trace %s: %d frame(s)%s", tag, count, g_tr.dump ? ", with every pass's attachments" : "");
    } else {
        snprintf(g_cap.tag, sizeof g_cap.tag, "%s", tag);
        g_cap.every = every;
        g_cap.n = 0;
        atomic_store(&g_cap.left, count);
        rlog("capture %s: %d frame(s), every %d", tag, count, every);
    }
}

// ---------------------------------------------------------------- what is known about BG3's objects
#define WB_NBUF 31
static char kInfo, kEnc, kPresented, kKind;
enum { PIPE_COMBINE_UI = 1, PIPE_COMPOSITE, PIPE_ADAPT, PIPE_SKY, PIPE_LIGHTING, PIPE_TAA, PIPE_TONEMAP, PIPE_OVERLAY, PIPE_BLOOM_IN };  // a pipeline this plugin knows by its function's name
// An encoder of BG3's: its command buffer, its pass, the pipeline bound and the draws since.
@interface WBEnc : NSObject {
@public
    id cb;                      // not retained: the command buffer outlives its encoders
    int kind;                   // 0 render, 1 compute, 2 blit
    uint64_t pass;
    id pipe;                    // not retained
    uint32_t draws, total, binds;
    int pipe_kind;              // PIPE_* of the pipeline bound
    int gbuffer;                // BG3's G-buffer pass at the picture's size
    int composite;              // BG3's composite was drawn in this pass
    int taa, tonemap;           // BG3's TAA, its display transform
    int late;                   // one of BG3's effects passes on the composite's image
    int sky;                    // BG3's first forward pass: it clears the forward target and draws the sky first
    int ovl;                    // one of BG3's overlay passes after its TAA (PIPE_OVERLAY)
    int bloom_in;               // BG3's bloom prefilter was drawn in this pass
    id ovl_in;                  // the scene it read (not retained)
    int voided;                 // a pass the void applies to: the hidden characters' draws are dropped (void_pass)
    id taa_in;                  // TAA's input (not retained)
    id target0;                 // the pass's first colour target (not retained)
    int dump;                   // its attachments are dumped at its end (tracedump)
    id ftex[8];                 // the fragment textures bound at indices 0..7 (not retained)
    id buf[2][WB_NBUF];         // the buffers bound, [0] vertex stage, [1] fragment stage (not retained)
    NSUInteger off[2][WB_NBUF];
    int view_at[2];             // where BG3's view block was last seen bound: the index, or -1
    MTLRenderPassDescriptor* rp;  // a copy: for the dump (tracedump), and of the G-buffer pass for the injection after it
}
@end
@implementation WBEnc
- (void)dealloc { [rp release]; [super dealloc]; }
@end
static WBEnc* enc_of(id e) { return objc_getAssociatedObject(e, &kEnc); }
static WBEnc* enc_new(id e, id cb, int kind) {
    WBEnc* r = [[WBEnc alloc] init];
    r->cb = cb;
    r->kind = kind;
    r->view_at[0] = r->view_at[1] = -1;
    objc_setAssociatedObject(e, &kEnc, r, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    [r release];
    return r;
}
static const char* info_of(id o) {
    NSString* s = o ? objc_getAssociatedObject(o, &kInfo) : nil;
    return s ? s.UTF8String : "(made before this plugin)";
}

// ---------------------------------------------------------------- hooks: replaced methods and their originals
static IMP swap(Class c, const char* sel, IMP repl) {
    SEL s = sel_registerName(sel);
    Method m = class_getInstanceMethod(c, s);
    if (!m) { rlog("%s has no %s", class_getName(c), sel); return NULL; }
    IMP orig = method_getImplementation(m);
    class_replaceMethod(c, s, repl, method_getTypeEncoding(m));  // an inherited method gets an override on c itself
    return orig;
}
#define ORIG(name) o_##name
#define CALL(name, type) ((type)ORIG(name))

// --- device: pipelines with their descriptors
static IMP o_newRPS, o_newRPSr, o_newRPSa, o_newRPSoa, o_newCPSf, o_newCPSfr, o_newCPSd, o_newCPSfa, o_newCPSfoa, o_newCPSda;
// Research (env WOW_BG3_REFLECT=1): what each of BG3's pipelines reads, by Metal's own reflection, once a pair of
// functions, to OUT/reflect.txt: every buffer, texture and sampler argument of each stage with its index, and a
// buffer's size and members. The Vulkan layer names BG3's constants by set and binding; this is how the same
// blocks are found on Metal. Each pipeline is made a second time for it: a research switch, not for play.
static int reflect_on(void) { static int on = -1; if (on < 0) { const char* e = getenv("WOW_BG3_REFLECT"); on = e && *e == '1'; } return on; }
static void reflect_bindings(FILE* f, const char* stage, NSArray<id<MTLBinding>>* bs) {
    for (id<MTLBinding> b in bs) {
        if (b.type == MTLBindingTypeBuffer) {
            id<MTLBufferBinding> bb = (id<MTLBufferBinding>)b;
            fprintf(f, "  %s buf %lu \"%s\" %lu bytes%s:", stage, (unsigned long)b.index, b.name.UTF8String, (unsigned long)bb.bufferDataSize, b.used ? "" : " (unused)");
            MTLStructType* st = bb.bufferStructType;
            int n = 0;
            for (MTLStructMember* m in st.members) { if (n++ < 40) fprintf(f, " %s@%lu", m.name.UTF8String, (unsigned long)m.offset); }
            fprintf(f, "\n");
        } else if (b.type == MTLBindingTypeTexture) {
            fprintf(f, "  %s tex %lu \"%s\"%s\n", stage, (unsigned long)b.index, b.name.UTF8String, b.used ? "" : " (unused)");
        } else if (b.type == MTLBindingTypeSampler) {
            fprintf(f, "  %s smp %lu \"%s\"%s\n", stage, (unsigned long)b.index, b.name.UTF8String, b.used ? "" : " (unused)");
        } else {
            fprintf(f, "  %s other(%ld) %lu \"%s\"\n", stage, (long)b.type, (unsigned long)b.index, b.name.UTF8String);
        }
    }
}
static NSMutableSet* g_reflected;
static pthread_mutex_t g_reflect_m = PTHREAD_MUTEX_INITIALIZER;
static int reflect_first(NSString* key) {
    pthread_mutex_lock(&g_reflect_m);
    if (!g_reflected) g_reflected = [[NSMutableSet alloc] init];
    const int first = ![g_reflected containsObject:key];
    if (first) [g_reflected addObject:key];
    pthread_mutex_unlock(&g_reflect_m);
    return first;
}
static void reflect_rps(id<MTLDevice> dev, MTLRenderPipelineDescriptor* d) {
    if (!reflect_on() || !dev) return;
    NSString* key = [NSString stringWithFormat:@"%@|%@", d.vertexFunction.name ?: @"-", d.fragmentFunction.name ?: @"-"];
    if (!reflect_first(key)) return;
    MTLAutoreleasedRenderPipelineReflection refl = nil;
    NSError* err = nil;
    id ps = [dev newRenderPipelineStateWithDescriptor:d options:MTLPipelineOptionBindingInfo | MTLPipelineOptionBufferTypeInfo reflection:&refl error:&err];
    pthread_mutex_lock(&g_reflect_m);
    FILE* f = fopen(outp("/reflect.txt"), "a");
    if (f) {
        fprintf(f, "P vs=%s fs=%s label=\"%s\"%s\n", d.vertexFunction.name.UTF8String ?: "-", d.fragmentFunction.name.UTF8String ?: "-", d.label.UTF8String ?: "", refl ? "" : " (no reflection)");
        if (refl) { reflect_bindings(f, "V", refl.vertexBindings); reflect_bindings(f, "F", refl.fragmentBindings); }
        MTLVertexDescriptor* vd = d.vertexDescriptor;
        for (int i = 0; vd && i < 31; i++) if (vd.layouts[i].stride) fprintf(f, "  L %d stride %lu step %lu\n", i, (unsigned long)vd.layouts[i].stride, (unsigned long)vd.layouts[i].stepFunction);
        for (int i = 0; vd && i < 31; i++) if (vd.attributes[i].format) fprintf(f, "  A %d fmt %lu off %lu buf %lu\n", i, (unsigned long)vd.attributes[i].format, (unsigned long)vd.attributes[i].offset, (unsigned long)vd.attributes[i].bufferIndex);
        fclose(f);
    }
    pthread_mutex_unlock(&g_reflect_m);
    [ps release];
}
static void reflect_cps(id<MTLDevice> dev, id<MTLFunction> fn) {
    if (!reflect_on() || !dev || !fn) return;
    if (!reflect_first([NSString stringWithFormat:@"cs|%@", fn.name])) return;
    MTLAutoreleasedComputePipelineReflection refl = nil;
    NSError* err = nil;
    id ps = [dev newComputePipelineStateWithFunction:fn options:MTLPipelineOptionBindingInfo | MTLPipelineOptionBufferTypeInfo reflection:&refl error:&err];
    pthread_mutex_lock(&g_reflect_m);
    FILE* f = fopen(outp("/reflect.txt"), "a");
    if (f) {
        fprintf(f, "C cs=%s%s\n", fn.name.UTF8String, refl ? "" : " (no reflection)");
        if (refl) reflect_bindings(f, "C", refl.bindings);
        fclose(f);
    }
    pthread_mutex_unlock(&g_reflect_m);
    [ps release];
}
static void note_rps(id ps, MTLRenderPipelineDescriptor* d) {
    reflect_rps([ps device], d);
    NSMutableString* s = [NSMutableString stringWithFormat:@"\"%@\" vs=%@ fs=%@ c=[", d.label ?: @"", d.vertexFunction.name ?: @"-", d.fragmentFunction.name ?: @"-"];
    for (int i = 0; i < 8; i++) {
        MTLRenderPipelineColorAttachmentDescriptor* a = d.colorAttachments[i];
        if (a.pixelFormat == MTLPixelFormatInvalid) continue;
        [s appendFormat:@"%d:%s", i, fmt_of(a.pixelFormat)->name];
        if (a.blendingEnabled) [s appendFormat:@"(blend %lu,%lu,%lu/%lu,%lu,%lu)", (unsigned long)a.sourceRGBBlendFactor, (unsigned long)a.destinationRGBBlendFactor, (unsigned long)a.rgbBlendOperation,
                                               (unsigned long)a.sourceAlphaBlendFactor, (unsigned long)a.destinationAlphaBlendFactor, (unsigned long)a.alphaBlendOperation];
        if (a.writeMask != MTLColorWriteMaskAll) [s appendFormat:@"(mask %lx)", (unsigned long)a.writeMask];
        [s appendString:@" "];
    }
    [s appendFormat:@"] d=%s s=%s x%lu", fmt_of(d.depthAttachmentPixelFormat)->name, fmt_of(d.stencilAttachmentPixelFormat)->name, (unsigned long)d.rasterSampleCount];
    objc_setAssociatedObject(ps, &kInfo, s, OBJC_ASSOCIATION_RETAIN);
    // BG3's last pass, and its composite: lighting, emissive and fog into the HDR picture its effects are then drawn on.
    if ([d.fragmentFunction.name isEqualToString:@"CombineUI"]) objc_setAssociatedObject(ps, &kKind, @(PIPE_COMBINE_UI), OBJC_ASSOCIATION_RETAIN);
    else if ([d.fragmentFunction.name hasPrefix:@"DeferredFog"]) objc_setAssociatedObject(ps, &kKind, @(PIPE_COMPOSITE), OBJC_ASSOCIATION_RETAIN);
    // The first pass on BG3's forward buffer (sky and emissive): the picture its composite then adds to its lighting.
    else if ([d.fragmentFunction.name hasPrefix:@"PPEmissiveSkydome"]) objc_setAssociatedObject(ps, &kKind, @(PIPE_SKY), OBJC_ASSOCIATION_RETAIN);
    // BG3's TAA, and its display transform (the picture its HUD is then laid over).
    else if ([d.fragmentFunction.name hasPrefix:@"PPTAA"]) objc_setAssociatedObject(ps, &kKind, @(PIPE_TAA), OBJC_ASSOCIATION_RETAIN);
    else if ([d.fragmentFunction.name hasPrefix:@"PPToneMap"]) objc_setAssociatedObject(ps, &kKind, @(PIPE_TONEMAP), OBJC_ASSOCIATION_RETAIN);
    // One of BG3's overlay passes between its TAA and its display transform, there only while something is aimed or
    // highlighted: it reads the scene and writes it again with its overlay. Known here by name: the outline's
    // (EocOutlineTAA, blur, then this). The Vulkan layer knows two such fragment shaders by their hashes (OVL_FS_A and
    // OVL_FS_B); which Metal function the other is has not been seen in a trace yet.
    else if ([d.fragmentFunction.name hasPrefix:@"EoCOutlineCombine"]) objc_setAssociatedObject(ps, &kKind, @(PIPE_OVERLAY), OBJC_ASSOCIATION_RETAIN);
    // BG3's bloom prefilter: the first pass of its bloom chain, from the scene into a smaller image.
    else if ([d.fragmentFunction.name hasPrefix:@"PPBloomScaleBias"]) objc_setAssociatedObject(ps, &kKind, @(PIPE_BLOOM_IN), OBJC_ASSOCIATION_RETAIN);
}
static void note_cps(id ps, NSString* label, id<MTLFunction> fn) {
    reflect_cps([ps device], fn);
    objc_setAssociatedObject(ps, &kInfo, [NSString stringWithFormat:@"\"%@\" cs=%@", label ?: @"", fn.name ?: @"-"], OBJC_ASSOCIATION_RETAIN);
    // BG3's eye adaptation: it writes the exposure the next frame is lit with.
    if ([fn.name hasPrefix:@"OldPPExposureCompute"]) objc_setAssociatedObject(ps, &kKind, @(PIPE_ADAPT), OBJC_ASSOCIATION_RETAIN);
    // BG3's deferred lighting (a compute pass): its composite is the next pass on an HDR target of the picture's size.
    else if ([fn.name hasPrefix:@"ClusteredLighting"]) objc_setAssociatedObject(ps, &kKind, @(PIPE_LIGHTING), OBJC_ASSOCIATION_RETAIN);
}
static id h_newRPS(id self, SEL _cmd, MTLRenderPipelineDescriptor* d, NSError** e) {
    id ps = CALL(newRPS, id (*)(id, SEL, id, NSError**))(self, _cmd, d, e);
    if (ps) note_rps(ps, d);
    return ps;
}
static id h_newRPSr(id self, SEL _cmd, MTLRenderPipelineDescriptor* d, MTLPipelineOption o, MTLAutoreleasedRenderPipelineReflection* r, NSError** e) {
    id ps = CALL(newRPSr, id (*)(id, SEL, id, MTLPipelineOption, MTLAutoreleasedRenderPipelineReflection*, NSError**))(self, _cmd, d, o, r, e);
    if (ps) note_rps(ps, d);
    return ps;
}
static void h_newRPSa(id self, SEL _cmd, MTLRenderPipelineDescriptor* d, void (^h)(id, NSError*)) {
    MTLRenderPipelineDescriptor* dc = [d copy];
    CALL(newRPSa, void (*)(id, SEL, id, id))(self, _cmd, d, ^(id ps, NSError* e) {
        if (ps) note_rps(ps, dc);
        [dc release];
        h(ps, e);
    });
}
static void h_newRPSoa(id self, SEL _cmd, MTLRenderPipelineDescriptor* d, MTLPipelineOption o, void (^h)(id, id, NSError*)) {
    MTLRenderPipelineDescriptor* dc = [d copy];
    CALL(newRPSoa, void (*)(id, SEL, id, MTLPipelineOption, id))(self, _cmd, d, o, ^(id ps, id refl, NSError* e) {
        if (ps) note_rps(ps, dc);
        [dc release];
        h(ps, refl, e);
    });
}
static id h_newCPSf(id self, SEL _cmd, id<MTLFunction> fn, NSError** e) {
    id ps = CALL(newCPSf, id (*)(id, SEL, id, NSError**))(self, _cmd, fn, e);
    if (ps) note_cps(ps, nil, fn);
    return ps;
}
static id h_newCPSfr(id self, SEL _cmd, id<MTLFunction> fn, MTLPipelineOption o, MTLAutoreleasedComputePipelineReflection* r, NSError** e) {
    id ps = CALL(newCPSfr, id (*)(id, SEL, id, MTLPipelineOption, MTLAutoreleasedComputePipelineReflection*, NSError**))(self, _cmd, fn, o, r, e);
    if (ps) note_cps(ps, nil, fn);
    return ps;
}
static id h_newCPSd(id self, SEL _cmd, MTLComputePipelineDescriptor* d, MTLPipelineOption o, MTLAutoreleasedComputePipelineReflection* r, NSError** e) {
    id ps = CALL(newCPSd, id (*)(id, SEL, id, MTLPipelineOption, MTLAutoreleasedComputePipelineReflection*, NSError**))(self, _cmd, d, o, r, e);
    if (ps) note_cps(ps, d.label, d.computeFunction);
    return ps;
}
static void h_newCPSfa(id self, SEL _cmd, id<MTLFunction> fn, void (^h)(id, NSError*)) {
    CALL(newCPSfa, void (*)(id, SEL, id, id))(self, _cmd, fn, ^(id ps, NSError* e) {
        if (ps) note_cps(ps, nil, fn);
        h(ps, e);
    });
}
static void h_newCPSfoa(id self, SEL _cmd, id<MTLFunction> fn, MTLPipelineOption o, void (^h)(id, id, NSError*)) {
    CALL(newCPSfoa, void (*)(id, SEL, id, MTLPipelineOption, id))(self, _cmd, fn, o, ^(id ps, id refl, NSError* e) {
        if (ps) note_cps(ps, nil, fn);
        h(ps, refl, e);
    });
}
static void h_newCPSda(id self, SEL _cmd, MTLComputePipelineDescriptor* d, MTLPipelineOption o, void (^h)(id, id, NSError*)) {
    NSString* label = [d.label copy];
    id<MTLFunction> fn = [d.computeFunction retain];
    CALL(newCPSda, void (*)(id, SEL, id, MTLPipelineOption, id))(self, _cmd, d, o, ^(id ps, id refl, NSError* e) {
        if (ps) note_cps(ps, label, fn);
        [label release];
        [fn release];
        h(ps, refl, e);
    });
}

// --- command buffer
static IMP o_rce, o_prce, o_cce, o_cced, o_ccet, o_bce, o_bced, o_present, o_presentAt, o_presentAfter, o_commit;
static IMP o_bEnd, o_bCopyTB;  // the blit encoder's own, for this plugin's copies
static id<MTLDevice> g_dev;

static const char* load_name(MTLLoadAction a) { return a == MTLLoadActionLoad ? "load" : a == MTLLoadActionClear ? "clear" : "dontcare"; }
static const char* store_name(MTLStoreAction a) {
    switch (a) {
        case MTLStoreActionStore: return "store";
        case MTLStoreActionDontCare: return "dontcare";
        case MTLStoreActionMultisampleResolve: return "resolve";
        case MTLStoreActionStoreAndMultisampleResolve: return "store+resolve";
        default: return "other";
    }
}
static void trace_pass(const char* what, id cb, id enc, WBEnc* r, MTLRenderPassDescriptor* d) {
    char t[400];
    tr("%s p%llu cb=%p enc=%p thread=%llx", what, r->pass, (void*)cb, (void*)enc, (unsigned long long)pthread_mach_thread_np(pthread_self()));
    for (int i = 0; i < 8; i++) {
        MTLRenderPassColorAttachmentDescriptor* a = d.colorAttachments[i];
        if (!a.texture) continue;
        tr("  c%d %s/%s mip%lu slice%lu: %s", i, load_name(a.loadAction), store_name(a.storeAction), (unsigned long)a.level, (unsigned long)a.slice, tex_str(a.texture, t, sizeof t));
        if (a.loadAction == MTLLoadActionClear) tr("     clear %.3f %.3f %.3f %.3f", a.clearColor.red, a.clearColor.green, a.clearColor.blue, a.clearColor.alpha);
        if (a.resolveTexture) tr("     resolve to %s", tex_str(a.resolveTexture, t, sizeof t));
    }
    if (d.depthAttachment.texture)
        tr("  d  %s/%s clear %.3f mip%lu slice%lu: %s", load_name(d.depthAttachment.loadAction), store_name(d.depthAttachment.storeAction), d.depthAttachment.clearDepth,
           (unsigned long)d.depthAttachment.level, (unsigned long)d.depthAttachment.slice, tex_str(d.depthAttachment.texture, t, sizeof t));
    if (d.stencilAttachment.texture)
        tr("  s  %s/%s: %s", load_name(d.stencilAttachment.loadAction), store_name(d.stencilAttachment.storeAction), tex_str(d.stencilAttachment.texture, t, sizeof t));
}
static int role_pass_seen(MTLRenderPassDescriptor* d);
static int void_pass(MTLRenderPassDescriptor* d);
static int late_pass_begin(id cb, MTLRenderPassDescriptor* d);
static id h_rce(id self, SEL _cmd, MTLRenderPassDescriptor* d) {
    const int late = late_pass_begin(self, d);
    id e = CALL(rce, id (*)(id, SEL, id))(self, _cmd, d);
    if (!e) return e;
    WBEnc* r = enc_new(e, self, 0);
    r->gbuffer = role_pass_seen(d);
    r->voided = void_pass(d);
    r->target0 = d.colorAttachments[0].texture;
    r->late = late;
    if (r->gbuffer) r->rp = [d copy];  // the injection's own pass follows it on the same targets
    if (TR_ON()) {
        pthread_mutex_lock(&g_tr.m);
        r->pass = g_tr.pass++;
        const int dump = g_tr.dump;
        pthread_mutex_unlock(&g_tr.m);
        trace_pass("RENDER", self, e, r, d);
        if (dump && !r->rp) r->rp = [d copy];
        r->dump = dump;
    }
    return e;
}
static id h_prce(id self, SEL _cmd, MTLRenderPassDescriptor* d) {
    id e = CALL(prce, id (*)(id, SEL, id))(self, _cmd, d);
    if (e && TR_ON()) tr("PARALLEL-RENDER cb=%p enc=%p (its encoders are not followed)", (void*)self, (void*)e);
    return e;
}
static id compute_made(id self, id e) {
    if (!e) return e;
    WBEnc* r = enc_new(e, self, 1);
    if (TR_ON()) {
        pthread_mutex_lock(&g_tr.m);
        r->pass = g_tr.pass++;
        pthread_mutex_unlock(&g_tr.m);
        tr("COMPUTE p%llu cb=%p enc=%p", r->pass, (void*)self, (void*)e);
    }
    return e;
}
static id h_cce(id self, SEL _cmd) { return compute_made(self, CALL(cce, id (*)(id, SEL))(self, _cmd)); }
static id h_cced(id self, SEL _cmd, id d) { return compute_made(self, CALL(cced, id (*)(id, SEL, id))(self, _cmd, d)); }
static id h_ccet(id self, SEL _cmd, MTLDispatchType t) { return compute_made(self, CALL(ccet, id (*)(id, SEL, MTLDispatchType))(self, _cmd, t)); }
static id blit_made(id self, id e) {
    if (!e) return e;
    WBEnc* r = enc_new(e, self, 2);
    if (TR_ON()) {
        pthread_mutex_lock(&g_tr.m);
        r->pass = g_tr.pass++;
        pthread_mutex_unlock(&g_tr.m);
        tr("BLIT p%llu cb=%p enc=%p", r->pass, (void*)self, (void*)e);
    }
    return e;
}
static id h_bce(id self, SEL _cmd) { return blit_made(self, CALL(bce, id (*)(id, SEL))(self, _cmd)); }
static id h_bced(id self, SEL _cmd, id d) { return blit_made(self, CALL(bced, id (*)(id, SEL, id))(self, _cmd, d)); }

// One texture level into a buffer of this plugin's, on BG3's command buffer `cb` (no encoder of BG3's is open).
// Returns the buffer (released by the caller's completion handler) or nil where Metal has no such copy.
static id<MTLBuffer> copy_out(id cb, id<MTLTexture> t, NSUInteger level, NSUInteger slice, uint32_t* w, uint32_t* h, uint32_t* bpp) {
    if (!t || t.sampleCount > 1 || t.storageMode == MTLStorageModeMemoryless || t.isFramebufferOnly) return nil;
    const Fmt* f = fmt_of(t.pixelFormat);
    if (!f->bpp) return nil;
    NSUInteger tw = t.width >> level, th = t.height >> level;
    if (!tw) tw = 1;
    if (!th) th = 1;
    id<MTLBuffer> b = [g_dev newBufferWithLength:tw * th * f->bpp options:MTLResourceStorageModeShared];
    if (!b) return nil;
    id be = CALL(bce, id (*)(id, SEL))(cb, @selector(blitCommandEncoder));
    const MTLBlitOption opt = t.pixelFormat == MTLPixelFormatDepth32Float_Stencil8 ? MTLBlitOptionDepthFromDepthStencil : MTLBlitOptionNone;
    CALL(bCopyTB, void (*)(id, SEL, id, NSUInteger, NSUInteger, MTLOrigin, MTLSize, id, NSUInteger, NSUInteger, NSUInteger, MTLBlitOption))(
        be, @selector(copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toBuffer:destinationOffset:destinationBytesPerRow:destinationBytesPerImage:options:),
        t, slice, level, MTLOriginMake(0, 0, 0), MTLSizeMake(tw, th, 1), b, 0, tw * f->bpp, tw * th * f->bpp, opt);
    CALL(bEnd, void (*)(id, SEL))(be, @selector(endEncoding));
    *w = (uint32_t)tw; *h = (uint32_t)th; *bpp = f->bpp;
    return b;
}
// A pass's attachment, at most 960 wide (every n-th pixel), for looking at.
static void dump_attachment(id cb, id<MTLTexture> t, NSUInteger level, NSUInteger slice, uint64_t frame, uint64_t pass, const char* which) {
    uint32_t w = 0, h = 0, bpp = 0;
    id<MTLBuffer> b = copy_out(cb, t, level, slice, &w, &h, &bpp);
    if (!b) { tr("  DUMP p%llu %s: no copy of this texture", pass, which); return; }
    char name[200];
    snprintf(name, sizeof name, "/%s-f%llu-p%03llu-%s.raw", g_tr.tag, frame, pass, which);
    NSString* path = [NSString stringWithUTF8String:outp(name)];
    const uint32_t step = (w + 959) / 960;
    tr("  DUMP p%llu %s: %s %s %ux%u", pass, which, name + 1, fmt_of(t.pixelFormat)->name, (w + step - 1) / step, (h + step - 1) / step);
    [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
        (void)done;
        FILE* f = fopen(path.UTF8String, "wb");
        if (f) {
            const uint8_t* p = b.contents;
            for (uint32_t y = 0; y < h; y += step)
                for (uint32_t x = 0; x < w; x += step) fwrite(p + ((size_t)y * w + x) * bpp, bpp, 1, f);
            fclose(f);
        }
        [b release];
    }];
}

// BG3 presents with its last pass still open on the command buffer (seen: rf::RenderFrame::EndFrame), so a frame
// ends for this plugin at the commit of the command buffer that presents: nothing is open then.
static void frame_present(id cb, id<CAMetalDrawable> drawable) {
    if (TR_ON()) {
        char t[400];
        tr("PRESENT cb=%p %s", (void*)cb, tex_str(drawable.texture, t, sizeof t));
    }
    objc_setAssociatedObject(cb, &kPresented, drawable.texture, OBJC_ASSOCIATION_RETAIN);
}
static void capture_presented(id cb, id<MTLTexture> t);
static void compose_frame(id cb, id<MTLTexture> target, uint64_t frame);
static void amb_present(void);
static void void_present(uint64_t present);
static void lock_finish(id cb);
static void ground_tris_check(id<MTLDevice> dev);
static void frame_end(id cb, id<MTLTexture> presented) {
    const uint64_t n = atomic_fetch_add(&g_presents, 1) + 1;
    lock_finish(cb);
    amb_present();
    void_present(n);
    if (n % 10 == 1) ground_tris_check([cb device]);
    compose_frame(cb, presented, n);
    if (atomic_load_explicit(&g_cap.left, memory_order_relaxed) > 0 && n % (uint64_t)g_cap.every == 0) capture_presented(cb, presented);
    if (TR_ON()) {
        tr("FRAME %llu ends", g_tr.frame);
        pthread_mutex_lock(&g_tr.m);
        g_tr.frame++;
        g_tr.pass = 0;
        if (atomic_fetch_sub(&g_tr.on, 1) == 1 && g_tr.f) { fclose(g_tr.f); g_tr.f = NULL; }
        pthread_mutex_unlock(&g_tr.m);
        if (!TR_ON()) rlog("trace %s: done", g_tr.tag);
    }
    if (n % 15 == 0) request_check();
}
static void h_present(id self, SEL _cmd, id<MTLDrawable> d) {
    frame_present(self, (id<CAMetalDrawable>)d);
    CALL(present, void (*)(id, SEL, id))(self, _cmd, d);
}
static void h_presentAt(id self, SEL _cmd, id<MTLDrawable> d, CFTimeInterval t) {
    frame_present(self, (id<CAMetalDrawable>)d);
    CALL(presentAt, void (*)(id, SEL, id, CFTimeInterval))(self, _cmd, d, t);
}
static void h_presentAfter(id self, SEL _cmd, id<MTLDrawable> d, CFTimeInterval t) {
    frame_present(self, (id<CAMetalDrawable>)d);
    CALL(presentAfter, void (*)(id, SEL, id, CFTimeInterval))(self, _cmd, d, t);
}
// The presented picture of a capture request, copied on the command buffer that presents it, before its commit.
static void capture_presented(id cb, id<MTLTexture> t) {
    if (atomic_load_explicit(&g_cap.left, memory_order_relaxed) <= 0) return;
    uint32_t w = 0, h = 0, bpp = 0;
    id<MTLBuffer> b = copy_out(cb, t, 0, 0, &w, &h, &bpp);
    const int k = g_cap.n;
    if (!b) {
        if (k == 0) rlog("capture %s: the presented picture cannot be copied (%s)", g_cap.tag, t.isFramebufferOnly ? "the layer is framebuffer-only" : "format");
        atomic_store(&g_cap.left, 0);
        return;
    }
    if (k == 0) g_cap.t0 = now_ns();
    if (k < 4096) g_cap.times[k] = now_ns();
    g_cap.w = w; g_cap.h = h; g_cap.fmt = t.pixelFormat;
    g_cap.n = k + 1;
    const int last = atomic_fetch_sub(&g_cap.left, 1) == 1;
    char name[200];
    snprintf(name, sizeof name, "/%s-%04d.raw", g_cap.tag, k);
    NSString* path = [NSString stringWithUTF8String:outp(name)];
    [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
        (void)done;
        FILE* f = fopen(path.UTF8String, "wb");
        if (f) { fwrite(b.contents, (size_t)w * h * bpp, 1, f); fclose(f); }
        [b release];
        if (last) { cap_json(); rlog("capture %s: %d frame(s) written", g_cap.tag, g_cap.n); }
    }];
}
static void h_commit(id self, SEL _cmd) {
    if (TR_ON()) tr("COMMIT cb=%p \"%s\"", (void*)self, [self label] ? [[self label] UTF8String] : "");
    id<MTLTexture> presented = objc_getAssociatedObject(self, &kPresented);
    if (presented) {
        frame_end(self, presented);
        objc_setAssociatedObject(self, &kPresented, nil, OBJC_ASSOCIATION_RETAIN);
    }
    CALL(commit, void (*)(id, SEL))(self, _cmd);
}

// --- the layer: its drawables can be copied (the Linux layer adds the copy usage to BG3's swapchain the same way)
static IMP o_nextDrawable, o_dPresent, o_dPresentAt, o_dPresentAfter;
static atomic_int g_drawable_hooked;
static void drawable_present_seen(id d) {
    if (TR_ON()) tr("DRAWABLE-PRESENT %p (the drawable's own present)", (void*)d);
}
static void h_dPresent(id self, SEL _cmd) { drawable_present_seen(self); CALL(dPresent, void (*)(id, SEL))(self, _cmd); }
static void h_dPresentAt(id self, SEL _cmd, CFTimeInterval t) { drawable_present_seen(self); CALL(dPresentAt, void (*)(id, SEL, CFTimeInterval))(self, _cmd, t); }
static void h_dPresentAfter(id self, SEL _cmd, CFTimeInterval t) { drawable_present_seen(self); CALL(dPresentAfter, void (*)(id, SEL, CFTimeInterval))(self, _cmd, t); }
static id h_nextDrawable(CAMetalLayer* self, SEL _cmd) {
    if (self.framebufferOnly) {
        self.framebufferOnly = NO;
        rlog("BG3's layer %p: %s %.0fx%.0f, its drawables can now be copied", (void*)self, fmt_of(self.pixelFormat)->name, self.drawableSize.width, self.drawableSize.height);
    }
    id d = CALL(nextDrawable, id (*)(id, SEL))(self, _cmd);
    if (d) {
        id<MTLTexture> t = [(id<CAMetalDrawable>)d texture];
        atomic_store_explicit(&g_layer_w, (unsigned)t.width, memory_order_relaxed);
        atomic_store_explicit(&g_layer_h, (unsigned)t.height, memory_order_relaxed);
    }
    if (d && !atomic_exchange(&g_drawable_hooked, 1)) {
        Class c = object_getClass(d);
        o_dPresent = swap(c, "present", (IMP)h_dPresent);
        o_dPresentAt = swap(c, "presentAtTime:", (IMP)h_dPresentAt);
        o_dPresentAfter = swap(c, "presentAfterMinimumDuration:", (IMP)h_dPresentAfter);
        rlog("drawables are %s", class_getName(c));
    }
    return d;
}

// --- render encoder
static IMP o_rPipe, o_rFTex, o_rFTexs, o_rEnd, o_d1, o_d2, o_d3, o_di1, o_di2, o_di3, o_dind, o_diind;
static void flush_draws(id enc, WBEnc* r) {
    if (r->draws && TR_ON()) {
        tr("  %5u draw(s) p%llu enc=%p pipe=%p %s", r->draws, r->pass, (void*)enc, (void*)r->pipe, info_of(r->pipe));
        for (int i = 0; i < 8 && (r->pipe_kind || r->total <= 3); i++) {
            char b[400];
            if (r->ftex[i]) tr("        reads texture %d: %s", i, tex_str(r->ftex[i], b, sizeof b));
        }
        for (int st = 0; st < 2 && r->total <= 3; st++)
            for (int i = 0; i < WB_NBUF; i++) {
                id<MTLBuffer> b = r->buf[st][i];
                if (b) tr("        %s buffer %d: %lu bytes at %lu, storage %lu, %p", st ? "fragment" : "vertex", i, (unsigned long)b.length, (unsigned long)r->off[st][i], (unsigned long)b.storageMode, (void*)b);
            }
    }
    r->draws = 0;
}
static void h_rPipe(id self, SEL _cmd, id ps) {
    WBEnc* r = enc_of(self);
    if (r) {
        if (r->pipe != ps) flush_draws(self, r);
        r->pipe = ps;
        r->binds++;
        r->pipe_kind = [(NSNumber*)objc_getAssociatedObject(ps, &kKind) intValue];
    }
    CALL(rPipe, void (*)(id, SEL, id))(self, _cmd, ps);
}
static void h_rFTex(id self, SEL _cmd, id t, NSUInteger i) {
    WBEnc* r = i < 8 ? enc_of(self) : nil;
    if (r) r->ftex[i] = t;
    CALL(rFTex, void (*)(id, SEL, id, NSUInteger))(self, _cmd, t, i);
}
static void h_rFTexs(id self, SEL _cmd, const id* t, NSRange range) {
    WBEnc* r = range.location < 8 ? enc_of(self) : nil;
    for (NSUInteger k = 0; r && k < range.length && range.location + k < 8; k++) r->ftex[range.location + k] = t[k];
    CALL(rFTexs, void (*)(id, SEL, const id*, NSRange))(self, _cmd, t, range);
}
// BG3's buffer binds, per stage: what a draw reads its constants from.
static IMP o_rBuf[2], o_rBufs[2], o_rBufOff[2], o_rBytes[2];
static void view_block_seen(WBEnc* r, int stage, NSUInteger index, const float* f, NSUInteger bytes);
static inline void buf_bound(id self, int stage, id b, NSUInteger off, NSUInteger i) {
    WBEnc* r = i < WB_NBUF ? enc_of(self) : nil;
    if (r) { r->buf[stage][i] = b; r->off[stage][i] = off; }
}
static void h_rVBuf(id self, SEL _cmd, id b, NSUInteger off, NSUInteger i) { buf_bound(self, 0, b, off, i); CALL(rBuf[0], void (*)(id, SEL, id, NSUInteger, NSUInteger))(self, _cmd, b, off, i); }
static void h_rFBuf(id self, SEL _cmd, id b, NSUInteger off, NSUInteger i) { buf_bound(self, 1, b, off, i); CALL(rBuf[1], void (*)(id, SEL, id, NSUInteger, NSUInteger))(self, _cmd, b, off, i); }
static inline void bufs_bound(id self, int stage, const id* b, const NSUInteger* off, NSRange range) {
    WBEnc* r = range.location < WB_NBUF ? enc_of(self) : nil;
    for (NSUInteger k = 0; r && k < range.length && range.location + k < WB_NBUF; k++) { r->buf[stage][range.location + k] = b[k]; r->off[stage][range.location + k] = off[k]; }
}
static void h_rVBufs(id self, SEL _cmd, const id* b, const NSUInteger* off, NSRange range) { bufs_bound(self, 0, b, off, range); CALL(rBufs[0], void (*)(id, SEL, const id*, const NSUInteger*, NSRange))(self, _cmd, b, off, range); }
static void h_rFBufs(id self, SEL _cmd, const id* b, const NSUInteger* off, NSRange range) { bufs_bound(self, 1, b, off, range); CALL(rBufs[1], void (*)(id, SEL, const id*, const NSUInteger*, NSRange))(self, _cmd, b, off, range); }
static inline void buf_off(id self, int stage, NSUInteger off, NSUInteger i) {
    WBEnc* r = i < WB_NBUF ? enc_of(self) : nil;
    if (r) r->off[stage][i] = off;
}
static void h_rVBufOff(id self, SEL _cmd, NSUInteger off, NSUInteger i) { buf_off(self, 0, off, i); CALL(rBufOff[0], void (*)(id, SEL, NSUInteger, NSUInteger))(self, _cmd, off, i); }
static void h_rFBufOff(id self, SEL _cmd, NSUInteger off, NSUInteger i) { buf_off(self, 1, off, i); CALL(rBufOff[1], void (*)(id, SEL, NSUInteger, NSUInteger))(self, _cmd, off, i); }
// Constants BG3 hands over as bytes (Metal copies them): looked at now, they cannot be read again later.
static inline void bytes_bound(id self, int stage, const void* bytes, NSUInteger n, NSUInteger i) {
    WBEnc* r = i < WB_NBUF ? enc_of(self) : nil;
    if (!r) return;
    r->buf[stage][i] = nil;
    if (r->gbuffer && n >= 224) view_block_seen(r, stage, i, bytes, n);
}
static void h_rVBytes(id self, SEL _cmd, const void* bytes, NSUInteger n, NSUInteger i) { bytes_bound(self, 0, bytes, n, i); CALL(rBytes[0], void (*)(id, SEL, const void*, NSUInteger, NSUInteger))(self, _cmd, bytes, n, i); }
static void h_rFBytes(id self, SEL _cmd, const void* bytes, NSUInteger n, NSUInteger i) { bytes_bound(self, 1, bytes, n, i); CALL(rBytes[1], void (*)(id, SEL, const void*, NSUInteger, NSUInteger))(self, _cmd, bytes, n, i); }
static void view_block_scan(WBEnc* r);
static void role_ui_seen(WBEnc* r);
static void wd_after_gbuffer(id cb, MTLRenderPassDescriptor* gb, uint64_t pass, int dump);
static void composite_seen(WBEnc* r);
static void forward_seen(id<MTLTexture> t);
static void mask_after_composite(id cb, id<MTLTexture> target, uint64_t pass, int dump);
static int late_pass_begin(id cb, MTLRenderPassDescriptor* d);
static void late_pass_end(id cb, id<MTLTexture> target);
static void post_after_taa(id cb, id<MTLTexture> out, id<MTLTexture> in, uint64_t pass, int dump);
static void postcas_after_display(id cb, id<MTLTexture> target, uint64_t pass, int dump);
static void feed_after_sky(id cb, id<MTLTexture> target);
static void ovl_after_pass(id cb, id<MTLTexture> before, id<MTLTexture> after);
static void bcut_after_prefilter(id cb, id<MTLTexture> target);
static int layer_sized(id<MTLTexture> t);
static int void_drop(const WBEnc* r, id ib);
static inline WBEnc* drew(id self) {
    WBEnc* r = enc_of(self);
    if (!r) return NULL;
    r->draws++;
    r->total++;
    if (r->pipe_kind == PIPE_COMBINE_UI) role_ui_seen(r);
    else if (r->pipe_kind == PIPE_COMPOSITE) { r->composite = 1; composite_seen(r); }
    else if (r->pipe_kind == PIPE_SKY && r->total == 1) { forward_seen(r->target0); r->sky = 1; }
    else if (r->pipe_kind == PIPE_TAA) { r->taa = 1; r->taa_in = r->ftex[0]; }
    else if (r->pipe_kind == PIPE_TONEMAP) r->tonemap = 1;
    else if (r->pipe_kind == PIPE_BLOOM_IN) r->bloom_in = 1;
    else if (r->pipe_kind == PIPE_OVERLAY && !r->ovl) {
        // Its scene input: the bound image of the scene's kind and size that is not its target (the layer's rule).
        for (int i = 0; i < 8 && !r->ovl; i++) {
            id<MTLTexture> t = r->ftex[i];
            if (t && t != r->target0 && t.pixelFormat == MTLPixelFormatRG11B10Float && layer_sized(t)) { r->ovl = 1; r->ovl_in = t; }
        }
    }
    if (r->gbuffer && r->total == 1) view_block_scan(r);  // the pass's first draw: its constants are bound
    return r;
}
static void h_d1(id self, SEL _cmd, MTLPrimitiveType p, NSUInteger a, NSUInteger b) { drew(self); CALL(d1, void (*)(id, SEL, MTLPrimitiveType, NSUInteger, NSUInteger))(self, _cmd, p, a, b); }
static void h_d2(id self, SEL _cmd, MTLPrimitiveType p, NSUInteger a, NSUInteger b, NSUInteger c) { drew(self); CALL(d2, void (*)(id, SEL, MTLPrimitiveType, NSUInteger, NSUInteger, NSUInteger))(self, _cmd, p, a, b, c); }
static void h_d3(id self, SEL _cmd, MTLPrimitiveType p, NSUInteger a, NSUInteger b, NSUInteger c, NSUInteger d) { drew(self); CALL(d3, void (*)(id, SEL, MTLPrimitiveType, NSUInteger, NSUInteger, NSUInteger, NSUInteger))(self, _cmd, p, a, b, c, d); }
static void h_di1(id self, SEL _cmd, MTLPrimitiveType p, NSUInteger n, MTLIndexType t, id ib, NSUInteger off) { if (void_drop(drew(self), ib)) return; CALL(di1, void (*)(id, SEL, MTLPrimitiveType, NSUInteger, MTLIndexType, id, NSUInteger))(self, _cmd, p, n, t, ib, off); }
static void h_di2(id self, SEL _cmd, MTLPrimitiveType p, NSUInteger n, MTLIndexType t, id ib, NSUInteger off, NSUInteger ic) { if (void_drop(drew(self), ib)) return; CALL(di2, void (*)(id, SEL, MTLPrimitiveType, NSUInteger, MTLIndexType, id, NSUInteger, NSUInteger))(self, _cmd, p, n, t, ib, off, ic); }
static void h_di3(id self, SEL _cmd, MTLPrimitiveType p, NSUInteger n, MTLIndexType t, id ib, NSUInteger off, NSUInteger ic, NSInteger bv, NSUInteger bi) { if (void_drop(drew(self), ib)) return; CALL(di3, void (*)(id, SEL, MTLPrimitiveType, NSUInteger, MTLIndexType, id, NSUInteger, NSUInteger, NSInteger, NSUInteger))(self, _cmd, p, n, t, ib, off, ic, bv, bi); }
static void h_dind(id self, SEL _cmd, MTLPrimitiveType p, id buf, NSUInteger off) { drew(self); CALL(dind, void (*)(id, SEL, MTLPrimitiveType, id, NSUInteger))(self, _cmd, p, buf, off); }
static void h_diind(id self, SEL _cmd, MTLPrimitiveType p, MTLIndexType t, id ib, NSUInteger ioff, id buf, NSUInteger off) { drew(self); CALL(diind, void (*)(id, SEL, MTLPrimitiveType, MTLIndexType, id, NSUInteger, id, NSUInteger))(self, _cmd, p, t, ib, ioff, buf, off); }
static void h_rEnd(id self, SEL _cmd) {
    WBEnc* r = enc_of(self);
    if (r) flush_draws(self, r);
    CALL(rEnd, void (*)(id, SEL))(self, _cmd);
    if (!r) return;
    if (TR_ON()) tr("END p%llu enc=%p: %u draw(s), %u pipeline bind(s)", r->pass, (void*)self, r->total, r->binds);
    if (r->rp && r->dump && TR_ON()) {
        const uint64_t frame = g_tr.frame;
        for (int i = 0; i < 8; i++) {
            MTLRenderPassColorAttachmentDescriptor* a = r->rp.colorAttachments[i];
            if (!a.texture) continue;
            char which[8];
            snprintf(which, sizeof which, "c%d", i);
            if (a.texture.sampleCount > 1 && a.resolveTexture) dump_attachment(r->cb, a.resolveTexture, a.resolveLevel, a.resolveSlice, frame, r->pass, which);
            else dump_attachment(r->cb, a.texture, a.level, a.slice, frame, r->pass, which);
        }
        MTLRenderPassDepthAttachmentDescriptor* d = r->rp.depthAttachment;
        if (d.texture) dump_attachment(r->cb, d.texture, d.level, d.slice, frame, r->pass, "d");
    }
    if (r->gbuffer && r->rp) wd_after_gbuffer(r->cb, r->rp, r->pass, r->dump && TR_ON());
    if (r->sky && r->target0) feed_after_sky(r->cb, r->target0);
    if (r->composite && r->target0) mask_after_composite(r->cb, r->target0, r->pass, r->dump && TR_ON());
    if (r->late) late_pass_end(r->cb, r->target0);
    if (r->taa && r->target0) post_after_taa(r->cb, r->target0, r->taa_in, r->pass, r->dump && TR_ON());
    if (r->ovl && r->ovl_in && r->target0) ovl_after_pass(r->cb, r->ovl_in, r->target0);
    if (r->bloom_in && r->target0) bcut_after_prefilter(r->cb, r->target0);
    if (r->tonemap && r->target0) postcas_after_display(r->cb, r->target0, r->pass, r->dump && TR_ON());
    objc_setAssociatedObject(self, &kEnc, nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}

// --- compute encoder
static IMP o_cPipe, o_cEnd, o_cDisp, o_cDispT, o_cDispI;
static IMP o_cBuf, o_cBufs, o_cBufOff, o_cTex, o_cTexs;
static void compute_trace(WBEnc* r) {
    tr("  %5u dispatch(es) p%llu pipe=%p %s", r->draws, r->pass, (void*)r->pipe, info_of(r->pipe));
    for (int i = 0; i < 8; i++) {
        char b[400];
        if (r->ftex[i]) tr("        texture %d: %s", i, tex_str(r->ftex[i], b, sizeof b));
    }
    for (int i = 0; i < WB_NBUF; i++) {
        id<MTLBuffer> b = r->buf[0][i];
        if (!b) continue;
        char v[160] = "";
        const NSUInteger off = r->off[0][i];
        if (b.storageMode != MTLStorageModePrivate && off + 24 <= b.length) {
            const float* f = (const float*)((const uint8_t*)b.contents + off);
            snprintf(v, sizeof v, ": %g %g %g %g %g %g", f[0], f[1], f[2], f[3], f[4], f[5]);
        }
        tr("        buffer %d: %lu bytes at %lu, storage %lu, %p%s", i, (unsigned long)b.length, (unsigned long)off, (unsigned long)b.storageMode, (void*)b, v);
    }
}
static void h_cPipe(id self, SEL _cmd, id ps) {
    WBEnc* r = enc_of(self);
    if (r) {
        if (r->pipe != ps && r->draws && TR_ON()) compute_trace(r);
        if (r->pipe != ps) r->draws = 0;
        r->pipe = ps;
        r->pipe_kind = [(NSNumber*)objc_getAssociatedObject(ps, &kKind) intValue];
    }
    CALL(cPipe, void (*)(id, SEL, id))(self, _cmd, ps);
}
// A compute pass's binds, kept as a render pass's are (its buffers in the vertex stage's place, its textures 0..7).
static void h_cBuf(id self, SEL _cmd, id b, NSUInteger off, NSUInteger i) { buf_bound(self, 0, b, off, i); CALL(cBuf, void (*)(id, SEL, id, NSUInteger, NSUInteger))(self, _cmd, b, off, i); }
static void h_cBufs(id self, SEL _cmd, const id* b, const NSUInteger* off, NSRange range) { bufs_bound(self, 0, b, off, range); CALL(cBufs, void (*)(id, SEL, const id*, const NSUInteger*, NSRange))(self, _cmd, b, off, range); }
static void h_cBufOff(id self, SEL _cmd, NSUInteger off, NSUInteger i) { buf_off(self, 0, off, i); CALL(cBufOff, void (*)(id, SEL, NSUInteger, NSUInteger))(self, _cmd, off, i); }
static void h_cTex(id self, SEL _cmd, id t, NSUInteger i) {
    WBEnc* r = i < 8 ? enc_of(self) : nil;
    if (r) r->ftex[i] = t;
    CALL(cTex, void (*)(id, SEL, id, NSUInteger))(self, _cmd, t, i);
}
static void h_cTexs(id self, SEL _cmd, const id* t, NSRange range) {
    WBEnc* r = range.location < 8 ? enc_of(self) : nil;
    for (NSUInteger k = 0; r && k < range.length && range.location + k < 8; k++) r->ftex[range.location + k] = t[k];
    CALL(cTexs, void (*)(id, SEL, const id*, NSRange))(self, _cmd, t, range);
}
static void exposure_seen(WBEnc* r);
static void lighting_seen(void);
static inline void dispatched(id self) {
    WBEnc* r = enc_of(self);
    if (!r) return;
    r->draws++;
    r->total++;
    if (r->pipe_kind == PIPE_ADAPT) exposure_seen(r);
    else if (r->pipe_kind == PIPE_LIGHTING) lighting_seen();
}
static void h_cDisp(id self, SEL _cmd, MTLSize a, MTLSize b) { dispatched(self); CALL(cDisp, void (*)(id, SEL, MTLSize, MTLSize))(self, _cmd, a, b); }
static void h_cDispT(id self, SEL _cmd, MTLSize a, MTLSize b) { dispatched(self); CALL(cDispT, void (*)(id, SEL, MTLSize, MTLSize))(self, _cmd, a, b); }
static void h_cDispI(id self, SEL _cmd, id buf, NSUInteger off, MTLSize b) { dispatched(self); CALL(cDispI, void (*)(id, SEL, id, NSUInteger, MTLSize))(self, _cmd, buf, off, b); }
static void h_cEnd(id self, SEL _cmd) {
    WBEnc* r = enc_of(self);
    if (r && TR_ON()) {
        if (r->draws) compute_trace(r);
        tr("END p%llu enc=%p: %u dispatch(es)", r->pass, (void*)self, r->total);
    }
    CALL(cEnd, void (*)(id, SEL))(self, _cmd);
    if (r) objc_setAssociatedObject(self, &kEnc, nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}

// --- blit encoder: what BG3 copies
static IMP o_bCopyTT, o_bCopyTT2, o_bCopyTT3, o_bMips;
static void traced_copy(id self, id<MTLTexture> s, id<MTLTexture> d) {
    if (!TR_ON()) return;
    char a[400], b[400];
    WBEnc* r = enc_of(self);
    tr("  COPY p%llu %s  ->  %s", r ? r->pass : 0, tex_str(s, a, sizeof a), tex_str(d, b, sizeof b));
}
static void h_bCopyTT(id self, SEL _cmd, id<MTLTexture> s, NSUInteger ss, NSUInteger sl, MTLOrigin so, MTLSize sz, id<MTLTexture> d, NSUInteger ds, NSUInteger dl, MTLOrigin dorg) {
    traced_copy(self, s, d);
    CALL(bCopyTT, void (*)(id, SEL, id, NSUInteger, NSUInteger, MTLOrigin, MTLSize, id, NSUInteger, NSUInteger, MTLOrigin))(self, _cmd, s, ss, sl, so, sz, d, ds, dl, dorg);
}
static void h_bCopyTT2(id self, SEL _cmd, id<MTLTexture> s, id<MTLTexture> d) {
    traced_copy(self, s, d);
    CALL(bCopyTT2, void (*)(id, SEL, id, id))(self, _cmd, s, d);
}
static void h_bCopyTT3(id self, SEL _cmd, id<MTLTexture> s, NSUInteger ss, NSUInteger sl, id<MTLTexture> d, NSUInteger ds, NSUInteger dl, NSUInteger sc, NSUInteger lc) {
    traced_copy(self, s, d);
    CALL(bCopyTT3, void (*)(id, SEL, id, NSUInteger, NSUInteger, id, NSUInteger, NSUInteger, NSUInteger, NSUInteger))(self, _cmd, s, ss, sl, d, ds, dl, sc, lc);
}
static void h_bMips(id self, SEL _cmd, id<MTLTexture> t) {
    if (TR_ON()) { char a[400]; tr("  MIPS %s", tex_str(t, a, sizeof a)); }
    CALL(bMips, void (*)(id, SEL, id))(self, _cmd, t);
}

// ---------------------------------------------------------------- roles: BG3's scene depth and its HUD
static struct {
    pthread_mutex_t m;
    id<MTLTexture> depth, ui;   // retained
    id hud_cleared;             // the HUD-sized RGBA8 target with a stencil that a pass last cleared (compared, never used)
    uint32_t said;
} g_role = {.m = PTHREAD_MUTEX_INITIALIZER};
static void role_set(id<MTLTexture>* slot, id<MTLTexture> t, const char* what) {
    pthread_mutex_lock(&g_role.m);
    const int changed = *slot != t;
    if (changed) { [t retain]; [*slot release]; *slot = t; }
    const int say = changed && g_role.said++ < 24;
    pthread_mutex_unlock(&g_role.m);
    if (say) { char b[400]; rlog("roles: %s %s", what, tex_str(t, b, sizeof b)); }
}
static int layer_sized(id<MTLTexture> t) {
    return t && t.width == atomic_load_explicit(&g_layer_w, memory_order_relaxed) && t.height == atomic_load_explicit(&g_layer_h, memory_order_relaxed);
}
static int hud_format(id<MTLTexture> t) { return t.pixelFormat == MTLPixelFormatRGBA8Unorm || t.pixelFormat == MTLPixelFormatBGRA8Unorm; }

// ---------------------------------------------------------------- the void (compose word "void")
// World mode: WoW draws the world's people, so the BG3 bodies of every character but the hero and her party are not
// drawn (a fight's stand-ins, NPCs). The mod names their index buffers in link/hide.txt and the party's in
// link/keep.txt (TavPlan.PublishKeep; on Metal a handle is the id<MTLBuffer> a draw call gets), read by the code the
// Vulkan layer reads them with. A draw is dropped when its index buffer is on the hide list, in the passes BG3's
// characters are drawn into: every pass on the picture's depth (the depth prepass, the G-buffer, the forward and
// effects passes) and the sun's shadow cascades (depth only, the slices of a square array). BG3's small renders of
// its own (a portrait's G-buffer and shadow) are not the picture's, and stay.
// Not here yet, and what the Vulkan layer does more: a mesh both a kept and a hidden character wear (a human guard's
// body and a human hero's are one buffer) is told apart there by where the draw is; this plugin does not read a
// draw's place yet, so such a draw stays (counted: "worn by the party too").
static pthread_mutex_t g_keep_lock = PTHREAD_MUTEX_INITIALIZER;
#define WB_KEEP_LOCK() pthread_mutex_lock(&g_keep_lock)
#define WB_KEEP_UNLOCK() pthread_mutex_unlock(&g_keep_lock)
#include "../capture/wowbg3_keep.inc.c"
static _Atomic uint64_t g_void_dropped;
static int void_pass(MTLRenderPassDescriptor* d) {
    id<MTLTexture> depth = d.depthAttachment.texture;
    if (!depth) return 0;
    if (layer_sized(depth)) return 1;
    if (d.colorAttachments[0].texture) return 0;
    // Depth only and not the picture's: the world's shadow cascades, or one of BG3's own little renders. Each kind
    // is said once.
    const int world = depth.width == depth.height && depth.textureType == MTLTextureType2DArray;
    static _Atomic uint64_t seen[16];
    const uint64_t key = (uint64_t)depth.width << 40 | (uint64_t)depth.height << 16 | (uint64_t)depth.textureType << 8 | 1;
    for (int k = 0; k < 16; k++) {
        uint64_t zero = 0;
        if (atomic_compare_exchange_strong(&seen[k], &zero, key)) {
            rlog("void: depth-only passes %lux%lu (%s, %lu slices) %s", (unsigned long)depth.width, (unsigned long)depth.height,
                 fmt_of(depth.pixelFormat)->name, (unsigned long)depth.arrayLength, world ? "voided (the sun's shadow cascades)" : "kept (not the world's)");
            break;
        }
        if (zero == key) break;
    }
    return world;
}
static int void_drop(const WBEnc* r, id ib) {
    if (!r || !r->voided || !g_keep_active || !g_cc.void_ || !g_cc.on) return 0;
    const uint64_t h = (uint64_t)(uintptr_t)ib;
    if (!hide_has(h)) return 0;
    if (keep_has(h)) { __atomic_add_fetch(&g_shared_kept, 1, __ATOMIC_RELAXED); return 0; }
    atomic_fetch_add_explicit(&g_void_dropped, 1, memory_order_relaxed);
    return 1;
}
static void void_present(uint64_t present) {
    if (!g_cc.on || !g_cc.void_) return;
    char path[700];
    snprintf(path, sizeof path, "%s/keep.txt", link_dir());
    keep_file_read(path, g_born);
    snprintf(path, sizeof path, "%s/hide.txt", link_dir());
    hide_file_read(path, g_born);
    if (present % 1800 == 0) {
        static uint64_t said;
        const uint64_t dropped = atomic_load_explicit(&g_void_dropped, memory_order_relaxed);
        if (dropped != said) {
            rlog("void: %llu draws of hidden characters dropped so far (%u buffers hidden, %u kept; %llu draws of a mesh worn by the party too stayed)",
                 (unsigned long long)dropped, g_hide_n, g_keep_n, (unsigned long long)__atomic_load_n(&g_shared_kept, __ATOMIC_RELAXED));
            said = dropped;
        }
    }
}
// A pass of BG3's begins. Its G-buffer pass is the scene depth, at the picture's size, with five colour targets
// cleared, the first RG16F (the Vulkan layer's rule, ground_pass; BG3 draws portraits through a small G-buffer of
// the same shape). Its HUD pass clears a picture-sized RGBA8 target with a stencil.
static int role_pass_seen(MTLRenderPassDescriptor* d) {
    MTLRenderPassColorAttachmentDescriptor* c0 = d.colorAttachments[0];
    id<MTLTexture> t0 = c0.texture;
    if (!t0 || !layer_sized(t0)) return 0;
    if (hud_format(t0)) {
        if (c0.loadAction == MTLLoadActionClear && d.stencilAttachment.texture) g_role.hud_cleared = t0;
        return 0;
    }
    id<MTLTexture> depth = d.depthAttachment.texture;
    if (!depth || t0.pixelFormat != MTLPixelFormatRG16Float || c0.loadAction != MTLLoadActionClear) return 0;
    for (int i = 1; i < 5; i++) {
        MTLRenderPassColorAttachmentDescriptor* c = d.colorAttachments[i];
        if (!c.texture || c.loadAction != MTLLoadActionClear) return 0;
    }
    if (d.colorAttachments[5].texture) return 0;
    role_set(&g_role.depth, depth, "scene depth");
    return 1;
}
// A draw with BG3's final pipeline (CombineUI): the HUD BG3 shows is the picture-sized RGBA8 texture it reads. BG3
// keeps more targets of that shape (Noesis panel caches, never cleared: the Vulkan layer's notes on roles), so of
// several the one a pass cleared this frame is the HUD; with none bound there is no HUD to show (a loading screen).
static void role_ui_seen(WBEnc* r) {
    id<MTLTexture> pick = nil;
    int n = 0;
    for (int i = 0; i < 8; i++) {
        id<MTLTexture> t = r->ftex[i];
        if (!t || !hud_format(t) || !layer_sized(t)) continue;
        if (t == g_role.hud_cleared) { pick = t; n = 1; break; }
        if (!n++) pick = t;
    }
    role_set(&g_role.ui, n == 1 ? pick : nil, "HUD");
}

// ---------------------------------------------------------------- BG3's camera of the frame
// BG3's per-view block (224 bytes; on Vulkan set 0 binding 2, the layer's ground_view_parse): view, projection,
// view-projection (camera-relative) and the eye. The camera BG3 draws a frame with, which the features that put
// WoW into BG3's own scene need. On Metal it is one of the buffers a G-buffer draw has bound; which index is read
// from the buffers themselves: the block is the one that parses as a perspective reverse-Z camera.
static struct {
    pthread_mutex_t m;
    GrRec rec;
    uint64_t frame, seen, missed;
    int stage, index, said;
} g_view = {.m = PTHREAD_MUTEX_INITIALIZER, .stage = -1, .index = -1};
static int view_parse(const float* f, GrRec* out) {
    // floats 50, 51 and 55 are not the camera's (55 is an int)
    for (int i = 0; i < 55; i++) if (i != 50 && i != 51 && !isfinite(f[i])) return 0;
    if (f[16 + 2 * 4 + 3] != 1.0f || f[16 + 3 * 4 + 3] != 0.0f || !(f[16] > 0.0f) || !(f[16 + 5] > 0.0f) || !(f[48] > 0.0f)) return 0;
    // A view matrix's axes are unit vectors: random constants that pass the tests above do not.
    for (int j = 0; j < 3; j++) {
        const float n = f[0 * 4 + j] * f[0 * 4 + j] + f[1 * 4 + j] * f[1 * 4 + j] + f[2 * 4 + j] * f[2 * 4 + j];
        if (!(n > 0.98f && n < 1.02f)) return 0;
    }
    memcpy(out->vp, f + 32, 64);
    out->eye[0] = f[52]; out->eye[1] = f[53]; out->eye[2] = f[54]; out->eye[3] = 1.0f;
    for (int i = 0; i < 3; i++) { out->right[i] = f[i * 4 + 0]; out->up[i] = f[i * 4 + 1]; out->fwd[i] = f[i * 4 + 2]; }
    out->right[3] = out->up[3] = out->fwd[3] = 0.0f;
    return 1;
}
static void view_block_seen(WBEnc* r, int stage, NSUInteger index, const float* f, NSUInteger bytes) {
    GrRec rec;
    if (bytes < 224 || !view_parse(f, &rec)) return;
    r->view_at[stage] = (int)index;
    pthread_mutex_lock(&g_view.m);
    g_view.rec = rec;
    g_view.frame = atomic_load_explicit(&g_presents, memory_order_relaxed);
    g_view.seen++;
    const int say = g_view.stage != stage || g_view.index != (int)index;
    g_view.stage = stage; g_view.index = (int)index;
    pthread_mutex_unlock(&g_view.m);
    if (say && g_view.said++ < 8)
        rlog("camera: BG3's view block is %s buffer %d of its G-buffer draws (eye %.2f %.2f %.2f, forward %.3f %.3f %.3f)", stage ? "fragment" : "vertex",
             (int)index, rec.eye[0], rec.eye[1], rec.eye[2], rec.fwd[0], rec.fwd[1], rec.fwd[2]);
}
// The G-buffer pass's first draw: the view block among the buffers bound (the index found before first).
static void view_block_scan(WBEnc* r) {
    for (int pass = 0; pass < 2; pass++) {
        for (int stage = 0; stage < 2; stage++) {
            for (int i = 0; i < WB_NBUF; i++) {
                if (pass == 0 && !(stage == g_view.stage && i == g_view.index)) continue;
                id<MTLBuffer> b = r->buf[stage][i];
                if (!b || b.storageMode == MTLStorageModePrivate) continue;
                const NSUInteger off = r->off[stage][i];
                if (off + 224 > b.length || (off & 3)) continue;
                view_block_seen(r, stage, (NSUInteger)i, (const float*)((const uint8_t*)b.contents + off), b.length - off);
                if (r->view_at[stage] == i) return;
            }
        }
    }
    pthread_mutex_lock(&g_view.m);
    const uint64_t missed = ++g_view.missed;
    pthread_mutex_unlock(&g_view.m);
    if (missed <= 3 || missed % 3000 == 0) {
        rlog("camera: no view block among the buffers of BG3's G-buffer pass's first draw (%llu times so far)", (unsigned long long)missed);
        for (int stage = 0; stage < 2 && missed <= 3; stage++)
            for (int i = 0; i < WB_NBUF; i++) {
                id<MTLBuffer> b = r->buf[stage][i];
                if (b) rlog("camera:   %s buffer %d: %lu bytes, offset %lu, storage %lu \"%s\"", stage ? "fragment" : "vertex", i, (unsigned long)b.length,
                            (unsigned long)r->off[stage][i], (unsigned long)b.storageMode, b.label ? b.label.UTF8String : "");
            }
    }
}

// ---------------------------------------------------------------- the plugin's camera records and the plan's mapping
// link/bg3cam.bin holds the newest BGC1 record the main plugin wrote (the camera benilla draws its next frame for);
// a WoW frame names the record it was drawn for (WBF1 40). The reader thread keeps the last ones by their seq, as
// the layer's g_pc ring does (pace_cam_note).
#define PC_N 256
static struct {
    pthread_mutex_t m;
    uint32_t seq[PC_N];
    uint8_t rec[PC_N][96];
    uint32_t head, last;
    // tavplan.txt's first line (TavPlan.lua): BG3's point `centre` is WoW's point `wow`; seq 0: no world mode.
    uint32_t plan_seq;
    float centre[3], wow[3];
    struct timespec plan_seen;
} g_pc = {.m = PTHREAD_MUTEX_INITIALIZER};
static void pace_cam_note(const uint8_t cam[96]) {
    uint32_t seq;
    memcpy(&seq, cam + 4, 4);
    pthread_mutex_lock(&g_pc.m);
    if (seq && seq != g_pc.last) {
        g_pc.seq[g_pc.head] = seq;
        memcpy(g_pc.rec[g_pc.head], cam, 96);
        g_pc.head = (g_pc.head + 1) % PC_N;
        g_pc.last = seq;
    }
    pthread_mutex_unlock(&g_pc.m);
}
// The frame lock's own camera records (wowbg3_lock.inc.c: a seq with WDG_SEQ set), the last WDG_N of them.
#include "../capture/wowbg3_lock.inc.c"
#define WDG_N 32
static struct { pthread_mutex_t m; uint32_t seq[WDG_N]; uint8_t rec[WDG_N][96]; uint32_t next; } g_wdg = {.m = PTHREAD_MUTEX_INITIALIZER};
static int sf_cam_rec(uint32_t seq, uint8_t out[96]) {
    int ok = 0;
    if (seq & WDG_SEQ) {
        pthread_mutex_lock(&g_wdg.m);
        for (uint32_t i = 0; i < WDG_N && !ok; i++) if (g_wdg.seq[i] == seq) { memcpy(out, g_wdg.rec[i], 96); ok = 1; }
        pthread_mutex_unlock(&g_wdg.m);
        return ok;
    }
    pthread_mutex_lock(&g_pc.m);
    for (uint32_t i = 0; i < PC_N && !ok; i++) {
        const uint32_t k = (g_pc.head + PC_N - 1 - i) % PC_N;
        if (g_pc.seq[k] == seq) { memcpy(out, g_pc.rec[k], 96); ok = 1; }
    }
    pthread_mutex_unlock(&g_pc.m);
    return ok;
}
static void plan_check(void) {
    static char path[1100];
    if (!path[0]) snprintf(path, sizeof path, "%s/tavplan.txt", link_dir());
    struct stat st;
    if (stat(path, &st) != 0) return;
    if (st.st_mtim.tv_sec == g_pc.plan_seen.tv_sec && st.st_mtim.tv_nsec == g_pc.plan_seen.tv_nsec) return;
    FILE* f = fopen(path, "r");
    if (!f) return;
    char line[256] = {0};
    if (!fgets(line, sizeof line, f)) line[0] = 0;
    fclose(f);
    unsigned ver = 0, seq = 0;
    float c[3] = {0, 0, 0}, w[3] = {0, 0, 0};
    const int got = sscanf(line, "TAVPLAN %u %u %f %f %f %f %f %f", &ver, &seq, &c[0], &c[1], &c[2], &w[0], &w[1], &w[2]);
    if (got < 2) return;  // a partial write: the next change tells
    pthread_mutex_lock(&g_pc.m);
    g_pc.plan_seen = st.st_mtim;
    const int changed = g_pc.plan_seq != (got >= 8 ? seq : 0) || memcmp(g_pc.centre, c, sizeof c) || memcmp(g_pc.wow, w, sizeof w);
    g_pc.plan_seq = got >= 8 ? seq : 0;
    memcpy(g_pc.centre, c, sizeof c);
    memcpy(g_pc.wow, w, sizeof w);
    pthread_mutex_unlock(&g_pc.m);
    if (changed) rlog("plan %u: BG3's %.2f %.2f %.2f is WoW's %.2f %.2f %.2f", got >= 8 ? seq : 0, c[0], c[1], c[2], w[0], w[1], w[2]);
}
// A WoW frame's camera in BG3's world, by the plan's mapping (the layer's sf_cam).
static int sf_cam(const uint8_t rec[96], const float eyeN[3], float eye[3], float fwd[3], float right[3], float up[3], float* tanx, float* tany) {
    float c[3], w[3];
    pthread_mutex_lock(&g_pc.m);
    const uint32_t seq = g_pc.plan_seq;
    memcpy(c, g_pc.centre, sizeof c);
    memcpy(w, g_pc.wow, sizeof w);
    pthread_mutex_unlock(&g_pc.m);
    if (!seq) return 0;
    return wb_cam_in_bg3(rec, c, w, eyeN, eye, fwd, right, up, tanx, tany);
}

// ---------------------------------------------------------------- WoW's frames
// benilla writes two slot files alternately (WBF1: a 64-byte header, colour rows, depth rows). A reader thread
// copies each new whole frame into one of a few buffers the GPU reads (a frame is never read from the file's own
// pages: benilla writes that slot again two frames later).
#define WR_N 4
typedef struct {
    uint32_t seq, ww, wh, code, cbpr, dbpr, packet, cam, wflags, glight;
    float wnear, wzoff;
} WowMeta;
static struct {
    pthread_mutex_t m;
    pthread_t th;
    int started;
    id<MTLDevice> dev;
    id<MTLBuffer> buf[WR_N];
    WowMeta meta[WR_N];
    int state[WR_N];            // 0 free, 1 being written, 2 whole
    int users[WR_N];            // command buffers still reading it
    int latest;
    uint64_t frames, torn, ns;  // since the last log line
} g_wr = {.m = PTHREAD_MUTEX_INITIALIZER, .latest = -1};
static int wr_pread(int fd, void* out, size_t n, off_t at) {
    uint8_t* p = out;
    while (n) {
        ssize_t r = pread(fd, p, n, at);
        if (r <= 0) return 0;
        p += r; n -= (size_t)r; at += r;
    }
    return 1;
}
static int wr_header(int fd, WowMeta* m) {
    uint8_t h[64];
    uint32_t seq2;
    if (fd < 0 || !wr_pread(fd, h, 64, 0) || memcmp(h, "WBF1", 4)) return 0;
    memcpy(&m->seq, h + 4, 4); memcpy(&m->ww, h + 8, 4); memcpy(&m->wh, h + 12, 4); memcpy(&m->code, h + 16, 4);
    memcpy(&m->cbpr, h + 20, 4); memcpy(&m->dbpr, h + 24, 4); memcpy(&m->wnear, h + 28, 4); memcpy(&m->wzoff, h + 32, 4);
    memcpy(&m->packet, h + 36, 4); memcpy(&m->cam, h + 40, 4); memcpy(&m->wflags, h + 44, 4); memcpy(&seq2, h + 56, 4);
    memcpy(&m->glight, h + 60, 4);
    if (!m->seq || m->seq != seq2) return 0;
    return m->ww && m->wh && m->ww <= 16384 && m->wh <= 16384 && m->cbpr >= m->ww * 4 && m->dbpr >= m->ww * 4 && m->cbpr <= 16384 * 8 && m->dbpr <= 16384 * 4;
}
static void* wr_main(void* arg) {
    (void)arg;
    pthread_setname_np("wowbg3 frames");
    int fd[2] = {-1, -1};
    uint32_t last = 0;
    int have = 0;
    uint64_t idle_since = 0;
    for (uint64_t turn = 0;; turn++) {
        @autoreleasepool {
            uint8_t cam[96];
            if (read_framed(bg3cam_path(), cam, sizeof cam, 4, 64)) pace_cam_note(cam);
            if (turn % 64 == 0) plan_check();
            WowMeta best = {0};
            int bk = -1, any = 0;
            for (int k = 0; k < 2; k++) {
                if (fd[k] < 0) fd[k] = open(wow_frame(k), O_RDONLY | O_CLOEXEC);
                WowMeta m;
                if (!wr_header(fd[k], &m)) continue;
                any = 1;
                if (have && (int32_t)(m.seq - last) <= 0) continue;
                if (bk < 0 || (int32_t)(m.seq - best.seq) > 0) { best = m; bk = k; }
            }
            if (bk < 0) {
                // Whole frames, none newer, for half a second: benilla started again and counts from one.
                const uint64_t now = now_ns();
                if (!any || !have) idle_since = now;
                else if (!idle_since) idle_since = now;
                else if (now - idle_since > 500000000ull) { have = 0; idle_since = now; }
                usleep(500);
                continue;
            }
            idle_since = 0;
            const uint64_t t0 = now_ns();
            const size_t bytes = (size_t)best.cbpr * best.wh + (size_t)best.dbpr * best.wh;
            pthread_mutex_lock(&g_wr.m);
            int j = -1;
            for (int i = 0; i < WR_N && j < 0; i++)
                if (i != g_wr.latest && g_wr.users[i] == 0 && g_wr.state[i] != 1) j = i;
            if (j >= 0) g_wr.state[j] = 1;
            pthread_mutex_unlock(&g_wr.m);
            if (j < 0) { usleep(500); continue; }  // every buffer is being read: the frame waits
            if (!g_wr.buf[j] || g_wr.buf[j].length < bytes) {
                [g_wr.buf[j] release];
                g_wr.buf[j] = [g_wr.dev newBufferWithLength:(bytes + 16383) & ~(size_t)16383 options:MTLResourceStorageModeShared];
            }
            WowMeta after;
            const int ok = g_wr.buf[j] && wr_pread(fd[bk], g_wr.buf[j].contents, bytes, 64) && wr_header(fd[bk], &after) && after.seq == best.seq;
            pthread_mutex_lock(&g_wr.m);
            if (ok) {
                g_wr.meta[j] = best;
                g_wr.state[j] = 2;
                g_wr.latest = j;
                g_wr.frames++;
                g_wr.ns += now_ns() - t0;
            } else {
                g_wr.state[j] = 0;
                g_wr.torn++;
            }
            pthread_mutex_unlock(&g_wr.m);
            if (ok) { last = best.seq; have = 1; }
            else if (fd[bk] >= 0 && !g_wr.buf[j]) usleep(100000);
        }
    }
    return NULL;
}

// ---------------------------------------------------------------- the compositor
#define CO_CNT 8
static struct {
    id<MTLDevice> dev;
    id<MTLComputePipelineState> pipe;
    id<MTLBuffer> out, dep, ui;     // BG3's final picture, its scene depth, its HUD: bytes, as the shader reads them
    id<MTLBuffer> cnt[CO_CNT], cam; // the shader's counters, one buffer a frame in flight; the surfaces' cameras (none yet: zero, surfaces off)
    atomic_int cnt_busy[CO_CNT];
    id<MTLTexture> none_f, none_u;  // 1x1 stand-ins for the surfaces' images
    uint32_t w, h;
    int failed, told_words, screen, screen_dialog;
    atomic_ullong wow_px, px;
} g_co;
// A shader of the Vulkan layer as a Metal library: the source tools/gen_msl.py made from its SPIR-V.
static id<MTLLibrary> msl_library(id<MTLDevice> dev, const unsigned char* src, unsigned int len, const char* name) {
    NSError* err = nil;
    NSString* text = [[[NSString alloc] initWithBytes:src length:len encoding:NSUTF8StringEncoding] autorelease];
    id<MTLLibrary> lib = [[dev newLibraryWithSource:text options:nil error:&err] autorelease];
    if (!lib) rlog("%s did not compile: %s", name, err.localizedDescription.UTF8String);
    return lib;
}
#define MSL_LIBRARY(dev, array) msl_library(dev, array##_metal, array##_metal_len, #array)
// The Vulkan layer's screen_check: while link/bg3screen.txt says a BG3 screen with its own 3D picture is open, the
// picture is BG3's own (a party dialog keeps WoW's world behind its actors). Only a file written since BG3 started
// counts.
static void screen_check(void) {
    static char path[1100];
    static time_t born;
    if (!path[0]) snprintf(path, sizeof path, "%s/bg3screen.txt", link_dir());
    if (!born) born = g_born;
    struct stat fs;
    char line[96] = {0};
    FILE* f = stat(path, &fs) == 0 && fs.st_mtime >= born ? fopen(path, "r") : NULL;
    if (f) { if (!fgets(line, sizeof line, f)) line[0] = 0; fclose(f); }
    const int on = line[0] == '1';
    if (on != g_co.screen) {
        line[strcspn(line, "\r\n")] = 0;
        rlog("screen: %s", on ? line + (line[1] ? 2 : 1) : "closed: WoW's world again");
        g_co.screen = on;
    }
    g_co.screen_dialog = on && strstr(line, "Dialogue") != NULL;
}
static int compose_init(id<MTLDevice> dev, uint32_t W, uint32_t H) {
    if (g_co.failed) return 0;
    @autoreleasepool {
        if (!g_co.pipe || g_co.dev != dev) {
            NSError* err = nil;
            id<MTLLibrary> lib = MSL_LIBRARY(dev, wowbg3_compose_spv);
            id<MTLFunction> fn = lib ? [[lib newFunctionWithName:@"wowbg3_compose_spv"] autorelease] : nil;
            id<MTLComputePipelineState> ps = fn ? CALL(newCPSf, id (*)(id, SEL, id, NSError**))(dev, @selector(newComputePipelineStateWithFunction:error:), fn, &err) : nil;
            if (!ps) { g_co.failed = 1; rlog("compose: no pipeline: %s", err ? err.localizedDescription.UTF8String : "no function"); return 0; }
            [g_co.pipe release];
            g_co.pipe = ps;
            g_co.dev = dev;
            g_co.w = g_co.h = 0;
            [g_co.cam release]; [g_co.none_f release]; [g_co.none_u release];
            for (int i = 0; i < CO_CNT; i++) {
                [g_co.cnt[i] release];
                g_co.cnt[i] = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
                atomic_store(&g_co.cnt_busy[i], 0);
            }
            g_co.cam = [dev newBufferWithLength:176 options:MTLResourceStorageModeShared];
            memset(g_co.cam.contents, 0, 176);
            MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:1 height:1 mipmapped:NO];
            td.usage = MTLTextureUsageShaderRead;
            g_co.none_f = [dev newTextureWithDescriptor:td];
            td.pixelFormat = MTLPixelFormatR32Uint;
            g_co.none_u = [dev newTextureWithDescriptor:td];
            rlog("compose: ready (Metal, the layer's compose shader)");
        }
        if (g_co.w != W || g_co.h != H) {
            [g_co.out release]; [g_co.dep release]; [g_co.ui release];
            const NSUInteger n = (NSUInteger)W * H * 4;
            g_co.out = [dev newBufferWithLength:n options:MTLResourceStorageModePrivate];
            g_co.dep = [dev newBufferWithLength:n options:MTLResourceStorageModePrivate];
            g_co.ui = [dev newBufferWithLength:n options:MTLResourceStorageModePrivate];
            g_co.w = W; g_co.h = H;
        }
    }
    return g_co.out && g_co.dep && g_co.ui && g_co.cnt[CO_CNT - 1] && g_co.cam && g_co.none_f && g_co.none_u;
}
// ---------------------------------------------------------------- WoW's depth in BG3's scene (word "wdepth")
// The layer's wowbg3_wd.frag, in a pass of our own on BG3's G-buffer targets right after BG3's G-buffer pass: WoW's
// depth where it is nearer than what BG3 drew (reverse-Z: GREATER), with the neutral placeholder in the G-buffer, so
// everything BG3 does after it (its eye depth, occlusion, shadows, lighting, fog, effects) has WoW's ground to
// work on. BG3's own depth is copied first: it decides "BG3 nearer" for the compositor, as on Linux
// (ground_pre_for_compose).
// Mac BG3's G-buffer: c0 the normal (RG16F), c1 the albedo, c2 the surface, as the layer's; its c3 and c4 are left
// alone. The shader's fourth output, WoW's eye depth in metres where the placeholder shows, goes to an image of our
// own cleared to 0, as in the layer's injection pass: the feed's mask.
static struct {
    id<MTLDevice> dev;
    id<MTLRenderPipelineState> pipe;
    id<MTLDepthStencilState> ds;
    MTLPixelFormat fmt[3], dfmt, sfmt;
    int failed;
    uint64_t draws, nowow, nocam, noview;
} g_wd;
// What a frame's passes share: the WoW frame they draw from and BG3's own depth (g_co.dep) of that frame.
static struct {
    uint64_t frame;             // the present this is for (g_presents + 1 while BG3 records it)
    int slot;                   // g_wr's buffer, or -1
    WowMeta w;
    int pre_depth;              // g_co.dep holds BG3's own depth of this frame
    id<MTLTexture> galb, gn, gsurf;  // BG3's G-buffer albedo, normal and surface of this frame (not retained)
    id<MTLTexture> cmp;         // the composite's image: BG3's effects passes draw into it next (not retained)
    int masked;                 // nob and late hold this frame's mask
    int cmp0, cmp1;             // the composite's image was copied before / after BG3's effects passes
    int fed;                    // the feed put WoW's picture into BG3's scene
    id<MTLTexture> fwd;         // BG3's forward buffer of this frame (not retained)
    int lit;                    // BG3's lighting has run: its composite is the next HDR pass
    int lock;                   // locked (lock_begin): the frame's passes read g_lk.buf, filled at its commit (lock_finish)
    uint32_t lock_want;         // the camera record's seq WoW's frame must carry
    uint64_t fed_pass_ok, fed_pass_bad;
} g_fr = {.slot = -1};
// The feed's own images, at the picture's size: where the placeholder shows (wd.frag's fourth output, WoW's eye depth
// in metres, 0 elsewhere: the layer's own Z target), what the feed wrote and WoW's own displayed colour (for the bloom
// and post words).
static struct {
    id<MTLDevice> dev;
    uint32_t w, h;
    id<MTLTexture> mask, wfed, wdsp, st;
    // The bloom and post words' (the layer's g_blm): which pixels are pure WoW (wowbg3_blmask.frag and on), BG3's share
    // of a pixel it drew over, the composite's image before and after BG3's effects passes, a target for a pass that
    // writes no colour; and for wdpostcas on Metal a copy of BG3's displayed picture and a read-write stand-in for it.
    id<MTLTexture> nob, late, cmp0, cmp1, scratch, cin, cout;
    int failed;
} g_ft;
static int ft_make(id<MTLDevice> dev, uint32_t W, uint32_t H) {
    if (g_ft.failed) return 0;
    if (g_ft.dev == dev && g_ft.w == W && g_ft.h == H && g_ft.mask) return 1;
    @autoreleasepool {
        [g_ft.mask release]; [g_ft.wfed release]; [g_ft.wdsp release];
        [g_ft.nob release]; [g_ft.late release]; [g_ft.cmp0 release]; [g_ft.cmp1 release]; [g_ft.scratch release]; [g_ft.cin release]; [g_ft.cout release];
        MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float width:W height:H mipmapped:NO];
        td.storageMode = MTLStorageModePrivate;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        g_ft.mask = [dev newTextureWithDescriptor:td];
        td.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
        td.pixelFormat = MTLPixelFormatRGBA32Float;
        g_ft.wfed = [dev newTextureWithDescriptor:td];
        td.pixelFormat = MTLPixelFormatRGBA16Float;
        g_ft.wdsp = [dev newTextureWithDescriptor:td];
        g_ft.late = [dev newTextureWithDescriptor:td];
        td.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        g_ft.cout = [dev newTextureWithDescriptor:td];
        td.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
        td.pixelFormat = MTLPixelFormatR32Float;
        g_ft.nob = [dev newTextureWithDescriptor:td];
        td.usage = MTLTextureUsageShaderRead;
        td.pixelFormat = MTLPixelFormatRG11B10Float;
        g_ft.cmp0 = [dev newTextureWithDescriptor:td];
        g_ft.cmp1 = [dev newTextureWithDescriptor:td];
        td.pixelFormat = MTLPixelFormatRGB10A2Unorm;
        g_ft.cin = [dev newTextureWithDescriptor:td];
        td.usage = MTLTextureUsageRenderTarget;
        td.pixelFormat = MTLPixelFormatR8Unorm;
        g_ft.scratch = [dev newTextureWithDescriptor:td];
        if (!g_ft.st || g_ft.dev != dev) {
            [g_ft.st release];
            MTLTextureDescriptor* sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:1 height:1 mipmapped:NO];
            sd.usage = MTLTextureUsageShaderRead;
            g_ft.st = [dev newTextureWithDescriptor:sd];
        }
        g_ft.dev = dev; g_ft.w = W; g_ft.h = H;
        if (!g_ft.mask || !g_ft.wfed || !g_ft.wdsp || !g_ft.st || !g_ft.nob || !g_ft.late || !g_ft.cmp0 || !g_ft.cmp1 || !g_ft.scratch || !g_ft.cin || !g_ft.cout) { g_ft.failed = 1; rlog("feed: its own images were not made (%ux%u)", W, H); return 0; }
    }
    return 1;
}
static int wd_make(id<MTLDevice> dev, MTLRenderPassDescriptor* gb) {
    if (g_wd.failed > 3) return 0;
    MTLPixelFormat fmt[3];
    for (int i = 0; i < 3; i++) fmt[i] = gb.colorAttachments[i].texture.pixelFormat;
    const MTLPixelFormat dfmt = gb.depthAttachment.texture.pixelFormat, sfmt = gb.stencilAttachment.texture ? gb.stencilAttachment.texture.pixelFormat : MTLPixelFormatInvalid;
    if (g_wd.pipe && g_wd.dev == dev && !memcmp(fmt, g_wd.fmt, sizeof fmt) && dfmt == g_wd.dfmt && sfmt == g_wd.sfmt) return 1;
    g_wd.failed++;
    @autoreleasepool {
        NSError* err = nil;
        id<MTLLibrary> vl = MSL_LIBRARY(dev, wowbg3_surf_alb_vert), fl = MSL_LIBRARY(dev, wowbg3_wd_frag);
        if (!vl || !fl) return 0;
        MTLRenderPipelineDescriptor* pd = [[[MTLRenderPipelineDescriptor alloc] init] autorelease];
        pd.label = @"wowbg3 wdepth";
        pd.vertexFunction = [[vl newFunctionWithName:@"wowbg3_surf_alb_vert"] autorelease];
        pd.fragmentFunction = [[fl newFunctionWithName:@"wowbg3_wd_frag"] autorelease];
        // The layer's write masks: the normal's two channels, albedo and surface whole, the mask's one.
        const MTLColorWriteMask mask[4] = {MTLColorWriteMaskRed | MTLColorWriteMaskGreen, MTLColorWriteMaskAll, MTLColorWriteMaskAll, MTLColorWriteMaskRed};
        for (int i = 0; i < 4; i++) {
            pd.colorAttachments[i].pixelFormat = i < 3 ? fmt[i] : MTLPixelFormatR32Float;
            pd.colorAttachments[i].writeMask = mask[i];
        }
        pd.depthAttachmentPixelFormat = dfmt;
        pd.stencilAttachmentPixelFormat = sfmt;
        id<MTLRenderPipelineState> ps = CALL(newRPS, id (*)(id, SEL, id, NSError**))(dev, @selector(newRenderPipelineStateWithDescriptor:error:), pd, &err);
        if (!ps) { rlog("wdepth: pipeline not made: %s", err.localizedDescription.UTF8String); return 0; }
        MTLDepthStencilDescriptor* dd = [[[MTLDepthStencilDescriptor alloc] init] autorelease];
        dd.depthCompareFunction = MTLCompareFunctionGreater;
        dd.depthWriteEnabled = YES;
        [g_wd.pipe release]; [g_wd.ds release];
        g_wd.pipe = ps;
        g_wd.ds = [dev newDepthStencilStateWithDescriptor:dd];
        g_wd.dev = dev;
        memcpy(g_wd.fmt, fmt, sizeof fmt);
        g_wd.dfmt = dfmt; g_wd.sfmt = sfmt;
        g_wd.failed = 0;
        rlog("wdepth: ready");
    }
    return 1;
}
// The ground mark (word "ground", the layer's wd_mark): WoW's collision ground (the bridge's triangle set, as the layer
// reads it: gr_tris_read) drawn after WoW's depth, tested against it. Where it passes, the ground is what WoW shows,
// so only those pixels get the "receives decals" byte and the ground's own normal: BG3's decals, surfaces and sight
// overlay then lie on WoW's ground, and WoW's models and leaves stay out of them.
static struct {
    pthread_mutex_t m;
    id<MTLBuffer> vb;           // retained; a draw keeps it until its command buffer is done
    uint32_t verts, tris, kept;
    struct timespec mtime;
    off_t size;
    id<MTLDevice> dev;
    id<MTLRenderPipelineState> pipe;
    id<MTLDepthStencilState> ds;
    MTLPixelFormat fmt[3], dfmt, sfmt;
    int failed;
    uint64_t loads, draws;
} g_gr = {.m = PTHREAD_MUTEX_INITIALIZER};
// The triangles, when the bridge wrote new ones (every 10 presents, as the layer).
static void ground_tris_check(id<MTLDevice> dev) {
    struct stat st, sk;
    if (!g_cc.on || !g_cc.ground || stat(GR_TRIS, &st) != 0 || stat(GR_KINDS, &sk) != 0) return;
    if (st.st_mtim.tv_sec == g_gr.mtime.tv_sec && st.st_mtim.tv_nsec == g_gr.mtime.tv_nsec && st.st_size == g_gr.size) return;
    size_t nt = 0, keep = 0;
    float* v = gr_tris_read((size_t)st.st_size, (size_t)sk.st_size, &nt, &keep);
    if (!v) return;
    id<MTLBuffer> vb = [dev newBufferWithBytes:v length:keep * 3 * 24 options:MTLResourceStorageModeShared];
    free(v);
    if (!vb) return;
    pthread_mutex_lock(&g_gr.m);
    [g_gr.vb release];
    g_gr.vb = vb;
    g_gr.verts = (uint32_t)(keep * 3);
    g_gr.tris = (uint32_t)nt; g_gr.kept = (uint32_t)keep;
    g_gr.mtime = st.st_mtim; g_gr.size = st.st_size;
    const uint64_t loads = ++g_gr.loads;
    pthread_mutex_unlock(&g_gr.m);
    if (loads <= 3 || loads % 50 == 0) rlog("ground: %u triangles read, %u kept (%llu loads)", (unsigned)nt, (unsigned)keep, (unsigned long long)loads);
}
static int ground_make(id<MTLDevice> dev, const MTLPixelFormat fmt[3], MTLPixelFormat dfmt, MTLPixelFormat sfmt) {
    if (g_gr.failed > 3) return 0;
    if (g_gr.pipe && g_gr.dev == dev && !memcmp(fmt, g_gr.fmt, sizeof g_gr.fmt) && dfmt == g_gr.dfmt && sfmt == g_gr.sfmt) return 1;
    g_gr.failed++;
    @autoreleasepool {
        NSError* err = nil;
        id<MTLLibrary> vl = MSL_LIBRARY(dev, wowbg3_wdt_vert), fl = MSL_LIBRARY(dev, wowbg3_ground_frag);
        if (!vl || !fl) return 0;
        MTLRenderPipelineDescriptor* pd = [[[MTLRenderPipelineDescriptor alloc] init] autorelease];
        pd.label = @"wowbg3 ground mark";
        pd.vertexFunction = [[vl newFunctionWithName:@"wowbg3_wdt_vert"] autorelease];
        pd.fragmentFunction = [[fl newFunctionWithName:@"wowbg3_ground_frag"] autorelease];
        // The layer's vertex input: a vertex its position and normal (24 bytes), an instance BG3's camera (GrRec).
        MTLVertexDescriptor* vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat3; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat3; vd.attributes[1].offset = 12; vd.attributes[1].bufferIndex = 0;
        for (int k = 0; k < 8; k++) {
            vd.attributes[2 + k].format = MTLVertexFormatFloat4;
            vd.attributes[2 + k].offset = 16 * k;
            vd.attributes[2 + k].bufferIndex = 1;
        }
        vd.layouts[0].stride = 24; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = sizeof(GrRec); vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance;
        pd.vertexDescriptor = vd;
        // The layer's write masks: the ground's normal, the material byte; nothing into the albedo or the mask.
        const MTLColorWriteMask mask[4] = {MTLColorWriteMaskRed | MTLColorWriteMaskGreen, MTLColorWriteMaskNone, MTLColorWriteMaskAll, MTLColorWriteMaskNone};
        for (int i = 0; i < 4; i++) {
            pd.colorAttachments[i].pixelFormat = i < 3 ? fmt[i] : MTLPixelFormatR32Float;
            pd.colorAttachments[i].writeMask = mask[i];
        }
        pd.depthAttachmentPixelFormat = dfmt;
        pd.stencilAttachmentPixelFormat = sfmt;
        id<MTLRenderPipelineState> ps = CALL(newRPS, id (*)(id, SEL, id, NSError**))(dev, @selector(newRenderPipelineStateWithDescriptor:error:), pd, &err);
        if (!ps) { rlog("ground: pipeline not made: %s", err.localizedDescription.UTF8String); return 0; }
        // Reverse-Z: passes where the ground, moved a little toward the eye, is at or nearer than WoW's depth. No depth write.
        MTLDepthStencilDescriptor* dd = [[[MTLDepthStencilDescriptor alloc] init] autorelease];
        dd.depthCompareFunction = MTLCompareFunctionGreaterEqual;
        dd.depthWriteEnabled = NO;
        [g_gr.pipe release]; [g_gr.ds release];
        g_gr.pipe = ps;
        g_gr.ds = [dev newDepthStencilStateWithDescriptor:dd];
        g_gr.dev = dev;
        memcpy(g_gr.fmt, fmt, sizeof g_gr.fmt);
        g_gr.dfmt = dfmt; g_gr.sfmt = sfmt;
        g_gr.failed = 0;
        rlog("wdepth: ground mark ready");
    }
    return 1;
}
static void dump_attachment(id cb, id<MTLTexture> t, NSUInteger level, NSUInteger slice, uint64_t frame, uint64_t pass, const char* which);
// BG3's G-buffer pass has ended on `cb`. gb: its descriptor.
// ---------------------------------------------------------------- the frame lock (compose words "wdlock wdgcam")
// The Vulkan layer's lockstep (wd_lock_submit) on Metal. There BG3 submits its G-buffer command buffer on its own and
// the layer holds that submit; here BG3 records the whole frame on one command buffer, so:
//   * lock_begin, at the end of the G-buffer pass (the frame's view block is known): the frame's own camera as a
//     camera record (wdg_record) goes to benilla in a frame packet (tavpose.bin: header, no meshes yet, the TVC1
//     trailer), which benilla answers with one WoW frame drawn for exactly that camera and tagged with its seq. The
//     frame's passes are encoded against g_lk.buf and that camera, so nothing is reprojected.
//   * lock_finish, at the frame's commit: waits for the WoW frame of that seq (at most 40 ms, as the layer; then the
//     newest one, counted as a miss) and copies it into g_lk.buf on a command buffer of its own committed first, so
//     the GPU has it before BG3's frame runs.
// benilla starts drawing while BG3 still records the rest of its frame.
static struct {
    id<MTLBuffer> buf;
    uint32_t wseq, frame;
    uint64_t frames, hits, misses, none, wait_ns, wait_max;
} g_lk;
static int lock_begin(id<MTLDevice> dev, const GrRec* rec, NSUInteger bytes, uint8_t crec[96], uint32_t* want) {
    if (!g_cc.wdlock || !g_cc.wdgcam) return 0;
    uint8_t base[96];
    float centre[3], wow[3];
    pthread_mutex_lock(&g_pc.m);
    const uint32_t newest = (g_pc.head + PC_N - 1) % PC_N, plan = g_pc.plan_seq;
    const int have = plan != 0 && g_pc.seq[newest] != 0;
    if (have) { memcpy(base, g_pc.rec[newest], 96); memcpy(centre, g_pc.centre, 12); memcpy(wow, g_pc.wow, 12); }
    pthread_mutex_unlock(&g_pc.m);
    if (!have) return 0;
    if (!g_lk.buf || g_lk.buf.length < bytes) {
        // An older one is not released: a frame in flight may still read it (BG3's command buffers need not retain).
        id<MTLBuffer> b = [dev newBufferWithLength:(bytes + 16383) & ~(NSUInteger)16383 options:MTLResourceStorageModePrivate];
        if (!b) return 0;
        b.label = @"wowbg3 locked WoW frame";
        g_lk.buf = b;
        rlog("wdlock: the locked frame's buffer made, %lu bytes", (unsigned long)b.length);
    }
    uint32_t nseq = (g_lk.wseq + 1) & ~WDG_SEQ;
    if (!nseq) nseq = 1;
    const uint32_t s = WDG_SEQ | nseq;
    if (!wdg_record(crec, base, rec->eye, rec->fwd, rec->up, rec->vp, centre, wow, s, NULL)) return 0;
    g_lk.wseq = nseq;
    pthread_mutex_lock(&g_wdg.m);
    g_wdg.seq[g_wdg.next] = s;
    memcpy(g_wdg.rec[g_wdg.next], crec, 96);
    g_wdg.next = (g_wdg.next + 1) % WDG_N;
    pthread_mutex_unlock(&g_wdg.m);
    // The packet: benilla draws once for it.
    uint8_t p[24 + TVC1_BYTES];
    const size_t at = tvp1_head(p, plan, ++g_lk.frame, 0);
    tvc1_put(p + at, g_lk.frame, now_ns() * 1e-9, atomic_load_explicit(&g_presents, memory_order_relaxed), crec, s);
    char path[700], tmp[720];
    snprintf(path, sizeof path, "%s/tavpose.bin", tav_dir());
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE* f = fopen(tmp, "wb");
    if (!f) return 0;
    const int ok = fwrite(p, 1, at + TVC1_BYTES, f) == at + TVC1_BYTES;
    fclose(f);
    if (!ok || rename(tmp, path) != 0) return 0;
    *want = s;
    return 1;
}
static void lock_finish(id cb) {
    // (called from frame_end, which has counted this present already: the frame's number is the count itself)
    if (!g_fr.lock || g_fr.frame != atomic_load_explicit(&g_presents, memory_order_relaxed) || !g_lk.buf) return;
    const uint32_t want = g_fr.lock_want;
    const uint64_t t0 = now_ns();
    int got = -1, hit = 0;
    for (;;) {
        int newest = -1;
        pthread_mutex_lock(&g_wr.m);
        for (int i = 0; i < WR_N; i++) {
            if (g_wr.state[i] != 2 || !g_wr.buf[i]) continue;
            if (g_wr.meta[i].cam == want) { got = i; hit = 1; break; }
            if (newest < 0 || (int32_t)(g_wr.meta[i].seq - g_wr.meta[newest].seq) > 0) newest = i;
        }
        const int late = now_ns() - t0 > 40000000ull;
        if (got < 0 && late) got = newest;
        if (got >= 0) g_wr.users[got]++;
        pthread_mutex_unlock(&g_wr.m);
        if (got >= 0 || late) break;
        usleep(200);
    }
    const uint64_t waited = now_ns() - t0;
    g_lk.frames++;
    g_lk.wait_ns += waited;
    if (waited > g_lk.wait_max) g_lk.wait_max = waited;
    if (got < 0) { g_lk.none++; return; }
    if (hit) g_lk.hits++; else g_lk.misses++;
    id<MTLBuffer> src = g_wr.buf[got];
    const NSUInteger n = src.length < g_lk.buf.length ? src.length : g_lk.buf.length;
    id c2 = [[cb commandQueue] commandBuffer];
    id<MTLBlitCommandEncoder> be = CALL(bce, id (*)(id, SEL))(c2, @selector(blitCommandEncoder));
    [be copyFromBuffer:src sourceOffset:0 toBuffer:g_lk.buf destinationOffset:0 size:n];
    [be endEncoding];
    [c2 addCompletedHandler:^(id<MTLCommandBuffer> done) {
        (void)done;
        pthread_mutex_lock(&g_wr.m);
        g_wr.users[got]--;
        pthread_mutex_unlock(&g_wr.m);
    }];
    CALL(commit, void (*)(id, SEL))(c2, @selector(commit));
    if (g_lk.frames % 600 == 0) {
        rlog("wdlock: %llu frames, %llu got WoW's frame for their own camera, %llu took the newest instead, %llu had none; waited %.2f ms a frame, longest %.2f ms",
             (unsigned long long)g_lk.frames, (unsigned long long)g_lk.hits, (unsigned long long)g_lk.misses, (unsigned long long)g_lk.none,
             (double)g_lk.wait_ns / (double)g_lk.frames / 1e6, (double)g_lk.wait_max / 1e6);
        g_lk.wait_max = 0;
    }
}
static void wd_after_gbuffer(id cb, MTLRenderPassDescriptor* gb, uint64_t pass, int dump) {
    const uint64_t frame = atomic_load_explicit(&g_presents, memory_order_relaxed) + 1;
    if (g_fr.frame != frame) { g_fr.frame = frame; g_fr.slot = -1; g_fr.pre_depth = 0; g_fr.galb = g_fr.gn = g_fr.gsurf = nil; g_fr.fed = 0; g_fr.fwd = nil; g_fr.lit = 0; g_fr.lock = 0; g_fr.lock_want = 0; g_fr.cmp = nil; g_fr.masked = g_fr.cmp0 = g_fr.cmp1 = 0; }
    if (!g_cc.on || !g_cc.wdepth || g_cc.raw || (g_co.screen && !g_co.screen_dialog)) return;
    id<MTLTexture> depth = gb.depthAttachment.texture;
    const uint32_t W = (uint32_t)depth.width, H = (uint32_t)depth.height;
    id<MTLDevice> dev = [cb device];
    if (!compose_init(dev, W, H) || !ft_make(dev, W, H) || !wd_make(dev, gb)) return;
    GrRec rec;
    pthread_mutex_lock(&g_view.m);
    rec = g_view.rec;
    const int seen = g_view.seen != 0;
    pthread_mutex_unlock(&g_view.m);
    if (!seen) { g_wd.noview++; return; }
    pthread_mutex_lock(&g_wr.m);
    const int j = g_wr.latest;
    WowMeta w = {0};
    id<MTLBuffer> wb = nil;
    if (j >= 0) { w = g_wr.meta[j]; wb = g_wr.buf[j]; }
    pthread_mutex_unlock(&g_wr.m);
    if (!wb || !w.cam || (w.wflags & 2u)) { g_wd.nowow++; return; }
    uint8_t crec[96];
    float eye[3], fwd[3], right[3], up[3], tx, ty, pc2[64];
    // Locked: WoW's frame for this very camera, in g_lk.buf by the time the GPU runs this frame (lock_finish).
    uint32_t want = 0;
    const int locked = lock_begin(dev, &rec, wb.length, crec, &want);
    if (locked) { w.cam = want; wb = g_lk.buf; }
    else if (!sf_cam_rec(w.cam, crec)) { g_wd.nocam++; return; }
    if (!sf_cam(crec, rec.eye, eye, fwd, right, up, &tx, &ty)) { g_wd.nocam++; return; }
    g_fr.lock = locked; g_fr.lock_want = want;
    if (!wd_pack(pc2, &rec, eye, fwd, right, up, tx, ty, w.ww, w.wh, w.cbpr, w.dbpr, w.wnear, w.wzoff, W, H, g_cc.wdocc)) return;
    pthread_mutex_lock(&g_wr.m);
    g_wr.users[j]++;
    pthread_mutex_unlock(&g_wr.m);
    g_fr.slot = j; g_fr.w = w;
    // BG3's own depth, before WoW's goes in.
    id<MTLBlitCommandEncoder> be = CALL(bce, id (*)(id, SEL))(cb, @selector(blitCommandEncoder));
    [be copyFromTexture:depth sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W, H, 1) toBuffer:g_co.dep destinationOffset:0
        destinationBytesPerRow:W * 4 destinationBytesPerImage:(NSUInteger)W * H * 4
        options:depth.pixelFormat == MTLPixelFormatDepth32Float_Stencil8 ? MTLBlitOptionDepthFromDepthStencil : MTLBlitOptionNone];
    [be endEncoding];
    g_fr.pre_depth = 1;
    MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
    for (int i = 0; i < 3; i++) {
        rp.colorAttachments[i].texture = gb.colorAttachments[i].texture;
        rp.colorAttachments[i].loadAction = MTLLoadActionLoad;
        rp.colorAttachments[i].storeAction = MTLStoreActionStore;
    }
    rp.colorAttachments[3].texture = g_ft.mask;
    rp.colorAttachments[3].loadAction = MTLLoadActionClear;
    rp.colorAttachments[3].clearColor = MTLClearColorMake(0, 0, 0, 0);
    rp.colorAttachments[3].storeAction = MTLStoreActionStore;
    rp.depthAttachment.texture = depth;
    rp.depthAttachment.loadAction = MTLLoadActionLoad;
    rp.depthAttachment.storeAction = MTLStoreActionStore;
    if (gb.stencilAttachment.texture) {
        rp.stencilAttachment.texture = gb.stencilAttachment.texture;
        rp.stencilAttachment.loadAction = MTLLoadActionLoad;
        rp.stencilAttachment.storeAction = MTLStoreActionStore;
    }
    id<MTLRenderCommandEncoder> e = CALL(rce, id (*)(id, SEL, id))(cb, @selector(renderCommandEncoderWithDescriptor:), rp);
    e.label = @"wowbg3 wdepth";
    [e setRenderPipelineState:g_wd.pipe];
    [e setDepthStencilState:g_wd.ds];
    [e setCullMode:MTLCullModeNone];
    [e setFragmentBuffer:wb offset:0 atIndex:0];
    [e setFragmentBytes:pc2 length:244 atIndex:30];  // the push constants (tools/gen_msl.py PUSH_BUFFER)
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    // The second draw: WoW's collision ground, tested against WoW's depth just written.
    id<MTLBuffer> gvb = nil;
    uint32_t gverts = 0;
    if (g_cc.ground) {
        pthread_mutex_lock(&g_gr.m);
        gvb = [g_gr.vb retain];
        gverts = g_gr.verts;
        pthread_mutex_unlock(&g_gr.m);
    }
    if (gvb && gverts && ground_make(dev, g_wd.fmt, g_wd.dfmt, g_wd.sfmt)) {
        [e setRenderPipelineState:g_gr.pipe];
        [e setDepthStencilState:g_gr.ds];
        [e setVertexBuffer:gvb offset:0 atIndex:0];
        [e setVertexBytes:&rec length:sizeof rec atIndex:1];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:gverts instanceCount:1];
        g_gr.draws++;
    }
    [e endEncoding];
    [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
        (void)done;
        pthread_mutex_lock(&g_wr.m);
        g_wr.users[j]--;
        pthread_mutex_unlock(&g_wr.m);
        [gvb release];
    }];
    g_fr.galb = gb.colorAttachments[1].texture;
    g_fr.gn = gb.colorAttachments[0].texture;
    g_fr.gsurf = gb.colorAttachments[2].texture;
    g_fr.fed = 0;
    if (dump) {
        dump_attachment(cb, g_ft.mask, 0, 0, g_tr.frame, pass, "wdmask");

        const uint64_t tf = g_tr.frame;
        dump_attachment(cb, gb.colorAttachments[0].texture, 0, 0, tf, pass, "wdc0");
        dump_attachment(cb, gb.colorAttachments[1].texture, 0, 0, tf, pass, "wdc1");
        dump_attachment(cb, gb.colorAttachments[2].texture, 0, 0, tf, pass, "wdc2");
        dump_attachment(cb, depth, 0, 0, tf, pass, "wdd");
    }
    if (++g_wd.draws % 600 == 1)
        rlog("wdepth: %llu draws, %llu without a WoW frame, %llu without its camera, %llu without BG3's view block", (unsigned long long)g_wd.draws,
             (unsigned long long)g_wd.nowow, (unsigned long long)g_wd.nocam, (unsigned long long)g_wd.noview);
}

// ---------------------------------------------------------------- the feed (word "wdfeed")
// WoW's picture into BG3's forward buffer, by the layer's wowbg3_fxbg2.frag, where the layer puts it: after BG3 has
// drawn that buffer (sky, emissive) and before its composite adds it to its lighting and fog. A pixel where the
// placeholder shows gets WoW's displayed colour taken back through the measured table and BG3's exposure, so BG3's
// own post brings it out as WoW shows it; a pixel of BG3's own gets WoW's ambient, fog factor and lights for it.
// On Metal BG3's lighting is a compute pass (ClusteredLighting*) and its composite the next render pass on an HDR
// target of the picture's size (fragment function DeferredFog*): the feed is a pass of our own on the forward buffer
// (the target of the pass that draws PPEmissiveSkydome*) put on the command buffer just before that pass begins.
#define WB_PRESENTS() atomic_load_explicit(&g_presents, memory_order_relaxed)
#define WB_PLAN_SEQ() g_pc.plan_seq
#define WB_PLAN_CENTRE() g_pc.centre
#define WB_PLAN_WOW() g_pc.wow
#define WB_HAVE_GNRM() (g_fr.gn != nil)
// The party's figures (link/wowshade.txt, which benilla writes for its copies of them): none yet. benilla has no
// copies on macOS until the plugin sends it their poses (the layer's Tav packets), and the shade discs
// (wowbg3_shade.inc.c) have no Metal twin either: BG3's sun reaches every figure, so the lobe that stands in for
// the sun in WoW's shade is not wanted, and WoW's fog and point lights, which go by a figure's depth, reach none.
#define WB_FIGURES_GET(at, level) ((void)(at), (void)(level), 0)
#define WB_SHADE_GET(at, level) ((void)(at), (void)(level), 0)
#include "../capture/wowbg3_feed.inc.c"

// BG3's eye: the two small buffers its adaptation works on, the one it writes (the exposure the next frame is lit
// with: the layer's patch60 state) and the one it reads. Found at the adaptation's dispatch for the main view.
static struct {
    pthread_mutex_t m;
    id<MTLBuffer> out, in;      // retained
    uint64_t n;
} g_exp = {.m = PTHREAD_MUTEX_INITIALIZER};
static void exposure_seen(WBEnc* r) {
    id<MTLBuffer> out = r->buf[0][1], in = r->buf[0][2];
    if (!out || !in || out.length < 16 || in.length < 16 || out.length > 64 || in.length > 64) return;
    int main_view = 0;
    for (int i = 0; i < 8 && !main_view; i++) main_view = r->ftex[i] && layer_sized(r->ftex[i]);
    if (!main_view) return;
    pthread_mutex_lock(&g_exp.m);
    if (g_exp.out != out) { [out retain]; [g_exp.out release]; g_exp.out = out; }
    if (g_exp.in != in) { [in retain]; [g_exp.in release]; g_exp.in = in; }
    const uint64_t n = ++g_exp.n;
    pthread_mutex_unlock(&g_exp.m);
    if (n == 1) rlog("feed: BG3's eye state: %lu and %lu bytes (its adaptation's buffers 1 and 2)", (unsigned long)out.length, (unsigned long)in.length);
}
static struct {
    id<MTLDevice> dev;
    id<MTLRenderPipelineState> pipe;
    id<MTLSamplerState> smp;
    id<MTLBuffer> tab;          // the measured table and its tail (FB_TAB + FB_TAIL floats)
    struct timespec tseen;
    int thave, failed;
    uint64_t feeds, refused, nowow;
} g_fbg;
static int fb_make(id<MTLDevice> dev) {
    if (g_fbg.failed > 3) return 0;
    if (g_fbg.pipe && g_fbg.dev == dev) return 1;
    g_fbg.failed++;
    @autoreleasepool {
        NSError* err = nil;
        id<MTLLibrary> vl = MSL_LIBRARY(dev, wowbg3_surf_alb_vert), fl = MSL_LIBRARY(dev, wowbg3_fxbg_frag);
        if (!vl || !fl) return 0;
        MTLRenderPipelineDescriptor* pd = [[[MTLRenderPipelineDescriptor alloc] init] autorelease];
        pd.label = @"wowbg3 feed";
        pd.vertexFunction = [[vl newFunctionWithName:@"wowbg3_surf_alb_vert"] autorelease];
        pd.fragmentFunction = [[fl newFunctionWithName:@"wowbg3_fxbg_frag"] autorelease];
        // The layer's blend: one over (1 - alpha), so alpha 1 replaces (WoW's pixels) and alpha 0 adds (BG3's own).
        MTLRenderPipelineColorAttachmentDescriptor* a = pd.colorAttachments[0];
        a.pixelFormat = MTLPixelFormatRG11B10Float;
        a.blendingEnabled = YES;
        a.sourceRGBBlendFactor = a.sourceAlphaBlendFactor = MTLBlendFactorOne;
        a.destinationRGBBlendFactor = a.destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        id<MTLRenderPipelineState> ps = CALL(newRPS, id (*)(id, SEL, id, NSError**))(dev, @selector(newRenderPipelineStateWithDescriptor:error:), pd, &err);
        if (!ps) { rlog("feed: pipeline not made: %s", err.localizedDescription.UTF8String); return 0; }
        [g_fbg.pipe release]; [g_fbg.smp release]; [g_fbg.tab release];
        g_fbg.pipe = ps;
        MTLSamplerDescriptor* sd = [[[MTLSamplerDescriptor alloc] init] autorelease];
        g_fbg.smp = [dev newSamplerStateWithDescriptor:sd];
        g_fbg.tab = [dev newBufferWithLength:(FB_TAB + FB_TAIL) * sizeof(float) options:MTLResourceStorageModeShared];
        memset(g_fbg.tab.contents, 0, (FB_TAB + FB_TAIL) * sizeof(float));
        memset(&g_fbg.tseen, 0, sizeof g_fbg.tseen);
        g_fbg.thave = 0;
        g_fbg.dev = dev;
        g_fbg.failed = 0;
        rlog("feed: ready");
    }
    return g_fbg.smp && g_fbg.tab;
}
static void forward_seen(id<MTLTexture> t) {
    const uint64_t frame = atomic_load_explicit(&g_presents, memory_order_relaxed) + 1;
    if (g_fr.frame == frame && layer_sized(t)) g_fr.fwd = t;
}
static void lighting_seen(void) {
    const uint64_t frame = atomic_load_explicit(&g_presents, memory_order_relaxed) + 1;
    if (g_fr.frame == frame) g_fr.lit = 1;
}
// BG3 draws its composite: the pass the feed went in front of was the right one when it is this pass.
static void composite_seen(WBEnc* r) {
    const uint64_t frame = atomic_load_explicit(&g_presents, memory_order_relaxed) + 1;
    if (g_fr.frame != frame || !layer_sized(r->target0)) return;
    if (g_fr.fed == 1) { g_fr.fed = 2; g_fr.fed_pass_ok++; }
    else if (!g_fr.fed && g_fr.slot >= 0 && g_cc.wdfeed && g_fr.fed_pass_bad++ % 600 == 0)
        rlog("feed: BG3's composite came without the feed before it (%llu times; %llu fed): lighting seen %d, forward buffer %s", (unsigned long long)g_fr.fed_pass_bad,
             (unsigned long long)g_fr.fed_pass_ok, g_fr.lit, g_fr.fwd ? "known" : "not seen");
}
// BG3's first forward pass has ended on `cb`: the one that clears its forward target (with the scene's depth) and
// draws the sky into it. The feed goes right after it, where the Vulkan layer puts it (the end of the pass on the
// full-size target BG3 clears with depth), so everything BG3 draws into that target afterwards lies over WoW's
// picture: the emissive layers of its decals (an ability's landing circle, a selection ring), glows and particles.
// The mask (wowbg3_blmask.frag) then finds what BG3 added by comparing the target with what the feed wrote.
// It used to go in front of the composite here, after those draws, and painted over them: no landing circle showed.
static void feed_after_sky(id cb, id<MTLTexture> sky_target) {
    const uint64_t present = atomic_load_explicit(&g_presents, memory_order_relaxed), frame = present + 1;
    if (g_fr.frame != frame || g_fr.fed || g_fr.slot < 0 || !g_fr.fwd || sky_target != g_fr.fwd) return;  // no injection this frame: nothing of WoW's is in BG3's scene
    if (!g_cc.on || !g_cc.wdepth || !g_cc.wdfeed || g_cc.raw) return;
    id<MTLTexture> target = g_fr.fwd;
    const uint64_t pass = 0;
    const int dump = TR_ON() && g_tr.dump;
    if (target.pixelFormat != MTLPixelFormatRG11B10Float || target.width != g_ft.w || target.height != g_ft.h) return;
    id<MTLDevice> dev = [cb device];
    if (!fb_make(dev)) return;
    float* tmap = g_fbg.tab.contents;
    // The measured table, read again when its file changes (log2 x for a displayed colour; capture/fxbg-table.bin).
    struct stat tst;
    if ((present % 30 == 0 || !g_fbg.thave) && stat(outp("/fxbg-table.bin"), &tst) == 0 && tst.st_mtim.tv_sec != g_fbg.tseen.tv_sec) {
        FILE* tf = fopen(outp("/fxbg-table.bin"), "rb");
        if (tf) { size_t got = fread(tmap, sizeof(float), FB_TAB, tf); fclose(tf); g_fbg.tseen = tst.st_mtim; g_fbg.thave = got == FB_TAB; rlog("feed: table read, %zu values", got); }
    }
    // No table: every colour reads as the same light (the layer's words: a whole day of play reports came from a
    // missing file). Said for as long as it lasts.
    if (!g_fbg.thave && present % 1800 == 0) rlog("feed: NO COLOUR TABLE (%s missing or short): WoW's picture is fed as one grey, BG3's characters get no WoW light", outp("/fxbg-table.bin"));
    pthread_mutex_lock(&g_exp.m);
    id<MTLBuffer> e0 = [[g_exp.out retain] autorelease], e1 = [[g_exp.in retain] autorelease];
    pthread_mutex_unlock(&g_exp.m);
    if (!e0 || !e1) { g_fbg.refused++; return; }
    pthread_mutex_lock(&g_wr.m);
    const int j = g_fr.slot;
    const WowMeta w = g_fr.w;
    id<MTLBuffer> wb = g_fr.lock ? g_lk.buf : g_wr.buf[j];
    pthread_mutex_unlock(&g_wr.m);
    if (!wb) { g_fbg.nowow++; return; }
    uint8_t nrec[96], crec[96];
    float zero[3] = {0, 0, 0}, eN[3], fN[3], rN[3], uN[3], txN, tyN, eK[3], fK[3], rK[3], uK[3], txK, tyK;
    // Locked: this frame's camera is the record its WoW frame is drawn for (w.cam), not the plugin's newest.
    if (!(g_fr.lock ? sf_cam_rec(w.cam, nrec) : read_framed(bg3cam_path(), nrec, sizeof nrec, 4, 64)) || !sf_cam(nrec, zero, eN, fN, rN, uN, &txN, &tyN)) { g_fbg.refused++; return; }
    if (!sf_cam_rec(w.cam, crec) || !sf_cam(crec, eN, eK, fK, rK, uK, &txK, &tyK)) { g_fbg.refused++; return; }
    // Binding 1 is BG3's newest eye state itself (patch61, word wdevref): the buffer its adaptation wrote last.
    const int wdx_fix = g_cc.wdevref > 0.0f && !g_cc.fxcal;
    float pc[48];
    fb_pack(pc, 0, g_fr.galb != nil, tmap + FB_TAB, eN, fN, rN, uN, txN, tyN, eK, fK, rK, uK, txK, tyK, w.ww, w.wh, w.cbpr, w.dbpr, w.code, w.wnear, w.wzoff,
            (uint32_t)target.width, (uint32_t)target.height, present, wdx_fix);
    pthread_mutex_lock(&g_wr.m);
    g_wr.users[j]++;
    pthread_mutex_unlock(&g_wr.m);
    MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = target;
    rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e = CALL(rce, id (*)(id, SEL, id))(cb, @selector(renderCommandEncoderWithDescriptor:), rp);
    e.label = @"wowbg3 feed";
    [e setRenderPipelineState:g_fbg.pipe];
    [e setCullMode:MTLCullModeNone];
    [e setFragmentBuffer:wb offset:0 atIndex:0];
    [e setFragmentBuffer:e0 offset:0 atIndex:1];
    [e setFragmentBuffer:e1 offset:0 atIndex:2];
    [e setFragmentBuffer:g_fbg.tab offset:0 atIndex:3];
    [e setFragmentBytes:pc length:FB_PC atIndex:30];  // the push constants (tools/gen_msl.py PUSH_BUFFER)
    [e setFragmentTexture:g_ft.mask atIndex:4];
    [e setFragmentTexture:g_ft.st atIndex:5];
    [e setFragmentTexture:g_ft.wfed atIndex:6];
    [e setFragmentTexture:g_ft.wdsp atIndex:7];
    [e setFragmentTexture:g_fr.galb ? g_fr.galb : g_ft.wdsp atIndex:8];
    [e setFragmentTexture:g_ft.mask atIndex:9];  // gz: read by a test view alone (wdzdbg=2); BG3 keeps no eye depth image
    [e setFragmentTexture:g_fr.gn ? g_fr.gn : g_ft.wdsp atIndex:10];
    for (NSUInteger i = 8; i <= 10; i++) [e setFragmentSamplerState:g_fbg.smp atIndex:i];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
    [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
        (void)done;
        pthread_mutex_lock(&g_wr.m);
        g_wr.users[j]--;
        pthread_mutex_unlock(&g_wr.m);
    }];
    g_fr.fed = 1;
    // Word "wdlog": BG3's two eye states as the feed read them, every 30th feed (the layer's line).
    if (g_cc.wdlog && g_fbg.feeds % 30 == 0) {
        id<MTLBuffer> rd = [[dev newBufferWithLength:64 options:MTLResourceStorageModeShared] autorelease];
        id<MTLBlitCommandEncoder> be = CALL(bce, id (*)(id, SEL))(cb, @selector(blitCommandEncoder));
        [be copyFromBuffer:e0 sourceOffset:0 toBuffer:rd destinationOffset:0 size:MIN((NSUInteger)28, e0.length)];
        [be copyFromBuffer:e1 sourceOffset:0 toBuffer:rd destinationOffset:32 size:MIN((NSUInteger)28, e1.length)];
        [be endEncoding];
        [rd retain];
        const float evk = pc[39];
        [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
            (void)done;
            const float* m = rd.contents;
            rlog("wdlog: %llu e0 %g %g %g %g %g %g %g e1 %g %g %g %g %g %g %g; evk %g", (unsigned long long)present, m[0], m[1], m[2], m[3], m[4], m[5], m[6],
                 m[8], m[9], m[10], m[11], m[12], m[13], m[14], evk);
            [rd release];
        }];
    }
    if (dump) dump_attachment(cb, target, 0, 0, g_tr.frame, pass, "fed");
    if (++g_fbg.feeds % 600 == 1)
        rlog("feed: %llu feeds, %llu refused, %llu without a WoW frame", (unsigned long long)g_fbg.feeds, (unsigned long long)g_fbg.refused, (unsigned long long)g_fbg.nowow);
}

// ---------------------------------------------------------------- the bloom and post words (wdbloom, wdpost, wdpostcas)
// The layer's passes after the feed, by its own shaders, each where the layer runs it (wowbg3_fxbg.inc.c):
//   fb_bmask   after BG3's composite: which pixels are pure WoW (wowbg3_blmask.frag: nob, late)
//   late_pass  the composite's image copied before and after BG3's effects passes on it (cmp0, cmp1)
//   fb_post    after BG3's TAA, on its output: TAA's own input at the pure pixels (wowbg3_post.frag)
//   post_cas   after BG3's display transform: WoW's own colour at the pure pixels (wowbg3_postcas.comp). The layer
//              runs it after BG3's CAS; Mac BG3 has no CAS pass, so CAS's input and output are one picture here.
static struct {
    id<MTLDevice> dev;
    id<MTLRenderPipelineState> mask_pipe, post_pipe, copy16, copy10;
    id<MTLComputePipelineState> cas_pipe, ovl_pipe;
    id<MTLRenderPipelineState> cut_pipe;
    uint64_t ovls, ovl_refused, cuts, cut_refused;
    MTLPixelFormat post_fmt;
    int failed;
    uint64_t masks, mask_refused, posts, post_refused, cas, cas_refused, lates;
} g_blm;
static id<MTLRenderPipelineState> blm_pipe(id<MTLDevice> dev, id<MTLLibrary> vl, NSString* vs, id<MTLLibrary> fl, NSString* fs, MTLPixelFormat fmt, MTLColorWriteMask mask, NSString* label) {
    if (!vl || !fl) return nil;
    NSError* err = nil;
    MTLRenderPipelineDescriptor* pd = [[[MTLRenderPipelineDescriptor alloc] init] autorelease];
    pd.label = label;
    pd.vertexFunction = [[vl newFunctionWithName:vs] autorelease];
    pd.fragmentFunction = [[fl newFunctionWithName:fs] autorelease];
    pd.colorAttachments[0].pixelFormat = fmt;
    pd.colorAttachments[0].writeMask = mask;
    id<MTLRenderPipelineState> ps = CALL(newRPS, id (*)(id, SEL, id, NSError**))(dev, @selector(newRenderPipelineStateWithDescriptor:error:), pd, &err);
    if (!ps) rlog("%s: pipeline not made: %s", label.UTF8String, err.localizedDescription.UTF8String);
    return ps;
}
static int blm_make(id<MTLDevice> dev) {
    if (g_blm.failed) return 0;
    if (g_blm.dev == dev && g_blm.mask_pipe) return 1;
    @autoreleasepool {
        id<MTLLibrary> vl = MSL_LIBRARY(dev, wowbg3_surf_alb_vert), cl = MSL_LIBRARY(dev, wowbg3_copy);
        const MTLColorWriteMask rgb = MTLColorWriteMaskRed | MTLColorWriteMaskGreen | MTLColorWriteMaskBlue;
        g_blm.mask_pipe = blm_pipe(dev, vl, @"wowbg3_surf_alb_vert", MSL_LIBRARY(dev, wowbg3_blmask_frag), @"wowbg3_blmask_frag", MTLPixelFormatR8Unorm, MTLColorWriteMaskNone, @"wowbg3 wdbloom mask");
        g_blm.post_pipe = blm_pipe(dev, vl, @"wowbg3_surf_alb_vert", MSL_LIBRARY(dev, wowbg3_post_frag), @"wowbg3_post_frag", MTLPixelFormatRG11B10Float, rgb, @"wowbg3 wdpost");
        g_blm.cut_pipe = blm_pipe(dev, vl, @"wowbg3_surf_alb_vert", MSL_LIBRARY(dev, wowbg3_blcut_frag), @"wowbg3_blcut_frag", MTLPixelFormatRG11B10Float, rgb, @"wowbg3 wdbloom cut");
        g_blm.copy16 = blm_pipe(dev, cl, @"wb_copy_vs", cl, @"wb_copy_fs", MTLPixelFormatRGBA16Float, MTLColorWriteMaskAll, @"wowbg3 copy to RGBA16F");
        g_blm.copy10 = blm_pipe(dev, cl, @"wb_copy_vs", cl, @"wb_copy_fs", MTLPixelFormatRGB10A2Unorm, MTLColorWriteMaskAll, @"wowbg3 copy to RGB10A2");
        NSError* err = nil;
        id<MTLLibrary> pl = MSL_LIBRARY(dev, wowbg3_postcas_comp);
        id<MTLFunction> fn = pl ? [[pl newFunctionWithName:@"wowbg3_postcas_comp"] autorelease] : nil;
        g_blm.cas_pipe = fn ? CALL(newCPSf, id (*)(id, SEL, id, NSError**))(dev, @selector(newComputePipelineStateWithFunction:error:), fn, &err) : nil;
        if (!g_blm.cas_pipe) rlog("wdpostcas: pipeline not made: %s", err ? err.localizedDescription.UTF8String : "no function");
        id<MTLLibrary> ol = MSL_LIBRARY(dev, wowbg3_ovl_comp);
        id<MTLFunction> ofn = ol ? [[ol newFunctionWithName:@"wowbg3_ovl_comp"] autorelease] : nil;
        err = nil;
        g_blm.ovl_pipe = ofn ? CALL(newCPSf, id (*)(id, SEL, id, NSError**))(dev, @selector(newComputePipelineStateWithFunction:error:), ofn, &err) : nil;
        if (!g_blm.ovl_pipe) rlog("wdpost: the overlay pipeline was not made (BG3's overlays after its TAA stay off WoW's pixels): %s", err ? err.localizedDescription.UTF8String : "no function");
        g_blm.dev = dev;
        if (!g_blm.mask_pipe || !g_blm.post_pipe || !g_blm.copy16 || !g_blm.copy10 || !g_blm.cas_pipe) { g_blm.failed = 1; return 0; }
        rlog("wdbloom, wdpost, wdpostcas: ready");
    }
    return 1;
}
static uint64_t frame_now(void) { return atomic_load_explicit(&g_presents, memory_order_relaxed) + 1; }
// A pass of ours over the whole of `target` (load and store), with `ps`.
static id<MTLRenderCommandEncoder> own_pass(id cb, id<MTLTexture> target, int load, id<MTLRenderPipelineState> ps, NSString* label) {
    MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = target;
    rp.colorAttachments[0].loadAction = load ? MTLLoadActionLoad : MTLLoadActionDontCare;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e = CALL(rce, id (*)(id, SEL, id))(cb, @selector(renderCommandEncoderWithDescriptor:), rp);
    e.label = label;
    [e setRenderPipelineState:ps];
    [e setCullMode:MTLCullModeNone];
    return e;
}
// After BG3's composite: which pixels are pure WoW (nob).
static void mask_after_composite(id cb, id<MTLTexture> target, uint64_t pass, int dump) {
    if (g_fr.frame != frame_now() || !layer_sized(target)) return;
    g_fr.cmp = target;  // BG3's effects passes draw into it next (late_pass_begin)
    if (!(g_cc.wdbloom || g_cc.wdpost) || g_fr.fed != 2 || g_fr.masked) return;  // patch46: wdpost reads the mask too
    if (!g_fr.fwd || (!g_cc.fxcal && (!g_fr.galb || !g_fr.gsurf)) || !blm_make([cb device]) || !fb_make([cb device])) { g_blm.mask_refused++; return; }
    id<MTLRenderCommandEncoder> e = own_pass(cb, g_ft.scratch, 0, g_blm.mask_pipe, @"wowbg3 wdbloom mask");
    const uint32_t pc[4] = {g_cc.fxcal ? 1u : 0u, 0, 0, 0};
    [e setFragmentBytes:pc length:sizeof pc atIndex:30];
    [e setFragmentTexture:g_ft.mask atIndex:0];
    [e setFragmentTexture:g_ft.wfed atIndex:1];
    [e setFragmentTexture:g_ft.nob atIndex:2];
    [e setFragmentTexture:g_fr.fwd atIndex:3];   // BG3's forward buffer, as the composite read it
    [e setFragmentTexture:g_fr.galb ? g_fr.galb : g_fr.fwd atIndex:4];
    [e setFragmentTexture:g_fr.gsurf ? g_fr.gsurf : g_fr.fwd atIndex:5];
    [e setFragmentTexture:g_ft.late atIndex:6];  // BG3's early addition a pixel, for wdpost
    for (NSUInteger i = 3; i <= 5; i++) [e setFragmentSamplerState:g_fbg.smp atIndex:i];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
    g_fr.masked = 1;
    if (dump) { dump_attachment(cb, g_ft.nob, 0, 0, g_tr.frame, pass, "nob"); dump_attachment(cb, target, 0, 0, g_tr.frame, pass, "cmp"); }
    if (g_blm.masks++ % 600 == 0) rlog("wdbloom: %llu masks, %llu refused", (unsigned long long)g_blm.masks, (unsigned long long)g_blm.mask_refused);
}
// BG3's effects pass: it loads the composite's image with the depth and draws what comes after the composite. The image
// is copied before the first such pass of a frame and after each, on the pass's own command buffer. 1: such a pass.
static int late_pass_begin(id cb, MTLRenderPassDescriptor* d) {
    if (g_fr.frame != frame_now() || !g_fr.cmp || !g_fr.masked || !g_cc.wdpost) return 0;
    MTLRenderPassColorAttachmentDescriptor* c0 = d.colorAttachments[0];
    if (c0.texture != g_fr.cmp || c0.loadAction != MTLLoadActionLoad || !d.depthAttachment.texture || d.colorAttachments[1].texture) return 0;
    if (!g_fr.cmp0) {
        id<MTLBlitCommandEncoder> be = CALL(bce, id (*)(id, SEL))(cb, @selector(blitCommandEncoder));
        [be copyFromTexture:g_fr.cmp toTexture:g_ft.cmp0];
        [be endEncoding];
        g_fr.cmp0 = 1;
    }
    return 1;
}
static void late_pass_end(id cb, id<MTLTexture> target) {
    if (g_fr.frame != frame_now() || target != g_fr.cmp || !g_fr.cmp0) return;
    id<MTLBlitCommandEncoder> be = CALL(bce, id (*)(id, SEL))(cb, @selector(blitCommandEncoder));
    [be copyFromTexture:g_fr.cmp toTexture:g_ft.cmp1];
    [be endEncoding];
    g_fr.cmp1 = 1;
    g_blm.lates++;
}
// wdpost: WoW's bare pixels after BG3's TAA (patch 31). out: TAA's target; in: its input.
static void post_after_taa(id cb, id<MTLTexture> out, id<MTLTexture> in, uint64_t pass, int dump) {
    if (!g_cc.wdpost || g_fr.frame != frame_now() || !layer_sized(out)) return;
    if (!g_fr.masked || !in || out.pixelFormat != MTLPixelFormatRG11B10Float || !blm_make([cb device])) {
        if (g_blm.post_refused++ % 600 == 0) rlog("wdpost: refused %llu (mask %d input %d)", (unsigned long long)g_blm.post_refused, g_fr.masked, in != nil);
        return;
    }
    // Bindings 3 and 4: BG3's composite before and after its effects pass, when both are this frame's.
    const int cmp_ok = g_fr.cmp0 && g_fr.cmp1;
    id<MTLRenderCommandEncoder> e = own_pass(cb, out, 1, g_blm.post_pipe, @"wowbg3 wdpost");
    const uint32_t dbg = (g_cc.wdpostdbg ? 1u : 0u) | (g_cc.wdtable || !g_fr.fwd ? 2u : 0u) | (cmp_ok ? 4u : 0u);
    [e setFragmentBytes:&dbg length:4 atIndex:30];
    [e setFragmentTexture:g_ft.nob atIndex:0];
    [e setFragmentTexture:g_ft.cmp0 atIndex:3];
    [e setFragmentTexture:g_ft.cmp1 atIndex:4];
    [e setFragmentTexture:in atIndex:5];
    [e setFragmentTexture:g_ft.late atIndex:6];
    for (NSUInteger i = 3; i <= 5; i++) [e setFragmentSamplerState:g_fbg.smp atIndex:i];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
    if (dump) { dump_attachment(cb, out, 0, 0, g_tr.frame, pass, "post"); dump_attachment(cb, g_ft.nob, 0, 0, g_tr.frame, pass, "nob2"); }
    { static uint64_t said; if (said++ % 1800 == 0) rlog("wdpost: BG3's effects passes on the composite's image this frame: %s (%llu such passes so far)", cmp_ok ? "copied before and after" : "none", (unsigned long long)g_blm.lates); }
    if (g_blm.posts++ % 600 == 0) rlog("wdpost: %llu passes, %llu refused (on wdbloom's mask)", (unsigned long long)g_blm.posts, (unsigned long long)g_blm.post_refused);
}
// wdbloom's cut (the layer's fb_bcut): after BG3's bloom prefilter, its output (smaller than the frame) is 0 where any of
// its source pixels is pure WoW (wowbg3_blcut.frag), so WoW's own picture, already lit and bloomed by WoW, is not
// bloomed again by BG3.
static void bcut_after_prefilter(id cb, id<MTLTexture> target) {
    if (!g_cc.wdbloom || g_fr.frame != frame_now() || !g_fr.masked || !blm_make([cb device]) || !g_blm.cut_pipe || !g_ft.nob) return;
    if (target.pixelFormat != MTLPixelFormatRG11B10Float || !target.width || !target.height) { g_blm.cut_refused++; return; }
    uint32_t pc[4] = {(uint32_t)(g_ft.w / target.width), (uint32_t)(g_ft.h / target.height), (uint32_t)g_ft.w, (uint32_t)g_ft.h};
    if (pc[0] < 1) pc[0] = 1;
    if (pc[1] < 1) pc[1] = 1;
    id<MTLRenderCommandEncoder> e = own_pass(cb, target, 1, g_blm.cut_pipe, @"wowbg3 wdbloom cut");
    [e setFragmentBytes:pc length:sizeof pc atIndex:30];
    [e setFragmentTexture:g_ft.nob atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
    if (g_blm.cuts++ % 1800 == 0) rlog("wdbloom: %llu cuts of BG3's bloom prefilter, %llu refused", (unsigned long long)g_blm.cuts, (unsigned long long)g_blm.cut_refused);
}
// wdpost, the overlay passes (the layer's fb_ovl): after one of them, what it changed at a pure pixel joins what BG3's
// effects pass drew there (late: BG3's share of the pixel a channel), so wdpostcas shows it over WoW's own colour.
static void ovl_after_pass(id cb, id<MTLTexture> before, id<MTLTexture> after) {
    if (!g_cc.wdpost || !g_cc.wdpostcas || g_fr.frame != frame_now() || !g_fr.masked || !blm_make([cb device]) || !g_blm.ovl_pipe) return;
    if (!layer_sized(after) || after.pixelFormat != MTLPixelFormatRG11B10Float || !g_ft.late || !g_ft.nob) { g_blm.ovl_refused++; return; }
    id<MTLComputeCommandEncoder> ce = CALL(cce, id (*)(id, SEL))(cb, @selector(computeCommandEncoder));
    ce.label = @"wowbg3 wdpost overlay";
    [ce setComputePipelineState:g_blm.ovl_pipe];
    [ce setTexture:g_ft.nob atIndex:0];
    [ce setTexture:before atIndex:1];
    [ce setTexture:after atIndex:2];
    [ce setTexture:g_ft.late atIndex:3];
    [ce setSamplerState:g_fbg.smp atIndex:1];
    [ce setSamplerState:g_fbg.smp atIndex:2];
    const uint32_t W = (uint32_t)after.width, H = (uint32_t)after.height;
    [ce dispatchThreadgroups:MTLSizeMake((W + 7) / 8, (H + 7) / 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    [ce endEncoding];
    if (g_blm.ovls++ % 1800 == 0) rlog("wdpost: %llu overlay passes of BG3's followed, %llu refused", (unsigned long long)g_blm.ovls, (unsigned long long)g_blm.ovl_refused);
}
// wdpostcas (patch 32): after BG3's display transform, WoW's own colour at wdpost's pixels. target: the displayed picture.
static void postcas_after_display(id cb, id<MTLTexture> target, uint64_t pass, int dump) {
    if (!g_cc.wdpostcas || !g_cc.wdpost || g_cc.wdpostdbg || g_fr.frame != frame_now() || !layer_sized(target)) return;
    if (!g_fr.masked || target.pixelFormat != MTLPixelFormatRGB10A2Unorm || !blm_make([cb device])) {
        if (g_blm.cas_refused++ % 600 == 0) rlog("wdpostcas: refused %llu (mask %d, picture %s)", (unsigned long long)g_blm.cas_refused, g_fr.masked, fmt_of(target.pixelFormat)->name);
        return;
    }
    // The picture as it stands (the shader's cin), and a read-write copy of it (cout): see wowbg3_copy.metal.
    id<MTLBlitCommandEncoder> be = CALL(bce, id (*)(id, SEL))(cb, @selector(blitCommandEncoder));
    [be copyFromTexture:target toTexture:g_ft.cin];
    [be endEncoding];
    id<MTLRenderCommandEncoder> e = own_pass(cb, g_ft.cout, 0, g_blm.copy16, @"wowbg3 wdpostcas in");
    [e setFragmentTexture:g_ft.cin atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
    id<MTLComputeCommandEncoder> ce = CALL(cce, id (*)(id, SEL))(cb, @selector(computeCommandEncoder));
    ce.label = @"wowbg3 wdpostcas";
    [ce setComputePipelineState:g_blm.cas_pipe];
    const uint32_t dbg = g_cc.wdpcdbg ? 1u : 0u;
    [ce setBytes:&dbg length:4 atIndex:30];
    [ce setTexture:g_ft.nob atIndex:0];
    [ce setTexture:g_ft.wdsp atIndex:1];   // WoW's own colour per pixel
    [ce setTexture:g_ft.late atIndex:3];   // what BG3 drew over a pure pixel
    [ce setTexture:g_ft.cin atIndex:5];
    [ce setTexture:g_ft.cout atIndex:6];
    [ce setSamplerState:g_fbg.smp atIndex:1];
    [ce setSamplerState:g_fbg.smp atIndex:3];
    [ce setSamplerState:g_fbg.smp atIndex:5];
    const uint32_t W = (uint32_t)target.width, H = (uint32_t)target.height;
    [ce dispatchThreadgroups:MTLSizeMake((W + 7) / 8, (H + 7) / 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    [ce endEncoding];
    e = own_pass(cb, target, 0, g_blm.copy10, @"wowbg3 wdpostcas out");
    [e setFragmentTexture:g_ft.cout atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
    if (dump) dump_attachment(cb, target, 0, 0, g_tr.frame, pass, "pcas");
    if (g_blm.cas++ % 600 == 0) rlog("wdpostcas: %llu runs, %llu refused", (unsigned long long)g_blm.cas, (unsigned long long)g_blm.cas_refused);
}

typedef struct {
    uint32_t W, H, ww, wh, cbpr, dbpr, code, flags;
    float P22, P32, P23, P33, wnear, wzoff, far, wgamma;
} GcPush;
#define CSKIP(n) { g_cc.skipped++; g_cc.why[n]++; return; }
// At the commit of the command buffer that presents `target` (nothing of BG3's is open on it).
static void compose_frame(id cb, id<MTLTexture> target, uint64_t frame) {
    compose_config();
    if (!g_cc.on || g_cc.raw) return;
    if (!g_co.told_words && (g_cc.surf || g_cc.fx || g_cc.wdbloom || g_cc.wdbare || !g_cc.noshade)) {
        g_co.told_words = 1;
        rlog("compose: wdepth with the ground mark, wdfeed, wdpost and wdpostcas are on Metal; surf, the effects words, wdbare, the bloom's cut (wdbloom) and the shade discs have no Metal twin yet");
    }
    screen_check();
    if (g_co.screen && !g_co.screen_dialog) return;  // BG3's own picture
    if (target.pixelFormat != MTLPixelFormatBGRA8Unorm && target.pixelFormat != MTLPixelFormatBGRA8Unorm_sRGB) CSKIP(0)
    const uint32_t W = (uint32_t)target.width, H = (uint32_t)target.height;
    pthread_mutex_lock(&g_role.m);
    id<MTLTexture> depth = [g_role.depth retain], ui = g_cc.ui ? [g_role.ui retain] : nil;
    pthread_mutex_unlock(&g_role.m);
    [depth autorelease];
    [ui autorelease];
    if (!depth || depth.width != W || depth.height != H || depth.sampleCount > 1) CSKIP(1)
    if (ui && (ui.width != W || ui.height != H)) ui = nil;
    uint8_t cam[96];
    if (!read_framed(bg3cam_path(), cam, sizeof cam, 4, 64)) CSKIP(2)
    id<MTLDevice> dev = [cb device];
    if (!compose_init(dev, W, H)) return;
    if (!g_wr.started) {
        g_wr.dev = [dev retain];
        g_wr.started = pthread_create(&g_wr.th, NULL, wr_main, NULL) == 0 ? 1 : -1;
        if (g_wr.started < 0) { g_co.failed = 1; rlog("compose: no reader thread"); return; }
    }
    // With WoW's picture fed into BG3's scene the presented picture is BG3's own, as it is (the layer's fxbgpass).
    if (g_fr.frame == frame && g_fr.fed) { g_cc.frames++; return; }
    // The WoW frame the frame's injection drew from, else the newest; BG3's own depth of the frame likewise.
    const int injected = g_fr.frame == frame && g_fr.slot >= 0 && g_fr.pre_depth;
    pthread_mutex_lock(&g_wr.m);
    const int j = injected ? g_fr.slot : g_wr.latest;
    WowMeta w = {0};
    id<MTLBuffer> wb = nil;
    if (j >= 0) { w = injected ? g_fr.w : g_wr.meta[j]; wb = g_wr.buf[j]; g_wr.users[j]++; }
    pthread_mutex_unlock(&g_wr.m);
    if (!wb) CSKIP(3)
    // A trip to camp: BG3's own picture, and of WoW's frame only its interface (WBF1 flag 2). A frame with the
    // world, from before benilla heard, is not shown; nor is a frame without the world at any other time.
    const int ui_only = g_cc.camp != 0;
    if (ui_only ? !(w.wflags & 2u) : (w.wflags & 2u) != 0) {
        pthread_mutex_lock(&g_wr.m); g_wr.users[j]--; pthread_mutex_unlock(&g_wr.m);
        return;
    }
    GcPush pc = {W, H, w.ww, w.wh, w.cbpr, w.dbpr, w.code, 0, 0, 0, 0, 0, w.wnear, w.wzoff, g_cc.far, g_cc.wgamma};
    memcpy(&pc.P22, cam + 80, 4); memcpy(&pc.P32, cam + 84, 4); memcpy(&pc.P23, cam + 88, 4); memcpy(&pc.P33, cam + 92, 4);
    if (!(pc.wzoff > -100.0f && pc.wzoff < 100.0f)) pc.wzoff = 0;
    if (ui) pc.flags |= 1u | (ui.pixelFormat == MTLPixelFormatRGBA8Unorm ? 2u : 0u);
    if (g_cc.light) pc.flags |= 4u;
    if (w.ww != W || w.wh != H) pc.flags |= 32u;
    if (w.code == 2 && !g_cc.wowraw) pc.flags |= 64u;  // WoW's bytes decoded once
    if (ui_only) pc.flags |= 128u;

    // The shader's counters: a buffer no frame in flight uses (the last one, unread, when all are taken).
    int ck = CO_CNT - 1, counted = 0;
    for (int i = 0; i < CO_CNT - 1 && !counted; i++) {
        int idle = 0;
        if (atomic_compare_exchange_strong(&g_co.cnt_busy[i], &idle, 1)) { ck = i; counted = 1; }
    }
    if (counted) memset(g_co.cnt[ck].contents, 0, 16);
    // Encoders BG3's hooks know nothing of (no record): their calls pass straight through them.
    const MTLSize size = MTLSizeMake(W, H, 1);
    const MTLOrigin zero = MTLOriginMake(0, 0, 0);
    id<MTLBlitCommandEncoder> be = CALL(bce, id (*)(id, SEL))(cb, @selector(blitCommandEncoder));
    [be copyFromTexture:target sourceSlice:0 sourceLevel:0 sourceOrigin:zero sourceSize:size toBuffer:g_co.out destinationOffset:0
        destinationBytesPerRow:W * 4 destinationBytesPerImage:(NSUInteger)W * H * 4];
    if (!injected)  // else g_co.dep holds the depth BG3 drew itself, copied before WoW's went in
        [be copyFromTexture:depth sourceSlice:0 sourceLevel:0 sourceOrigin:zero sourceSize:size toBuffer:g_co.dep destinationOffset:0
            destinationBytesPerRow:W * 4 destinationBytesPerImage:(NSUInteger)W * H * 4
            options:depth.pixelFormat == MTLPixelFormatDepth32Float_Stencil8 ? MTLBlitOptionDepthFromDepthStencil : MTLBlitOptionNone];
    if (ui)
        [be copyFromTexture:ui sourceSlice:0 sourceLevel:0 sourceOrigin:zero sourceSize:size toBuffer:g_co.ui destinationOffset:0
            destinationBytesPerRow:W * 4 destinationBytesPerImage:(NSUInteger)W * H * 4];
    [be endEncoding];
    id<MTLComputeCommandEncoder> ce = CALL(cce, id (*)(id, SEL))(cb, @selector(computeCommandEncoder));
    ce.label = @"wowbg3 compose";
    [ce setComputePipelineState:g_co.pipe];
    [ce setBuffer:g_co.out offset:0 atIndex:0];
    [ce setBuffer:g_co.dep offset:0 atIndex:1];
    [ce setBuffer:ui ? g_co.ui : g_co.out offset:0 atIndex:2];
    [ce setBuffer:wb offset:0 atIndex:3];
    [ce setBuffer:g_co.cnt[ck] offset:0 atIndex:4];
    [ce setBuffer:g_co.cam offset:0 atIndex:9];
    [ce setBytes:&pc length:sizeof pc atIndex:30];  // the push constants (tools/gen_msl.py PUSH_BUFFER)
    [ce setTexture:g_co.none_f atIndex:5];
    [ce setTexture:g_co.none_f atIndex:6];
    [ce setTexture:g_co.none_f atIndex:7];
    [ce setTexture:g_co.none_u atIndex:8];
    [ce dispatchThreadgroups:MTLSizeMake((W + 7) / 8, (H + 7) / 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    [ce endEncoding];
    be = CALL(bce, id (*)(id, SEL))(cb, @selector(blitCommandEncoder));
    [be copyFromBuffer:g_co.out sourceOffset:0 sourceBytesPerRow:W * 4 sourceBytesPerImage:(NSUInteger)W * H * 4 sourceSize:size
             toTexture:target destinationSlice:0 destinationLevel:0 destinationOrigin:zero];
    [be endEncoding];
    [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
        (void)done;
        pthread_mutex_lock(&g_wr.m);
        g_wr.users[j]--;
        pthread_mutex_unlock(&g_wr.m);
        if (counted) {
            uint32_t n;
            memcpy(&n, g_co.cnt[ck].contents, 4);
            atomic_fetch_add(&g_co.wow_px, n);
            atomic_fetch_add(&g_co.px, (uint64_t)W * H);
            atomic_store(&g_co.cnt_busy[ck], 0);
        }
    }];
    if (++g_cc.frames % 300 == 1) {
        pthread_mutex_lock(&g_wr.m);
        const uint64_t fr = g_wr.frames, ns = g_wr.ns, torn = g_wr.torn;
        const uint64_t wpx = atomic_exchange(&g_co.wow_px, 0), px = atomic_exchange(&g_co.px, 0);
        g_wr.frames = g_wr.ns = g_wr.torn = 0;
        pthread_mutex_unlock(&g_wr.m);
        rlog("compose: %llu frames (Metal), %llu skipped (target %llu, depth %llu, camera %llu, no WoW frame %llu), ui %s, wow %.1f%% of pixels, WoW frame %ux%u%s seq %u for camera %u; reader: %llu WoW frames, %.2f ms each, %llu torn",
             (unsigned long long)g_cc.frames, (unsigned long long)g_cc.skipped, (unsigned long long)g_cc.why[0], (unsigned long long)g_cc.why[1],
             (unsigned long long)g_cc.why[2], (unsigned long long)g_cc.why[3], ui ? "yes" : "no", px ? 100.0 * wpx / px : 0.0, w.ww, w.wh,
             (pc.flags & 32u) ? " scaled" : "", w.seq, w.cam, (unsigned long long)fr, fr ? ns / 1e6 / fr : 0.0, (unsigned long long)torn);
    }
}

// ---------------------------------------------------------------- start
static int hooks_install(void) {
    @autoreleasepool {
        g_dev = MTLCreateSystemDefaultDevice();
        if (!g_dev) { rlog("no Metal device"); return 0; }
        id<MTLCommandQueue> q = [g_dev newCommandQueue];
        id<MTLCommandBuffer> cb = [q commandBuffer];
        MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:4 height:4 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget;
        td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> tex = [g_dev newTextureWithDescriptor:td];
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
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        Class cBlit = object_getClass(be);
        [be endEncoding];
        Class cDev = object_getClass(g_dev), cCb = object_getClass(cb);
        [cb commit];
        [tex release];
        [q release];
        rlog("Metal classes: device %s, command buffer %s, encoders %s / %s / %s", class_getName(cDev), class_getName(cCb), class_getName(cRender),
             class_getName(cCompute), class_getName(cBlit));

        o_newRPS = swap(cDev, "newRenderPipelineStateWithDescriptor:error:", (IMP)h_newRPS);
        o_newRPSr = swap(cDev, "newRenderPipelineStateWithDescriptor:options:reflection:error:", (IMP)h_newRPSr);
        o_newRPSa = swap(cDev, "newRenderPipelineStateWithDescriptor:completionHandler:", (IMP)h_newRPSa);
        o_newRPSoa = swap(cDev, "newRenderPipelineStateWithDescriptor:options:completionHandler:", (IMP)h_newRPSoa);
        o_newCPSf = swap(cDev, "newComputePipelineStateWithFunction:error:", (IMP)h_newCPSf);
        o_newCPSfr = swap(cDev, "newComputePipelineStateWithFunction:options:reflection:error:", (IMP)h_newCPSfr);
        o_newCPSd = swap(cDev, "newComputePipelineStateWithDescriptor:options:reflection:error:", (IMP)h_newCPSd);
        o_newCPSfa = swap(cDev, "newComputePipelineStateWithFunction:completionHandler:", (IMP)h_newCPSfa);
        o_newCPSfoa = swap(cDev, "newComputePipelineStateWithFunction:options:completionHandler:", (IMP)h_newCPSfoa);
        o_newCPSda = swap(cDev, "newComputePipelineStateWithDescriptor:options:completionHandler:", (IMP)h_newCPSda);

        // The blit encoder's originals first: this plugin's own copies call them.
        o_bEnd = method_getImplementation(class_getInstanceMethod(cBlit, @selector(endEncoding)));
        o_bCopyTB = method_getImplementation(class_getInstanceMethod(cBlit, @selector(copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toBuffer:destinationOffset:destinationBytesPerRow:destinationBytesPerImage:options:)));
        o_bCopyTT = swap(cBlit, "copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toTexture:destinationSlice:destinationLevel:destinationOrigin:", (IMP)h_bCopyTT);
        o_bCopyTT2 = swap(cBlit, "copyFromTexture:toTexture:", (IMP)h_bCopyTT2);
        o_bCopyTT3 = swap(cBlit, "copyFromTexture:sourceSlice:sourceLevel:toTexture:destinationSlice:destinationLevel:sliceCount:levelCount:", (IMP)h_bCopyTT3);
        o_bMips = swap(cBlit, "generateMipmapsForTexture:", (IMP)h_bMips);

        o_rPipe = swap(cRender, "setRenderPipelineState:", (IMP)h_rPipe);
        o_rBuf[0] = swap(cRender, "setVertexBuffer:offset:atIndex:", (IMP)h_rVBuf);
        o_rBuf[1] = swap(cRender, "setFragmentBuffer:offset:atIndex:", (IMP)h_rFBuf);
        o_rBufs[0] = swap(cRender, "setVertexBuffers:offsets:withRange:", (IMP)h_rVBufs);
        o_rBufs[1] = swap(cRender, "setFragmentBuffers:offsets:withRange:", (IMP)h_rFBufs);
        o_rBufOff[0] = swap(cRender, "setVertexBufferOffset:atIndex:", (IMP)h_rVBufOff);
        o_rBufOff[1] = swap(cRender, "setFragmentBufferOffset:atIndex:", (IMP)h_rFBufOff);
        o_rBytes[0] = swap(cRender, "setVertexBytes:length:atIndex:", (IMP)h_rVBytes);
        o_rBytes[1] = swap(cRender, "setFragmentBytes:length:atIndex:", (IMP)h_rFBytes);
        o_rFTex = swap(cRender, "setFragmentTexture:atIndex:", (IMP)h_rFTex);
        o_rFTexs = swap(cRender, "setFragmentTextures:withRange:", (IMP)h_rFTexs);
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
        o_cEnd = swap(cCompute, "endEncoding", (IMP)h_cEnd);
        o_cBuf = swap(cCompute, "setBuffer:offset:atIndex:", (IMP)h_cBuf);
        o_cBufs = swap(cCompute, "setBuffers:offsets:withRange:", (IMP)h_cBufs);
        o_cBufOff = swap(cCompute, "setBufferOffset:atIndex:", (IMP)h_cBufOff);
        o_cTex = swap(cCompute, "setTexture:atIndex:", (IMP)h_cTex);
        o_cTexs = swap(cCompute, "setTextures:withRange:", (IMP)h_cTexs);
        o_cDisp = swap(cCompute, "dispatchThreadgroups:threadsPerThreadgroup:", (IMP)h_cDisp);
        o_cDispT = swap(cCompute, "dispatchThreads:threadsPerThreadgroup:", (IMP)h_cDispT);
        o_cDispI = swap(cCompute, "dispatchThreadgroupsWithIndirectBuffer:indirectBufferOffset:threadsPerThreadgroup:", (IMP)h_cDispI);

        o_rce = swap(cCb, "renderCommandEncoderWithDescriptor:", (IMP)h_rce);
        o_prce = swap(cCb, "parallelRenderCommandEncoderWithDescriptor:", (IMP)h_prce);
        o_cce = swap(cCb, "computeCommandEncoder", (IMP)h_cce);
        o_cced = swap(cCb, "computeCommandEncoderWithDescriptor:", (IMP)h_cced);
        o_ccet = swap(cCb, "computeCommandEncoderWithDispatchType:", (IMP)h_ccet);
        o_bce = swap(cCb, "blitCommandEncoder", (IMP)h_bce);
        o_bced = swap(cCb, "blitCommandEncoderWithDescriptor:", (IMP)h_bced);
        o_present = swap(cCb, "presentDrawable:", (IMP)h_present);
        o_presentAt = swap(cCb, "presentDrawable:atTime:", (IMP)h_presentAt);
        o_presentAfter = swap(cCb, "presentDrawable:afterMinimumDuration:", (IMP)h_presentAfter);
        o_commit = swap(cCb, "commit", (IMP)h_commit);

        o_nextDrawable = swap([CAMetalLayer class], "nextDrawable", (IMP)h_nextDrawable);
        return o_rce && o_rEnd && o_present && o_commit && o_bce && o_bCopyTB && o_nextDrawable;
    }
}

BG3LE_PLUGIN_EXPORT int bg3le_plugin_init(const bg3le_host* host, bg3le_plugin* self) {
    H = host;
    S = self;
    g_born = time(NULL);
    host->describe(self, "wowbg3-render", RENDER_VERSION);
    if (!hooks_install()) { rlog("the Metal hooks are not in: this plugin stays out"); return 1; }
    rlog("wowbg3-render %s (Metal): hooks in, requests in %s/request", RENDER_VERSION, out_dir());
    return 0;
}
