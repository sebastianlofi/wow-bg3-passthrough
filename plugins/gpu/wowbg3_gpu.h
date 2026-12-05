// wowbg3_gpu.h: the render plugin's GPU layer (a thin RHI). Every compose feature (wdepth, wdfeed, wowfog,
// wdpost, ...) is written once against this table; one backend per GPU API fills it in at load:
//   Vulkan  (wowbg3_gpu_vk.c)   Linux, and Windows when BG3 runs in Vulkan mode
//   Metal   (wowbg3_gpu_mtl.m)  macOS
//   DX11    (wowbg3_gpu_dx11.c) placeholder: every entry logs "not implemented" and compose stays off
//
// Two directions:
//   1. Shared code -> backend: the primitives below (resources, pipelines from shared shaders, passes,
//      binds, draws, copies, barriers, submits). Handles are opaque 64-bit values; 0 is "none".
//   2. Backend -> shared code: hook events (wb_host_events) describing BG3's own work in API-neutral terms,
//      so shared code can tell BG3's passes apart (G-buffer, lighting, composite, post, UI) and decide
//      where each feature goes.
//
// Windows: a Windows host fills the same table: Vulkan through the same backend (layer loaded by the registry
// instead of env), DX11 through the placeholder. Nothing in shared code may include an API header.
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef uint64_t wb_buf, wb_img, wb_view, wb_sampler, wb_layout, wb_pipe, wb_set, wb_target, wb_cmd, wb_fence, wb_query;

// Formats the features use (BG3's own targets are reported in these terms; others come through as WB_FMT_OTHER
// with the API value in wb_attach.api_format, enough to match a pass by signature).
typedef enum {
    WB_FMT_NONE, WB_FMT_RGBA8, WB_FMT_BGRA8, WB_FMT_RGBA8_SRGB, WB_FMT_BGRA8_SRGB, WB_FMT_RGB10A2, WB_FMT_RG11B10F,
    WB_FMT_RGBA16F, WB_FMT_RGBA32F, WB_FMT_R32F, WB_FMT_RG16F, WB_FMT_R8, WB_FMT_RG8, WB_FMT_R32U,
    WB_FMT_D32F, WB_FMT_D32F_S8, WB_FMT_D24_S8, WB_FMT_D16, WB_FMT_RGB32F /* vertex attributes */, WB_FMT_D24X8, WB_FMT_OTHER
} wb_format;

typedef enum { WB_STAGE_VERTEX = 1, WB_STAGE_FRAGMENT = 2, WB_STAGE_COMPUTE = 4 } wb_stage;
// WB_BIND_UNIFORM_DYN, WB_BIND_STORAGE_DYN: a uniform or storage buffer whose offset is given when the set is bound
// (bind_set_dyn), in binding order.
typedef enum { WB_BIND_UNIFORM, WB_BIND_STORAGE, WB_BIND_TEXTURE, WB_BIND_STORAGE_IMAGE, WB_BIND_SAMPLER, WB_BIND_TEXTURE_SAMPLER, WB_BIND_UNIFORM_DYN, WB_BIND_STORAGE_DYN } wb_bind_kind;
typedef enum { WB_LOAD_KEEP, WB_LOAD_CLEAR, WB_LOAD_DONTCARE } wb_load;
typedef enum { WB_STORE_KEEP, WB_STORE_DONTCARE } wb_store;
typedef enum { WB_CMP_NEVER, WB_CMP_LESS, WB_CMP_EQUAL, WB_CMP_LEQUAL, WB_CMP_GREATER, WB_CMP_NOTEQUAL, WB_CMP_GEQUAL, WB_CMP_ALWAYS } wb_cmp;
typedef enum { WB_TOPO_TRIANGLES, WB_TOPO_TRIANGLE_STRIP, WB_TOPO_LINES, WB_TOPO_POINTS } wb_topo;
typedef enum { WB_BF_ZERO, WB_BF_ONE, WB_BF_SRC_ALPHA, WB_BF_ONE_MINUS_SRC_ALPHA, WB_BF_DST_ALPHA, WB_BF_ONE_MINUS_DST_ALPHA,
               WB_BF_SRC_COLOR, WB_BF_DST_COLOR, WB_BF_CONSTANT_COLOR, WB_BF_ONE_MINUS_CONSTANT_COLOR } wb_bf;
typedef enum { WB_BOP_ADD, WB_BOP_SUBTRACT, WB_BOP_REV_SUBTRACT, WB_BOP_MIN, WB_BOP_MAX } wb_bop;
// Resource states for barriers. Metal tracks hazards itself and ignores most of these; Vulkan maps each to
// layout + stage + access. An image of ours made with WB_USE_STORAGE stays in Vulkan's general layout whatever its
// state (the layer reads, writes and copies those freely); only what waits for what changes.
typedef enum {
    WB_ST_UNDEFINED, WB_ST_COLOR_TARGET, WB_ST_DEPTH_TARGET, WB_ST_DEPTH_READ, WB_ST_SHADER_READ, WB_ST_SHADER_WRITE,
    WB_ST_COPY_SRC, WB_ST_COPY_DST, WB_ST_PRESENT, WB_ST_HOST_READ, WB_ST_HOST_WRITE, WB_ST_VERTEX_READ
} wb_state;

// A shader shared by every backend: the SPIR-V from the GLSL source (Vulkan), and the MSL generated from that SPIR-V
// (Metal, compiled at run time). Generated headers fill both; a backend uses its own half.
typedef struct { const uint32_t* spv; size_t spv_bytes; const char* msl; const char* entry; } wb_shader;

typedef struct { uint32_t binding; wb_bind_kind kind; uint32_t stages; uint32_t count; } wb_binding;
typedef struct { const wb_binding* b; uint32_t n; uint32_t push_bytes; uint32_t push_stages; } wb_layout_desc;

typedef struct { uint32_t location, binding, offset; wb_format fmt; } wb_vattr;
typedef struct { uint32_t binding, stride; int per_instance; } wb_vbuf;

// One colour output's blend: dst = src*src_c (op_c) dst*dst_c for RGB, the same with the _a fields for alpha.
typedef struct { int blend; wb_bf src_c, dst_c; wb_bop op_c; wb_bf src_a, dst_a; wb_bop op_a; uint8_t write_mask; /* bit 0 R, 1 G, 2 B, 3 A */ } wb_color_out;

// Where a pipeline draws: into BG3's pass as it stands (host_pass, a value from wb_pass_desc.host_pass, plus the
// subpass), or into a pass of our own with these formats. Metal needs only the formats and sample count.
typedef struct {
    uint64_t host_pass; uint32_t subpass;
    wb_format color[8]; uint32_t ncolor; wb_format depth; uint32_t samples;
    uint32_t api_color[8], api_depth;    // the API's own value where the format is WB_FMT_OTHER (an image of BG3's), else 0
} wb_target_sig;

typedef struct {
    wb_shader vs, fs;                    // fs.spv NULL for a depth-only pipeline
    const wb_vattr* attrs; uint32_t nattrs; const wb_vbuf* vbufs; uint32_t nvbufs;
    wb_topo topo; int cull_back; int front_ccw;
    int depth_test, depth_write; wb_cmp depth_cmp;
    int stencil_test; uint8_t stencil_ref, stencil_read, stencil_write; wb_cmp stencil_cmp;
    wb_color_out out[8]; uint32_t nout;
    wb_layout layout; wb_target_sig target;
    // Drawing inside BG3's pass: binding this pipeline must leave BG3's dynamic state (line width, depth bias,
    // blend constants, depth bounds, stencil masks and reference) as BG3 set it, for BG3's next draws. Vulkan
    // declares all of them dynamic; Metal has no such state on the pipeline.
    int keep_host_state;
} wb_pipe_desc;

typedef struct { wb_shader cs; wb_layout layout; } wb_compute_desc;

typedef struct { uint32_t w, h, depth, mips, layers, samples; wb_format fmt; uint32_t usage; /* WB_USE_* */ } wb_img_desc;
// WB_USE_MIXED: sampled, copied into and read in turn like a storage image, without being one (Vulkan keeps it in the
// general layout too).
enum { WB_USE_SAMPLED = 1, WB_USE_STORAGE = 2, WB_USE_COLOR = 4, WB_USE_DEPTH = 8, WB_USE_COPY_SRC = 16, WB_USE_COPY_DST = 32, WB_USE_MIXED = 64 };
// WB_BUF_HOST: host-visible and mapped, system memory, host cached preferred. WB_BUF_HOST_BAR: host-visible video
// memory the CPU writes through (falls back to WB_BUF_HOST when there is none or it is full). Neither: GPU-only.
enum { WB_BUF_UNIFORM = 1, WB_BUF_STORAGE = 2, WB_BUF_VERTEX = 4, WB_BUF_INDEX = 8, WB_BUF_COPY_SRC = 16, WB_BUF_COPY_DST = 32, WB_BUF_HOST = 64, WB_BUF_HOST_BAR = 128 };

// BG3's own resources in a set of ours, by the handles the host reported: host_buf where buf is 0; host_view where
// view is 0, with the state BG3 has that image in (api_state, as in wb_attach); host_sampler where sampler is 0.
typedef struct { uint32_t binding, index; wb_bind_kind kind; wb_buf buf; uint64_t off, range; wb_view view; wb_sampler sampler; uint64_t host_buf;
                 uint64_t host_view; uint32_t api_state; uint64_t host_sampler; } wb_write;

// One attachment of a pass (BG3's or ours). api_state: for an image of BG3's in a pass of ours, the state BG3 left it
// in and expects it back in, as the host reported it (a host event's value; Vulkan: the image's layout plus one).
// 0: the image is ours, or the backend tracks states itself (Metal).
// after: for an image of ours, the state the pass leaves it in when shared code reads it right after the pass
// (WB_ST_SHADER_READ, WB_ST_SHADER_WRITE); WB_ST_UNDEFINED: a target, as it was.
typedef struct { wb_img img; wb_view view; wb_format fmt; uint32_t api_format; uint32_t w, h, samples; wb_load load; wb_store store; float clear[4]; uint32_t api_state; wb_state after; } wb_attach;

// An image of BG3's own, as the host knows it (h: the handle host events carry; VkImage, id<MTLTexture>).
// id: the host's small number for it (its traces and logs name images by it); copy_dst: BG3 made it so that it may be
// copied or cleared into.
typedef struct { uint64_t h; wb_format fmt; uint32_t api_format; uint32_t w, hgt, depth, layers, mips, samples; int is_depth; uint32_t id; int copy_dst; } wb_host_img;

// One binding of one of BG3's sets as BG3 has it bound on the calling thread (Vulkan: a descriptor of the set bound
// at that index; Metal: the buffer or texture index the host knows that binding by).
typedef struct {
    wb_bind_kind kind; uint32_t api_kind;   // api_kind: the API's own value (logs)
    uint64_t res;                            // a buffer of BG3's, or a view of an image of BG3's (host handles); 0: only a sampler
    uint64_t off, dyn, range;                // a buffer: where it is bound; dyn: the part of off BG3 gave with the bind; range WB_WHOLE: to its end
    uint64_t sampler;                        // BG3's sampler, where the binding has one
    uint32_t api_state;                      // a view: its image's state, as wb_attach.api_state
} wb_host_slot;
#define WB_WHOLE (~0ull)
#define WB_HOST_SLOTS 32   // bindings a set of BG3's is asked for (0..31)

// A present of BG3's being hooked: the queue it presents on, its picture, and the value present_submit takes.
typedef struct { uint64_t hq, img; uint32_t w, h; wb_format fmt; uint64_t present; } wb_present;

// What a backend tells shared code about BG3's own work.
typedef struct {
    uint64_t host_pass;                  // stable id of the pass object (VkRenderPass; Metal: hash of the descriptor's formats)
    wb_attach color[8]; uint32_t ncolor; wb_attach depth; int has_depth;
    uint32_t w, h;
} wb_pass_desc;

typedef struct {
    // BG3's work, as it is recorded. cmd is BG3's command context (VkCommandBuffer / MTLCommandBuffer+encoder).
    void (*pass_begin)(wb_cmd cmd, const wb_pass_desc* p);
    void (*pass_end)(wb_cmd cmd);        // shared code may record its draws here, before BG3's pass closes
    void (*pipeline_bound)(wb_cmd cmd, uint64_t pipe_id, uint64_t shader_hash);
    void (*draw)(wb_cmd cmd, uint32_t vertices, uint32_t instances);
    void (*dispatch)(wb_cmd cmd, uint32_t x, uint32_t y, uint32_t z);
    void (*copy)(wb_cmd cmd, wb_img src, wb_img dst);
    void (*submit)(uint64_t queue, const wb_cmd* cmds, uint32_t n);
    void (*present)(uint64_t queue, wb_img image, uint32_t w, uint32_t h);
    void (*image_made)(wb_img img, const wb_img_desc* d);
    void (*image_gone)(wb_img img);
    void (*pipeline_made)(uint64_t pipe_id, uint64_t shader_hash, const char* label);
} wb_host_events;

// One mip level of one layer of an image (a volume: `depth` slices of it), at `off` in a buffer.
typedef struct { uint64_t off; uint32_t mip, layer, w, hgt, depth; } wb_region;

typedef struct wb_gpu {
    const char* name;                    // "vulkan", "metal", "dx11"
    int implemented;                     // 0: the placeholder; shared code turns compose off

    // Resources
    wb_buf  (*buf_make)(uint64_t bytes, uint32_t use);
    void*   (*buf_map)(wb_buf b);        // host-visible buffers stay mapped; NULL otherwise
    void    (*buf_free)(wb_buf b);
    wb_img  (*img_make)(const wb_img_desc* d);
    void    (*img_free)(wb_img i);
    wb_view (*view_make)(wb_img i, wb_format fmt, uint32_t mip, uint32_t layer);
    void    (*view_free)(wb_view v);
    wb_sampler (*sampler_make)(int linear, int clamp);
    // Wrap memory the plugin already holds (the WoW frame file, mmapped) as a buffer without a copy where the API
    // allows it (Metal: newBufferWithBytesNoCopy on unified memory; Vulkan: host-pointer import or a staging copy).
    wb_buf  (*buf_wrap)(void* p, uint64_t bytes, uint32_t use);

    // Pipelines and binding
    wb_layout (*layout_make)(const wb_layout_desc* d);
    wb_pipe (*pipe_make)(const wb_pipe_desc* d);
    wb_pipe (*compute_make)(const wb_compute_desc* d);
    void    (*pipe_free)(wb_pipe p);
    wb_set  (*set_make)(wb_layout l);
    void    (*set_write)(wb_set s, const wb_write* w, uint32_t n);

    // Recording. cmd is either BG3's (from a hook event) or one of ours (cmd_begin).
    void (*bind_pipe)(wb_cmd c, wb_pipe p);
    void (*bind_set)(wb_cmd c, wb_layout l, uint32_t index, wb_set s);
    void (*push)(wb_cmd c, wb_layout l, uint32_t stages, uint32_t off, uint32_t bytes, const void* data);
    void (*bind_vbuf)(wb_cmd c, uint32_t binding, wb_buf b, uint64_t off);
    void (*viewport)(wb_cmd c, float x, float y, float w, float h);
    void (*scissor)(wb_cmd c, int32_t x, int32_t y, uint32_t w, uint32_t h);
    void (*blend_const)(wb_cmd c, const float rgba[4]);   // for WB_BF_CONSTANT_COLOR
    void (*draw)(wb_cmd c, uint32_t vertices, uint32_t instances, uint32_t first_vertex, uint32_t first_instance);
    void (*dispatch)(wb_cmd c, uint32_t x, uint32_t y, uint32_t z);
    void (*pass_begin)(wb_cmd c, const wb_attach* color, uint32_t ncolor, const wb_attach* depth);
    void (*pass_end)(wb_cmd c);
    void (*barrier_img)(wb_cmd c, wb_img i, wb_state from, wb_state to);
    void (*barrier_buf)(wb_cmd c, wb_buf b, wb_state from, wb_state to);
    void (*copy_img)(wb_cmd c, wb_img src, wb_img dst, uint32_t w, uint32_t h);
    void (*copy_img_buf)(wb_cmd c, wb_img src, wb_buf dst, uint64_t off, uint32_t w, uint32_t h);
    void (*copy_buf)(wb_cmd c, wb_buf src, uint64_t soff, wb_buf dst, uint64_t doff, uint64_t bytes);
    // BG3's own state back after our draws on its command context: its sets, pipeline, vertex buffers 0 and 1,
    // viewport and scissor, as the host saw BG3 set them.
    void (*host_restore)(wb_cmd c);
    // GPU timestamps: n slots; 0 where the device has none. timestamp: at the start of what is recorded next
    // (begin) or at the end of what was recorded before. query_read: 1 read (ns: nanoseconds on the GPU's clock),
    // 0 not ready yet, -1 failed.
    wb_query (*query_make)(uint32_t n);
    void (*timestamp)(wb_cmd c, wb_query q, uint32_t slot, int begin);
    int  (*query_read)(wb_query q, uint32_t first, uint32_t n, uint64_t* ns);

    // Our own work outside BG3's command stream: a command context of ours on one of BG3's queues (host_queue: the
    // handle a submit event carries), made once and recorded again each time its last submission has run.
    wb_cmd   (*cmd_make)(uint64_t host_queue);
    void     (*cmd_begin)(wb_cmd c);                                    // start recording (again)
    int      (*cmd_submit)(uint64_t host_queue, wb_cmd c, wb_fence f);   // 1: submitted; f: signalled when it has run (0: none)
    wb_fence (*fence_make)(int signalled);
    int      (*fence_wait)(wb_fence f, uint64_t timeout_ns);            // 1: signalled (timeout 0 only asks)
    void     (*fence_reset)(wb_fence f);

    // BG3's own resources, by the handles host events carry.
    int      (*host_img)(uint64_t h, wb_host_img* out);                 // 1: an image of BG3's the host knows
    wb_view  (*host_view)(uint64_t h, uint32_t mip, uint32_t layer);    // one layer of it (a depth image: its depth); view_free frees it
    // An image of BG3's (a depth image: its depth) copied into a buffer of ours; the image is left in the state it
    // was in (api_state as in wb_attach).
    void     (*copy_host_img_buf)(wb_cmd c, uint64_t h, uint32_t api_state, wb_buf dst, uint64_t off, uint32_t w, uint32_t hgt);
    void     (*query_reset)(wb_cmd c, wb_query q, uint32_t first, uint32_t n);  // before slots are written again
    // Everything written before this point (by BG3 or by us, on the GPU or from the CPU) is seen by what follows in
    // the state `to` (Vulkan: a memory barrier; Metal orders this itself).
    // (to WB_ST_UNDEFINED: whatever follows, of any kind.)
    void     (*barrier_all)(wb_cmd c, wb_state to);
    // An image of BG3's copied into an image of ours of the same size and texel size (the formats may differ: the
    // bits are copied); BG3's image is left in the state it was in, ours readable.
    void     (*copy_host_img)(wb_cmd c, uint64_t h, uint32_t api_state, wb_img dst, uint32_t w, uint32_t hgt);
    uint32_t (*push_limit)(void);        // the most push-constant bytes a layout may have
    void     (*copy_buf_img)(wb_cmd c, wb_buf src, wb_img dst, uint32_t w, uint32_t hgt);   // the buffer's rows into the image (one copy destination)
    // An image of BG3's filled with a colour and then, with pic, a box of an image of ours (src: x0 y0 x1 y1) drawn
    // into a box of it (dst), scaled with linear filtering. BG3's image is left in the state it was in.
    void     (*host_fill)(wb_cmd c, uint64_t h, uint32_t api_state, const float rgba[4], wb_img pic, const int32_t src[4], const int32_t dst[4]);
    // A buffer of ours copied into an image of BG3's (colour rows of four bytes a texel); the image is left in the
    // state it was in.
    void     (*copy_buf_host_img)(wb_cmd c, wb_buf src, uint64_t h, uint32_t api_state, uint32_t w, uint32_t hgt);
    // Work of ours on the picture of the present being hooked (present: the value the host's present event carries):
    // it runs after everything BG3 submitted for that picture and before the picture is shown. 1: submitted.
    // More than one for a present run in the order they are submitted.
    int      (*present_submit)(uint64_t present, wb_cmd c, wb_fence f);
    uint32_t (*host_present_state)(void);   // the api_state of the picture at its present (Vulkan: the present layout)
    // A set with WB_BIND_UNIFORM_DYN or WB_BIND_STORAGE_DYN bindings: their offsets, in binding order.
    void     (*bind_set_dyn)(wb_cmd c, wb_layout l, uint32_t index, wb_set s, const uint32_t* offs, uint32_t n);
    // Bytes between a buffer of BG3's own (host handle) and one of ours.
    void     (*copy_host_buf)(wb_cmd c, uint64_t src, uint64_t soff, wb_buf dst, uint64_t doff, uint64_t bytes);
    void     (*copy_buf_host)(wb_cmd c, wb_buf src, uint64_t soff, uint64_t dst, uint64_t doff, uint64_t bytes);
    void     (*clear_img)(wb_cmd c, wb_img i, const float rgba[4]);   // an image of ours (a copy destination), filled
    // An image of BG3's moved from the state it is in (api_state) to `st` for a use of ours outside a pass (back 0),
    // and back to its state afterwards (back 1).
    void     (*host_state)(wb_cmd c, uint64_t h, uint32_t api_state, wb_state st, int back);
    void     (*host_restore_compute)(wb_cmd c);   // BG3's compute pipeline and sets back after a compute step of ours
    uint32_t (*host_sampled_state)(void);   // the api_state of an image of BG3's while its shaders sample it
    // Parts of an image of BG3's (colour) into a buffer of ours; the whole image is left in the state it was in.
    void     (*copy_host_img_regions)(wb_cmd c, uint64_t h, uint32_t api_state, wb_buf dst, const wb_region* r, uint32_t n);

    // BG3's own state on the calling thread, where the host is inside one of BG3's recording calls (or was, on this
    // thread, a moment ago). compute: BG3's compute state instead of its drawing state.
    int      (*host_bound)(wb_cmd c, int compute);      // 1: the state the host has on this thread is this command context's
    uint64_t (*host_pipe)(int compute);                 // BG3's bound pipeline (host handle; 0 none)
    uint64_t (*host_shader)(int compute, wb_stage s);   // the host's key of that pipeline's shader at a stage (0 none)
    uint64_t (*host_set)(int compute, uint32_t set);    // the set bound at an index (host handle; 0 none)
    int      (*host_slot)(int compute, uint32_t set, uint32_t binding, wb_host_slot* out);   // 1: something is bound there
    // A buffer of BG3's as the CPU sees it now, from `off` (left: the bytes from there to its end); NULL when it cannot.
    const uint8_t* (*host_buf_bytes)(uint64_t buf, uint64_t off, uint64_t* left);
    uint64_t (*host_view_img)(uint64_t view);           // the image a view of BG3's is of (0: not known)
    uint32_t (*host_view_layer)(uint64_t view);         // its first layer
    int      (*host_state_is)(uint32_t api_state, wb_state st);  // whether an image in api_state is in the state st (Metal: always)
    int      (*host_restorable)(int compute);            // host_restore / host_restore_compute can put BG3's state back now
    // Like cmd_begin, for work that goes to present_submit for this present (present: wb_present.present).
    void     (*cmd_begin_present)(wb_cmd c, uint64_t present);
    // Whether work given to present_submit can be waited for (its fence) before the host's present hook returns.
    // Metal: no, it runs with BG3's own command buffer, which BG3 commits after the hook.
    int      (*present_waits)(void);
    // The view BG3 itself would read an image of its own through, where the host can name one without having seen
    // BG3 bind it (Metal: an image is its own view); 0 where it cannot (Vulkan: the layer waits for BG3's descriptor).
    uint64_t (*host_img_as_view)(uint64_t img);
    // An image of ours drawn over the whole of another of ours (the formats may differ; linear filtering). The source
    // is readable and the target a colour target or copy destination before; the target is readable after.
    void     (*blit_img)(wb_cmd c, wb_img src, wb_img dst, uint32_t w, uint32_t hgt);
    int      (*storage_rw_ok)(wb_format f);              // whether a shader may read and write a storage image of this format
    int      (*host_cmd_final)(wb_cmd c);                // a submitted command context of BG3's holds its frame's final pass (the one that reads its HUD)
    // An image of ours (readable, or a storage image) copied over an image of BG3's of the same size and format; BG3's
    // image is left in the state it was in (api_state), ours as it was.
    void     (*copy_img_host)(wb_cmd c, wb_img src, uint64_t h, uint32_t api_state, uint32_t w, uint32_t hgt);
} wb_gpu;

// The backend in use, chosen at load (Linux: Vulkan; macOS: Metal; Windows: whatever BG3 runs).
extern const wb_gpu* g_gpu;
// Shared code's hooks; a backend calls them from its interception of BG3.
extern wb_host_events g_host;

extern const wb_gpu wb_gpu_vulkan, wb_gpu_metal, wb_gpu_dx11;
