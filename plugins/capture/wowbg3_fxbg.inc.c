// fx-route prototype (not for release): WoW's picture as the background of BG3's own effects pass.
// Word "fxbg" (with "ground surf"); "fxcal": the same pass draws a grey ramp, to measure BG3's display
// chain from BG3's own output. See AI Context/fx-route-comparison.md.
#include "wowbg3_fxbg_spv.h"
#include "wowbg3_fxfog_spv.h"
#include "wowbg3_bare_spv.h"
#include "wowbg3_post_spv.h"
#include "wowbg3_postcas_spv.h"
#include "wowbg3_ovl_spv.h"
#include "wowbg3_blmask_spv.h"
#include "wowbg3_blcut_spv.h"
#define FB_IMGS 8
static pthread_mutex_t g_fbt_m = PTHREAD_MUTEX_INITIALIZER;  // g_fbg.t and g_bare.t (patch35)
// BG3's G-buffer (normal, albedo, surface, its fourth target) for the feed and the mask: views of the plugin's own, of
// the images BG3's G-buffer pass has now (ground_pass: g_gb_*), an image a view, forgotten when BG3 destroys the image.
// They used to be read through BG3's own views, remembered from its lighting pass. BG3 rebuilds its G-buffer whenever
// its passes change (Shift's highlights, an armed ability), and the frame after still read the remembered view: of
// an image that was gone or held something else by then. That frame's "albedo" was taken for decals all over WoW's
// ground: a frame of purple, green or far too bright ground and wrong-coloured sight cones at every Shift press
// (a play report: "holding Shift the colours switch for a few frames and then back").
// BG3's lighting, forward passes and composite all sample its G-buffer in the state a shader reads an image in, which
// is what a view of ours in a set of ours is bound in.
#define GBV_N 16
static struct { uint64_t img; wb_view view; } g_gbv[GBV_N];
static wb_view gbv_view(uint64_t img) {  // takes g_fbt_m
    if (!img) return 0;
    wb_view v = 0;
    pthread_mutex_lock(&g_fbt_m);
    int slot = -1;
    for (int i = 0; i < GBV_N && slot < 0; i++) if (g_gbv[i].img == img) slot = i;
    if (slot >= 0) v = g_gbv[slot].view;
    else {
        for (int i = 0; i < GBV_N && slot < 0; i++) if (!g_gbv[i].img) slot = i;
        wb_host_img hi;
        static uint64_t made, full;
        if (slot < 0) { if (full++ % 600 == 0) logf_("gbuffer: no room for a view of image %llx (%llu times): BG3 keeps more than %d G-buffer images alive", (unsigned long long)img, (unsigned long long)full, GBV_N); }
        else if (GPU->host_img(img, &hi)) {
            if ((g_gbv[slot].view = GPU->host_view(img, 0, 0))) {
                g_gbv[slot].img = img; v = g_gbv[slot].view;
                if (++made <= 12 || made % 50 == 0) logf_("gbuffer: own view of BG3's image %llx (format %u, %ux%u), %llu made so far", (unsigned long long)img, hi.api_format, hi.w, hi.hgt, (unsigned long long)made);
            }
        }
    }
    pthread_mutex_unlock(&g_fbt_m);
    return v;
}
// Images of the plugin's own that BG3's scene size has outgrown (a resolution changed, upscaling switched on or off): freed
// once the GPU is past every command buffer that could still use them (FB_RETIRE presents later), never at once. The
// queue grows with what is retired: one size change retires 36 to 40 images and views at once (wdbloom 7, the surfaces'
// slots 18 and copies 8, wdfog, wdpostcas, the wdepth mask, G-buffer standbys), more than a fixed ring of 32 held, and a
// full ring forgot the rest (a leak per size change, worst while a window is dragged).
#define FB_RETIRE 8
typedef struct { SfImg i; wb_view view; uint64_t at; } FbRetired;
static FbRetired* g_retire;
static uint32_t g_nretire, g_capretire, g_retire_peak;
static uint64_t g_retire_freed, g_retire_lost;
static pthread_mutex_t g_retire_m = PTHREAD_MUTEX_INITIALIZER;
// Under g_retire_m. 0 only when no memory is left for the queue (the item is then kept: logged, counted).
static int fb_retire_push(const SfImg* i, wb_view view) {
    if (g_nretire == g_capretire) {
        const uint32_t cap = g_capretire ? g_capretire * 2 : 64;
        FbRetired* q = realloc(g_retire, cap * sizeof *q);
        if (!q) {
            if (g_retire_lost++ % 100 == 0) logf_("fxbg: no memory to queue a retired image (%u waiting): it is kept (%llu so far)", g_nretire, (unsigned long long)g_retire_lost);
            return 0;
        }
        g_retire = q; g_capretire = cap;
    }
    FbRetired* r = &g_retire[g_nretire++];
    memset(r, 0, sizeof *r);
    if (i) r->i = *i;
    r->view = view;
    r->at = __atomic_load_n(&g_req.presents, __ATOMIC_RELAXED);
    if (g_nretire > g_retire_peak) g_retire_peak = g_nretire;
    return 1;
}
static void fb_retire(SfImg* i) {
    if (!i->img) return;
    pthread_mutex_lock(&g_retire_m);
    fb_retire_push(i, 0);
    pthread_mutex_unlock(&g_retire_m);
    memset(i, 0, sizeof *i);
}
// A view of ours of an image of BG3's (may be none), the same way. (A pass's framebuffer over it is the backend's and
// goes with the view.)
static void fb_retire_view(wb_view view) {
    if (!view) return;
    pthread_mutex_lock(&g_retire_m);
    fb_retire_push(NULL, view);
    pthread_mutex_unlock(&g_retire_m);
}
static void fb_retire_sweep(void) {  // at a present
    const uint64_t pr = __atomic_load_n(&g_req.presents, __ATOMIC_RELAXED);
    uint32_t freed = 0;
    pthread_mutex_lock(&g_retire_m);
    uint32_t keep = 0;
    for (uint32_t j = 0; j < g_nretire; j++) {
        FbRetired* r = &g_retire[j];
        if (pr - r->at <= FB_RETIRE) { g_retire[keep++] = *r; continue; }
        if (r->i.img) wimg_free(&r->i);
        if (r->view) GPU->view_free(r->view);
        freed++;
    }
    g_nretire = keep;
    if (freed) {
        g_retire_freed += freed;
        static uint64_t lines;
        if (++lines <= 12 || lines % 50 == 0)
            logf_("fxbg: %u retired images and views freed %u presents after they were retired (%u still waiting, %llu freed so far, at most %u waiting at once)",
                  freed, FB_RETIRE, keep, (unsigned long long)g_retire_freed, g_retire_peak);
    }
    pthread_mutex_unlock(&g_retire_m);
}
static uint8_t g_fb_dead[FB_IMGS + 4];   // patch36 (fbstale): slot whose image BG3 destroyed, view kept
static uint64_t g_fb_stale[2], g_fb_dead_n;  // draws through a dead slot: feed, wdbare; destroys seen
static void fb_stale_note(int bare, int slot) {
    if (!g_fb_dead[bare ? FB_IMGS + slot : slot]) return;
    uint64_t n = ++g_fb_stale[bare];
    if (n <= 10 || n % 300 == 0) logf_("fbstale: %s drew through the view of an image BG3 destroyed (slot %d), %llu such draws", bare ? "wdbare" : "feed", slot, (unsigned long long)n);
}
static wb_view wd_mask_view(void);
// wdjit: BG3's TAA jitter (NDC, y down) of the frame recorded at a present, from wd_draw's G-buffer camera.
static struct { uint64_t p; float j[2]; } g_jit[8];
static uint64_t g_jit_used, g_jit_missing, g_jit_dp[5]; static float g_jit_last[2];
// The feed's descriptor sets: a ring, each draw taking the next and writing all of it. Two sets rewritten in place
// were still in use by BG3's frames in flight (a set updated while a command buffer used it: Nvidia's driver lost
// its state); 16 outlast the frames BG3 keeps in flight, as the fog's ring does.
#define FBG_SETS 16
static struct {
    int ready, failed;
    wb_layout layout; wb_pipe pipe;
    wb_set set[FBG_SETS]; uint32_t ring;
    struct { uint64_t img; wb_view view; } t[FB_IMGS];
    uint64_t fed_present, fed_img; uint64_t feeds, refused, nowow; uint64_t fedp[3], fedi[3], fogs;
    WBuf tbuf; float* tmap; struct timespec tseen; int thave;
    uint64_t ebuf[2], eoff[2]; int etype[2];
    wb_sampler asmp;
} g_fbg;
#define WB_PRESENTS() __atomic_load_n(&g_req.presents, __ATOMIC_RELAXED)
#define WB_PLAN_SEQ() g_tav.seq
#define WB_PLAN_CENTRE() g_tav.centre
#define WB_PLAN_WOW() g_tav.wow
// The figures in WoW's shade (wowbg3_shade.inc.c): their places and levels; how many.
static int fb_shade_get(float at[SHD_MAX][3], float level[SHD_MAX]) {
    pthread_mutex_lock(&g_shd.m);
    const int n = g_shd.n;
    memcpy(at, g_shd.at, sizeof g_shd.at); memcpy(level, g_shd.level, sizeof g_shd.level);
    pthread_mutex_unlock(&g_shd.m);
    return n;
}
#define WB_SHADE_GET(at, level) fb_shade_get(at, level)
#define WB_FIGURES_GET(at, level) fb_shade_get(at, level)
#include "wowbg3_feed.inc.c"  // FB_PC, FB_TAB..FB_TAIL, WoW's ambient, fog and lights for the feed, its push constants
// patch60: BG3's eye state, where its adaptation writes it.
#define WDX_METER 0x7387a4a6b28ed0d9ull
#define WDX_ADAPT 0x1f20b342cda3d311ull
#define WDX_WANT (g_cc.wdevref > 0.0f)  // patch61: the feed's wdevref
static struct {
    WBuf cur, held; int cur_ok, held_ok, made_fail; float held_e;
    uint64_t out_res, out_off, in_res, in_off, n, skipped; uint32_t maxw;
    uint32_t w_now, w_last;  // the widest meter input since the last present, and in the present before (wdx_present)
    FILE* csv; uint64_t csv_last;
    struct { uint64_t key; uint32_t set, bind; } seen[64]; int nseen;
} g_wdx;
static __thread wb_cmd t_wdx_cb; static __thread uint32_t t_wdx_mw, t_wdx_mh; static __thread uint64_t t_wdx_key;
static void wdx_dispatch_pre(wb_cmd cb) {
    t_wdx_key = 0;
    if (!GPU->host_bound(cb, 1) || !GPU->host_pipe(1)) return;
    const uint64_t key = GPU->host_shader(1, WB_STAGE_COMPUTE);
    if (!key) return;
    t_wdx_key = key;
    if (key != WDX_METER) return;
    wb_host_img im;
    const int have = GPU->host_img(host_slot_img(1, 1, 1), &im);  // the HDR target the meter reads
    t_wdx_cb = cb; t_wdx_mw = have ? im.w : 0; t_wdx_mh = have ? im.hgt : 0;
    // The main view's meter reads the widest HDR target of the frame. The widest of this present and the one before, not of
    // the session: it was the widest ever, so after the scene got narrower (a lower resolution, upscaling on, a lower
    // upscaling quality) every adaptation was skipped as "not the main view", the feed kept BG3's eye state from before
    // the change, and WoW's picture brightened and darkened with BG3's eye from then on.
    if (have && im.w > g_wdx.w_now) g_wdx.w_now = im.w;
    { const uint32_t m = g_wdx.w_now > g_wdx.w_last ? g_wdx.w_now : g_wdx.w_last; if (m) g_wdx.maxw = m; }
    if (g_cc.wdexplog) {
        static uint64_t nm;
        wb_host_slot s2 = {0};
        const int h2 = GPU->host_slot(1, 1, 2, &s2);
        if (nm++ < 4 || nm % 1800 == 0) logf_("wdexplog: meter %llu reads %ux%u, state %llx+%llu (type %d range %llu)", (unsigned long long)nm, t_wdx_mw, t_wdx_mh,
                                              (unsigned long long)s2.res, (unsigned long long)s2.off, h2 ? (int)s2.api_kind : -1, (unsigned long long)s2.range);
    }
}
static void wdx_dispatch_after(wb_cmd cb) {
    const wb_cmd c = cb;
    if (t_wdx_key != WDX_ADAPT || !GPU->host_bound(cb, 1)) return;
    if (!(g_cc.wdexplog || g_cc.wdexp > 0.0f || WDX_WANT)) return;
    wb_host_slot so_ = {0}, si_ = {0};
    const wb_host_slot* so = GPU->host_slot(1, 1, 1, &so_) ? &so_ : NULL;
    const wb_host_slot* si = GPU->host_slot(1, 1, 2, &si_) ? &si_ : NULL;
    if (!so || !so->res) return;
    const uint64_t oo = so_.off, oi = si_.off;
    // Only the main view's eye: its meter ran in this command buffer on the widest HDR target seen.
    if (t_wdx_cb != cb || !t_wdx_mw || t_wdx_mw < g_wdx.maxw) { if (g_wdx.skipped++ < 4) logf_("wdexplog: an adaptation not on the main view skipped (meter %ux%u, widest %u)", t_wdx_mw, t_wdx_mh, g_wdx.maxw); return; }
    if (!g_wdx.cur_ok && !g_wdx.made_fail) {
        if (wbuf_fit(&g_wdx.cur, 32, WB_BUF_UNIFORM | WB_BUF_STORAGE | WB_BUF_COPY_DST | WB_BUF_HOST)) g_wdx.cur_ok = 1;
        else { g_wdx.made_fail = 1; logf_("wdexplog: own state buffer not made"); return; }
        memset(wbuf_map(&g_wdx.cur), 0, 32);
    }
    g_wdx.out_res = so->res; g_wdx.out_off = oo; g_wdx.in_res = si ? si->res : 0; g_wdx.in_off = oi; g_wdx.n++;
    GPU->barrier_all(c, WB_ST_COPY_DST);  // BG3's adaptation wrote its state: seen by the copies
    if (g_cc.wdexp > 0.0f) {  // the hold: all three values where BG3's adaptation wrote them
        if (!g_wdx.held_ok) g_wdx.held_ok = wbuf_fit(&g_wdx.held, 16, WB_BUF_COPY_SRC | WB_BUF_HOST);
        if (g_wdx.held_ok) {
            if (g_wdx.held_e != g_cc.wdexp) {  // a new value only when the word changes
                float e = g_cc.wdexp, v[4] = {e, 1.0f / e, log2f(1.0f / (1.2f * e)), -8.0f};
                memcpy(wbuf_map(&g_wdx.held), v, sizeof v); g_wdx.held_e = e;
                logf_("wdexp: holding BG3's eye at EV %g (%g, %g) after its adaptation", v[2], v[0], v[1]);
            }
            GPU->copy_buf_host(c, g_wdx.held.b, 0, so->res, oo, 12);
            GPU->barrier_all(c, WB_ST_COPY_SRC);
        }
    } else g_wdx.held_e = 0.0f;
    GPU->copy_host_buf(c, so->res, oo, g_wdx.cur.b, 0, 24);  // BG3's newest state into ours (read by the feed of the next frame, in queue order)
    GPU->barrier_all(c, WB_ST_UNDEFINED);
    if (g_cc.wdexplog) {
        float u[4] = {0}; int ok = host_slot_copy(1, 1, 3, u, 16);
        const float* c = (const float*)wbuf_map(&g_wdx.cur);  // a frame or two old on the CPU: a log, not a control
        if (g_wdx.n <= 4 || g_wdx.n % 300 == 0)
            logf_("wdexplog: adaptation %llu out %llx+%llu (type %d) in %llx+%llu; window %g..%g compensation %g speed %g (%s); state %g %g EV %g %g",
                  (unsigned long long)g_wdx.n, (unsigned long long)so->res, (unsigned long long)oo, (int)so->api_kind, (unsigned long long)g_wdx.in_res, (unsigned long long)oi,
                  u[0], u[1], u[2], u[3], ok ? "read" : "not mapped", c[0], c[1], c[2], c[3]);
        if (!g_wdx.csv) { g_wdx.csv = fopen(outp("/wdev.csv"), "a"); if (g_wdx.csv) fprintf(g_wdx.csv, "present,ev,ev_min,ev_max,comp,speed\n"); }
        if (g_wdx.csv && g_req.presents != g_wdx.csv_last) { g_wdx.csv_last = g_req.presents; fprintf(g_wdx.csv, "%llu,%.4f,%g,%g,%g,%g\n", (unsigned long long)g_req.presents, c[2], u[0], u[1], u[2], u[3]); if (g_wdx.n % 60 == 0) fflush(g_wdx.csv); }
    }
}
// At each present: the meter widths seen move one present back (wdx_dispatch_pre takes the wider of the two windows).
static void wdx_present(void) {
    g_wdx.w_last = g_wdx.w_now;
    g_wdx.w_now = 0;
}
// Every pipeline that binds the eye state's buffer near its offset (who reads BG3's exposure on the GPU), once per key/set/binding.
static void wdx_readers(wb_cmd cb, int compute) {
    if (!g_wdx.out_res || g_wdx.nseen >= 64) return;
    if (!GPU->host_bound(cb, compute) || !GPU->host_pipe(compute)) return;
    const uint64_t key = GPU->host_shader(compute, compute ? WB_STAGE_COMPUTE : WB_STAGE_FRAGMENT), key2 = compute ? 0 : GPU->host_shader(0, WB_STAGE_VERTEX);
    for (uint32_t s = 0; s < 8; s++) {
        for (uint32_t b = 0; b < WB_HOST_SLOTS; b++) {
            wb_host_slot hs;
            if (!GPU->host_slot(compute, s, b, &hs)) continue;
            const wb_host_slot* sl = &hs;
            if (!sl->res || (sl->res != g_wdx.out_res && sl->res != g_wdx.in_res)) continue;
            const uint64_t off = hs.off, rng = hs.range;
            int hit_out = sl->res == g_wdx.out_res && g_wdx.out_off >= off && g_wdx.out_off < off + rng;
            int hit_in = sl->res == g_wdx.in_res && g_wdx.in_off >= off && g_wdx.in_off < off + rng;
            int dup = 0;
            for (int k = 0; k < g_wdx.nseen; k++) dup |= g_wdx.seen[k].key == key && g_wdx.seen[k].set == s && g_wdx.seen[k].bind == b;
            if (dup || g_wdx.nseen >= 64) continue;
            g_wdx.seen[g_wdx.nseen].key = key; g_wdx.seen[g_wdx.nseen].set = s; g_wdx.seen[g_wdx.nseen].bind = b; g_wdx.nseen++;
            logf_("wdexplog: reader %s %llx%s%llx set %u binding %u type %d at %llx+%llu range %llu: %s (last out %llx+%llu, in %llx+%llu)", compute ? "cs" : "fs",
                  (unsigned long long)key, compute ? "" : " vs ", (unsigned long long)key2, s, b, (int)sl->api_kind, (unsigned long long)sl->res, (unsigned long long)off,
                  (unsigned long long)sl->range, hit_out ? "covers the last state written" : hit_in ? "covers the last state read" : "same buffer, elsewhere",
                  (unsigned long long)g_wdx.out_res, (unsigned long long)g_wdx.out_off, (unsigned long long)g_wdx.in_res, (unsigned long long)g_wdx.in_off);
        }
    }
}
static int fb_make(void) {
    if (g_fbg.ready) return 1;
    if (g_fbg.failed) return 0;
    g_fbg.failed = 1;
    // 0 WoW's frame, 1 and 2 BG3's eye state (storage buffers, as BG3's exposure pass binds them; offsets given at the
    // bind), 3 the colour table, 4 to 7 storage images
    // (the wdepth mask, the fog's S/T, what the feed wrote, WoW's own colour), 8 to 10 BG3's G-buffer albedo, eye depth
    // and normal through a nearest, clamped sampler.
    const wb_binding b[11] = {{10, WB_BIND_TEXTURE_SAMPLER, WB_STAGE_FRAGMENT, 1}, {8, WB_BIND_TEXTURE_SAMPLER, WB_STAGE_FRAGMENT, 1}, {9, WB_BIND_TEXTURE_SAMPLER, WB_STAGE_FRAGMENT, 1},
        {5, WB_BIND_STORAGE_IMAGE, WB_STAGE_FRAGMENT, 1}, {0, WB_BIND_STORAGE, WB_STAGE_FRAGMENT, 1},
        {1, WB_BIND_STORAGE_DYN, WB_STAGE_FRAGMENT, 1}, {2, WB_BIND_STORAGE_DYN, WB_STAGE_FRAGMENT, 1},
        {3, WB_BIND_STORAGE, WB_STAGE_FRAGMENT, 1},
        {4, WB_BIND_STORAGE_IMAGE, WB_STAGE_FRAGMENT, 1}, {6, WB_BIND_STORAGE_IMAGE, WB_STAGE_FRAGMENT, 1},
        {7, WB_BIND_STORAGE_IMAGE, WB_STAGE_FRAGMENT, 1}};
    const wb_layout_desc ld = {.b = b, .n = 11, .push_bytes = FB_PC, .push_stages = WB_STAGE_FRAGMENT};
    if (!(g_fbg.layout = GPU->layout_make(&ld))) return 0;
    if (!(g_fbg.asmp = GPU->sampler_make(0, 1))) return 0;
    // WoW's pixel replaces what BG3 lit there (alpha 1), and on BG3's own pixels WoW's ambient is added to BG3's
    // light (alpha 0): source + destination x (1 - source alpha). Word "fxbgmax": the brighter of the two instead.
    const wb_pipe_desc pd = {
        .vs = {wowbg3_surf_alb_vert, sizeof wowbg3_surf_alb_vert, NULL, "main"}, .fs = {wowbg3_fxbg_frag, sizeof wowbg3_fxbg_frag, NULL, "main"},
        .topo = WB_TOPO_TRIANGLES, .cull_back = 0, .front_ccw = 1,
        .out = {{.blend = 1, .src_c = WB_BF_ONE, .dst_c = g_cc.fxbgmax ? WB_BF_ONE : WB_BF_ONE_MINUS_SRC_ALPHA, .op_c = g_cc.fxbgmax ? WB_BOP_MAX : WB_BOP_ADD,
                 .src_a = WB_BF_ONE, .dst_a = WB_BF_ZERO, .op_a = WB_BOP_ADD, .write_mask = 0x7}}, .nout = 1,
        .layout = g_fbg.layout, .target = {.color = {WB_FMT_RG11B10F}, .ncolor = 1, .samples = 1}};
    if (!(g_fbg.pipe = GPU->pipe_make(&pd))) return 0;
    for (int k = 0; k < FBG_SETS; k++) if (!(g_fbg.set[k] = GPU->set_make(g_fbg.layout))) return 0;
    if (!wbuf_fit(&g_fbg.tbuf, (FB_TAB + FB_TAIL) * sizeof(float), WB_BUF_STORAGE | WB_BUF_HOST)) return 0;
    g_fbg.tmap = (float*)wbuf_map(&g_fbg.tbuf);
    for (int k = 0; k < FBG_SETS; k++) {
        const wb_write wr = {.binding = 3, .kind = WB_BIND_STORAGE, .buf = g_fbg.tbuf.b};
        GPU->set_write(g_fbg.set[k], &wr, 1);
    }
    g_fbg.ready = 1; g_fbg.failed = 0;
    logf_("fxbg: ready");
    return 1;
}

// wdfog: the composite's own atmosphere inputs, read from BG3's bound sets at its draw (recording thread).
#define FOG_FS 0x54fb164bcf9f7fe8ull
// The same composite with Subsurface Scattering off (BG3's lowest quality preset turns it off): another permutation of the
// shader, the same inputs (set 1: depth, forward target, the two lighting buffers). Not known before, the plugin made none of
// its classes under it, and WoW's pixels were classed by a frame long gone (2026-11-12, every video option).
#define FOG_FS_NOSSS 0xc05e629d82e8426aull
// Other fog-quality and SSS permutations have keys of their own (the Mac game names two: DeferredFog_Cubic_PS and
// DeferredFog_Trilinear_PS; on Vulkan only the two above are listed). A fragment shader not listed is taken as the
// composite by its shape, decided once per key at its first draw: one target, BG3's lighting format (RG11B10F) at the
// scene's size, a 3D texture (the froxel volume) at set 1 binding 21 and textures at set 1 bindings 0 and 1 (depth,
// forward target). Each key taken so is named once.
static struct { pthread_mutex_t m; uint64_t key[32]; uint8_t yes[32]; int n; } g_cshape = {.m = PTHREAD_MUTEX_INITIALIZER};
static int composite_shape_now(void) {
    wb_host_img ti, fi;
    wb_host_slot s0, s1, s21;
    if (t_pass_n != 1 || !t_pass_img0 || !GPU->host_img(t_pass_img0, &ti) || ti.fmt != WB_FMT_RG11B10F || ti.w != SCENE_W || ti.hgt != SCENE_H) return 0;
    if (!GPU->host_slot(0, 1, 0, &s0) || s0.kind != WB_BIND_TEXTURE || !s0.res) return 0;
    if (!GPU->host_slot(0, 1, 1, &s1) || s1.kind != WB_BIND_TEXTURE || !s1.res) return 0;
    if (!GPU->host_slot(0, 1, 21, &s21) || s21.kind != WB_BIND_TEXTURE || !s21.res) return 0;
    return GPU->host_img(GPU->host_view_img(s21.res), &fi) && fi.depth > 1;
}
static int composite_fs(uint64_t k) {
    if (k == FOG_FS || k == FOG_FS_NOSSS) return 1;
    if (!k) return 0;
    pthread_mutex_lock(&g_cshape.m);
    for (int i = 0; i < g_cshape.n; i++)
        if (g_cshape.key[i] == k) { const int y = g_cshape.yes[i]; pthread_mutex_unlock(&g_cshape.m); return y; }
    pthread_mutex_unlock(&g_cshape.m);
    const int y = composite_shape_now();  // (host queries outside the lock: they take the trace lock)
    pthread_mutex_lock(&g_cshape.m);
    int known = 0;
    for (int i = 0; i < g_cshape.n; i++) known |= g_cshape.key[i] == k;
    if (!known && g_cshape.n < 32) { g_cshape.key[g_cshape.n] = k; g_cshape.yes[g_cshape.n] = (uint8_t)y; g_cshape.n++; }
    pthread_mutex_unlock(&g_cshape.m);
    if (y && !known) logf_("wdfog: fragment shader %016llx taken as BG3's lighting composite by its shape (one RG11B10F target at the scene's size %ux%u, a froxel volume at set 1 binding 21): a permutation not listed", (unsigned long long)k, SCENE_W, SCENE_H);
    return y;
}

#define BARE_FS 0x11129c8f138629e1ull  // BG3's last pass on its lighting buffer (second skin-diffusion pass), which renders into it
#define TAA_FS 0x415d66f480407a17ull  // BG3's TAA resolve (wdpost)
#define CLD_FS 0x2ae2e7a50880c0bbull  // BG3's clouds, composited into its forward target after the sky pass
// The descriptor sets of the plugin's own passes: a ring per pass, each set stamped with the present it was last written
// at and written again only when that is more than FB_RETIRE presents ago, when the GPU is past every command buffer
// that bound it (the rule fb_retire frees images by). The rings were 8 sets taken in turn with no such check: BG3's sight
// overlay (Shift held, Hide) adds 3 to 6 overlay passes a frame, so a ring went round in under 2 frames and a pass the
// GPU had not run yet read another pass's images (a play report: pink, speckled ground and teal blocks while Shift was
// held, clean whenever a capture made the CPU wait for the GPU). 128 sets go round in well over FB_RETIRE presents;
// should one still be busy, that pass is left out for the frame and counted, never drawn with another pass's inputs.
// Passes are recorded on several threads, so a set is taken under a lock.
#define FOG_SETS 128
static pthread_mutex_t g_ds_m = PTHREAD_MUTEX_INITIALIZER;
static wb_set ds_take(wb_set* sets, uint64_t* at, uint32_t* ring, const char* who) {
    const uint64_t pr = __atomic_load_n(&g_req.presents, __ATOMIC_RELAXED) + 1;  // 0 in `at`: never written
    wb_set s = 0;
    uint64_t ago = 0;
    pthread_mutex_lock(&g_ds_m);
    const uint32_t k = (*ring)++ % FOG_SETS;
    if (!at[k] || pr - at[k] > FB_RETIRE) { at[k] = pr; s = sets[k]; }
    else ago = pr - at[k];
    pthread_mutex_unlock(&g_ds_m);
    if (!s) {
        static uint64_t busy;
        if (__atomic_fetch_add(&busy, 1, __ATOMIC_RELAXED) % 600 == 0)
            logf_("descriptor sets: %s's set %u still in use (written %llu presents ago): its pass left out (%llu times)",
                  who, k, (unsigned long long)ago, (unsigned long long)busy);
    }
    return s;
}
static struct {
    int ready, failed; wb_layout layout; wb_pipe pipe;
    wb_set set[FOG_SETS]; uint64_t at[FOG_SETS]; uint32_t ring; uint64_t refused;
    SfImg st; uint32_t stw, sth, stfw, stfh; int stfail; wb_pipe pipest;
} g_fog;
static __thread struct { wb_host_slot dep, frox, samp, u30, u4, b1, b2, b3; uint64_t o30, o4; } t_fogd;
static const wb_shader FOG_VS = {wowbg3_surf_alb_vert, sizeof wowbg3_surf_alb_vert, NULL, "main"};
static const wb_shader FOG_FRAG = {wowbg3_fxfog_frag, sizeof wowbg3_fxfog_frag, NULL, "main"};
static int fog_make(void) {
    if (g_fog.ready) return 1;
    if (g_fog.failed) return 0;
    g_fog.failed = 1;
    // 0 WoW's frame, 1 and 2 BG3's eye state (offsets given at the bind), 3 the colour table, 4 the wdepth mask,
    // 5 and 6 BG3's depth and froxels, 7 its sampler, 8 and 9 its fog blocks, 10 to 12 the composite's own inputs.
    const wb_binding b[13] = {{10, WB_BIND_TEXTURE, WB_STAGE_FRAGMENT, 1}, {11, WB_BIND_TEXTURE, WB_STAGE_FRAGMENT, 1},
        {12, WB_BIND_TEXTURE, WB_STAGE_FRAGMENT, 1}, {0, WB_BIND_STORAGE, WB_STAGE_FRAGMENT, 1},
        {1, WB_BIND_STORAGE_DYN, WB_STAGE_FRAGMENT, 1}, {2, WB_BIND_STORAGE_DYN, WB_STAGE_FRAGMENT, 1},
        {3, WB_BIND_STORAGE, WB_STAGE_FRAGMENT, 1}, {4, WB_BIND_STORAGE_IMAGE, WB_STAGE_FRAGMENT, 1},
        {5, WB_BIND_TEXTURE, WB_STAGE_FRAGMENT, 1}, {6, WB_BIND_TEXTURE, WB_STAGE_FRAGMENT, 1},
        {7, WB_BIND_SAMPLER, WB_STAGE_FRAGMENT, 1}, {8, WB_BIND_UNIFORM, WB_STAGE_FRAGMENT, 1},
        {9, WB_BIND_UNIFORM, WB_STAGE_FRAGMENT, 1}};
    const wb_layout_desc ld = {.b = b, .n = 13, .push_bytes = FB_PC, .push_stages = WB_STAGE_FRAGMENT};
    if (!(g_fog.layout = GPU->layout_make(&ld))) return 0;
    // Added to the composite's output (blend constant 1); the calibration ramp replaces it (constant 0).
    const wb_pipe_desc pd = {
        .vs = FOG_VS, .fs = FOG_FRAG, .topo = WB_TOPO_TRIANGLES, .cull_back = 0, .front_ccw = 1,
        .out = {{.blend = 1, .src_c = WB_BF_ONE, .dst_c = WB_BF_CONSTANT_COLOR, .op_c = WB_BOP_ADD, .src_a = WB_BF_ONE, .dst_a = WB_BF_ZERO, .op_a = WB_BOP_ADD, .write_mask = 0x7}}, .nout = 1,
        .layout = g_fog.layout, .target = {.color = {WB_FMT_RG11B10F}, .ncolor = 1, .samples = 1}};
    if (!(g_fog.pipe = GPU->pipe_make(&pd))) return 0;
    for (int i = 0; i < FOG_SETS; i++) if (!(g_fog.set[i] = GPU->set_make(g_fog.layout))) return 0;
    g_fog.ready = 1; g_fog.failed = 0;
    logf_("wdfog: ready");
    return 1;
}

// The S/T image (RGBA16F at the target's size: BG3's in-scatter, its transmittance) and the fog pass that writes it.
// The plugin's images a pixel of BG3's scene (fog_st, bl_imgs) are made at the scene's first feed and again when its size
// changes (the resolution, the upscaler or its quality). BG3 records on several threads, so two feeds can reach this at once;
// one lock makes and swaps them. The new images are made beside the old and only then put in place: a thread reading a
// handle never sees one half made or cleared, and the old ones are retired (freed some presents later).
static pthread_mutex_t g_mk_m = PTHREAD_MUTEX_INITIALIZER;
static int fog_st(wb_cmd c, uint32_t w, uint32_t h) {
    pthread_mutex_lock(&g_mk_m);
    int ok = 0;
    if (g_fog.st.img && g_fog.stw == w && g_fog.sth == h) { ok = 1; goto out; }
    if (g_fog.stfail && g_fog.stfw == w && g_fog.stfh == h) goto out;
    SfImg n = {0};
    if (!wimg_make(&n, WB_FMT_RGBA16F, w, h, WB_USE_STORAGE | WB_USE_COLOR | WB_USE_COPY_DST)) {
        g_fog.stfail = 1; g_fog.stfw = w; g_fog.stfh = h; goto out;
    }
    const float one[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    GPU->barrier_img(c, n.img, WB_ST_UNDEFINED, WB_ST_COPY_DST);
    GPU->clear_img(c, n.img, one);
    GPU->barrier_img(c, n.img, WB_ST_COPY_DST, WB_ST_SHADER_READ);
    if (g_fog.st.img) {  // the S/T pass's framebuffer is the backend's: it goes when the old view is freed
        logf_("wdfog: BG3's scene is %ux%u now (was %ux%u): the S/T image made again", w, h, g_fog.stw, g_fog.sth);
        SfImg old = g_fog.st;
        fb_retire(&old);
    }
    g_fog.st = n; g_fog.stw = w; g_fog.sth = h; g_fog.stfail = 0;
    logf_("wdfog: S/T image %ux%u", w, h);
    ok = 1;
out:
    pthread_mutex_unlock(&g_mk_m);
    return ok;
}
// The S/T pass's pipeline, and the S/T image's view as it is now (read under the lock: a size change on another thread
// cannot swap it between here and the pass).
static int fog_st_pass(wb_view* stv) {
    pthread_mutex_lock(&g_mk_m);
    *stv = g_fog.st.view;
    pthread_mutex_unlock(&g_mk_m);
    if (!*stv || !g_fog.ready) return 0;
    if (g_fog.pipest) return 1;
    const wb_pipe_desc pd = {
        .vs = FOG_VS, .fs = FOG_FRAG, .topo = WB_TOPO_TRIANGLES, .cull_back = 0, .front_ccw = 1,
        .out = {{.blend = 0, .write_mask = 0xf}}, .nout = 1,
        .layout = g_fog.layout, .target = {.color = {WB_FMT_RGBA16F}, .ncolor = 1, .samples = 1}};
    if (!(g_fog.pipest = GPU->pipe_make(&pd))) return 0;
    logf_("wdfog: S/T pass ready");
    return 1;
}

// wdbare: the lighting buffer's image and layout, and BG3's own views of its G-buffer albedo and surface (recording thread).
static __thread struct { uint64_t img; int32_t lay; uint64_t alb, surf, z, nrm; int32_t lalb, lsurf, lz, lnrm; } t_bare;
static struct {
    int ready, failed; wb_layout layout; wb_pipe pipe; wb_sampler smp;
    wb_set set[FOG_SETS]; uint64_t at[FOG_SETS]; uint32_t ring;
    struct { uint64_t img; wb_view view; } t[4];
    uint64_t passes, refused;
} g_bare;
static uint64_t g_bare_at;  // 1 + the present during whose frame the bare pass last ran
// BG3 destroys one of its images (layer_DestroyImage, before the driver's destroy): its view and framebuffer in
// either table go too, so a new image at a recycled handle gets its own. BG3 has finished every command that used
// it (Vulkan's rule for destroying an image), and our draws are in BG3's command buffers.
static void post_forget_image(uint64_t img);  // patch46 (after g_pst and g_blm)
// BG3's G-buffer images go with the scene depth of the pass that drew them (g_gb_depth). BG3 records a frame's passes on
// several threads, and when it makes its targets again (each Shift press) its forward pass was at times recorded before
// that frame's G-buffer pass: the feed then read the previous G-buffer's images, alive but no longer drawn, whose memory
// held something else by then (a red world for a frame, then red ground while TAA forgot it; Nvidia). Such a feed reads
// the plugin's standby images (g_gbs) instead, and the G-buffer pass of its depth copies its targets into them when it
// ends: BG3 submits that pass before its forward pass, so the copy is done before the read, whoever recorded first.
static uint64_t g_gb_depth;
static struct { SfImg nrm, alb, z; uint32_t w[3], h[3]; uint32_t fmt[3]; uint64_t want; uint64_t copies, races; } g_gbs;
static __thread wb_cmd t_gbs_cb; static __thread uint64_t t_gbs_src[3]; static __thread int32_t t_gbs_lay[3];
static void gbs_named(wb_cmd cb, uint64_t depth, const uint64_t* col, const int32_t* cfin, uint32_t nc) {
    pthread_mutex_lock(&g_fbt_m);
    g_gb_nrm = col[0]; g_gb_alb = col[1]; g_gb_surf = col[2]; g_gb_z = nc > 3 ? col[3] : 0; g_gb_depth = depth;
    if (g_gbs.want && g_gbs.want == depth && nc > 3) {
        g_gbs.want = 0; t_gbs_cb = cb;
        t_gbs_src[0] = col[0]; t_gbs_src[1] = col[1]; t_gbs_src[2] = col[3];
        t_gbs_lay[0] = cfin[0]; t_gbs_lay[1] = cfin[1]; t_gbs_lay[2] = cfin[3];
    }
    pthread_mutex_unlock(&g_fbt_m);
}
static void gbs_copy(wb_cmd cb) {  // at the end of BG3's G-buffer pass, after WoW's ground went in (ground_end)
    if (t_gbs_cb != cb) return;
    t_gbs_cb = 0;
    SfImg* dst[3] = {&g_gbs.nrm, &g_gbs.alb, &g_gbs.z};
    for (int k = 0; k < 3; k++) {
        wb_host_img ii;
        if (!GPU->host_img(t_gbs_src[k], &ii) || !dst[k]->img || t_gbs_lay[k] < 0 || g_gbs.w[k] != ii.w || g_gbs.h[k] != ii.hgt || g_gbs.fmt[k] != ii.api_format) continue;
        sf_copy(cb, t_gbs_src[k], t_gbs_lay[k], dst[k], ii.w, ii.hgt);
    }
    if (g_gbs.copies++ % 50 == 0) logf_("gbuffer: %llu frames whose forward pass was recorded before their G-buffer pass: read through standby images", (unsigned long long)g_gbs.copies + 1);
}
// At a feed: views of BG3's G-buffer that belongs to this frame's scene depth, or of the standby images when that
// frame's G-buffer pass has not been recorded yet. Returns 1 for the standby images.
static int gbs_views(wb_view* alb, wb_view* z, wb_view* nrm) {
    pthread_mutex_lock(&g_fbt_m);
    const int race = g_role.depth && g_gb_depth && g_gb_depth != g_role.depth;
    if (race) {
        uint64_t like[3] = {g_gb_nrm, g_gb_alb, g_gb_z}; SfImg* sb[3] = {&g_gbs.nrm, &g_gbs.alb, &g_gbs.z};
        int ok = 1;
        for (int k = 0; k < 3; k++) {
            wb_host_img ii;
            if (!like[k] || !GPU->host_img(like[k], &ii) || ii.fmt == WB_FMT_OTHER || ii.fmt == WB_FMT_NONE) { ok = 0; continue; }
            if (sb[k]->img && (g_gbs.w[k] != ii.w || g_gbs.h[k] != ii.hgt || g_gbs.fmt[k] != ii.api_format)) fb_retire(sb[k]);
            if (!sb[k]->img) {
                if (wimg_make(sb[k], ii.fmt, ii.w, ii.hgt, WB_USE_SAMPLED | WB_USE_COPY_DST | WB_USE_MIXED)) {
                    g_gbs.w[k] = ii.w; g_gbs.h[k] = ii.hgt; g_gbs.fmt[k] = ii.api_format;
                } else ok = 0;
            }
        }
        g_gbs.want = g_role.depth; g_gbs.races++;
        pthread_mutex_unlock(&g_fbt_m);
        *nrm = ok ? g_gbs.nrm.view : 0; *alb = ok ? g_gbs.alb.view : 0; *z = ok ? g_gbs.z.view : 0;
        return 1;
    }
    const uint64_t ia = g_gb_alb, iz = g_gb_z, in = g_gb_nrm;
    pthread_mutex_unlock(&g_fbt_m);
    *alb = gbv_view(ia); *z = gbv_view(iz); *nrm = gbv_view(in);
    return 0;
}
static void fb_forget_image(uint64_t img) {
    if (!img) return;
    static uint64_t forgot;
    pthread_mutex_lock(&g_fbt_m);
    // A G-buffer image: our view of it goes, and it is no longer the G-buffer's until BG3's next G-buffer pass names one.
    for (int i = 0; i < GBV_N; i++) if (g_gbv[i].img == (uint64_t)img) {
        if (g_gbv[i].view) GPU->view_free(g_gbv[i].view);
        g_gbv[i].img = 0; g_gbv[i].view = 0;
    }
    if (g_gb_nrm == (uint64_t)img) g_gb_nrm = 0;
    if (g_gb_alb == (uint64_t)img) g_gb_alb = 0;
    if (g_gb_surf == (uint64_t)img) g_gb_surf = 0;
    if (g_gb_z == (uint64_t)img) g_gb_z = 0;
    for (int i = 0; i < FB_IMGS + 4; i++) {
        uint64_t* im = i < FB_IMGS ? &g_fbg.t[i].img : &g_bare.t[i - FB_IMGS].img;
        wb_view* v = i < FB_IMGS ? &g_fbg.t[i].view : &g_bare.t[i - FB_IMGS].view;
        if (*im != img) continue;
        if (g_cc.fbstale) {
            if (!g_fb_dead[i]) { g_fb_dead[i] = 1; uint64_t n = ++g_fb_dead_n; if (n <= 20 || n % 100 == 0) logf_("fbstale: BG3 destroyed image %llx while it is cached (%s slot %d): view kept, %llu so far", (unsigned long long)img, i < FB_IMGS ? "feed" : "wdbare", i < FB_IMGS ? i : i - FB_IMGS, (unsigned long long)n); }
            continue;
        }
        if (*v) GPU->view_free(*v);
        *im = 0; *v = 0;
        forgot++;
        if (forgot <= 20 || forgot % 100 == 0)
            logf_("%s: BG3 destroyed its image %llx: its view and framebuffer forgotten (%llu so far)", i < FB_IMGS ? "fxbg" : "wdbare", (unsigned long long)img, (unsigned long long)forgot);
    }
    if (!g_cc.fbstale) post_forget_image(img);
    pthread_mutex_unlock(&g_fbt_m);
}
static void bare_draw(wb_cmd cb) {
    // BG3's sets at its draw: the views of its albedo and surface images.
    t_bare.alb = t_bare.surf = t_bare.z = t_bare.nrm = 0;
    for (uint32_t s = 0; s < 4; s++) {
        for (uint32_t b = 0; b < WB_HOST_SLOTS; b++) {
            wb_host_slot sl;
            if (!GPU->host_slot(0, s, b, &sl) || sl.kind != WB_BIND_TEXTURE || !sl.res) continue;
            const uint64_t im = GPU->host_view_img(sl.res);
            const int32_t lay = host_slot_lay(&sl);
            if (im && im == g_gb_alb) { t_bare.alb = sl.res; t_bare.lalb = lay; }
            if (im && im == g_gb_z) { t_bare.z = sl.res; t_bare.lz = lay; }  // bound for the test view alone (wdzdbg=2): no depth is in it
            if (im && im == g_gb_nrm) { t_bare.nrm = sl.res; t_bare.lnrm = lay; }
            if (im && im == g_gb_surf) { t_bare.surf = sl.res; t_bare.lsurf = lay; }
        }
    }
    {   // once a G-buffer: every image the lighting pass samples (which of them holds the eye depth)
        static uint64_t said_for;
        if (said_for != g_gb_alb && g_gb_alb) {
            said_for = g_gb_alb;
            for (uint32_t s = 0; s < 4; s++) {
                for (uint32_t b = 0; b < WB_HOST_SLOTS; b++) {
                    wb_host_slot sl;
                    if (!GPU->host_slot(0, s, b, &sl) || (sl.kind != WB_BIND_TEXTURE && sl.kind != WB_BIND_TEXTURE_SAMPLER) || !sl.res) continue;
                    const uint64_t im = GPU->host_view_img(sl.res);
                    wb_host_img ii = {0};
                    const int ok = im && GPU->host_img(im, &ii);
                    logf_("wdbare: lighting pass samples set %u binding %u: image %llx format %d %ux%u layout %d%s%s", s, b, (unsigned long long)im, ok ? (int)ii.api_format : -1,
                          ii.w, ii.hgt, (int)host_slot_lay(&sl), im == g_role.depth ? " (the scene depth)" : "", im == g_gb_z ? " (G-buffer target 4)" : "");
                }
            }
        }
    }
    t_bare.img = 0;
    for (uint32_t k = 0; k < t_pass_n && k < 8; k++) {
        wb_host_img i;
        if (GPU->host_img(t_pass_imgs[k], &i) && i.fmt == WB_FMT_RG11B10F) { t_bare.img = t_pass_imgs[k]; t_bare.lay = t_pass_fins[k]; }
    }
    static int said;
    if (!t_bare.img || !t_bare.alb || !t_bare.surf) { if (!said++) logf_("wdbare: pass found without its parts: target %llx albedo %llx surface %llx (G-buffer %llx %llx)", (unsigned long long)t_bare.img, (unsigned long long)t_bare.alb, (unsigned long long)t_bare.surf, (unsigned long long)g_gb_alb, (unsigned long long)g_gb_surf); return; }
    t_bare_cb = cb;
}
static int bare_make(void) {
    if (g_bare.ready) return 1;
    if (g_bare.failed) return 0;
    g_bare.failed = 1;
    // 0 the wdepth mask, 1 and 2 BG3's G-buffer albedo and surface through a nearest, clamped sampler.
    const wb_binding b[3] = {{0, WB_BIND_STORAGE_IMAGE, WB_STAGE_FRAGMENT, 1}, {1, WB_BIND_TEXTURE_SAMPLER, WB_STAGE_FRAGMENT, 1}, {2, WB_BIND_TEXTURE_SAMPLER, WB_STAGE_FRAGMENT, 1}};
    const wb_layout_desc ld = {.b = b, .n = 3, .push_bytes = 0, .push_stages = 0};
    if (!(g_bare.layout = GPU->layout_make(&ld))) return 0;
    if (!(g_bare.smp = GPU->sampler_make(0, 1))) return 0;
    const wb_pipe_desc pd = {
        .vs = {wowbg3_surf_alb_vert, sizeof wowbg3_surf_alb_vert, NULL, "main"}, .fs = {wowbg3_bare_frag, sizeof wowbg3_bare_frag, NULL, "main"},
        .topo = WB_TOPO_TRIANGLES, .cull_back = 0, .front_ccw = 1, .out = {{.blend = 0, .write_mask = 0x7}}, .nout = 1,
        .layout = g_bare.layout, .target = {.color = {WB_FMT_RG11B10F}, .ncolor = 1, .samples = 1}};
    if (!(g_bare.pipe = GPU->pipe_make(&pd))) return 0;
    for (int i = 0; i < FOG_SETS; i++) if (!(g_bare.set[i] = GPU->set_make(g_bare.layout))) return 0;
    g_bare.ready = 1; g_bare.failed = 0;
    logf_("wdbare: ready");
    return 1;
}
// Where BG3 has no pass of its own on its lighting buffer after its lighting step (the Mac game lights by a compute
// step and runs no skin-diffusion pass): the bare pass's place is after that step, on the image the step writes its
// diffuse light into (set 1 binding 7 of the step), with the G-buffer's own images as their views. A host names the
// step by this key; one that never does (Vulkan: BARE_FS is there) never gets here.
#define LIGHT_CS 0x4c49474854494e47ull
static void bare_after_lighting(wb_cmd cb) {
    if ((!g_cc.wdbare && !g_cc.wdbloom && !g_cc.wdpost) || !GPU->host_bound(cb, 1) || GPU->host_shader(1, WB_STAGE_COMPUTE) != LIGHT_CS) return;
    wb_host_slot out;
    if (!g_gb_alb || !GPU->host_slot(1, 1, 7, &out) || !out.res) return;
    t_bare.img = GPU->host_view_img(out.res); t_bare.lay = host_slot_lay(&out);
    t_bare.alb = GPU->host_img_as_view(g_gb_alb); t_bare.surf = GPU->host_img_as_view(g_gb_surf);
    t_bare.z = GPU->host_img_as_view(g_gb_z); t_bare.nrm = GPU->host_img_as_view(g_gb_nrm);
    t_bare.lalb = t_bare.lsurf = t_bare.lz = t_bare.lnrm = t_bare.lay;
    if (!t_bare.img || !t_bare.alb || !t_bare.surf) return;
    t_bare_cb = cb;
}
static void fb_bare(wb_cmd cb) {
    if (!g_cc.wdbare || !g_fbg.ready || !bare_make()) return;
    const wb_cmd c = (wb_cmd)(uintptr_t)cb;
    const wb_view mv = wd_mask_view();
    wb_host_img hi;
    if (!mv || !GPU->host_img(t_bare.img, &hi) || t_bare.lay < 0) { g_bare.refused++; return; }
    int slot = -1;
    pthread_mutex_lock(&g_fbt_m);
    for (int i = 0; i < 4 && slot < 0; i++) if (g_bare.t[i].img == t_bare.img) slot = i;
    if (slot < 0) {
        for (int i = 0; i < 4 && slot < 0; i++) if (!g_bare.t[i].img) slot = i;
        if (slot < 0) { g_bare.refused++; pthread_mutex_unlock(&g_fbt_m); return; }
        if (!(g_bare.t[slot].view = GPU->host_view(t_bare.img, 0, 0))) { pthread_mutex_unlock(&g_fbt_m); return; }
        g_bare.t[slot].img = t_bare.img; g_fb_dead[FB_IMGS + slot] = 0;
        logf_("wdbare: lighting buffer %llx %ux%u layout %d", (unsigned long long)t_bare.img, hi.w, hi.hgt, (int)t_bare.lay);
    }
    const wb_view bare_view = g_bare.t[slot].view;
    fb_stale_note(1, slot);
    pthread_mutex_unlock(&g_fbt_m);
    const wb_set set = ds_take(g_bare.set, g_bare.at, &g_bare.ring, "wdbare");
    if (!set) return;
    const wb_write wr[3] = {
        {.binding = 0, .kind = WB_BIND_STORAGE_IMAGE, .view = mv},
        {.binding = 1, .kind = WB_BIND_TEXTURE_SAMPLER, .sampler = g_bare.smp, .host_view = t_bare.alb, .api_state = (uint32_t)t_bare.lalb + 1},
        {.binding = 2, .kind = WB_BIND_TEXTURE_SAMPLER, .sampler = g_bare.smp, .host_view = t_bare.surf, .api_state = (uint32_t)t_bare.lsurf + 1}};
    GPU->set_write(set, wr, 3);
    // BG3's lighting buffer, loaded and kept in the state its pass left it in.
    const wb_attach ca = {.view = bare_view, .fmt = hi.fmt, .api_format = hi.api_format, .w = hi.w, .h = hi.hgt, .samples = 1,
                          .load = WB_LOAD_KEEP, .store = WB_STORE_KEEP, .api_state = (uint32_t)t_bare.lay + 1};
    GPU->pass_begin(c, &ca, 1, NULL);
    GPU->bind_pipe(c, g_bare.pipe);
    GPU->bind_set(c, g_bare.layout, 0, set);
    GPU->viewport(c, 0, 0, (float)hi.w, (float)hi.hgt);
    GPU->scissor(c, 0, 0, hi.w, hi.hgt);
    GPU->draw(c, 3, 1, 0, 0);
    GPU->pass_end(c);
    // BG3's state as it was (as fb_draw does): pipeline, sets, viewport and scissor.
    GPU->host_restore(c);
    if (g_bare.passes++ % 600 == 0) logf_("wdbare: %llu passes, %llu refused", (unsigned long long)g_bare.passes, (unsigned long long)g_bare.refused);
    __atomic_store_n(&g_bare_at, __atomic_load_n(&g_req.presents, __ATOMIC_RELAXED) + 1, __ATOMIC_RELAXED);
}
// At the lighting composite: a frame whose bare pass did not run before it, counted. With Subsurface Scattering off (the
// option, the Low preset) the Vulkan game draws no PPSSSS_V, the only place wdbare runs there: BG3's light on the grey
// placeholder then stays at mixed pixels. Said every 600 such frames until the pass has an anchor of its own there.
static void bare_missing_note(void) {
    if (!g_cc.wdbare) return;
    const uint64_t now = __atomic_load_n(&g_req.presents, __ATOMIC_RELAXED);
    if (__atomic_load_n(&g_bare_at, __ATOMIC_RELAXED) == now + 1) return;
    static uint64_t n;
    if (n++ % 600 == 0) logf_("wdbare: no bare pass before the lighting composite in %llu frames (no PPSSSS_V and no lighting step seen this frame: Subsurface Scattering off?)", (unsigned long long)n);
}


// ---- wdbloom (patch28): bare WoW pixels out of BG3's bloom. wfed: what the feed wrote (rgb, a 1); nob: 1 at pure WoW pixels.
static struct {
    SfImg wfed, nob, wdsp; uint32_t w, h, fw, fh; int fail;  // wdsp: WoW's own displayed colour per fed pixel (the feed), for wdpostcas
    SfImg cmp0, cmp1, late;  // BG3's composite before and after its effects pass; late: what that pass drew over a pure pixel (wowbg3_post.frag)
    SfImg gain;  // a decal's change of WoW's ground a channel (wowbg3_blmask.frag), for wdpostcas
    int ready, failed; wb_layout ml, cl; wb_pipe mp, cp; wb_sampler smp;
    wb_set mset[FOG_SETS], cset[FOG_SETS]; uint64_t mat[FOG_SETS], cat[FOG_SETS]; uint32_t mring, cring;
    struct { uint64_t img; wb_view view; uint32_t w, h; } t[8];
    uint64_t masks, cuts, refused;
    uint64_t cmp_img, cmp_at, mask_at;  // the composite's image, the present at which its effects pass was last copied before and after, and of the last mask
} g_blm;
static int bl_imgs(wb_cmd c, uint32_t w, uint32_t h) {  // made and swapped under g_mk_m (fog_st)
    pthread_mutex_lock(&g_mk_m);
    int ok = 0;
    if (g_blm.wfed.img && g_blm.w == w && g_blm.h == h) { ok = 1; goto out; }
    if (g_blm.fail && g_blm.fw == w && g_blm.fh == h) goto out;
    SfImg n[7] = {{0}};
    const wb_format fm[7] = {WB_FMT_RGBA32F, WB_FMT_R32F, WB_FMT_RGBA16F, WB_FMT_RG11B10F, WB_FMT_RG11B10F, WB_FMT_RGBA16F, WB_FMT_RGBA16F};
    const uint32_t us[7] = {
        WB_USE_STORAGE | WB_USE_SAMPLED | WB_USE_COPY_DST,  // wfed
        WB_USE_STORAGE | WB_USE_COPY_DST,                   // nob
        WB_USE_STORAGE | WB_USE_SAMPLED | WB_USE_COPY_DST,  // wdsp
        WB_USE_SAMPLED | WB_USE_COPY_DST | WB_USE_MIXED,    // cmp0
        WB_USE_SAMPLED | WB_USE_COPY_DST | WB_USE_MIXED,    // cmp1
        WB_USE_STORAGE | WB_USE_SAMPLED | WB_USE_COPY_DST,  // late
        WB_USE_STORAGE | WB_USE_SAMPLED | WB_USE_COPY_DST}; // gain
    for (int i = 0; i < 7; i++)
        if (!wimg_make(&n[i], fm[i], w, h, us[i])) {
            for (int j = 0; j < i; j++) wimg_free(&n[j]);  // never used: freed now
            g_blm.fail = 1; g_blm.fw = w; g_blm.fh = h;
            goto out;
        }
    const float z[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    for (int i = 0; i < 7; i++) {
        GPU->barrier_img(c, n[i].img, WB_ST_UNDEFINED, WB_ST_COPY_DST);
        GPU->clear_img(c, n[i].img, z);
        GPU->barrier_img(c, n[i].img, WB_ST_COPY_DST, WB_ST_SHADER_WRITE);
    }
    SfImg* cur[7] = {&g_blm.wfed, &g_blm.nob, &g_blm.wdsp, &g_blm.cmp0, &g_blm.cmp1, &g_blm.late, &g_blm.gain};
    if (g_blm.wfed.img) {
        // BG3's scene changed size (the resolution, or upscaling: FSR renders the scene smaller than the screen). Until the
        // images are made again every feed is refused and the scene keeps BG3's placeholder (with FSR 1.0 a black figure).
        logf_("wdbloom: BG3's scene is %ux%u now (was %ux%u): the plugin's images a pixel made again", w, h, g_blm.w, g_blm.h);
        for (int i = 0; i < 7; i++) { SfImg old = *cur[i]; fb_retire(&old); }
        g_blm.cmp_img = 0;
    }
    for (int i = 0; i < 7; i++) *cur[i] = n[i];
    g_blm.w = w; g_blm.h = h; g_blm.fail = 0;
    logf_("wdbloom: images %ux%u", w, h);
    ok = 1;
out:
    pthread_mutex_unlock(&g_mk_m);
    return ok;
}
// A full-picture pass of ours into one of BG3's B10G11R11 targets, writing the channels of wmask.
static wb_pipe bl_pipe(wb_layout layout, const uint32_t* code, size_t size, uint8_t wmask) {
    const wb_pipe_desc pd = {
        .vs = {wowbg3_surf_alb_vert, sizeof wowbg3_surf_alb_vert, NULL, "main"}, .fs = {code, size, NULL, "main"},
        .topo = WB_TOPO_TRIANGLES, .cull_back = 0, .front_ccw = 1, .out = {{.blend = 0, .write_mask = wmask}}, .nout = 1,
        .layout = layout, .target = {.color = {WB_FMT_RG11B10F}, .ncolor = 1, .samples = 1}};
    return GPU->pipe_make(&pd);
}
static int bl_make(void) {
    if (g_blm.ready) return 1;
    if (g_blm.failed) return 0;
    g_blm.failed = 1;
    // The mask: 0 the wdepth mask, 1 what the feed wrote, 2 the mask it writes, 6 BG3's early addition a pixel, 7 a
    // decal's change of WoW's ground (storage images); 3 to 5 the composite's forward input and BG3's G-buffer albedo
    // and surface (sampled). The cut: the mask.
    const wb_binding mb[8] = {{6, WB_BIND_STORAGE_IMAGE, WB_STAGE_FRAGMENT, 1}, {0, WB_BIND_STORAGE_IMAGE, WB_STAGE_FRAGMENT, 1}, {1, WB_BIND_STORAGE_IMAGE, WB_STAGE_FRAGMENT, 1},
        {2, WB_BIND_STORAGE_IMAGE, WB_STAGE_FRAGMENT, 1}, {3, WB_BIND_TEXTURE_SAMPLER, WB_STAGE_FRAGMENT, 1},
        {4, WB_BIND_TEXTURE_SAMPLER, WB_STAGE_FRAGMENT, 1}, {5, WB_BIND_TEXTURE_SAMPLER, WB_STAGE_FRAGMENT, 1},
        {7, WB_BIND_STORAGE_IMAGE, WB_STAGE_FRAGMENT, 1}};  // 7: gain
    const wb_binding cb1 = {0, WB_BIND_STORAGE_IMAGE, WB_STAGE_FRAGMENT, 1};
    const wb_layout_desc ml = {.b = mb, .n = 8, .push_bytes = 16, .push_stages = WB_STAGE_FRAGMENT};
    const wb_layout_desc cl = {.b = &cb1, .n = 1, .push_bytes = 16, .push_stages = WB_STAGE_FRAGMENT};
    if (!(g_blm.ml = GPU->layout_make(&ml)) || !(g_blm.cl = GPU->layout_make(&cl))) return 0;
    if (!(g_blm.smp = GPU->sampler_make(0, 1))) return 0;
    g_blm.mp = bl_pipe(g_blm.ml, wowbg3_blmask_frag, sizeof wowbg3_blmask_frag, 0);  // writes nob only
    g_blm.cp = bl_pipe(g_blm.cl, wowbg3_blcut_frag, sizeof wowbg3_blcut_frag, 0x7);
    if (!g_blm.mp || !g_blm.cp) return 0;
    for (int i = 0; i < FOG_SETS; i++)
        if (!(g_blm.mset[i] = GPU->set_make(g_blm.ml)) || !(g_blm.cset[i] = GPU->set_make(g_blm.cl))) return 0;
    g_blm.ready = 1; g_blm.failed = 0;
    logf_("wdbloom: ready");
    return 1;
}
// A view of ours of one of BG3's B10G11R11 targets (the composite's, the prefilter's).
static int bl_target_l(uint64_t img, int* slot);
static int bl_target(uint64_t img, int* slot) {
    pthread_mutex_lock(&g_fbt_m); int r = bl_target_l(img, slot); pthread_mutex_unlock(&g_fbt_m); return r;
}
static int bl_target_l(uint64_t img, int* slot) {
    wb_host_img hi;
    if (!GPU->host_img(img, &hi) || hi.fmt != WB_FMT_RG11B10F) return 0;
    *slot = -1;
    for (int i = 0; i < 8 && *slot < 0; i++) if (g_blm.t[i].img == img) *slot = i;
    if (*slot >= 0) return 1;
    for (int i = 0; i < 8 && *slot < 0; i++) if (!g_blm.t[i].img) *slot = i;
    if (*slot < 0) return 0;
    if (!(g_blm.t[*slot].view = GPU->host_view(img, 0, 0))) return 0;
    g_blm.t[*slot].img = img; g_blm.t[*slot].w = hi.w; g_blm.t[*slot].h = hi.hgt;
    logf_("wdbloom: target %llx %ux%u", (unsigned long long)img, hi.w, hi.hgt);
    return 1;
}
// lay: the state BG3's image is in (the host's value); the pass keeps it there.
static void bl_run(wb_cmd c, int slot, int32_t lay, wb_pipe pipe, wb_layout pl, wb_set set, const uint32_t* pc) {
    const uint32_t w = g_blm.t[slot].w, h = g_blm.t[slot].h;
    const wb_attach ca = {.view = g_blm.t[slot].view, .fmt = WB_FMT_RG11B10F, .w = w, .h = h, .samples = 1, .load = WB_LOAD_KEEP, .store = WB_STORE_KEEP, .api_state = (uint32_t)lay + 1};
    GPU->pass_begin(c, &ca, 1, NULL);
    GPU->bind_pipe(c, pipe);
    GPU->bind_set(c, pl, 0, set);
    GPU->viewport(c, 0, 0, (float)w, (float)h);
    GPU->scissor(c, 0, 0, w, h);
    GPU->push(c, pl, WB_STAGE_FRAGMENT, 0, 16, pc);
    GPU->draw(c, 3, 1, 0, 0);
    GPU->pass_end(c);
    // BG3's state as it was (as fb_bare does): pipeline, sets, viewport and scissor.
    GPU->host_restore(c);
}
// BG3's effects pass: it loads the composite's image with the depth and draws what comes after the composite (the aura
// of a character aiming, an ability's area, a spell's wisps and glow). The image is copied before and after the pass, in
// the pass's own command buffer, so the two copies are in order whatever BG3's threads record first; wdpost compares
// them (wowbg3_post.frag).
static void late_fold(wb_cmd cb);  // after g_ovl (g_fbt_m held)
static __thread wb_cmd t_late_cb; static __thread uint64_t t_late_img; static __thread int32_t t_late_fin;
// Research (word wdlatelog): every pass on the scene depth and one full-size B10G11R11 target, whether it is taken as BG3's
// effects pass, and the draws of the attack preview's figure (ghost_recipe) with the pass they fall in.
static __thread wb_cmd t_lp_cb; static __thread uint64_t t_lp_img; static __thread int t_lp_taken; static __thread uint32_t t_lp_ghosts;
static uint64_t g_lp_present, g_lp_n, g_lp_said;
static void late_log_pass(wb_cmd cb, uint32_t n, const uint64_t* imgs, const uint8_t* load, int taken) {
    t_lp_cb = 0;
    if (!g_cc.wdlatelog || !g_role.depth) return;
    int depth = 0; uint64_t img = 0;
    for (uint32_t k = 0; k < n; k++) {
        if (imgs[k] == g_role.depth) { depth = 1; continue; }
        wb_host_img i;
        if (GPU->host_img(imgs[k], &i) && i.fmt == WB_FMT_RG11B10F) img = imgs[k];
    }
    if (!depth || !img) return;
    const uint64_t pr = __atomic_load_n(&g_req.presents, __ATOMIC_RELAXED);
    uint64_t k = __atomic_load_n(&g_lp_present, __ATOMIC_RELAXED) == pr ? __atomic_add_fetch(&g_lp_n, 1, __ATOMIC_RELAXED) : (__atomic_store_n(&g_lp_present, pr, __ATOMIC_RELAXED), __atomic_store_n(&g_lp_n, 1, __ATOMIC_RELAXED), 1);
    t_lp_cb = cb; t_lp_img = img; t_lp_taken = taken; t_lp_ghosts = 0;
    if (__atomic_add_fetch(&g_lp_said, 1, __ATOMIC_RELAXED) % 97 < 12)
        logf_("wdlatelog: present %llu pass %llu on %llx (%u attachments, load %d) composite's image %llx: %s", (unsigned long long)pr, (unsigned long long)k,
              (unsigned long long)img, n, n ? (int)load[n - 1] : -1, (unsigned long long)g_blm.cmp_img, taken ? "taken as the effects pass" : "not taken");
}
static void late_log_draw(wb_cmd cb) {
    if (!g_cc.wdlatelog || !GPU->host_bound(cb, 0) || !t_pipe || !g_rec) return;
    RecInfo* ri = TABLE_FIND(g_rec, REC_CAP, t_pipe, 0);
    if (!ri || !ri->r || !ghost_recipe(ri->r)) return;
    static uint64_t n;
    if (t_lp_cb == cb) t_lp_ghosts++;
    if (n++ % 53 < 6) logf_("wdlatelog: the attack preview's figure drawn at present %llu in %s (image %llx, %s)", (unsigned long long)__atomic_load_n(&g_req.presents, __ATOMIC_RELAXED),
                            t_lp_cb == cb ? "a scene pass" : "no scene pass seen", t_lp_cb == cb ? (unsigned long long)t_lp_img : 0ull, t_lp_cb == cb && t_lp_taken ? "the effects pass" : "not the effects pass");
}
static void late_pass_begin(wb_cmd cb, uint32_t n, const uint64_t* imgs, const uint8_t* load, const int32_t* ini, const int32_t* fin) {
    t_late_cb = 0;
    late_log_pass(cb, n, imgs, load, 0);
    if (!g_cc.wdpost || !g_blm.ready || !g_blm.cmp0.img || !g_blm.cmp_img || !g_role.depth) return;
    int depth = 0, at = -1;
    for (uint32_t k = 0; k < n; k++) {
        if (imgs[k] == g_role.depth) depth = 1;
        else if (imgs[k] == g_blm.cmp_img) at = (int)k;
        else return;
    }
    if (!depth || at < 0 || load[at] != WB_LOAD_KEEP || ini[at] < 0 || fin[at] < 0) return;
    if (t_lp_cb == cb) t_lp_taken = 1;
    if (!host_img_is(imgs[at], WB_FMT_RG11B10F, g_blm.w, g_blm.h)) return;
    sf_copy((wb_cmd)(uintptr_t)cb, imgs[at], ini[at], &g_blm.cmp0, g_blm.w, g_blm.h);  // called with the trace lock held: no other lock here
    t_late_cb = cb; t_late_img = imgs[at]; t_late_fin = fin[at];
}
static void late_pass_end(wb_cmd cb) {
    if (t_lp_cb == cb) {
        if (t_lp_ghosts) { static uint64_t n; if (n++ % 31 < 6) logf_("wdlatelog: a pass on %llx with %u draws of the attack preview's figure ended (%s)", (unsigned long long)t_lp_img, t_lp_ghosts, t_lp_taken ? "taken as the effects pass" : "not taken"); }
        t_lp_cb = 0;
    }
    if (t_late_cb != cb) return;
    t_late_cb = 0;
    pthread_mutex_lock(&g_fbt_m);
    if (g_blm.cmp1.img && t_late_img == g_blm.cmp_img) {
        sf_copy((wb_cmd)(uintptr_t)cb, t_late_img, t_late_fin, &g_blm.cmp1, g_blm.w, g_blm.h);
        __atomic_store_n(&g_blm.cmp_at, __atomic_load_n(&g_req.presents, __ATOMIC_RELAXED), __ATOMIC_RELAXED);
        late_fold(cb);
    }
    pthread_mutex_unlock(&g_fbt_m);
}
// After BG3's composite: which pixels are pure WoW (nob).
static void fb_bmask(wb_cmd cb) {
    if (!(g_cc.wdbloom || g_cc.wdpost) || !g_fbg.ready || !g_blm.wfed.img || !bl_make()) return;  // patch46: wdpost reads it too
    const wb_cmd c = (wb_cmd)(uintptr_t)cb;
    const wb_view mv = wd_mask_view();
    const wb_view ga = gbv_view(g_gb_alb), gs = gbv_view(g_gb_surf);  // BG3's albedo and surface as they are now
    int slot;
    if (!mv || !t_blm_b1 || t_blm_lay < 0 || t_blm_b1lay < 0 || (!g_cc.fxcal && (!ga || !gs)) || !bl_target(t_blm_img, &slot)) { g_blm.refused++; return; }
    const wb_set set = ds_take(g_blm.mset, g_blm.mat, &g_blm.mring, "wdbloom mask");
    if (!set) { g_blm.refused++; return; }
    // 3: the composite's forward input (BG3's own view, in its state); 4 and 5: BG3's G-buffer albedo and surface through
    // views of ours, the forward input in their place while BG3 has no G-buffer.
    const wb_write fwd_in = {.kind = WB_BIND_TEXTURE_SAMPLER, .sampler = g_blm.smp, .host_view = t_blm_b1, .api_state = (uint32_t)t_blm_b1lay + 1};
    wb_write wr[8] = {
        {.binding = 7, .kind = WB_BIND_STORAGE_IMAGE, .view = g_blm.gain.view},  // a decal's change of WoW's ground, for wdpostcas
        {.binding = 6, .kind = WB_BIND_STORAGE_IMAGE, .view = g_blm.late.view},  // BG3's early addition a pixel, for wdpost
        {.binding = 0, .kind = WB_BIND_STORAGE_IMAGE, .view = mv},
        {.binding = 1, .kind = WB_BIND_STORAGE_IMAGE, .view = g_blm.wfed.view},
        {.binding = 2, .kind = WB_BIND_STORAGE_IMAGE, .view = g_blm.nob.view}};
    wr[5] = fwd_in; wr[5].binding = 3;
    wr[6] = ga ? (wb_write){.kind = WB_BIND_TEXTURE_SAMPLER, .sampler = g_blm.smp, .view = ga} : fwd_in; wr[6].binding = 4;
    wr[7] = gs ? (wb_write){.kind = WB_BIND_TEXTURE_SAMPLER, .sampler = g_blm.smp, .view = gs} : fwd_in; wr[7].binding = 5;
    GPU->set_write(set, wr, 8);
    const wb_img im[4] = {g_blm.wfed.img, g_blm.nob.img, g_blm.late.img, g_blm.gain.img};  // the feed's writes before; the last cut's reads before; wdpostcas's reads before
    for (int i = 0; i < 4; i++) GPU->barrier_img(c, im[i], WB_ST_SHADER_WRITE, WB_ST_SHADER_WRITE);
    uint32_t pc[4] = {g_cc.fxcal ? 1u : 0u, 0, 0, 0};
    bl_run(c, slot, t_blm_lay, g_blm.mp, g_blm.ml, set, pc);
    g_blm.cmp_img = t_blm_img;  // the composite's image: BG3's effects pass draws into it next (late_pass_begin)
    __atomic_store_n(&g_blm.mask_at, __atomic_load_n(&g_req.presents, __ATOMIC_RELAXED), __ATOMIC_RELAXED);  // late reset at this composite (late_fold)
    if (g_blm.masks++ % 600 == 0) logf_("wdbloom: %llu masks, %llu cuts, %llu refused", (unsigned long long)g_blm.masks, (unsigned long long)g_blm.cuts, (unsigned long long)g_blm.refused);
}
// After BG3's bloom prefilter: 0 where its source pixels hold pure WoW.
static void fb_bcut(wb_cmd cb) {
    if (!g_cc.wdbloom || !g_blm.ready || !g_blm.nob.img) return;
    const wb_cmd c = (wb_cmd)(uintptr_t)cb;
    int slot;
    if (t_blc_lay < 0 || !bl_target(t_blc_img, &slot)) { g_blm.refused++; return; }
    const wb_set set = ds_take(g_blm.cset, g_blm.cat, &g_blm.cring, "wdbloom cut");
    if (!set) { g_blm.refused++; return; }
    const wb_write wr = {.binding = 0, .kind = WB_BIND_STORAGE_IMAGE, .view = g_blm.nob.view};
    GPU->set_write(set, &wr, 1);
    GPU->barrier_img(c, g_blm.nob.img, WB_ST_SHADER_WRITE, WB_ST_SHADER_READ);
    uint32_t pc[4] = {g_blm.w / (g_blm.t[slot].w ? g_blm.t[slot].w : 1), g_blm.h / (g_blm.t[slot].h ? g_blm.t[slot].h : 1), g_blm.w, g_blm.h};
    if (pc[0] < 1) pc[0] = 1;
    if (pc[1] < 1) pc[1] = 1;
    bl_run(c, slot, t_blc_lay, g_blm.cp, g_blm.cl, set, pc);
    g_blm.cuts++;
}

// wdpost: WoW's bare pixels after BG3's TAA (patch 31).
static struct {
    struct { uint64_t img; SfImg s; uint32_t w, h; int init; uint64_t at; } sn[2];  // per fed image (the feed runs on each full-size target BG3 clears with depth)
    uint64_t fwd_img;  // the image the composite reads as its forward target
    uint64_t alb, surf, fwd; int32_t lalb, lsurf, lfwd;  // BG3's own views of its albedo, surface and forward target, newest
    int ready, failed; wb_layout layout; wb_pipe pipe, pipe_mask; wb_sampler smp;
    wb_set set[FOG_SETS]; uint64_t at[FOG_SETS]; uint32_t ring;
    struct { uint64_t img; wb_view view; } t[8];
    uint64_t passes, refused, snaps, nocomp, noalb, fins;
} g_pst;
static __thread struct { uint64_t out, in; int32_t lout, lin; } t_pst;
// BG3's overlay passes between its TAA and its display transform, there only while something is aimed or highlighted:
// each reads the scene and writes it again with its overlay (an ability's area on the ground, an outline).
// BG3's exposure pass (the meter's EV applied to this frame's composite, after its effects passes): there under every
// anti-aliasing mode. wdpost's classes are made at its end (fb_post_fin); TAA, where it runs, comes after it.
#define EXP_FS 0xe7a0be45256eff51ull  // t_pfin_*: wowbg3_surf.inc.c
#define OVL_FS_A 0xf9ac3c52a928d4f4ull
#define OVL_FS_B 0x4571b5640092d8cbull
static __thread uint64_t t_ovl_in, t_ovl_out; static __thread int32_t t_ovl_lin, t_ovl_lout;
// patch46: no snapshot of the forward target any more (wdpost reads wdbloom's mask, made at the composite).
// At BG3's draws (fog_draw): the views wdpost needs, and the TAA pass to follow.
static void post_watch(wb_cmd cb, uint64_t key) {
    if (key == BARE_FS) {
        for (uint32_t s = 0; s < 4; s++) {
            for (uint32_t b = 0; b < WB_HOST_SLOTS; b++) {
                wb_host_slot sl;
                if (!GPU->host_slot(0, s, b, &sl) || sl.kind != WB_BIND_TEXTURE || !sl.res) continue;
                const uint64_t im = GPU->host_view_img(sl.res);
                if (im && im == g_gb_alb) { g_pst.alb = sl.res; g_pst.lalb = host_slot_lay(&sl); }
                if (im && im == g_gb_surf) { g_pst.surf = sl.res; g_pst.lsurf = host_slot_lay(&sl); }
            }
        }
    } else if (composite_fs(key)) {
        wb_host_slot s1;
        if (GPU->host_slot(0, 1, 1, &s1) && s1.res) { g_pst.fwd = s1.res; g_pst.lfwd = host_slot_lay(&s1); g_pst.fwd_img = GPU->host_view_img(s1.res); }
    } else if (key == EXP_FS) {
        t_pfin_cb = cb; t_pfin_img = t_pass_img0; t_pfin_lay = t_pass_fin0;
    } else if (key == OVL_FS_A || key == OVL_FS_B) {
        // One of BG3's overlay passes: its scene input (the bound image of the scene's kind and size) and its target.
        t_ovl_cb = 0;
        for (uint32_t s = 0; s < 4 && t_ovl_cb != cb; s++) {
            for (uint32_t b = 0; b < WB_HOST_SLOTS; b++) {
                wb_host_slot sl;
                if (!GPU->host_slot(0, s, b, &sl) || (sl.kind != WB_BIND_TEXTURE && sl.kind != WB_BIND_TEXTURE_SAMPLER) || !sl.res) continue;
                const uint64_t im = GPU->host_view_img(sl.res);
                if (!host_img_is(im, WB_FMT_RG11B10F, g_blm.w, g_blm.h) || im == t_pass_img0) continue;
                t_ovl_in = sl.res; t_ovl_lin = host_slot_lay(&sl); t_ovl_out = t_pass_img0; t_ovl_lout = t_pass_fin0; t_ovl_cb = cb;
                break;
            }
        }
    } else if (key == TAA_FS) {
        wb_host_slot s1 = {0};
        const int have = GPU->host_slot(0, 1, 2, &s1);
        t_pst.out = 0;
        for (uint32_t k = 0; k < t_pass_n && k < 8; k++) {
            wb_host_img i;
            if (GPU->host_img(t_pass_imgs[k], &i) && i.fmt == WB_FMT_RG11B10F) { t_pst.out = t_pass_imgs[k]; t_pst.lout = t_pass_fins[k]; }
        }
        if (!have || !s1.res || !t_pst.out) { static int said; if (!said++) logf_("wdpost: TAA drawn without its parts: set %llx input %llx target %llx", (unsigned long long)GPU->host_set(0, 1), (unsigned long long)s1.res, (unsigned long long)t_pst.out); return; }
        t_pst.in = s1.res; t_pst.lin = host_slot_lay(&s1);
        t_post_cb = cb;
    }
}
static int post_make(void) {
    if (g_pst.ready) return 1;
    if (g_pst.failed) return 0;
    g_pst.failed = 1;
    // 0 the pure-WoW mask and 6 BG3's share of a pixel (storage images); 1 to 5 sampled: what the feed wrote, BG3's
    // forward target, its composite before and after its effects pass, the TAA's input.
    wb_binding b[7] = {{0, WB_BIND_STORAGE_IMAGE, WB_STAGE_FRAGMENT, 1}};
    for (uint32_t k = 1; k < 6; k++) b[k] = (wb_binding){k, WB_BIND_TEXTURE_SAMPLER, WB_STAGE_FRAGMENT, 1};
    b[6] = (wb_binding){6, WB_BIND_STORAGE_IMAGE, WB_STAGE_FRAGMENT, 1};  // late
    const wb_layout_desc ld = {.b = b, .n = 7, .push_bytes = 4, .push_stages = WB_STAGE_FRAGMENT};  // patch45: wdpostdbg
    if (!(g_pst.layout = GPU->layout_make(&ld))) return 0;
    if (!(g_pst.smp = GPU->sampler_make(0, 1))) return 0;
    const wb_pipe_desc pd = {
        .vs = {wowbg3_surf_alb_vert, sizeof wowbg3_surf_alb_vert, NULL, "main"}, .fs = {wowbg3_post_frag, sizeof wowbg3_post_frag, NULL, "main"},
        .topo = WB_TOPO_TRIANGLES, .cull_back = 0, .front_ccw = 1, .out = {{.blend = 0, .write_mask = 0x7}}, .nout = 1,
        .layout = g_pst.layout, .target = {.color = {WB_FMT_RG11B10F}, .ncolor = 1, .samples = 1}};
    if (!(g_pst.pipe = GPU->pipe_make(&pd))) return 0;
    // The same pass writing no colour: the classes alone, at the end of BG3's exposure pass (fb_post_fin).
    wb_pipe_desc pm = pd;
    pm.out[0].write_mask = 0;
    if (!(g_pst.pipe_mask = GPU->pipe_make(&pm))) return 0;
    for (int i = 0; i < FOG_SETS; i++) if (!(g_pst.set[i] = GPU->set_make(g_pst.layout))) return 0;
    g_pst.ready = 1; g_pst.failed = 0;
    logf_("wdpost: ready");
    return 1;
}
// in: the pass's input as a set write (BG3's own view in its state, or a view of ours); its binding is set here.
static void fb_post_run(wb_cmd c, uint64_t out, int32_t lout, const wb_write* in, int fin);
// At the end of BG3's TAA pass: TAA's input over its output at WoW's pixels, and the classes.
static void fb_post(wb_cmd cb) {
    if (!g_cc.wdpost || !g_fbg.ready || !post_make()) return;
    const wb_write taa_in = {.kind = WB_BIND_TEXTURE_SAMPLER, .sampler = g_pst.smp, .host_view = t_pst.in, .api_state = (uint32_t)t_pst.lin + 1};
    pthread_mutex_lock(&g_fbt_m); fb_post_run((wb_cmd)(uintptr_t)cb, t_pst.out, t_pst.lout, t_pst.in ? &taa_in : NULL, 0); pthread_mutex_unlock(&g_fbt_m);
}
// At the end of BG3's exposure pass, under every anti-aliasing mode: the classes alone (no colour written), so wdpostcas
// has them whether or not a TAA pass follows (with Anti-Aliasing on None or SMAA there is none, and the classes were
// never made: every WoW pixel showed BG3's display transform of the fed value). With TAA the TAA's own run makes the
// same classes again from these (wowbg3_post.frag is the same on a second run).
static void fb_post_fin(wb_cmd cb) {
    if (!g_cc.wdpost || !g_fbg.ready || !g_blm.wfed.view || !post_make()) return;
    const wb_write fed_in = {.kind = WB_BIND_TEXTURE_SAMPLER, .sampler = g_pst.smp, .view = g_blm.wfed.view};
    pthread_mutex_lock(&g_fbt_m); fb_post_run((wb_cmd)(uintptr_t)cb, t_pfin_img, t_pfin_lay, &fed_in, 1); pthread_mutex_unlock(&g_fbt_m);
}
static void fb_post_run(wb_cmd c, uint64_t out, int32_t lout, const wb_write* in, int fin) {
    wb_host_img hi;
    const int known = GPU->host_img(out, &hi);
    // patch46: the pure-WoW mask wdbloom's pass made at this frame's composite (same size as the TAA output)
    if (!g_blm.ready || !g_blm.nob.img || !known || lout < 0 || !in || hi.w != g_blm.w || hi.hgt != g_blm.h || hi.fmt != WB_FMT_RG11B10F) {
        if (g_pst.refused++ % 600 == 0) logf_("wdpost: refused %llu (mask %d target %d input %d, mask %ux%u)", (unsigned long long)g_pst.refused,
            g_blm.nob.img != 0, known, in != NULL, g_blm.w, g_blm.h);
        return;
    }
    int slot = -1;
    for (int i = 0; i < 8 && slot < 0; i++) if (g_pst.t[i].img == out) slot = i;
    if (slot < 0) {
        for (int i = 0; i < 8 && slot < 0; i++) if (!g_pst.t[i].img) slot = i;
        if (slot < 0) { g_pst.refused++; return; }
        if (!(g_pst.t[slot].view = GPU->host_view(out, 0, 0))) return;
        g_pst.t[slot].img = out;
        logf_("wdpost: %s %llx %ux%u layout %d, input view %llx layout %d, forward view %llx (image %llx) layout %d, albedo %d, surface %d", fin ? "the exposure pass's output (classes alone)" : "TAA output", (unsigned long long)out, hi.w, hi.hgt, (int)lout,
              (unsigned long long)(in->view ? in->view : in->host_view), (int)in->api_state - 1, (unsigned long long)g_pst.fwd, (unsigned long long)g_pst.fwd_img, (int)g_pst.lfwd, (int)g_pst.lalb, (int)g_pst.lsurf);
    }
    const wb_set set = ds_take(g_pst.set, g_pst.at, &g_pst.ring, "wdpost");
    if (!set) { g_pst.refused++; return; }
    GPU->barrier_img(c, g_blm.wfed.img, WB_ST_SHADER_WRITE, WB_ST_SHADER_READ);
    GPU->barrier_img(c, g_blm.nob.img, WB_ST_SHADER_WRITE, WB_ST_SHADER_WRITE);
    // Bindings 3 and 4: BG3's composite before and after its effects pass, when both are this frame's.
    const uint64_t pres = __atomic_load_n(&g_req.presents, __ATOMIC_RELAXED);
    const int cmp_ok = g_blm.cmp_img && pres - __atomic_load_n(&g_blm.cmp_at, __ATOMIC_RELAXED) <= 1;
    { static uint64_t said; if (said++ % 1800 == 0) logf_("wdpost: BG3's effects pass on the composite's image %llx copied %llu presents ago: what it drew over WoW's ground is %s", (unsigned long long)g_blm.cmp_img,
          (unsigned long long)(pres - g_blm.cmp_at), cmp_ok ? "kept" : "not known"); }
    // patch46: binding 0 is the mask, 5 TAA's input (BG3's own view, in its state); 1 what the feed wrote; 2 BG3's
    // forward target after its effects pass (TAA's input until the composite has been seen).
    const wb_write taa_in = *in;
    wb_write wr[7];
    wr[0] = (wb_write){.binding = 0, .kind = WB_BIND_STORAGE_IMAGE, .view = g_blm.nob.view};
    wr[1] = (wb_write){.binding = 1, .kind = WB_BIND_TEXTURE_SAMPLER, .sampler = g_pst.smp, .view = g_blm.wfed.view};
    wr[2] = taa_in; wr[2].binding = 2;
    if (g_pst.fwd) wr[2] = (wb_write){.binding = 2, .kind = WB_BIND_TEXTURE_SAMPLER, .sampler = g_pst.smp, .host_view = g_pst.fwd, .api_state = (uint32_t)g_pst.lfwd + 1};
    wr[3] = (wb_write){.binding = 3, .kind = WB_BIND_TEXTURE_SAMPLER, .sampler = g_pst.smp, .view = g_blm.cmp0.view};
    wr[4] = (wb_write){.binding = 4, .kind = WB_BIND_TEXTURE_SAMPLER, .sampler = g_pst.smp, .view = g_blm.cmp1.view};
    wr[5] = taa_in; wr[5].binding = 5;
    wr[6] = (wb_write){.binding = 6, .kind = WB_BIND_STORAGE_IMAGE, .view = g_blm.late.view};
    GPU->set_write(set, wr, 7);
    // BG3's TAA output, loaded and kept in the state its pass left it in.
    const wb_attach ca = {.view = g_pst.t[slot].view, .fmt = WB_FMT_RG11B10F, .w = hi.w, .h = hi.hgt, .samples = 1, .load = WB_LOAD_KEEP, .store = WB_STORE_KEEP, .api_state = (uint32_t)lout + 1};
    GPU->pass_begin(c, &ca, 1, NULL);
    GPU->bind_pipe(c, fin ? g_pst.pipe_mask : g_pst.pipe);
    GPU->bind_set(c, g_pst.layout, 0, set);
    { uint32_t dbg = (g_cc.wdpostdbg ? 1u : 0u) | (g_cc.wdtable || !g_pst.fwd ? 2u : 0u) | (cmp_ok ? 4u : 0u); GPU->push(c, g_pst.layout, WB_STAGE_FRAGMENT, 0, 4, &dbg); }
    GPU->viewport(c, 0, 0, (float)hi.w, (float)hi.hgt);
    GPU->scissor(c, 0, 0, hi.w, hi.hgt);
    GPU->draw(c, 3, 1, 0, 0);
    GPU->pass_end(c);
    GPU->host_restore(c);
    if (fin) { if (g_pst.fins++ % 600 == 0) logf_("wdpost: %llu class passes at BG3's exposure pass", (unsigned long long)g_pst.fins); }
    else if (g_pst.passes++ % 600 == 0) logf_("wdpost: %llu passes, %llu refused (on wdbloom's mask)", (unsigned long long)g_pst.passes, (unsigned long long)g_pst.refused);
}

// wdpost, the overlay passes: after one of them, what it changed at a pure pixel joins what BG3's effects pass drew there
// (late: BG3's share of the pixel a channel), so wdpostcas shows it over WoW's own colour.
static struct { int ready, failed; wb_layout layout; wb_pipe pipe; wb_set set[FOG_SETS]; uint64_t at[FOG_SETS]; uint32_t ring;
                struct { uint64_t img; wb_view view; } t[8]; uint64_t runs, refused; } g_ovl;
static int ovl_make(void) {
    if (g_ovl.ready) return 1;
    if (g_ovl.failed) return 0;
    g_ovl.failed = 1;
    // 0 the pure-WoW mask and 3 BG3's share of a pixel (storage images); 1 and 2 the overlay pass's input and output.
    const wb_binding b[4] = {{0, WB_BIND_STORAGE_IMAGE, WB_STAGE_COMPUTE, 1}, {1, WB_BIND_TEXTURE_SAMPLER, WB_STAGE_COMPUTE, 1},
        {2, WB_BIND_TEXTURE_SAMPLER, WB_STAGE_COMPUTE, 1}, {3, WB_BIND_STORAGE_IMAGE, WB_STAGE_COMPUTE, 1}};
    const wb_layout_desc ld = {.b = b, .n = 4, .push_bytes = 4, .push_stages = WB_STAGE_COMPUTE};  // mode: 0 after an overlay pass, 1 after an effects pass (wowbg3_ovl.comp)
    if (!(g_ovl.layout = GPU->layout_make(&ld))) return 0;
    const wb_compute_desc cd = {.cs = {wowbg3_ovl_comp, sizeof wowbg3_ovl_comp, NULL, "main"}, .layout = g_ovl.layout};
    if (!(g_ovl.pipe = GPU->compute_make(&cd))) return 0;
    for (int i = 0; i < FOG_SETS; i++) if (!(g_ovl.set[i] = GPU->set_make(g_ovl.layout))) return 0;
    g_ovl.ready = 1; g_ovl.failed = 0;
    return 1;
}
static void fb_ovl(wb_cmd cb) {
    if (!g_cc.wdpost || !g_cc.wdpostcas || !g_blm.ready || !g_blm.late.img || !g_pst.ready || !t_ovl_in || !t_ovl_out || t_ovl_lout < 0 || !ovl_make()) return;
    const wb_cmd c = (wb_cmd)(uintptr_t)cb;
    pthread_mutex_lock(&g_fbt_m);
    int slot = -1;
    for (int i = 0; i < 8 && slot < 0; i++) if (g_ovl.t[i].img == t_ovl_out) slot = i;
    for (int i = 0; i < 8 && slot < 0; i++) if (!g_ovl.t[i].img) {
        if ((g_ovl.t[i].view = GPU->host_view(t_ovl_out, 0, 0))) { g_ovl.t[i].img = t_ovl_out; slot = i; }
        break;
    }
    if (slot < 0) { g_ovl.refused++; pthread_mutex_unlock(&g_fbt_m); return; }
    const wb_set set = ds_take(g_ovl.set, g_ovl.at, &g_ovl.ring, "overlay");
    if (!set) { g_ovl.refused++; pthread_mutex_unlock(&g_fbt_m); return; }
    // 1: the overlay pass's input (BG3's own view, in its state); 2: its output through a view of ours, read while
    // the image is moved to a shader's reading and back.
    const wb_write wr[4] = {
        {.binding = 0, .kind = WB_BIND_STORAGE_IMAGE, .view = g_blm.nob.view},
        {.binding = 1, .kind = WB_BIND_TEXTURE_SAMPLER, .sampler = g_pst.smp, .host_view = t_ovl_in, .api_state = (uint32_t)t_ovl_lin + 1},
        {.binding = 2, .kind = WB_BIND_TEXTURE_SAMPLER, .sampler = g_pst.smp, .view = g_ovl.t[slot].view},
        {.binding = 3, .kind = WB_BIND_STORAGE_IMAGE, .view = g_blm.late.view}};
    GPU->set_write(set, wr, 4);
    GPU->host_state(c, t_ovl_out, (uint32_t)t_ovl_lout + 1, WB_ST_SHADER_READ, 0);
    GPU->barrier_all(c, WB_ST_SHADER_WRITE);
    GPU->bind_pipe(c, g_ovl.pipe);
    GPU->bind_set(c, g_ovl.layout, 0, set);
    { const uint32_t mode = 0; GPU->push(c, g_ovl.layout, WB_STAGE_COMPUTE, 0, 4, &mode); }
    GPU->dispatch(c, (g_blm.w + 7) / 8, (g_blm.h + 7) / 8, 1);
    GPU->host_state(c, t_ovl_out, (uint32_t)t_ovl_lout + 1, WB_ST_SHADER_READ, 1);
    // BG3's compute state as it was, where it had one in this command buffer.
    GPU->host_restore_compute(c);
    if (g_ovl.runs++ % 1800 == 0) logf_("wdpost: %llu overlay passes of BG3's followed, %llu refused", (unsigned long long)g_ovl.runs, (unsigned long long)g_ovl.refused);
    pthread_mutex_unlock(&g_fbt_m);
}
// At the end of each of BG3's effects passes on the composite's image (late_pass_end, g_fbt_m held): what that pass drew over
// WoW's ground (its copy before, cmp0, and after, cmp1) folded into late (wowbg3_ovl.comp, mode 1), in the pass's own command
// buffer, so the passes of a frame add up in queue order whatever thread recorded each. Only after this frame's mask
// (fb_bmask resets late at the composite): a fold onto an older frame's late would carry it over.
static void late_fold(wb_cmd c) {
    if (!g_cc.wdpostcas || !g_blm.late.img || !g_blm.cmp0.view || !g_blm.cmp1.view || !g_pst.ready || !ovl_make()) return;
    const uint64_t pres = __atomic_load_n(&g_req.presents, __ATOMIC_RELAXED);
    if (pres - __atomic_load_n(&g_blm.mask_at, __ATOMIC_RELAXED) > 1) { g_ovl.refused++; return; }
    const wb_set set = ds_take(g_ovl.set, g_ovl.at, &g_ovl.ring, "fold");
    if (!set) { g_ovl.refused++; return; }
    const wb_write wr[4] = {
        {.binding = 0, .kind = WB_BIND_STORAGE_IMAGE, .view = g_blm.nob.view},
        {.binding = 1, .kind = WB_BIND_TEXTURE_SAMPLER, .sampler = g_pst.smp, .view = g_blm.cmp0.view},
        {.binding = 2, .kind = WB_BIND_TEXTURE_SAMPLER, .sampler = g_pst.smp, .view = g_blm.cmp1.view},
        {.binding = 3, .kind = WB_BIND_STORAGE_IMAGE, .view = g_blm.late.view}};
    GPU->set_write(set, wr, 4);
    // The mask's and the last fold's writes (fragment and compute) before this fold reads and writes late; the copies are
    // made available by the copies' own barriers.
    GPU->barrier_all(c, WB_ST_SHADER_WRITE);
    GPU->bind_pipe(c, g_ovl.pipe);
    GPU->bind_set(c, g_ovl.layout, 0, set);
    { const uint32_t mode = 1; GPU->push(c, g_ovl.layout, WB_STAGE_COMPUTE, 0, 4, &mode); }
    GPU->dispatch(c, (g_blm.w + 7) / 8, (g_blm.h + 7) / 8, 1);
    GPU->barrier_all(c, WB_ST_UNDEFINED);
    // BG3's compute state as it was, where it had one in this command buffer.
    GPU->host_restore_compute(c);
    { static uint64_t n; if (n++ % 1800 == 0) logf_("wdpost: %llu of BG3's effects passes folded into what it drew over WoW's ground", (unsigned long long)n); }
}
// patch46: BG3 destroyed img (g_fbt_m held): wdpost's view of it and wdbloom's.
static void post_forget_image(uint64_t img) {
    // BG3's own view of its forward target, taken from its composite draw: BG3 destroys it with the image (its targets made
    // again at a resolution or upscaling change). Kept, wdpost wrote the destroyed view into its set whenever BG3 recorded
    // that frame's TAA or exposure pass before its composite draw (BG3 records a frame's passes on several threads).
    if (img && g_pst.fwd_img == img) { g_pst.fwd = 0; g_pst.fwd_img = 0; }
    for (int i = 0; i < 8; i++) if (g_pst.t[i].img == img) {
        if (g_pst.t[i].view) GPU->view_free(g_pst.t[i].view);
        g_pst.t[i].img = 0; g_pst.t[i].view = 0;
        logf_("wdpost: BG3 destroyed its image %llx: our view of it forgotten", (unsigned long long)img);
    }
    for (int i = 0; i < 8; i++) if (g_ovl.t[i].img == img) {
        if (g_ovl.t[i].view) GPU->view_free(g_ovl.t[i].view);
        g_ovl.t[i].img = 0; g_ovl.t[i].view = 0;
    }
    for (int i = 0; i < 8; i++) if (g_blm.t[i].img == img) {
        if (g_blm.t[i].view) GPU->view_free(g_blm.t[i].view);
        g_blm.t[i].img = 0; g_blm.t[i].view = 0;
        logf_("wdbloom: BG3 destroyed its image %llx: our view of it forgotten", (unsigned long long)img);
    }
}
// wdpostcas (patch 32): after BG3's CAS (compute e2ffaef8), its input over its output at the pixels that show WoW's own colour
// (wowbg3_postcas.comp mode 1; the colours themselves were put on its input right after the display transform, post_dt).
#define CAS_CS 0xe2ffaef855eba087ull
static struct { int ready, failed; wb_layout layout; wb_pipe pipe; wb_set set[FOG_SETS]; uint64_t at[FOG_SETS]; uint32_t ring;
                uint64_t runs, refused, dts, dtrefused; SfImg dtc, dto; uint32_t dtw, dth, dtfail_w, dtfail_h; int dtfail, dtsame; wb_sampler lsmp; } g_pcas;
// BG3's display transform: a compute pass from its HDR scene to the A2B10G10R10 image the UI is put over, there under
// every video option. With FidelityFX Sharpening on, BG3's CAS (CAS_CS) reads that image and writes another.
#define DT_CS 0x35d9685ac5afceceull
// BG3's display transform as a fragment pass into its 10-bit image (seen on Nvidia's driver: no DT_CS there, and WoW's
// colours never came back over BG3's grading and fog). Same input and output as DT_CS; wdpostcas follows either.
#define DT_FS 0x732bda0d1dc3fc33ull
// A host whose BG3 has only ever a fragment display transform (the Mac game: PPToneMap_LUT, and no CAS) names that
// fragment shader by DT_CS's value (POST_DISPLAY in wowbg3_fxcap.inc.c): as a fragment key it is followed as DT_FS is.
#define DISPLAY_FS DT_CS
static int pcas_make(void) {
    if (g_pcas.ready) return 1;
    if (g_pcas.failed) return 0;
    g_pcas.failed = 1;
    // 0 the pure-WoW mask and 6 the step's output (storage images); 1 to 5 sampled: WoW's own colour (2: the same,
    // filtered), BG3's share of a pixel, a decal's change of WoW's ground, the step's input.
    wb_binding b[7] = {{0, WB_BIND_STORAGE_IMAGE, WB_STAGE_COMPUTE, 1}};
    for (uint32_t k = 1; k < 6; k++) b[k] = (wb_binding){k, WB_BIND_TEXTURE_SAMPLER, WB_STAGE_COMPUTE, 1};
    b[6] = (wb_binding){6, WB_BIND_STORAGE_IMAGE, WB_STAGE_COMPUTE, 1};
    if (!(g_pcas.lsmp = GPU->sampler_make(1, 1))) return 0;  // WoW's colour between the scene's pixels (upscaling)
    const wb_layout_desc ld = {.b = b, .n = 7, .push_bytes = 8, .push_stages = WB_STAGE_COMPUTE};  // wdpcdbg, and the mode (wowbg3_postcas.comp)
    if (!(g_pcas.layout = GPU->layout_make(&ld))) return 0;
    const wb_compute_desc cd = {.cs = {wowbg3_postcas_comp, sizeof wowbg3_postcas_comp, NULL, "main"}, .layout = g_pcas.layout};
    if (!(g_pcas.pipe = GPU->compute_make(&cd))) return 0;
    for (int i = 0; i < FOG_SETS; i++) if (!(g_pcas.set[i] = GPU->set_make(g_pcas.layout))) return 0;
    g_pcas.ready = 1; g_pcas.failed = 0;
    logf_("wdpostcas: ready");
    return 1;
}
// The step's set: `in` its input (binding 5; a write without its binding), `out` its output (binding 6).
static void pcas_write(wb_set set, const wb_write* in, const wb_write* out) {
    wb_write wr[7];
    wr[0] = (wb_write){.binding = 0, .kind = WB_BIND_STORAGE_IMAGE, .view = g_blm.nob.view};
    wr[1] = (wb_write){.binding = 1, .kind = WB_BIND_TEXTURE_SAMPLER, .sampler = g_pst.smp, .view = g_blm.wdsp.view};   // WoW's own colour per pixel
    wr[2] = (wb_write){.binding = 2, .kind = WB_BIND_TEXTURE_SAMPLER, .sampler = g_pcas.lsmp, .view = g_blm.wdsp.view}; // the same, filtered
    wr[3] = (wb_write){.binding = 3, .kind = WB_BIND_TEXTURE_SAMPLER, .sampler = g_pst.smp, .view = g_blm.late.view};   // what BG3 drew over a pure pixel after its composite
    wr[4] = (wb_write){.binding = 4, .kind = WB_BIND_TEXTURE_SAMPLER, .sampler = g_pst.smp, .view = g_blm.gain.view};   // a decal's change of WoW's ground
    wr[5] = *in; wr[5].binding = 5;
    wr[6] = *out; wr[6].binding = 6;
    GPU->set_write(set, wr, 7);
}
// HDR output (g_present_hdr, the present's format): wdpostcas puts WoW's SDR-displayed colour back, which an HDR picture
// (PQ in 10 bits, or 16-bit float) would read at the wrong luminance. Off while BG3 presents HDR, with the reason said.
static int pcas_hdr_off(void) {
    if (!g_present_hdr) return 0;
    static uint64_t n;
    if (n++ % 600 == 0) logf_("wdpostcas: off while BG3 presents HDR output (WoW's colour is SDR-encoded; %llu steps not run)", (unsigned long long)n);
    return 1;
}
static void post_cas_l(wb_cmd c);
static void post_cas(wb_cmd cb) {
    if (!GPU->host_bound(cb, 1) || !GPU->host_pipe(1) || !GPU->host_set(1, 1)) return;
    if (GPU->host_shader(1, WB_STAGE_COMPUTE) != CAS_CS) return;
    if (!g_cc.wdpost || g_cc.wdpostdbg || !g_fbg.ready || pcas_hdr_off() || !pcas_make()) return;
    pthread_mutex_lock(&g_fbt_m); post_cas_l(cb); pthread_mutex_unlock(&g_fbt_m);
}
static void post_cas_l(wb_cmd c) {
    wb_host_slot s1 = {0}, s2 = {0};
    const int have = GPU->host_slot(1, 1, 1, &s1) | GPU->host_slot(1, 1, 2, &s2);
    if (!s1.res || !s2.res || !g_blm.ready || !g_blm.nob.img || !GPU->host_restorable(1)) {
        if (g_pcas.refused++ % 600 == 0) logf_("wdpostcas: refused %llu (set %d input %d output %d mask %d layout %d)", (unsigned long long)g_pcas.refused,
            have, s1.res != 0, s2.res != 0, g_blm.nob.img != 0, GPU->host_restorable(1));
        return;
    }
    const uint64_t oimg = GPU->host_view_img(s2.res);
    wb_host_img hi;
    if (!oimg || !GPU->host_img(oimg, &hi) || hi.w < g_blm.w || hi.hgt < g_blm.h) { g_pcas.refused++; return; }  // the screen's size: the scene's or larger
    if (g_pcas.runs == 0) logf_("wdpostcas: CAS input view %llx layout %d, output view %llx (image %llx f%u %ux%u) layout %d", (unsigned long long)s1.res, (int)host_slot_lay(&s1),
        (unsigned long long)s2.res, (unsigned long long)oimg, hi.api_format, hi.w, hi.hgt, (int)host_slot_lay(&s2));
    const wb_set set = ds_take(g_pcas.set, g_pcas.at, &g_pcas.ring, "wdpostcas");
    if (!set) { g_pcas.refused++; return; }
    // The CAS's input (BG3's own view, in its state) and its output, written.
    const wb_write cas_in = {.kind = WB_BIND_TEXTURE_SAMPLER, .sampler = g_pst.smp, .host_view = s1.res, .api_state = s1.api_state};
    const wb_write cas_out = {.kind = WB_BIND_STORAGE_IMAGE, .host_view = s2.res};
    pcas_write(set, &cas_in, &cas_out);
    GPU->barrier_all(c, WB_ST_SHADER_WRITE);
    GPU->bind_pipe(c, g_pcas.pipe);
    GPU->bind_set(c, g_pcas.layout, 0, set);
    { uint32_t pcv[2] = {g_cc.wdpcdbg ? 1u : 0u, 1u}; GPU->push(c, g_pcas.layout, WB_STAGE_COMPUTE, 0, 8, pcv); }  // mode 1: CAS's input back over WoW's pixels
    GPU->dispatch(c, (hi.w + 7) / 8, (hi.hgt + 7) / 8, 1);
    GPU->barrier_all(c, WB_ST_UNDEFINED);
    // BG3's compute state as it was.
    GPU->host_restore_compute(c);
    if (g_pcas.runs++ % 600 == 0) logf_("wdpostcas: %llu runs, %llu refused", (unsigned long long)g_pcas.runs, (unsigned long long)g_pcas.refused);
}
// Right after BG3's display transform, whatever follows: WoW's own colour over its output at WoW's pixels, with what BG3
// drew over them, WoW's fog on BG3's pixels and the figures' edges (wowbg3_postcas.comp, mode 0). Its output is the
// 10-bit image at the screen's size the transform writes; a copy of it is the shader's input, as CAS's input was.
// This used to run only after BG3's CAS, so with FidelityFX Sharpening off it never ran.
static void post_dt_run(wb_cmd c, uint64_t img, const wb_host_img* oi, uint32_t api_state, uint64_t out_view, int frag);
static __thread wb_cmd t_dtf_cb;  // BG3's fragment display transform (DT_FS) drawn in the pass now open
static __thread uint64_t t_dtf_img;
static __thread int32_t t_dtf_lay;
// After the pass BG3 drew its fragment display transform in (DT_FS): as post_dt for DT_CS.
static void post_dtf(wb_cmd cb) {
    if (t_dtf_cb != cb) return;
    t_dtf_cb = 0;
    if (!g_cc.wdpostcas || !g_cc.wdpost || g_cc.wdpostdbg || !g_fbg.ready || !pcas_make() || !g_pst.ready) return;
    wb_host_img oi = {0};
    if (!t_dtf_img || t_dtf_lay < 0 || !GPU->host_img(t_dtf_img, &oi) || oi.fmt != WB_FMT_RGB10A2 || !oi.copy_dst) {
        if (g_pcas.dtrefused++ % 600 == 0) logf_("wdpostcas: BG3's fragment display transform's output %llx not usable (format %u, copy destination %d; %llu times)",
                                                 (unsigned long long)t_dtf_img, oi.api_format, oi.copy_dst, (unsigned long long)g_pcas.dtrefused);
        return;
    }
    pthread_mutex_lock(&g_fbt_m); post_dt_run(cb, t_dtf_img, &oi, (uint32_t)t_dtf_lay + 1, 0, 1); pthread_mutex_unlock(&g_fbt_m);
}
static void post_dt(wb_cmd cb) {
    if (!GPU->host_bound(cb, 1) || !GPU->host_pipe(1)) return;
    if (GPU->host_shader(1, WB_STAGE_COMPUTE) != DT_CS) return;
    if (!g_cc.wdpost || g_cc.wdpostdbg || !g_fbg.ready || !pcas_make() || !g_pst.ready) return;
    pthread_mutex_lock(&g_fbt_m);
    wb_host_slot out = {0}; wb_host_img oi = {0}; uint64_t oimg = 0;
    for (uint32_t s = 0; s < 8 && !oimg; s++) {
        for (uint32_t b = 0; b < WB_HOST_SLOTS && !oimg; b++) {
            wb_host_slot sl; wb_host_img ii;
            if (!GPU->host_slot(1, s, b, &sl) || sl.kind != WB_BIND_STORAGE_IMAGE || !sl.res) continue;
            const uint64_t im = GPU->host_view_img(sl.res);
            // At the screen's size, which is the scene's or, with upscaling, larger (wowbg3_postcas.comp maps between them).
            if (im && GPU->host_img(im, &ii) && ii.fmt == WB_FMT_RGB10A2 && ii.w >= g_blm.w && ii.hgt >= g_blm.h) { out = sl; oi = ii; oimg = im; }
        }
    }
    if (!oimg || !GPU->host_restorable(1)) {
        if (g_pcas.dtrefused++ % 600 == 0) logf_("wdpostcas: the display transform's output not found (%llu times)", (unsigned long long)g_pcas.dtrefused);
        pthread_mutex_unlock(&g_fbt_m);
        return;
    }
    GPU->barrier_all(cb, WB_ST_UNDEFINED);  // the transform wrote its output as a storage image: its writes before the copy
    post_dt_run(cb, oimg, &oi, out.api_state, out.res, 0);
    pthread_mutex_unlock(&g_fbt_m);
}
// wowbg3_postcas.comp mode 0 on the display transform's output image IMG (in api_state): a copy of it is the input; the
// output is OUT_VIEW (DT_CS's own storage view) or, for the fragment pass (FRAG), an image of ours, put back over IMG.
// That image is the picture's format where a shader may read and write one, and then filled and put back by copies;
// else 16-bit float, filled and put back by draws (Metal).
static void post_dt_run(wb_cmd c, uint64_t img, const wb_host_img* oi, uint32_t api_state, uint64_t out_view, int frag) {
    if (pcas_hdr_off()) return;
    if (!g_blm.ready || !g_blm.nob.img) {
        if (g_pcas.dtrefused++ % 600 == 0) logf_("wdpostcas: the mask not ready (%llu times)", (unsigned long long)g_pcas.dtrefused);
        return;
    }
    if (!g_pcas.dtc.img || g_pcas.dtw != oi->w || g_pcas.dth != oi->hgt || (frag && !g_pcas.dto.img)) {
        if (g_pcas.dtfail && g_pcas.dtfail_w == oi->w && g_pcas.dtfail_h == oi->hgt) return;  // failed at this size; another size tries again
        g_pcas.dtfail = 0;
        if (g_pcas.dtc.img) fb_retire(&g_pcas.dtc);
        if (g_pcas.dto.img) fb_retire(&g_pcas.dto);
        g_pcas.dtsame = GPU->storage_rw_ok(WB_FMT_RGB10A2);
        if (!wimg_make(&g_pcas.dtc, WB_FMT_RGB10A2, oi->w, oi->hgt, WB_USE_SAMPLED | WB_USE_COPY_SRC | WB_USE_COPY_DST | WB_USE_MIXED)) { g_pcas.dtfail = 1; g_pcas.dtfail_w = oi->w; g_pcas.dtfail_h = oi->hgt; logf_("wdpostcas: no copy image for the display transform's output (%ux%u)", oi->w, oi->hgt); return; }
        if (frag && !wimg_make(&g_pcas.dto, g_pcas.dtsame ? WB_FMT_RGB10A2 : WB_FMT_RGBA16F, oi->w, oi->hgt, WB_USE_STORAGE | WB_USE_SAMPLED | WB_USE_COLOR | WB_USE_COPY_SRC | WB_USE_COPY_DST)) { g_pcas.dtfail = 1; g_pcas.dtfail_w = oi->w; g_pcas.dtfail_h = oi->hgt; logf_("wdpostcas: no output image for the fragment display transform (%ux%u)", oi->w, oi->hgt); return; }
        g_pcas.dtw = oi->w; g_pcas.dth = oi->hgt;
        logf_("wdpostcas: after BG3's display transform (%s), on its output image %llx, %ux%u", frag ? "fragment pass" : "compute", (unsigned long long)img, oi->w, oi->hgt);
    }
    if (g_pcas.dtfail) return;
    const wb_set set = ds_take(g_pcas.set, g_pcas.at, &g_pcas.ring, "wdpostcas display transform");
    if (!set) { g_pcas.refused++; return; }
    GPU->copy_host_img(c, img, api_state, g_pcas.dtc.img, oi->w, oi->hgt);
    if (frag) {
        // The shader writes only the pixels it changes; the rest must be BG3's own (its characters), so the output
        // starts as BG3's image. (On the compute path the output is BG3's image itself.)
        if (g_pcas.dtsame) GPU->copy_host_img(c, img, api_state, g_pcas.dto.img, oi->w, oi->hgt);
        else GPU->blit_img(c, g_pcas.dtc.img, g_pcas.dto.img, oi->w, oi->hgt);
    }
    const wb_write dt_in = {.kind = WB_BIND_TEXTURE_SAMPLER, .sampler = g_pst.smp, .view = g_pcas.dtc.view};
    const wb_write dt_out = frag ? (wb_write){.kind = WB_BIND_STORAGE_IMAGE, .view = g_pcas.dto.view} : (wb_write){.kind = WB_BIND_STORAGE_IMAGE, .host_view = out_view};
    pcas_write(set, &dt_in, &dt_out);
    GPU->barrier_all(c, WB_ST_SHADER_WRITE);
    GPU->bind_pipe(c, g_pcas.pipe);
    GPU->bind_set(c, g_pcas.layout, 0, set);
    { uint32_t pcv[2] = {g_cc.wdpcdbg ? 1u : 0u, 0u}; GPU->push(c, g_pcas.layout, WB_STAGE_COMPUTE, 0, 8, pcv); }
    GPU->dispatch(c, (oi->w + 7) / 8, (oi->hgt + 7) / 8, 1);
    GPU->barrier_all(c, WB_ST_UNDEFINED);
    if (frag) {  // the result over BG3's image, left in its own state again
        if (g_pcas.dtsame) GPU->copy_img_host(c, g_pcas.dto.img, img, api_state, oi->w, oi->hgt);
        else {
            const float none[4] = {0, 0, 0, 1};
            const int32_t box[4] = {0, 0, (int32_t)oi->w, (int32_t)oi->hgt};
            GPU->host_fill(c, img, api_state, none, g_pcas.dto.img, box, box);
        }
    }
    // BG3's compute state as it was, where it had one in this command buffer.
    GPU->host_restore_compute(c);
    if (g_pcas.dts++ % 600 == 0) logf_("wdpostcas: %llu runs after BG3's display transform, %llu refused", (unsigned long long)g_pcas.dts, (unsigned long long)g_pcas.dtrefused);
}
static void fog_draw(wb_cmd cb) {
    if ((!g_cc.wdfog && !g_cc.wdbare && !g_cc.wdbloom && !g_cc.wdpost) || !GPU->host_bound(cb, 0) || !GPU->host_pipe(0) || t_pass_cb != cb) return;
    const uint64_t fs = GPU->host_shader(0, WB_STAGE_FRAGMENT);
    const int is = composite_fs(fs) ? 1 : fs == CLD_FS ? 2 : 0;
    if (is == 1) bare_missing_note();
    if (g_cc.wdpost) post_watch(cb, fs);
    if (fs == DT_FS || fs == DISPLAY_FS) { t_dtf_cb = cb; t_dtf_img = t_pass_img0; t_dtf_lay = t_pass_fin0; }
    if (g_cc.wdbare && fs == BARE_FS) { bare_draw(cb); return; }
    if ((g_cc.wdbloom || g_cc.wdpost) && is == 1) {  // patch28: after the composite, the pure WoW pixels (patch46: also for wdpost)
        wb_host_slot sb;
        if (GPU->host_slot(0, 1, 1, &sb) && sb.res) { t_blm_b1 = sb.res; t_blm_b1lay = host_slot_lay(&sb); t_blm_img = t_pass_img0; t_blm_lay = t_pass_fin0; t_blm_cb = cb; }
    }
    if (!g_cc.wdfog) return;
    if (is == 2) { t_cld_cb = cb; t_cld_img = t_pass_img0; t_cld_lay = t_pass_fin0; return; }  // clear WoW's pixels again after BG3's clouds
    if (!is) return;
    static int said;
    if (!GPU->host_set(0, 0) || !GPU->host_set(0, 1)) { if (!said++) logf_("wdfog: composite drawn with sets %llx %llx not known", (unsigned long long)GPU->host_set(0, 0), (unsigned long long)GPU->host_set(0, 1)); return; }
    {
        const wb_host_slot none = {0};
        struct { wb_host_slot* to; uint32_t set, b; } want[8] = {{&t_fogd.b1, 1, 1}, {&t_fogd.b2, 1, 2}, {&t_fogd.b3, 1, 3}, {&t_fogd.dep, 1, 0}, {&t_fogd.frox, 1, 21},
                                                                 {&t_fogd.samp, 1, 23}, {&t_fogd.u30, 1, 30}, {&t_fogd.u4, 0, 4}};
        for (int k = 0; k < 8; k++) if (!GPU->host_slot(0, want[k].set, want[k].b, want[k].to)) *want[k].to = none;
    }
    t_fogd.o30 = t_fogd.u30.off; t_fogd.o4 = t_fogd.u4.off;
    static uint64_t n;
    if (n++ % 120 == 0)
        logf_("wdfog: composite %llu (present %llu, fog passes %llu): depth view %llx (type %d layout %d) froxels %llx (type %d layout %d) sampler %llx (type %d) u30 %llx+%llu range %llu (type %d) u4 %llx+%llu (type %d); target %llx layout %d",
              (unsigned long long)n, (unsigned long long)__atomic_load_n(&g_req.presents, __ATOMIC_RELAXED), (unsigned long long)g_fbg.fogs, (unsigned long long)t_fogd.dep.res, (int)t_fogd.dep.api_kind, (int)host_slot_lay(&t_fogd.dep), (unsigned long long)t_fogd.frox.res, (int)t_fogd.frox.api_kind, (int)host_slot_lay(&t_fogd.frox),
              (unsigned long long)t_fogd.samp.sampler, (int)t_fogd.samp.api_kind, (unsigned long long)t_fogd.u30.res, (unsigned long long)t_fogd.o30, (unsigned long long)t_fogd.u30.range, (int)t_fogd.u30.api_kind,
              (unsigned long long)t_fogd.u4.res, (unsigned long long)t_fogd.o4, (int)t_fogd.u4.api_kind, (unsigned long long)t_pass_img0, (int)t_pass_fin0);
    if ((n - 1) % 120 == 0) {
        uint64_t left = 0, l4 = 0;
        const float* v = (const float*)GPU->host_buf_bytes(t_fogd.u30.res, t_fogd.o30, &left);
        const uint32_t* q = (const uint32_t*)GPU->host_buf_bytes(t_fogd.u4.res, t_fogd.o4, &l4);
        if (v && left >= 528)
            logf_("wdfog: u30 f0-8 %g %g %g %g %g %g %g %g | 15,16 %g %g %g %g | 17 %g %g %g | 18 %g | 19 rows %g %g %g %g / %g %g %g %g / %g %g %g %g | 21-33 %g %g %g %g %g %g %g %g %g %g %g %g %g | u4 %u %u %u %u %u %u %u",
                  v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[84], v[85], v[86], v[87], v[88], v[89], v[90], v[91],
                  v[92], v[93], v[94], v[95], v[96], v[97], v[98], v[99], v[100], v[101], v[102], v[103],
                  v[120], v[121], v[122], v[123], v[124], v[125], v[126], v[127], v[128], v[129], v[130], v[131], v[132],
                  q && l4 >= 48 ? q[0] : 0, q && l4 >= 48 ? q[1] : 0, q && l4 >= 48 ? q[8] : 0, q && l4 >= 48 ? q[9] : 0, q && l4 >= 48 ? q[10] : 0, q && l4 >= 48 ? q[11] : 0, q && l4 >= 48 ? q[12] : 0);
        else logf_("wdfog: u30 not readable on the CPU (left %llu)", (unsigned long long)left);
    }
    t_fog_cb = cb; t_fog_img = t_pass_img0; t_fog_lay = t_pass_fin0;
}
// BG3's HDR image, left in `lay`: WoW's picture into it, back in `lay`. Outside any pass. BG3's dynamic state is
// rebound by BG3 at its next pass (it binds per pass; the ground injection sets the same rule).
static void fb_draw(wb_cmd cb, uint64_t img, int32_t lay, int mode) {
    const int fog = mode == 1;  // 0 the feed (with wdfog: the clear), 1 the fog pass after the composite, 2 the clear after BG3's clouds
    const uint64_t present = __atomic_load_n(&g_req.presents, __ATOMIC_RELAXED);
    if ((g_cc.wdepth && !g_cc.wdfeed) || !g_cc.fxbg || !g_sf.ready || !fb_make()) return;
    if (fog && !fog_make()) return;
    const wb_cmd c = (wb_cmd)(uintptr_t)cb;
    // The measured table, read again when its file changes (log2 x for a displayed colour; capture/fxbg-table.bin).
    struct stat tst;
    if (present % 30 == 0 && stat(outp("/fxbg-table.bin"), &tst) == 0 && tst.st_mtim.tv_sec != g_fbg.tseen.tv_sec) {
        FILE* tf = fopen(outp("/fxbg-table.bin"), "rb");
        if (tf) { size_t got = fread(g_fbg.tmap, sizeof(float), FB_TAB, tf); fclose(tf); g_fbg.tseen = tst.st_mtim; g_fbg.thave = got == FB_TAB; logf_("fxbg: table read, %zu values", got); }
    }
    // No table: every colour reads as the same light, WoW's picture goes in as one grey and no ambient reaches BG3's
    // pixels. Said in the log for as long as it lasts (a whole day of play reports came from a missing file).
    if (!g_fbg.thave && present % 1800 == 0) logf_("fxbg: NO COLOUR TABLE (%s missing or short): WoW's picture is fed as one grey, BG3's characters get no WoW light", outp("/fxbg-table.bin"));
    pthread_mutex_lock(&g_sf.m);
    if (g_fbg.fedp[mode] == present + 1 && g_fbg.fedi[mode] == img) { pthread_mutex_unlock(&g_sf.m); return; }
    g_fbg.fedp[mode] = present + 1; g_fbg.fedi[mode] = img;
    int k = g_sf.wc_latest;
    __typeof__(g_sf.wcm[0]) w0;
    wb_buf wb = 0;
    if (k >= 0) { w0 = g_sf.wcm[k]; wb = g_sf.wc[k].b; }
    pthread_mutex_unlock(&g_sf.m);
    if (g_cc.wdlock && g_lk.have) { k = 0; wb = lk_read(&w0, NULL); }
    if (!wb) { g_fbg.nowow++; return; }
    PaceCam cn;
    int have = 0;
    pthread_mutex_lock(&g_pc.m);
    if (g_pc.n) { cn = g_pc.r[(g_pc.head + PC_N - 1) % PC_N]; have = 1; }
    pthread_mutex_unlock(&g_pc.m);
    uint8_t crec[96];
    float zero[3] = {0, 0, 0}, eN[3], fN[3], rN[3], uN[3], txN, tyN, eK[3], fK[3], rK[3], uK[3], txK, tyK;
    if (!have || !sf_cam(cn.rec, zero, eN, fN, rN, uN, &txN, &tyN)) { g_fbg.refused++; return; }
    if (g_cc.wdlock && g_lk.have) {  // the frame drawn from this very camera: no warp
        memset(eK, 0, sizeof eK); memcpy(fK, fN, 12); memcpy(rK, rN, 12); memcpy(uK, uN, 12); txK = txN; tyK = tyN;
    } else if (!sf_cam_rec(w0.cam, crec) || !sf_cam(crec, eN, eK, fK, rK, uK, &txK, &tyK)) { g_fbg.refused++; return; }
    wb_host_img hi;
    if (!GPU->host_img(img, &hi) || hi.fmt != WB_FMT_RG11B10F || lay < 0) return;
    const uint32_t W = hi.w, H = hi.hgt;
    if (!fog_st(c, W, H)) { g_fbg.refused++; return; }
    if (!bl_imgs(c, W, H)) { g_fbg.refused++; return; }  // patch28: wfed
    int slot = -1;
    pthread_mutex_lock(&g_fbt_m);
    for (int i = 0; i < FB_IMGS && slot < 0; i++) if (g_fbg.t[i].img == img) slot = i;
    if (slot < 0) {
        for (int i = 0; i < FB_IMGS && slot < 0; i++) if (!g_fbg.t[i].img) slot = i;
        if (slot < 0) { slot = (int)(present % FB_IMGS); }
        if (!(g_fbg.t[slot].view = GPU->host_view(img, 0, 0))) { g_fbg.t[slot].img = 0; pthread_mutex_unlock(&g_fbt_m); return; }
        g_fbg.t[slot].img = img; g_fb_dead[slot] = 0;
        logf_("fxbg: target %llx %ux%u (layout %d)", (unsigned long long)img, W, H, (int)lay);
    }
    const wb_view slot_view = g_fbg.t[slot].view;
    fb_stale_note(0, slot);
    pthread_mutex_unlock(&g_fbt_m);
    // BG3's G-buffer as it is now (gbv_view): its albedo, its fourth target and its normal; or the standby images.
    wb_view gv_alb, gv_z, gv_nrm;
    gbs_views(&gv_alb, &gv_z, &gv_nrm);
    { static uint64_t none; if (!fog && !gv_alb && none++ % 600 == 0) logf_("gbuffer: a feed without BG3's albedo (%llu so far): no WoW ambient on BG3's pixels in that frame", (unsigned long long)none); }
    if (!g_fbg.ebuf[0] || !g_fbg.ebuf[1]) { g_fbg.refused++; return; }
    const int wdx_fix = mode == 0 && g_cc.wdevref > 0.0f && !g_cc.fxcal && g_wdx.cur_ok;  // patch61: binding 1 = BG3's newest eye state
    const wb_view mv = wd_mask_view();
    if (!mv) { g_fbg.refused++; return; }
    const wb_set fs = g_fbg.set[g_fbg.ring++ % FBG_SETS];  // this draw's set, written whole below (3, the table, at fb_make)
    {
        // Bindings 1 and 2: BG3's eye state where its exposure pass reads it (BG3's own buffers), or our copy of its newest.
        const wb_buf eown[2] = {wdx_fix ? g_wdx.cur.b : 0, 0};
        const uint64_t eb[2] = {wdx_fix ? (uint64_t)g_wdx.cur.b : g_fbg.ebuf[0], g_fbg.ebuf[1]};
        // Binding 8: BG3's G-buffer albedo, for WoW's ambient on BG3's pixels; while BG3 has no G-buffer, an image of
        // our own, and no ambient.
        // Binding 9: BG3's G-buffer fourth target (the test view wdzdbg=2 alone reads it: no depth is in it).
        // Binding 10: BG3's G-buffer normal (R16G16): the facing WoW's light falls on, with the detail of BG3's own
        // materials. While BG3 has no G-buffer, an image of our own (the table's tail says which, and the facing is
        // toward the eye).
        const wb_write wr[10] = {
            {.binding = 0, .kind = WB_BIND_STORAGE, .buf = wb},
            {.binding = 1, .kind = WB_BIND_STORAGE_DYN, .buf = eown[0], .off = 0, .range = 16, .host_buf = eown[0] ? 0 : eb[0]},
            {.binding = 2, .kind = WB_BIND_STORAGE_DYN, .buf = eown[1], .off = 0, .range = 16, .host_buf = eown[1] ? 0 : eb[1]},
            {.binding = 4, .kind = WB_BIND_STORAGE_IMAGE, .view = mv},
            {.binding = 5, .kind = WB_BIND_STORAGE_IMAGE, .view = g_fog.st.view},
            {.binding = 6, .kind = WB_BIND_STORAGE_IMAGE, .view = g_blm.wfed.view},
            {.binding = 7, .kind = WB_BIND_STORAGE_IMAGE, .view = g_blm.wdsp.view},
            {.binding = 8, .kind = WB_BIND_TEXTURE_SAMPLER, .sampler = g_fbg.asmp, .view = gv_alb ? gv_alb : g_blm.wdsp.view},
            {.binding = 9, .kind = WB_BIND_TEXTURE_SAMPLER, .sampler = g_fbg.asmp, .view = gv_z ? gv_z : g_blm.wdsp.view},
            {.binding = 10, .kind = WB_BIND_TEXTURE_SAMPLER, .sampler = g_fbg.asmp, .view = gv_nrm ? gv_nrm : g_blm.wdsp.view}};
        GPU->set_write(fs, wr, 10);
    }
    if (g_cc.wdlog) {
        static WBuf rd; static uint64_t n;
        if (wbuf_fit(&rd, 32, WB_BUF_COPY_DST | WB_BUF_HOST)) {
            const float* m = (const float*)wbuf_map(&rd);
            if (++n % 30 == 0) logf_("wdlog: %llu e0 %g %g %g %g e1 %g %g %g %g", (unsigned long long)present, m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7]);
            GPU->copy_host_buf(c, g_fbg.ebuf[0], g_fbg.eoff[0], rd.b, 0, 16);
            GPU->copy_host_buf(c, g_fbg.ebuf[1], g_fbg.eoff[1], rd.b, 16, 16);
        }
    }
    // patch60: the wdexp hold moved to right after BG3's adaptation (wdx_dispatch_after), all three values.
    wb_set fset = 0;
    if (fog) {
        const wb_host_slot *dp = &t_fogd.dep, *fx = &t_fogd.frox, *sm = &t_fogd.samp, *u30 = &t_fogd.u30, *u4 = &t_fogd.u4;
        int ubo30 = u30->kind == WB_BIND_UNIFORM;
        int ubo4 = u4->kind == WB_BIND_UNIFORM;
        if (dp->kind != WB_BIND_TEXTURE || fx->kind != WB_BIND_TEXTURE || sm->kind != WB_BIND_SAMPLER || !ubo30 || !ubo4
            || !dp->res || !fx->res || !sm->sampler || !u30->res || !u4->res) {
            if (!g_fog.refused++) logf_("wdfog: refused: descriptor types %d %d %d %d %d, target format %u", (int)dp->api_kind, (int)fx->api_kind, (int)sm->api_kind, (int)u30->api_kind, (int)u4->api_kind, hi.api_format);
            return;
        }
        if (t_fogd.b1.kind != WB_BIND_TEXTURE || t_fogd.b2.kind != WB_BIND_TEXTURE || t_fogd.b3.kind != WB_BIND_TEXTURE) {
            if (!g_fog.refused++) logf_("wdfog: refused: b1-b3 types %d %d %d", (int)t_fogd.b1.api_kind, (int)t_fogd.b2.api_kind, (int)t_fogd.b3.api_kind);
            return;
        }
        fset = ds_take(g_fog.set, g_fog.at, &g_fog.ring, "wdfog");
        if (!fset) { g_fog.refused++; return; }
        // BG3's own views, sampler and buffers, as the composite's draw had them bound (in the states it had them in).
        const wb_write wr[13] = {
            {.binding = 10, .kind = WB_BIND_TEXTURE, .host_view = t_fogd.b1.res, .api_state = t_fogd.b1.api_state},
            {.binding = 11, .kind = WB_BIND_TEXTURE, .host_view = t_fogd.b2.res, .api_state = t_fogd.b2.api_state},
            {.binding = 12, .kind = WB_BIND_TEXTURE, .host_view = t_fogd.b3.res, .api_state = t_fogd.b3.api_state},
            {.binding = 0, .kind = WB_BIND_STORAGE, .buf = wb},
            {.binding = 1, .kind = WB_BIND_STORAGE_DYN, .range = 16, .host_buf = g_fbg.ebuf[0]},
            {.binding = 2, .kind = WB_BIND_STORAGE_DYN, .range = 16, .host_buf = g_fbg.ebuf[1]},
            {.binding = 3, .kind = WB_BIND_STORAGE, .buf = g_fbg.tbuf.b},
            {.binding = 4, .kind = WB_BIND_STORAGE_IMAGE, .view = mv},
            {.binding = 5, .kind = WB_BIND_TEXTURE, .host_view = dp->res, .api_state = dp->api_state},
            {.binding = 6, .kind = WB_BIND_TEXTURE, .host_view = fx->res, .api_state = fx->api_state},
            {.binding = 7, .kind = WB_BIND_SAMPLER, .host_sampler = sm->sampler},
            {.binding = 8, .kind = WB_BIND_UNIFORM, .off = t_fogd.o30, .range = u30->range, .host_buf = u30->res},
            {.binding = 9, .kind = WB_BIND_UNIFORM, .off = t_fogd.o4, .range = u4->range, .host_buf = u4->res}};
        GPU->set_write(fset, wr, 13);
    }
    float pc[48];
    uint32_t* u = (uint32_t*)(pc + 28);
    fb_pack(pc, fog, gv_alb != 0, gv_nrm != 0, g_fbg.tmap ? g_fbg.tmap + FB_TAB : NULL, eN, fN, rN, uN, txN, tyN, eK, fK, rK, uK, txK, tyK, w0.ww, w0.wh, w0.cbpr, w0.dbpr, w0.code,
            w0.wnear, w0.wzoff, W, H, present, wdx_fix);
    if (g_cc.wdjit && !fog) {
        int b = -1;  // the newest G-buffer camera recorded: this frame's (its G-buffer pass comes before the forward pass)
        for (int j = 0; j < 8; j++) if (g_jit[j].p && (b < 0 || g_jit[j].p > g_jit[b].p)) b = j;
        if (b >= 0) { pc[37] = g_jit[b].j[0]; pc[38] = g_jit[b].j[1]; u[5] |= 128u; g_jit_used++; g_jit_last[0] = pc[37]; g_jit_last[1] = pc[38];
                      int dp = (int)((int64_t)present - (int64_t)g_jit[b].p) + 2; if (dp < 0) dp = 0; if (dp > 4) dp = 4; g_jit_dp[dp]++; } else g_jit_missing++;
        if ((g_jit_used + g_jit_missing) % 600 == 1) logf_("wdjit: %llu feeds with the newest jitter, %llu without; feed present minus jitter present -2..2+: %llu %llu %llu %llu %llu; last %.6f %.6f (NDC), %.3f %.3f px",
            (unsigned long long)g_jit_used, (unsigned long long)g_jit_missing, (unsigned long long)g_jit_dp[0], (unsigned long long)g_jit_dp[1], (unsigned long long)g_jit_dp[2], (unsigned long long)g_jit_dp[3], (unsigned long long)g_jit_dp[4],
            g_jit_last[0], g_jit_last[1], g_jit_last[0] * 0.5f * (float)W, g_jit_last[1] * 0.5f * (float)H);
    }
    GPU->barrier_img(c, g_blm.wfed.img, WB_ST_SHADER_READ, WB_ST_SHADER_WRITE);  // patch28: after the last mask read it
    const int tost = fog && g_cc.wdfogst;
    wb_view stv = 0;
    if (tost && !fog_st_pass(&stv)) { g_fbg.refused++; return; }
    if (tost) GPU->barrier_img(c, g_fog.st.img, WB_ST_SHADER_READ, WB_ST_COLOR_TARGET);
    // BG3's HDR image, loaded and kept in the state it is in; or (the fog's S/T pass) our own image, written whole.
    const wb_attach ca = tost
        ? (wb_attach){.view = stv, .fmt = WB_FMT_RGBA16F, .w = W, .h = H, .samples = 1, .load = WB_LOAD_DONTCARE, .store = WB_STORE_KEEP, .after = WB_ST_SHADER_WRITE}
        : (wb_attach){.view = slot_view, .fmt = WB_FMT_RG11B10F, .w = W, .h = H, .samples = 1, .load = WB_LOAD_KEEP, .store = WB_STORE_KEEP, .api_state = (uint32_t)lay + 1};
    GPU->pass_begin(c, &ca, 1, NULL);
    const uint32_t eoffs[2] = {wdx_fix ? 0u : (uint32_t)g_fbg.eoff[0], (uint32_t)g_fbg.eoff[1]};
    GPU->bind_pipe(c, fog ? (tost ? g_fog.pipest : g_fog.pipe) : g_fbg.pipe);
    GPU->bind_set_dyn(c, fog ? g_fog.layout : g_fbg.layout, 0, fog ? fset : fs, eoffs, 2);
    if (fog) { float kk = (g_cc.fxcal || g_cc.wdfogdbg >= 2) ? 0.0f : 1.0f; const float bc[4] = {kk, kk, kk, 1.0f}; GPU->blend_const(c, bc); }
    GPU->viewport(c, 0, 0, (float)W, (float)H);
    GPU->scissor(c, 0, 0, W, H);
    GPU->push(c, fog ? g_fog.layout : g_fbg.layout, WB_STAGE_FRAGMENT, 0, FB_PC, pc);
    GPU->draw(c, 3, 1, 0, 0);
    GPU->pass_end(c);
    if (tost) GPU->barrier_img(c, g_fog.st.img, WB_ST_COLOR_TARGET, WB_ST_SHADER_READ);
    // BG3's state as it was, as ground_inject does, and its descriptor sets (this pass binds its own).
    GPU->host_restore(c);
    if (fog) { if (g_fbg.fogs++ % 600 == 0) logf_("wdfog: %llu fog passes", (unsigned long long)g_fbg.fogs); return; }
    g_fbg.feeds++;
    if (g_fbg.feeds % 600 == 1) logf_("fxbg: %llu feeds, %llu refused, %llu without a WoW frame", (unsigned long long)g_fbg.feeds, (unsigned long long)g_fbg.refused, (unsigned long long)g_fbg.nowow);
}

static void fb_feed(wb_cmd cb, uint64_t img, int32_t lay) { fb_draw(cb, img, lay, 0); }
static void fb_fog(wb_cmd cb) { fb_draw(cb, t_fog_img, t_fog_lay, 1); }
static void fb_clr(wb_cmd cb) { if (g_cc.wdfog) fb_draw(cb, t_cld_img, t_cld_lay, 2); }
// BG3's exposure this frame: the two buffers its exposure pass reads (g_fxl_lock held). The feed reads them on the GPU,
// so WoW's picture keeps its own brightness while BG3's eye adapts for its effects as it does in BG3.
static void fb_exposure(const wb_host_slot* a, uint64_t o0, const wb_host_slot* b, uint64_t o1) {
    static int said;
    if (!said) { said = 1; logf_("fxbg: exposure buffers type %d %d offsets %llu %llu", (int)a->api_kind, (int)b->api_kind, (unsigned long long)o0, (unsigned long long)o1); }
    g_fbg.ebuf[0] = a->res; g_fbg.eoff[0] = o0; g_fbg.ebuf[1] = b->res; g_fbg.eoff[1] = o1;
}
static void fb_copy_hook(wb_cmd cb, uint64_t s, uint64_t t, int32_t sl) { (void)cb; (void)s; (void)t; (void)sl; }
