// wowbg3_gpu_rec.inc.c: the frame recorder of the test bench (tools/wbtest/RECORDING.md). A proxy in front of the
// GPU table's backend: when it is on, every GPU->... call of the shared layer files goes through it, and for one
// frame on request the calls are written to a recording that wbreplay runs again on any backend.
//
// Included once, after the backend has defined GPU (any backend: this file names no API). From then on GPU is the
// proxy when the environment's WOWBG3_WBREC names a folder (read once, at the layer's first call through the
// table), and the backend itself otherwise: a player's build pays one once-check and one branch per call.
//
// The includer provides logf_(fmt, ...) or defines WBREC_LOG. Needs <pthread.h>, <stdio.h>.
//
// State kept while on (cheap: one small record per object the layer makes): how each live object was made and what
// every set currently holds, so a recording can begin with them (the preamble) whenever it is asked for.
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/stat.h>
#include "wowbg3_gpu_wbrec.h"
#ifndef WBREC_LOG
#define WBREC_LOG(...) logf_(__VA_ARGS__)
#endif

#define WBREC_MAX_TAPS 256
#define WBREC_CTX 32
#define WBREC_LATE 4
enum { RK_NONE, RK_BUF, RK_IMG, RK_VIEW, RK_SAMPLER, RK_LAYOUT, RK_PIPE, RK_SET, RK_CMD, RK_FENCE, RK_QUERY, RK_HOST };
#define WBREC_SET_WRITES 96
typedef struct WbRecObj {
    uint64_t real, id;
    uint8_t kind, dead, mapped;
    uint32_t op;                    // the making call
    uint8_t* make; uint32_t make_n;  // its payload
    uint8_t* writes; uint32_t nwrites;   // a set: its current writes, WBREC_WRITE_BYTES each, one per (binding, index)
    wb_img_desc desc;               // an image of the layer's: how it was made
    uint64_t src; uint8_t src_host; // a view: the image it is of (a handle of the backend's), and whether that is BG3's
    char label[16];                 // a pipeline: the start of its fragment (else vertex, compute) shader's SHA-1
    struct WbRecObj* next;            // in the order of making
} WbRecObj;
typedef struct { uint64_t real; WbRecObj* o; } WbRecSlot;
typedef struct { uint8_t sha[20]; const void* p; size_t n; } WbRecPending;

static struct {
    const wb_gpu* real;             // the backend
    const wb_gpu* cur;              // the proxy's table when the recorder is on, else NULL
    wb_gpu table;
    pthread_mutex_t m;
    int on;                         // a frame is being recorded
    int armed;                      // a recording begins at the next present
    char name[64], root[400], dir[512];
    FILE* f;
    WbRecSlot* slot; uint32_t cap, used;          // real handle -> object (open addressing)
    WbRecObj* first; WbRecObj* last; uint64_t next_id, next_host;
    WbRecPending* pend; uint32_t npend, pend_cap;  // shader bytes named in making records, not yet in a blob store
    const struct { const uint32_t* spv; const char* name; }* names; uint32_t nnames;
    uint64_t records, bytes, frames;
    uint32_t taps, width, height;
    // Taps: what each pass of the layer's own left in its targets, copied out where the pass ends.
    struct { wb_buf buf; uint32_t w, h, fmt, api_format; char label[32]; } tap[WBREC_MAX_TAPS];
    uint32_t ntap, taps_skipped;
    struct { uint64_t cmd; wb_attach color[8]; uint32_t ncolor; wb_attach depth; int has_depth, open; char label[16]; uint64_t set[4];
             int host_open, host_drew; uint32_t host_n; uint64_t host_img[8]; uint32_t host_state[8]; } ctx[WBREC_CTX];
    uint32_t late;                  // presents left before the taps are read (a backend whose present work cannot be waited for)
    uint64_t queue; wb_cmd tap_cmd; wb_fence tap_fence;   // a queue of BG3's the layer submits on, and the recorder's own marker on it
} g_wbrec = {.m = PTHREAD_MUTEX_INITIALIZER};

static inline const wb_gpu* wbrec_backend(void) { return GPU; }   // the backend's own GPU, as defined before this file
// The table every GPU->... call goes through from here on. The first call decides (WBREC_ENV in the environment
// names the folder recordings go to; unset: the backend itself, for good), before the layer has made anything.
#ifndef WBREC_ENV
#define WBREC_ENV "WOWBG3_WBREC"
#endif
static pthread_once_t g_wbrec_once = PTHREAD_ONCE_INIT;
static void wbrec_init(const char* root);
static void wbrec_first(void) { wbrec_init(getenv(WBREC_ENV)); }
static inline const wb_gpu* wbrec_gpu(void) {
    pthread_once(&g_wbrec_once, wbrec_first);
    return g_wbrec.cur ? g_wbrec.cur : wbrec_backend();
}
#undef GPU
#define GPU (wbrec_gpu())

static void wbrec_lock(void) { pthread_mutex_lock(&g_wbrec.m); }
static void wbrec_unlock(void) { pthread_mutex_unlock(&g_wbrec.m); }

// ---- the objects (g_wbrec.m held)
static uint32_t wbrec_hash(uint64_t v) { v ^= v >> 33; v *= 0xff51afd7ed558ccdull; v ^= v >> 33; return (uint32_t)v; }
static WbRecSlot* wbrec_slot(uint64_t real, int make) {
    if (!g_wbrec.cap || (make && g_wbrec.used * 2 >= g_wbrec.cap)) {
        const uint32_t ncap = g_wbrec.cap ? g_wbrec.cap * 2 : 1024;
        WbRecSlot* ns = (WbRecSlot*)calloc(ncap, sizeof *ns);
        if (!ns) return NULL;
        for (uint32_t i = 0; i < g_wbrec.cap; i++) {
            if (!g_wbrec.slot[i].real) continue;
            uint32_t at = wbrec_hash(g_wbrec.slot[i].real) & (ncap - 1);
            while (ns[at].real) at = (at + 1) & (ncap - 1);
            ns[at] = g_wbrec.slot[i];
        }
        free(g_wbrec.slot); g_wbrec.slot = ns; g_wbrec.cap = ncap;
    }
    uint32_t at = wbrec_hash(real) & (g_wbrec.cap - 1);
    while (g_wbrec.slot[at].real && g_wbrec.slot[at].real != real) at = (at + 1) & (g_wbrec.cap - 1);
    if (!g_wbrec.slot[at].real) {
        if (!make) return NULL;
        g_wbrec.slot[at].real = real; g_wbrec.used++;
    }
    return &g_wbrec.slot[at];
}
static WbRecObj* wbrec_find(uint64_t real) { WbRecSlot* s = real ? wbrec_slot(real, 0) : NULL; return s ? s->o : NULL; }
// A new object of the layer's own; a handle value the backend gave out before (after a free) is a new object.
static uint64_t wbrec_new(uint8_t kind, uint64_t real) {
    WbRecSlot* s = wbrec_slot(real, 1);
    WbRecObj* o = (WbRecObj*)calloc(1, sizeof *o);
    if (!s || !o) { free(o); return 0; }
    if (s->o) s->o->dead = 1;
    o->real = real; o->kind = kind; o->id = ++g_wbrec.next_id;
    s->o = o;
    if (g_wbrec.last) g_wbrec.last->next = o; else g_wbrec.first = o;
    g_wbrec.last = o;
    return o->id;
}
static void wbrec_dead(uint64_t real) { WbRecObj* o = wbrec_find(real); if (o && o->kind != RK_HOST) o->dead = 1; }
// A handle as its id: the layer's own objects by their number, anything else is one of BG3's and gets a host id.
static uint64_t wbx_out(uint64_t real) {
    if (!real) return 0;
    WbRecObj* o = wbrec_find(real);
    if (o && !(o->dead && o->kind != RK_HOST)) return o->id;
    WbRecSlot* s = wbrec_slot(real, 1);
    WbRecObj* h = (WbRecObj*)calloc(1, sizeof *h);
    if (!s || !h) { free(h); return 0; }
    h->real = real; h->kind = RK_HOST; h->id = WBREC_HOST | ++g_wbrec.next_host;
    s->o = h;       // not in the making list: it has no making call
    return h->id;
}
static uint64_t wbx_in(uint64_t id) { return id; }   // the reader's direction, unused here
static const void* wbx_blob_in(const uint8_t sha[20], size_t* n) { (void)sha; *n = 0; return NULL; }

// ---- blobs
static void wbrec_blob_file(const uint8_t sha[20], const void* p, size_t n) {
    char hex[41], path[600];
    wbsha_hex(sha, hex);
    snprintf(path, sizeof path, "%s/blobs/%s", g_wbrec.dir, hex);
    struct stat st;
    if (stat(path, &st) == 0 && (size_t)st.st_size == n) return;
    FILE* f = fopen(path, "wb");
    if (!f) { WBREC_LOG("wbrec: cannot write %s (%d)", path, errno); return; }
    fwrite(p, 1, n, f);
    fclose(f);
    g_wbrec.bytes += n;
}
// While a frame is recorded bytes go straight to the store. Before that (a pipeline made at start-up) the bytes
// are remembered by address: only static data is named outside a frame (the shaders' arrays).
static void wbx_blob_out(const void* p, size_t n, uint8_t sha[20]) {
    wbsha(p, n, sha);
    if (g_wbrec.on) { wbrec_blob_file(sha, p, n); return; }
    for (uint32_t i = 0; i < g_wbrec.npend; i++) if (!memcmp(g_wbrec.pend[i].sha, sha, 20)) return;
    if (g_wbrec.npend == g_wbrec.pend_cap) {
        const uint32_t nc = g_wbrec.pend_cap ? g_wbrec.pend_cap * 2 : 64;
        WbRecPending* np = (WbRecPending*)realloc(g_wbrec.pend, nc * sizeof *np);
        if (!np) return;
        g_wbrec.pend = np; g_wbrec.pend_cap = nc;
    }
    memcpy(g_wbrec.pend[g_wbrec.npend].sha, sha, 20); g_wbrec.pend[g_wbrec.npend].p = p; g_wbrec.pend[g_wbrec.npend].n = n; g_wbrec.npend++;
}
static const char* wbx_shader_name(const uint32_t* spv) {
    for (uint32_t i = 0; i < g_wbrec.nnames; i++) if (g_wbrec.names[i].spv == spv) return g_wbrec.names[i].name;
    return "";
}

// ---- records (g_wbrec.m held)
static void wbrec_write(uint32_t op, const uint8_t* p, size_t n) {
    if (!g_wbrec.f) return;
    const uint32_t head[2] = {op, (uint32_t)n};
    const uint64_t thread = (uint64_t)(uintptr_t)pthread_self();
    fwrite(head, 4, 2, g_wbrec.f); fwrite(&thread, 8, 1, g_wbrec.f);
    if (n) fwrite(p, 1, n, g_wbrec.f);
    g_wbrec.records++;
}
static void wbrec_emit(uint32_t op, WbW* w) { if (g_wbrec.on && !w->bad) wbrec_write(op, w->p, w->n); }
// A making call: kept with the object for later preambles, and written now when a frame is being recorded.
static void wbrec_made(uint64_t real, uint32_t op, WbW* w) {
    WbRecObj* o = wbrec_find(real);
    if (!o || w->bad) { free(w->p); return; }
    o->op = op; o->make = w->p; o->make_n = (uint32_t)w->n;
    if (g_wbrec.on) wbrec_write(op, o->make, o->make_n);
}
// What a set holds now: the last write of each (binding, index), for the preamble.
static void wbrec_set_written(wb_set s, const wb_write* x, uint32_t n) {
    WbRecObj* o = wbrec_find((uint64_t)s);
    if (!o || o->kind != RK_SET) return;
    if (!o->writes && !(o->writes = (uint8_t*)calloc(WBREC_SET_WRITES, WBREC_WRITE_BYTES))) return;
    for (uint32_t i = 0; i < n; i++) {
        WbW w = {0};
        wbw_write(&w, &x[i]);
        if (w.bad || w.n != WBREC_WRITE_BYTES) { free(w.p); continue; }
        uint32_t at = o->nwrites;
        for (uint32_t k = 0; k < o->nwrites; k++) if (!memcmp(o->writes + (size_t)k * WBREC_WRITE_BYTES, w.p, 8)) { at = k; break; }   // binding, index lead
        if (at < WBREC_SET_WRITES) { memcpy(o->writes + (size_t)at * WBREC_WRITE_BYTES, w.p, WBREC_WRITE_BYTES); if (at == o->nwrites) o->nwrites++; }
        free(w.p);
    }
}
#define WBREC_POST_set_write(s, w, n) do { wbrec_lock(); wbrec_set_written((s), (w), (n)); wbrec_unlock(); } while (0)


// ---- taps (the frame being recorded only)
// Bytes of one texel as an image-to-buffer copy gives it (a depth image: its depth); 0: a format with no reader.
static uint32_t wbrec_texel(uint32_t fmt, uint32_t api) {
    switch (fmt) {
    case WB_FMT_RGBA8: case WB_FMT_BGRA8: case WB_FMT_RGBA8_SRGB: case WB_FMT_BGRA8_SRGB: case WB_FMT_RGB10A2: case WB_FMT_RG11B10F: case WB_FMT_R32F:
    case WB_FMT_RG16F: case WB_FMT_R32U: case WB_FMT_D32F: case WB_FMT_D32F_S8: case WB_FMT_D24_S8: case WB_FMT_D24X8: return 4;
    case WB_FMT_RGBA16F: return 8;
    case WB_FMT_RGBA32F: return 16;
    case WB_FMT_R8: return 1;
    case WB_FMT_RG8: case WB_FMT_D16: return 2;
    case WB_FMT_OTHER:
        switch (api) {   // Vulkan's numbers (wowbg3_wire.h)
        case 37: case 43: case 44: case 50: case 64: case 122: case 100: case 83: case 98: case 126: case 130: case 129: case 125: return 4;
        case 97: return 8;
        case 109: return 16;
        case 9: return 1;
        case 16: case 124: return 2;
        default: return 0;
        }
    default: return 0;
    }
}
// g_wbrec.m held. The record of a command context in this frame (made on first use).
static __typeof__(&g_wbrec.ctx[0]) wbrec_ctx(uint64_t cmd, int make) {
    int free_at = -1;
    for (int i = 0; i < WBREC_CTX; i++) {
        if (g_wbrec.ctx[i].cmd == cmd) return &g_wbrec.ctx[i];
        if (!g_wbrec.ctx[i].cmd && free_at < 0) free_at = i;
    }
    if (!make || free_at < 0) return NULL;
    memset(&g_wbrec.ctx[free_at], 0, sizeof g_wbrec.ctx[0]);
    g_wbrec.ctx[free_at].cmd = cmd;
    return &g_wbrec.ctx[free_at];
}
// One image copied into a buffer of the recorder's own on c (outside a pass), and its TAP record. own: an image of
// the layer's in state st; else one of BG3's, left in api_state. g_wbrec.m held.
static void wbrec_tap(wb_cmd c, int own, uint64_t img, wb_state st, uint32_t api_state, uint32_t w, uint32_t h, uint32_t fmt, uint32_t api, const char* label) {
    const uint32_t texel = wbrec_texel(fmt, api);
    if (!img || !w || !h || !texel || g_wbrec.ntap >= WBREC_MAX_TAPS) { g_wbrec.taps_skipped++; return; }
    const wb_buf buf = g_wbrec.real->buf_make((uint64_t)w * h * texel, WB_BUF_HOST | WB_BUF_COPY_DST);
    if (!buf || !g_wbrec.real->buf_map(buf)) { if (buf) g_wbrec.real->buf_free(buf); g_wbrec.taps_skipped++; return; }
    if (own) {
        g_wbrec.real->barrier_img(c, (wb_img)img, st, WB_ST_COPY_SRC);
        g_wbrec.real->copy_img_buf(c, (wb_img)img, buf, 0, w, h);
        g_wbrec.real->barrier_img(c, (wb_img)img, WB_ST_COPY_SRC, st);
    } else {
        g_wbrec.real->copy_host_img_buf(c, img, api_state, buf, 0, w, h);
    }
    const uint32_t n = g_wbrec.ntap++;
    g_wbrec.tap[n].buf = buf; g_wbrec.tap[n].w = w; g_wbrec.tap[n].h = h; g_wbrec.tap[n].fmt = fmt; g_wbrec.tap[n].api_format = api;
    snprintf(g_wbrec.tap[n].label, sizeof g_wbrec.tap[n].label, "%03u-%s", n, label && *label ? label : "pass");
    WbW x = {0};
    wbw_u32(&x, n); wbw_h(&x, img); wbw_u32(&x, 0); wbw_u32(&x, 0); wbw_str(&x, g_wbrec.tap[n].label);
    wbrec_emit(WBREC_X + WBX_TAP, &x);
    free(x.p);
    g_wbrec.taps = g_wbrec.ntap;
}
// One attachment of a pass that just ended on c.
static void wbrec_tap_attach(wb_cmd c, const wb_attach* a, int depth, const char* label) {
    WbRecObj* io = a->img ? wbrec_find((uint64_t)a->img) : NULL;
    WbRecObj* vo = a->view ? wbrec_find((uint64_t)a->view) : NULL;
    if (io && io->kind == RK_IMG && !io->dead) {
        const wb_state st = a->after != WB_ST_UNDEFINED ? a->after : depth ? WB_ST_DEPTH_TARGET : WB_ST_COLOR_TARGET;
        wbrec_tap(c, 1, io->real, st, 0, a->w, a->h, (uint32_t)io->desc.fmt, 0, label);
    } else if (vo && vo->kind == RK_VIEW && vo->src && !vo->src_host) {
        WbRecObj* so = wbrec_find(vo->src);
        const wb_state st = a->after != WB_ST_UNDEFINED ? a->after : depth ? WB_ST_DEPTH_TARGET : WB_ST_COLOR_TARGET;
        if (so && so->kind == RK_IMG) wbrec_tap(c, 1, so->real, st, 0, a->w, a->h, (uint32_t)so->desc.fmt, 0, label);
        else g_wbrec.taps_skipped++;
    } else if (vo && vo->kind == RK_VIEW && vo->src && vo->src_host && a->api_state) {
        wb_host_img hi;
        if (g_wbrec.real->host_img(vo->src, &hi)) wbrec_tap(c, 0, vo->src, WB_ST_UNDEFINED, a->api_state, a->w, a->h, (uint32_t)hi.fmt, hi.api_format, label);
        else g_wbrec.taps_skipped++;
    } else g_wbrec.taps_skipped++;
}
static void wbrec_pass_began(wb_cmd c, const wb_attach* color, uint32_t ncolor, const wb_attach* depth) {
    if (!g_wbrec.on) return;
    wbrec_lock();
    __typeof__(&g_wbrec.ctx[0]) x = g_wbrec.on ? wbrec_ctx((uint64_t)c, 1) : NULL;
    if (x) {
        x->ncolor = ncolor > 8 ? 8 : ncolor;
        for (uint32_t i = 0; i < x->ncolor; i++) x->color[i] = color[i];
        x->has_depth = depth != NULL;
        if (depth) x->depth = *depth;
        x->open = 1; x->label[0] = 0;
    }
    wbrec_unlock();
}
static void wbrec_pass_ended(wb_cmd c) {
    if (!g_wbrec.on) return;
    wbrec_lock();
    __typeof__(&g_wbrec.ctx[0]) x = g_wbrec.on ? wbrec_ctx((uint64_t)c, 0) : NULL;
    if (x && x->open) {
        x->open = 0;
        for (uint32_t i = 0; i < x->ncolor; i++) wbrec_tap_attach(c, &x->color[i], 0, x->label);
        if (x->has_depth) wbrec_tap_attach(c, &x->depth, 1, x->label);
    }
    wbrec_unlock();
}
static void wbrec_pipe_bound(wb_cmd c, wb_pipe p) {
    if (!g_wbrec.on) return;
    wbrec_lock();
    __typeof__(&g_wbrec.ctx[0]) x = g_wbrec.on ? wbrec_ctx((uint64_t)c, 1) : NULL;
    WbRecObj* o = wbrec_find((uint64_t)p);
    if (x && o) snprintf(x->label, sizeof x->label, "%s", o->label);
    wbrec_unlock();
}
static void wbrec_set_bound(wb_cmd c, uint32_t index, wb_set s) {
    if (!g_wbrec.on) return;
    wbrec_lock();
    __typeof__(&g_wbrec.ctx[0]) x = g_wbrec.on ? wbrec_ctx((uint64_t)c, 1) : NULL;
    if (x && index < 4) x->set[index] = (uint64_t)s;
    wbrec_unlock();
}
// After a compute step: every storage image of the layer's own in the sets bound on c (what the step may have written).
static void wbrec_dispatched(wb_cmd c) {
    if (!g_wbrec.on) return;
    wbrec_lock();
    __typeof__(&g_wbrec.ctx[0]) x = g_wbrec.on ? wbrec_ctx((uint64_t)c, 0) : NULL;
    for (int k = 0; x && !x->open && k < 4; k++) {
        WbRecObj* so = x->set[k] ? wbrec_find(x->set[k]) : NULL;
        for (uint32_t i = 0; so && so->kind == RK_SET && i < so->nwrites; i++) {
            WbR r = {so->writes + (size_t)i * WBREC_WRITE_BYTES, WBREC_WRITE_BYTES, 0, 0};
            const uint32_t binding = wbr_u32(&r); (void)binding; (void)wbr_u32(&r);
            const uint32_t kind = wbr_u32(&r);
            (void)wbr_u64(&r); (void)wbr_u64(&r); (void)wbr_u64(&r);
            const uint64_t view_id = wbr_u64(&r);
            if (kind != WB_BIND_STORAGE_IMAGE || !view_id || (view_id & WBREC_HOST)) continue;
            WbRecObj* vo = NULL;
            for (WbRecObj* o = g_wbrec.first; o; o = o->next) if (o->id == view_id) { vo = o; break; }
            WbRecObj* io = vo && vo->src && !vo->src_host ? wbrec_find(vo->src) : NULL;
            if (io && io->kind == RK_IMG && !io->dead) wbrec_tap(c, 1, io->real, WB_ST_SHADER_WRITE, 0, io->desc.w, io->desc.h, (uint32_t)io->desc.fmt, 0, x->label);
        }
    }
    wbrec_unlock();
}
static void wbrec_drew(wb_cmd c) {
    if (!g_wbrec.on) return;
    wbrec_lock();
    __typeof__(&g_wbrec.ctx[0]) x = g_wbrec.on ? wbrec_ctx((uint64_t)c, 0) : NULL;
    if (x && x->host_open && !x->open) x->host_drew = 1;
    wbrec_unlock();
}
static void wbrec_label(uint64_t pipe, const wb_shader* s) {
    WbRecObj* o = wbrec_find(pipe);
    if (!o || !s->spv) return;
    uint8_t sha[20]; char hex[41];
    wbsha(s->spv, s->spv_bytes, sha); wbsha_hex(sha, hex);
    snprintf(o->label, sizeof o->label, "%.12s", hex);
}
// g_wbrec.m is held in the making hooks (the generated code calls them under it).
#define WBREC_POST_img_make(r, d) do { WbRecObj* o_ = wbrec_find((uint64_t)(r)); if (o_) o_->desc = *(d); } while (0)
#define WBREC_POST_view_make(r, i, fmt, mip, layer) do { WbRecObj* o_ = wbrec_find((uint64_t)(r)); if (o_) { o_->src = (uint64_t)(i); o_->src_host = 0; } } while (0)
#define WBREC_POST_host_view(r, h, mip, layer) do { WbRecObj* o_ = wbrec_find((uint64_t)(r)); if (o_) { o_->src = (h); o_->src_host = 1; } } while (0)
#define WBREC_POST_pipe_make(r, d) wbrec_label((uint64_t)(r), (d)->fs.spv ? &(d)->fs : &(d)->vs)
#define WBREC_POST_compute_make(r, d) wbrec_label((uint64_t)(r), &(d)->cs)
#define WBREC_POST_cmd_make(r, host_queue) (g_wbrec.queue = (host_queue))
#define WBREC_POST_pass_begin(c, color, ncolor, depth) wbrec_pass_began((c), (color), (ncolor), (depth))
#define WBREC_POST_pass_end(c) wbrec_pass_ended(c)
#define WBREC_POST_bind_pipe(c, p) wbrec_pipe_bound((c), (p))
#define WBREC_POST_bind_set(c, l, index, s) wbrec_set_bound((c), (index), (s))
#define WBREC_POST_bind_set_dyn(c, l, index, s, offs, n) wbrec_set_bound((c), (index), (s))
#define WBREC_POST_dispatch(c, x, y, z) wbrec_dispatched(c)
#define WBREC_POST_draw(c, vertices, instances, first_vertex, first_instance) wbrec_drew(c)

#define WBREC_WRITER
#include "wowbg3_gpu_rec_gen.h"

// ---- one frame
// Every live object's making call, in the order of making, and every set's contents: what a replay needs before the
// frame's first call. g_wbrec.m held.
static void wbrec_preamble(void) {
    for (uint32_t i = 0; i < g_wbrec.npend; i++) wbrec_blob_file(g_wbrec.pend[i].sha, g_wbrec.pend[i].p, g_wbrec.pend[i].n);
    uint32_t made = 0, sets = 0;
    for (WbRecObj* o = g_wbrec.first; o; o = o->next) {
        if (o->dead || !o->make) continue;
        wbrec_write(o->op, o->make, o->make_n);
        made++;
    }
    for (WbRecObj* o = g_wbrec.first; o; o = o->next) {
        if (o->dead || o->kind != RK_SET || !o->nwrites) continue;
        WbW w = {0};
        wbw_u64(&w, o->id); wbw_u32(&w, o->nwrites);
        wbw_put(&w, o->writes, (size_t)o->nwrites * WBREC_WRITE_BYTES);
        if (!w.bad) wbrec_write(14u /* set_write */, w.p, w.n);
        free(w.p);
        sets++;
    }
    WBREC_LOG("wbrec: preamble of %u objects, %u sets", made, sets);
}
static int wbrec_mkdir(const char* p) { return mkdir(p, 0755) == 0 || errno == EEXIST; }

// The frame's taps into live/<label>.wbi, once the GPU has done everything submitted so far: a marker of the
// recorder's own goes on the queue the layer submits on and is waited for. g_wbrec.m held.
static void wbrec_taps_out(void) {
    char path[640];
    int ran = 0;
    if (g_wbrec.ntap && !g_wbrec.real->present_waits()) {
        // Metal: the copies are in BG3's own command buffer, which runs only after BG3 commits it, after the present
        // hook: nothing here can wait for them. They are read WBREC_LATE presents later (wbrec_present).
        if (!g_wbrec.late) { g_wbrec.late = WBREC_LATE; return; }
        ran = 1;
    } else if (g_wbrec.ntap && g_wbrec.queue) {
        if (!g_wbrec.tap_cmd) { g_wbrec.tap_cmd = g_wbrec.real->cmd_make(g_wbrec.queue); g_wbrec.tap_fence = g_wbrec.real->fence_make(0); }
        if (g_wbrec.tap_cmd && g_wbrec.tap_fence) {
            g_wbrec.real->fence_reset(g_wbrec.tap_fence);
            g_wbrec.real->cmd_begin(g_wbrec.tap_cmd);
            ran = g_wbrec.real->cmd_submit(g_wbrec.queue, g_wbrec.tap_cmd, g_wbrec.tap_fence) && g_wbrec.real->fence_wait(g_wbrec.tap_fence, 5000000000ull);
        }
    }
    snprintf(path, sizeof path, "%s/live", g_wbrec.dir);
    uint32_t written = 0;
    if (ran && wbrec_mkdir(path)) {
        for (uint32_t i = 0; i < g_wbrec.ntap; i++) {
            const void* px = g_wbrec.real->buf_map(g_wbrec.tap[i].buf);
            snprintf(path, sizeof path, "%s/live/%s.wbi", g_wbrec.dir, g_wbrec.tap[i].label);
            FILE* f = px ? fopen(path, "wb") : NULL;
            if (!f) continue;
            WbiHead head = {{0}, g_wbrec.tap[i].fmt, g_wbrec.tap[i].api_format, (uint16_t)g_wbrec.tap[i].w, (uint16_t)g_wbrec.tap[i].h, 1, 1, 1, 1};
            memcpy(head.magic, WBI_MAGIC, 4);
            fwrite(&head, sizeof head, 1, f);
            fwrite(px, wbrec_texel(g_wbrec.tap[i].fmt, g_wbrec.tap[i].api_format), (size_t)g_wbrec.tap[i].w * g_wbrec.tap[i].h, f);
            fclose(f);
            written++;
        }
    }
    WBREC_LOG("wbrec: taps: %u written of %u taken, %u not taken (a format without a reader, an image the recorder cannot name, or over %d)%s",
              written, g_wbrec.ntap, g_wbrec.taps_skipped, WBREC_MAX_TAPS, ran || !g_wbrec.ntap ? "" : "; the GPU's work could not be waited for (no queue of the layer's known), none written");
    for (uint32_t i = 0; i < g_wbrec.ntap; i++) g_wbrec.real->buf_free(g_wbrec.tap[i].buf);
    g_wbrec.ntap = 0;
}
// Asked for by the request file (tag "wbrec<name>"): the next present starts a recording named <name>.
static void wbrec_arm(const char* name) {
    (void)wbrec_gpu();
    if (!g_wbrec.cur) { WBREC_LOG("wbrec: the recorder is off (start BG3 with WOWBG3_WBREC=<folder>)"); return; }
    wbrec_lock();
    snprintf(g_wbrec.name, sizeof g_wbrec.name, "%s", name && *name ? name : "frame");
    for (char* c = g_wbrec.name; *c; c++) if (!((*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || *c == '-' || *c == '_' || *c == '.')) *c = '-';
    g_wbrec.armed = 1;
    wbrec_unlock();
    WBREC_LOG("wbrec: armed for %s", g_wbrec.name);
}
// At each present of BG3's, before the layer's own work on it. w, h: the picture's size.
static void wbrec_present(uint64_t image, uint32_t w, uint32_t h) {
    if (!g_wbrec.cur || !(g_wbrec.on || g_wbrec.armed || g_wbrec.late)) return;
    wbrec_lock();
    if (g_wbrec.late && !g_wbrec.on && --g_wbrec.late == 0) wbrec_taps_out();
    if (g_wbrec.on) {     // the frame ends here
        WbW x = {0};
        wbw_h(&x, image);
        wbrec_write(WBREC_X + WBX_PRESENT, x.p, x.n);
        free(x.p);
        fclose(g_wbrec.f); g_wbrec.f = NULL; g_wbrec.on = 0; g_wbrec.frames++;
        wbrec_taps_out();
        char path[600];
        snprintf(path, sizeof path, "%s/scene.json", g_wbrec.dir);
        FILE* j = fopen(path, "w");
        if (j) {
            fprintf(j, "{\"format\": \"WBREC %u\", \"name\": \"%s\", \"backend\": \"%s\", \"width\": %u, \"height\": %u, \"records\": %llu, \"blob_bytes\": %llu, "
                       "\"taps\": %u, \"inputs\": \"%s\"}\n", WBREC_VERSION, g_wbrec.name, g_wbrec.real->name, g_wbrec.width, g_wbrec.height,
                    (unsigned long long)g_wbrec.records, (unsigned long long)g_wbrec.bytes, g_wbrec.taps,
                    "calls and taps: what the calls read (BG3's images, the layer's own as they stood) is not captured by this recorder yet");
            fclose(j);
        }
        WBREC_LOG("wbrec: %s done: %llu records, %llu blob bytes, in %s", g_wbrec.name, (unsigned long long)g_wbrec.records, (unsigned long long)g_wbrec.bytes, g_wbrec.dir);
    } else if (g_wbrec.armed) {
        g_wbrec.armed = 0;
        char path[600];
        snprintf(g_wbrec.dir, sizeof g_wbrec.dir, "%s/%s", g_wbrec.root, g_wbrec.name);
        snprintf(path, sizeof path, "%s/blobs", g_wbrec.dir);
        if (!wbrec_mkdir(g_wbrec.root) || !wbrec_mkdir(g_wbrec.dir) || !wbrec_mkdir(path)) { WBREC_LOG("wbrec: cannot make %s (%d)", path, errno); wbrec_unlock(); return; }
        snprintf(path, sizeof path, "%s/frame.wbrec", g_wbrec.dir);
        if (!(g_wbrec.f = fopen(path, "wb"))) { WBREC_LOG("wbrec: cannot write %s (%d)", path, errno); wbrec_unlock(); return; }
        WbrecHead head = {{0}, WBREC_VERSION, WBREC_ENTRIES, w, h, 0};
        memcpy(head.magic, WBREC_MAGIC, 8);
        fwrite(&head, sizeof head, 1, g_wbrec.f);
        g_wbrec.records = 0; g_wbrec.bytes = 0; g_wbrec.taps = 0; g_wbrec.width = w; g_wbrec.height = h;
        g_wbrec.ntap = 0; g_wbrec.taps_skipped = 0; memset(g_wbrec.ctx, 0, sizeof g_wbrec.ctx);
        g_wbrec.on = 1;
        wbrec_preamble();
    }
    wbrec_unlock();
}
// A pass of BG3's begins on a command context (a host's shared event): its attachments' images and the state each
// is in when the pass has ended (api_state as in wb_attach; 0 unknown). Draws of the layer's inside it are tapped
// when it ends.
static void wbrec_host_pass_begin(uint64_t cmd, const uint64_t* imgs, const int32_t* fin, uint32_t n, uint32_t w, uint32_t h) {
    if (!g_wbrec.on) return;
    wbrec_lock();
    __typeof__(&g_wbrec.ctx[0]) x = g_wbrec.on ? wbrec_ctx(cmd, 1) : NULL;
    if (x) {
        x->host_open = 1; x->host_drew = 0; x->host_n = n > 8 ? 8 : n; x->label[0] = 0;
        WbW r = {0};
        wbw_h(&r, cmd); wbw_u32(&r, x->host_n);
        for (uint32_t k = 0; k < x->host_n; k++) {
            x->host_img[k] = imgs[k]; x->host_state[k] = fin[k] >= 0 ? (uint32_t)fin[k] + 1 : 0;
            wbw_h(&r, imgs[k]); wbw_u32(&r, x->host_state[k]);
        }
        wbw_u32(&r, w); wbw_u32(&r, h);
        wbrec_emit(WBREC_X + WBX_HOST_PASS, &r);
        free(r.p);
    }
    wbrec_unlock();
}
// It has ended (BG3's own end is recorded; the layer's own passes on this context come after).
static void wbrec_host_pass_end(uint64_t cmd) {
    if (!g_wbrec.on) return;
    wbrec_lock();
    __typeof__(&g_wbrec.ctx[0]) x = g_wbrec.on ? wbrec_ctx(cmd, 0) : NULL;
    if (x && x->host_open) {
        x->host_open = 0;
        WbW r = {0};
        wbw_h(&r, cmd);
        wbrec_emit(WBREC_X + WBX_HOST_PASS_END, &r);
        free(r.p);
        for (uint32_t k = 0; x->host_drew && k < x->host_n; k++) {
            wb_host_img hi;
            if (x->host_img[k] && x->host_state[k] && g_wbrec.real->host_img(x->host_img[k], &hi))
                wbrec_tap((wb_cmd)cmd, 0, x->host_img[k], WB_ST_UNDEFINED, x->host_state[k], hi.w, hi.hgt, (uint32_t)hi.fmt, hi.api_format, x->label);
            else g_wbrec.taps_skipped++;
        }
    }
    wbrec_unlock();
}
__attribute__((unused)) static void wbrec_host_submit(wb_cmd c) {
    if (!g_wbrec.on) return;
    wbrec_lock();
    if (g_wbrec.on) { WbW w = {0}; wbw_h(&w, (uint64_t)c); wbrec_emit(WBREC_X + WBX_SUBMIT, &w); free(w.p); }
    wbrec_unlock();
}
// Shader names for the recording's pipelines: {array, "its name"} of every SPIR-V array the layer has.
__attribute__((unused)) static void wbrec_names(const void* table, uint32_t n) { g_wbrec.names = table; g_wbrec.nnames = n; }
// At load, before the layer makes anything through the table. root: where recordings go (NULL or "": stay off).
static void wbrec_init(const char* root) {
    if (!root || !*root || g_wbrec.cur) return;
    g_wbrec.real = wbrec_backend();
    g_wbrec.table = *g_wbrec.real;
    wbrec_fill_table(&g_wbrec.table);
    snprintf(g_wbrec.root, sizeof g_wbrec.root, "%s", root);
    g_wbrec.cur = &g_wbrec.table;
    WBREC_LOG("wbrec: recorder on (%s backend), recordings go to %s", g_wbrec.real->name, g_wbrec.root);
}
