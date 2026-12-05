// Gate a prototype (not for release): WoW's depth per pixel in BG3's depth, neutral placeholder. Word "wdepth".
#include "wowbg3_wd_spv.h"
static struct {
    int ready, failed; wb_target_sig sig;  // the targets the pipeline was made for (the ground's pass)
    wb_layout layout; wb_pipe pipe; wb_set set[2]; wb_buf setbuf[2];
    uint64_t draws, nowow, nocam;
} g_wd;
// Built against BG3's ground pass (host_pass), in place of its triangles: WoW's depth and the neutral placeholder into BG3's
// G-buffer. Outputs: albedo RG only, surface and normal whole, material R only. Depth tested GREATER and written.
static int wd_make(const wb_target_sig* sig) {
    if (g_wd.ready && !memcmp(&g_wd.sig, sig, sizeof *sig)) return 1;
    if (g_wd.failed > 3) return 0;
    g_wd.failed++;
    if (!g_wd.layout) {
        const wb_binding b = {0, WB_BIND_STORAGE, WB_STAGE_FRAGMENT, 1};
        const wb_layout_desc ld = {&b, 1, 244, WB_STAGE_FRAGMENT};
        if (!(g_wd.layout = GPU->layout_make(&ld))) return 0;
        if (!(g_wd.set[0] = GPU->set_make(g_wd.layout)) || !(g_wd.set[1] = GPU->set_make(g_wd.layout))) return 0;
    }
    wb_pipe_desc pd = {
        .vs = {wowbg3_surf_alb_vert, sizeof wowbg3_surf_alb_vert, NULL, "main"}, .fs = {wowbg3_wd_frag, sizeof wowbg3_wd_frag, NULL, "main"},
        .topo = WB_TOPO_TRIANGLES, .cull_back = 0, .front_ccw = 1, .depth_test = 1, .depth_write = 1, .depth_cmp = WB_CMP_GREATER,
        .out = {{.write_mask = 0x3}, {.write_mask = 0xf}, {.write_mask = 0xf}, {.write_mask = 0x1}}, .nout = 4,
        .layout = g_wd.layout, .target = *sig, .keep_host_state = 1};
    // The previous pipeline is kept: frames still in flight may use it (as before the GPU layer).
    if (!(g_wd.pipe = GPU->pipe_make(&pd))) { logf_("wdepth: pipeline not made"); return 0; }
    g_wd.sig = *sig; g_wd.ready = 1; g_wd.failed = 0;
    logf_("wdepth: ready");
    return 1;
}
// Inside the ground's render pass, in place of its triangles. 1: drawn.
static struct { pthread_mutex_t m; float eye[3], fwd[3], up[3], vp[16]; double vpe[4]; uint64_t t, n; } g_lkr = {PTHREAD_MUTEX_INITIALIZER, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0}, {0, 0, 0, 0}, 0, 0};
// The eye a view-projection implies: the kernel of its x, y and w rows (vp column-major), homogeneous.
static void wd_vp_eye(const float* vp, double out[4]) {
    double A[3][4];
    const int rows[3] = {0, 1, 3};
    for (int i = 0; i < 3; i++) for (int c = 0; c < 4; c++) A[i][c] = vp[c * 4 + rows[i]];
    for (int k = 0; k < 4; k++) {
        int cols[3], n = 0; for (int c = 0; c < 4; c++) if (c != k) cols[n++] = c;
        double m = A[0][cols[0]] * (A[1][cols[1]] * A[2][cols[2]] - A[1][cols[2]] * A[2][cols[1]])
                 - A[0][cols[1]] * (A[1][cols[0]] * A[2][cols[2]] - A[1][cols[2]] * A[2][cols[0]])
                 + A[0][cols[2]] * (A[1][cols[0]] * A[2][cols[1]] - A[1][cols[1]] * A[2][cols[0]]);
        out[k] = (k % 2 ? -m : m);
    }
}
static int wd_draw(wb_cmd cb, const GrRec* rec, uint32_t w, uint32_t h, const wb_target_sig* sig) {
    if (g_cc.wdjit) {  // where BG3's jittered projection puts the centre ray: its jitter, NDC (camera-relative vp, element (r, c) at vp[c * 4 + r])
        double cl[4];
        for (int r = 0; r < 4; r++) cl[r] = (rec->vp[0 * 4 + r] * rec->fwd[0] + rec->vp[1 * 4 + r] * rec->fwd[1] + rec->vp[2 * 4 + r] * rec->fwd[2]) * 10.0 + rec->vp[12 + r];
        const uint64_t pr = __atomic_load_n(&g_req.presents, __ATOMIC_RELAXED);
        if (cl[3] > 1e-6) { int s = (int)(pr % 8); g_jit[s].p = pr + 1; g_jit[s].j[0] = (float)(cl[0] / cl[3]); g_jit[s].j[1] = (float)(cl[1] / cl[3]); }
    }
    pthread_mutex_lock(&g_lkr.m); memcpy(g_lkr.eye, rec->eye, 12); memcpy(g_lkr.fwd, rec->fwd, 12); memcpy(g_lkr.up, rec->up, 12); memcpy(g_lkr.vp, rec->vp, 64); wd_vp_eye(rec->vp, g_lkr.vpe); g_lkr.t = now_ns(); g_lkr.n++; pthread_mutex_unlock(&g_lkr.m);
    if (!wd_make(sig)) return 0;
    pthread_mutex_lock(&g_sf.m);
    int k = g_sf.wc_latest;
    __typeof__(g_sf.wcm[0]) w0;
    wb_buf wb = 0;
    if (k >= 0) { w0 = g_sf.wcm[k]; wb = g_sf.wc[k].b; }
    pthread_mutex_unlock(&g_sf.m);
    uint32_t lgen = 0;
    if (g_cc.wdlock && g_lk.have) { k = 0; wb = lk_read(&w0, &lgen); }
    if (!wb || !w0.cam) { g_wd.nowow++; return 0; }
    uint8_t crec[96];
    float eye[3], fwd[3], right[3], up[3], tx, ty;
    if (g_cc.wdlock && g_lk.have) {
        memset(eye, 0, sizeof eye); memcpy(fwd, rec->fwd, 12); memcpy(right, rec->right, 12); memcpy(up, rec->up, 12); tx = g_lk.tx; ty = g_lk.ty;
    } else if (!sf_cam_rec(w0.cam, crec) || !sf_cam(crec, rec->eye, eye, fwd, right, up, &tx, &ty)) { g_wd.nocam++; return 0; }
    float pc2[64];
    if (!wd_pack(pc2, rec, eye, fwd, right, up, tx, ty, w0.ww, w0.wh, w0.cbpr, w0.dbpr, w0.wnear, w0.wzoff, w, h, g_cc.wdocc)) return 0;
    {   // BG3's depth convention, measured from its own camera (camera-relative): the depth of points 1, 10 and 100 m ahead.
        // Reverse-Z (near 1, far 0) is what the sky's placeholder and the depth test assume.
        static int said;
        if (said < 3) {
            float dz[3];
            const float dist[3] = {1.0f, 10.0f, 100.0f};
            const float* f = pc2;  // 28..35: the view-projection's z and w rows (wd_pack)
            for (int i = 0; i < 3; i++) {
                float p[3] = {rec->fwd[0] * dist[i], rec->fwd[1] * dist[i], rec->fwd[2] * dist[i]};
                float zz = f[28] * p[0] + f[29] * p[1] + f[30] * p[2] + f[31], ww = f[32] * p[0] + f[33] * p[1] + f[34] * p[2] + f[35];
                dz[i] = ww != 0.0f ? zz / ww : -1.0f;
            }
            logf_("wdepth: BG3's depth at 1, 10, 100 m ahead: %.7f %.7f %.7f (%s; depth format %u)", dz[0], dz[1], dz[2],
                  dz[0] > dz[2] ? "reverse-Z: near is greater" : "forward Z: near is smaller", sig->api_depth);
            said++;
        }
    }
    wb_set set = g_wd.set[k];
    wb_buf* setbuf = &g_wd.setbuf[k];
    if (g_cc.wdlock && g_lk.have) {  // the lock's frame: its generation's own set
        const uint32_t gi = (lgen >> 1) % LK_GENS;
        if (!g_lkg.set[gi] && !(g_lkg.set[gi] = GPU->set_make(g_wd.layout))) return 0;
        set = g_lkg.set[gi]; setbuf = &g_lkg.setbuf[gi];
    }
    if (*setbuf != wb) {
        const wb_write wr = {.binding = 0, .kind = WB_BIND_STORAGE, .buf = wb};
        GPU->set_write(set, &wr, 1);
        *setbuf = wb;
    }
    const wb_cmd c = (wb_cmd)(uintptr_t)cb;
    GPU->bind_pipe(c, g_wd.pipe);
    GPU->bind_set(c, g_wd.layout, 0, set);
    GPU->push(c, g_wd.layout, WB_STAGE_FRAGMENT, 0, 244, pc2);
    GPU->draw(c, 3, 1, 0, 0);
    if (++g_wd.draws % 600 == 1) logf_("wdepth: %llu draws, %llu without a WoW frame, %llu without its camera", (unsigned long long)g_wd.draws, (unsigned long long)g_wd.nowow, (unsigned long long)g_wd.nocam);
    return 1;
}

// The second draw: WoW's collision ground, tested against WoW's depth just written. Where it passes, the ground is what WoW shows, so
// only those pixels get the "receives decals" byte and the ground's own normal. WoW's models and leaves stay out of BG3's decals.
// Its fragment stage (wowbg3_wdm.frag) reads WoW's depth for the pixel as the first draw does, so the pipeline has that draw's
// layout and uses the set and the constants it left bound: a triangle far in front of what WoW shows (a wall its see-through
// opening cut away) marks nothing, where the depth test alone let it overwrite a character's normal and material.
#include "wowbg3_wdt_spv.h"
#include "wowbg3_wdm_spv.h"
static wb_pipe g_wd_tri; static wb_target_sig g_wd_tri_for;
static wb_pipe wd_tri(const wb_target_sig* sig) {
    if (g_wd_tri && !memcmp(&g_wd_tri_for, sig, sizeof *sig)) return g_wd_tri;
    // Reverse-Z: passes where the ground, moved a little toward the eye, is at or nearer than WoW's depth. No depth write.
    // Only the ground's normal (target 0, RG) and the material byte (target 2) are written.
    const wb_pipe_desc pd = {
        .vs = {wowbg3_wdt_vert, sizeof wowbg3_wdt_vert, NULL, "main"}, .fs = {wowbg3_wdm_frag, sizeof wowbg3_wdm_frag, NULL, "main"},
        .attrs = GR_ATTRS, .nattrs = 10, .vbufs = GR_VBUFS, .nvbufs = 2,
        .topo = WB_TOPO_TRIANGLES, .cull_back = 0, .front_ccw = 1, .depth_test = 1, .depth_write = 0, .depth_cmp = WB_CMP_GEQUAL,
        .out = {{.write_mask = 0x3}, {.write_mask = 0}, {.write_mask = 0xf}, {.write_mask = 0}}, .nout = 4,
        .layout = g_wd.layout, .target = *sig, .keep_host_state = 1};
    // The previous pipeline is kept: frames still in flight may use it.
    wb_pipe p = GPU->pipe_make(&pd);
    if (!p) return 0;
    g_wd_tri = p; g_wd_tri_for = *sig;
    logf_("wdepth: ground mark ready (a triangle marks only at WoW's own depth)");
    return g_wd_tri;
}
static void wd_mark(wb_cmd c, const wb_target_sig* sig, wb_buf vbuf, wb_buf recb, uint64_t recoff, uint32_t verts) {
    wb_pipe p = wd_tri(sig);
    if (!p) return;
    GPU->bind_pipe(c, p);
    GPU->bind_vbuf(c, 0, vbuf, 0);
    GPU->bind_vbuf(c, 1, recb, recoff);
    GPU->draw(c, verts, 1, 0, 0);
}

static SfImg g_wd_mask; static uint32_t g_wd_mw, g_wd_mh; static int g_wd_minit;
static wb_view wd_mask_view(void) { return g_wd_mask.view; }
static void wd_mask_copy(wb_cmd cb, uint64_t serial, uint32_t w, uint32_t h) {
    const wb_cmd c = (wb_cmd)(uintptr_t)cb;
    pthread_mutex_lock(&g_sf.m);
    const wb_img z = g_sf.s[serial % SF_SLOTS].z.img;
    if (!g_wd_mask.img || g_wd_mw != w || g_wd_mh != h) {
        if (g_wd_mask.img) fb_retire(&g_wd_mask);  // the scene changed size: freed once the GPU is past it
        if (!wimg_make(&g_wd_mask, WB_FMT_R32F, w, h, WB_USE_STORAGE | WB_USE_COPY_DST)) { pthread_mutex_unlock(&g_sf.m); return; }
        g_wd_mw = w; g_wd_mh = h; g_wd_minit = 0;
    }
    const wb_img m = g_wd_mask.img; int init = g_wd_minit; g_wd_minit = 1;
    pthread_mutex_unlock(&g_sf.m);
    // The mask: read by the shaders of the frame before, written by this copy, read again. The Z: just drawn as a
    // target of the ground's pass, read by this copy, then by the surfaces' readers.
    GPU->barrier_img(c, m, init ? WB_ST_SHADER_READ : WB_ST_UNDEFINED, WB_ST_COPY_DST);
    GPU->barrier_img(c, z, WB_ST_COLOR_TARGET, WB_ST_COPY_SRC);
    GPU->copy_img(c, z, m, w, h);
    GPU->barrier_img(c, m, WB_ST_COPY_DST, WB_ST_SHADER_READ);
    GPU->barrier_img(c, z, WB_ST_COPY_SRC, WB_ST_SHADER_READ);
}

#define LK_N 4
static struct { int made; wb_cmd cb[LK_N]; wb_fence f[LK_N]; uint32_t n; uint64_t frames, hits, misses, none, wait_ns, wait_max, unpresented; } g_lks;
// How long a BG3 frame waits for WoW's frame of its camera: WoW's measured turnaround, not a constant.
// The wait is a guard against a WoW side that stalls (loading, gone), and it was a fixed 40 ms. On a GPU that BG3 and
// benilla share, WoW's frame for a camera comes after BG3's own GPU work of the frame before: on the maintainer's Mac
// (M5, BG3 at 3440x1440, BG3 33 to 43 ms of GPU a present) it came at 37 ms at the median and 59% of frames passed
// 40 ms (wdlock "late", 1426 of 2400; wdtrail.csv: 960 of 1390 of those one camera short, the wanted frame still being
// drawn). Each such frame showed WoW's frame for the camera before: WoW's world one step behind BG3's characters and
// camera, the "visual desync" he saw. The turnaround is learnt from every frame for a lock camera that arrives,
// whether its BG3 frame still waited for it or not (a slot's ready time minus the time its camera's packet was
// written), so frames that come after the deadline count too and the deadline is not held down by its own cut-off.
// Deadline = the longest of the last LKD_W turnarounds + 2 ms, never under 40 ms (the old constant: a quick machine
// waits as before) nor over 100 ms (a WoW side slower than that is stalled, not drawing). A WoW side that delivers
// nothing adds no samples, so a stall cannot raise it. "wdlock deadline" lines log each change.
// The longest, not a percentile: it was the 95th, which by its own definition lets one frame in twenty pass the
// deadline wherever WoW's slow frames are longer than the 40 ms floor, against a bound of one in fifty late (the
// bench's lock_hit_min 0.98). In a fight with stand-ins WoW had stretches of 40 to 57 ms frames (Mac 0.2.0.4 bench,
// fight-standins: "p50 21.0 p95 55.3 ms"), each cost every frame of the stretch until six had been late, and 21 of 900
// frames showed WoW a camera behind (879 on the very camera, 0.9767). A longer deadline costs nothing while WoW's
// frames come: a wait ends when the frame is there. It costs its length only for a frame that never comes, and
// those are bounded by LKD_MAX_NS and the stall rule below.
#define LKD_RING 64            // packets whose camera's frame may still arrive
#define LKD_W 300              // turnarounds the deadline is taken from (6 s at 50 a second: a fight's slow stretches recur within it)
#define LKD_MIN_NS 40000000ull
#define LKD_MAX_NS 100000000ull
// Turnarounds are taken again as soon as one came after the deadline: that frame is the measurement that says the
// deadline is too short, and the next slow frame is waited for. (It was six of them, and before that "every 30
// samples": a second of frames one camera behind after a setting that slows WoW.)
#define LKD_FAST 1
// A packet that came more than LKD_GAP_NS after the one before is not learnt from: benilla waits at most 60 ms for the
// next packet (patch 0013's MAX_WAIT) and then redraws the old camera, so that packet's frame waited for a redraw to
// end (an unfocused or throttled BG3, a low frame cap): its turnaround is not WoW's.
#define LKD_GAP_NS 60000000ull
// No frame for any lock camera for LKD_STALE_NS (benilla's own lockstep timeout, 250 ms): WoW is stalled (a load, a
// crash, a logout), and BG3's frames stop waiting for it until one comes. Before, every frame waited the whole
// deadline (up to 100 ms) for as long as the stall lasted.
#define LKD_STALE_NS 250000000ull
static struct {
    struct { uint32_t seq; uint64_t t0, gap; } p[LKD_RING];  // a lock camera's packet: seq 0 free or its frame seen
    uint32_t pn;
    uint32_t tt[LKD_W];        // turnarounds, microseconds
    uint32_t tn, tnew, tlate;  // samples held (<= LKD_W), new since the deadline was last taken, and of those after it
    uint64_t deadline_ns;
    uint64_t seen, said, unsaid, said_ns;
    uint64_t last_t0;          // the last packet's time (for `gap`)
    uint64_t unanswered_ns;    // the first packet written since a frame for a lock camera last came (0: none since)
    int stalled; uint64_t stall_ns, stall_frames, stall_total;
    uint64_t gapped;           // samples left out (LKD_GAP_NS)
} g_lkd = {.deadline_ns = LKD_MIN_NS};
static int lkd_cmp(const void* a, const void* b) { const uint32_t x = *(const uint32_t*)a, y = *(const uint32_t*)b; return x < y ? -1 : x > y; }
// Under g_wr.m: every ready slot drawn for a lock camera whose packet is held gives that packet's turnaround.
static void lkd_learn(void) {
    for (int j = 0; j < WR_N; j++) {
        const WowSlot* w = &g_wr.s[j];
        if ((w->state != 2 && w->state != 3) || w->gen != g_wr.gen || !(w->cam & WDG_SEQ) || !w->ready_ns) continue;
        for (uint32_t i = 0; i < LKD_RING; i++) {
            if (g_lkd.p[i].seq != w->cam) continue;
            if (w->ready_ns > g_lkd.p[i].t0) {
                g_lkd.unanswered_ns = 0;
                if (g_lkd.stalled) {
                    g_lkd.stalled = 0;
                    logf_("wdlock: WoW's frames for lock cameras are back after %.2f s; %llu BG3 frames did not wait for it meanwhile",
                          (w->ready_ns - g_lkd.stall_ns) / 1e9, (unsigned long long)g_lkd.stall_frames);
                }
                if (g_lkd.p[i].gap > LKD_GAP_NS) { g_lkd.gapped++; g_lkd.p[i].seq = 0; break; }
                const uint64_t us = (w->ready_ns - g_lkd.p[i].t0) / 1000;
                g_lkd.tt[(g_lkd.seen++) % LKD_W] = us > 0xffffffffull ? 0xffffffffu : (uint32_t)us;
                if (g_lkd.tn < LKD_W) g_lkd.tn++;
                g_lkd.tnew++;
                if (us * 1000 > g_lkd.deadline_ns) g_lkd.tlate++;
            }
            g_lkd.p[i].seq = 0;
            break;
        }
    }
    if (g_lkd.tn < 30 || (g_lkd.tnew < 30 && g_lkd.tlate < LKD_FAST)) return;
    g_lkd.tnew = 0; g_lkd.tlate = 0;
    uint32_t s[LKD_W];
    memcpy(s, g_lkd.tt, g_lkd.tn * sizeof s[0]);
    qsort(s, g_lkd.tn, sizeof s[0], lkd_cmp);
    const uint32_t p50 = s[g_lkd.tn / 2], p95 = s[(g_lkd.tn * 95) / 100], longest = s[g_lkd.tn - 1];
    uint64_t d = (uint64_t)longest * 1000 + 2000000ull;
    if (d < LKD_MIN_NS) d = LKD_MIN_NS;
    if (d > LKD_MAX_NS) d = LKD_MAX_NS;
    const uint64_t old = g_lkd.deadline_ns;
    if (d + 1000000ull < old || d > old + 1000000ull) {  // a change of more than 1 ms
        g_lkd.deadline_ns = d;
        // Every change while few, then at most one line a second (a count would hide a long session's later switches).
        const uint64_t tn = now_ns();
        if (g_lkd.said < 60 || tn - g_lkd.said_ns >= 1000000000ull) {
            g_lkd.said++; g_lkd.said_ns = tn;
            logf_("wdlock deadline: %.1f ms (was %.1f): WoW's turnaround p50 %.1f p95 %.1f longest %.1f ms over the last %u frames for a lock camera"
                  " (%llu changes not logged since the last line; %llu frames left out so far: packets more than %.0f ms apart)",
                  d / 1e6, old / 1e6, p50 / 1e3, p95 / 1e3, longest / 1e3, g_lkd.tn, (unsigned long long)g_lkd.unsaid, (unsigned long long)g_lkd.gapped, LKD_GAP_NS / 1e6);
            g_lkd.unsaid = 0;
        } else g_lkd.unsaid++;
    }
}
// WoW's frame changed its layout (a new size: BG3's resolution, the window, a display) or outgrew the buffer: a new
// generation. Before, the buffer was freed and remade at once while BG3's frames in flight and the frame just
// recorded still read it, and the one set was written again under them (a GPU fault or garbage, on Vulkan undefined).
// Grown with half again as much room, so dragging a window's edge makes few buffers.
static int lk_new_gen(const WowSlot* w, uint64_t n) {
    const uint64_t have = g_lk.b.b ? g_lk.b.size : 0;
    uint64_t want = have >= n ? have : (n > have + have / 2 ? n : have + have / 2);
    want = (want + 0xfffffull) & ~0xfffffull;  // whole MiB
    const wb_buf nb = GPU->buf_make(want, WB_BUF_STORAGE | WB_BUF_COPY_DST);  // made while the old one lives: never its handle
    if (!nb) return 0;
    const wb_buf ob = g_lk.b.b;
    // The buffer and the layout its frame will have, published together: a frame recorded from here on is submitted
    // after this lock's copy fills the buffer, and reads it with this stride (wd_draw reads both inside the generation).
    __atomic_add_fetch(&g_lkg.gen, 1, __ATOMIC_ACQ_REL);   // odd: being published
    g_lk.b.b = nb; g_lk.b.size = want;
    g_lk.m.ww = w->ww; g_lk.m.wh = w->wh; g_lk.m.cbpr = w->cbpr; g_lk.m.dbpr = w->dbpr;
    __atomic_add_fetch(&g_lkg.gen, 1, __ATOMIC_ACQ_REL);   // even: the new generation
    wbuf_retire(ob);  // BG3's frames recorded before read it: freed WBUF_RETIRE presents from now
    if (g_lkg.made++ < 40 || g_lkg.made % 100 == 0)
        logf_("wdlock: lock buffer %llu bytes (was %llu) for WoW's frame %ux%u (was %ux%u), generation %u; the old one is freed %d presents from now",
              (unsigned long long)want, (unsigned long long)have, w->ww, w->wh, g_lkg.ww, g_lkg.wh, g_lkg.gen >> 1, WBUF_RETIRE);
    g_lkg.ww = w->ww; g_lkg.wh = w->wh; g_lkg.cbpr = w->cbpr; g_lkg.dbpr = w->dbpr;
    return 1;
}
static void wd_lock_submit(uint64_t hq) {
    if (!g_cc.wdepth || !g_wr.d) return;
    if (g_lk_sent_) {
        // Locked once since the last present. A G-buffer sample newer than the locked one means either a frame BG3 rendered
        // and did not present (a swapchain remade, no drawable: that frame's next lock is skipped, one camera step behind)
        // or BG3 recording the next frame before this frame's last submit (where a second lock would be wrong). Counted per
        // sample, so a run tells the two apart before the guard is changed: this count rising in plain play is the second.
        static uint64_t locked_t_seen;
        pthread_mutex_lock(&g_pace.m);
        uint64_t newest = 0;
        for (uint32_t i = 0; i < PACE_CBS; i++) if (g_pace.cbs[i].cb && g_pace.cbs[i].t > newest) newest = g_pace.cbs[i].t;
        const uint64_t locked = g_pace.framed_ok ? g_pace.framed.t : 0;
        pthread_mutex_unlock(&g_pace.m);
        if (newest > locked && newest != locked_t_seen) { locked_t_seen = newest; g_lks.unpresented++; }
        return;
    }
    // this frame's camera: the G-buffer sample recorded since the last present, newest
    static uint64_t last_present; static uint64_t last_t;
    const uint64_t pres = __atomic_load_n(&g_req.presents, __ATOMIC_RELAXED);
    PaceSample best; int found = 0;
    pthread_mutex_lock(&g_pace.m);
    for (uint32_t i = 0; i < PACE_CBS; i++) if (g_pace.cbs[i].cb && g_pace.cbs[i].t > last_t && (!found || g_pace.cbs[i].t > best.t)) { best = g_pace.cbs[i]; found = 1; }
    if (found) { g_pace.framed = best; g_pace.framed_ok = 1; last_t = best.t; }
    pthread_mutex_unlock(&g_pace.m);
    if (!found) { if (last_present != pres) { g_lks.none++; last_present = pres; } return; }
    last_present = pres;
    g_lk_sent_ = 1;
    if (!(g_tav.mesh_ok || !g_tav.n)) return;
    if (g_cc.wdgcam) {
        static uint64_t prev_lock, built, stale, said; static uint32_t wseq;
        float re[3], rf[3], ru[3], vp[16]; uint64_t rt;
        pthread_mutex_lock(&g_lkr.m); memcpy(re, g_lkr.eye, 12); memcpy(rf, g_lkr.fwd, 12); memcpy(ru, g_lkr.up, 12); memcpy(vp, g_lkr.vp, 64); rt = g_lkr.t; pthread_mutex_unlock(&g_lkr.m);
        uint8_t base[96]; int bok = 0;
        pthread_mutex_lock(&g_pc.m); if (g_pc.n) { memcpy(base, g_pc.r[(g_pc.head + PC_N - 1) % PC_N].rec, 96); bok = 1; } pthread_mutex_unlock(&g_pc.m);
        // The record itself: wowbg3_lock.inc.c (shared with the Metal plugin).
        float v[11];
        uint32_t nseq = (wseq + 1) & ~WDG_SEQ; if (!nseq) nseq = 1;
        const uint32_t s = WDG_SEQ | nseq;
        uint8_t* c = g_wdg_cam_;
        if (rt > prev_lock && bok && g_tav.seq && wdg_record(c, base, re, rf, ru, vp, g_tav.centre, g_tav.wow, s, v)) {
            wseq = nseq;
            pthread_mutex_lock(&g_wdg.m); g_wdg.seq[g_wdg.next] = s; memcpy(g_wdg.rec[g_wdg.next], c, 96); g_wdg.next = (g_wdg.next + 1) % WDG_N; pthread_mutex_unlock(&g_wdg.m);
            g_wdg_pending_ = 1; built++;
            if (said < 3 || built % 600 == 0) {  // round trip: the record read back as sf_cam reads it must be the block's camera
                said++;
                float e[3], fw[3], ri[3], up[3], tx, ty;
                if (sf_cam(c, re, e, fw, ri, up, &tx, &ty)) {
                    double de = sqrt((double)e[0] * e[0] + (double)e[1] * e[1] + (double)e[2] * e[2]);
                    double df = fw[0] * rf[0] + fw[1] * rf[1] + fw[2] * rf[2], du = up[0] * ru[0] + up[1] * ru[1] + up[2] * ru[2];
                    float bfov; memcpy(&bfov, base + 44, 4); float basp; memcpy(&basp, base + 48, 4);
                    logf_("wdgcam: %llu built, %llu stale; round trip eye %.5f m, fwd dot %.7f, up dot %.7f; fov %.5f (plugin's %.5f), aspect %.5f (plugin's %.5f)",
                          (unsigned long long)built, (unsigned long long)stale, de, df, du, v[9], bfov, v[10], basp);
                }
            }
        } else stale++;
        prev_lock = now_ns();
    }
    const uint64_t tp0 = now_ns();
    tav_write_pose();
    const uint64_t tp1 = now_ns();
    const uint32_t want = g_lk_seq_;
    // the frame drawn from it
    const uint64_t t0 = now_ns();
    int got = -1;
    g_wr_hurry = 1;
    pthread_mutex_lock(&g_wr.m);
    lkd_learn();  // earlier lock cameras' frames that came since (late ones included)
    if (want & WDG_SEQ) {
        g_lkd.p[g_lkd.pn].seq = want; g_lkd.p[g_lkd.pn].t0 = tp1; g_lkd.p[g_lkd.pn].gap = g_lkd.last_t0 ? tp1 - g_lkd.last_t0 : 0;
        g_lkd.pn = (g_lkd.pn + 1) % LKD_RING;
        g_lkd.last_t0 = tp1;
        // The stall clock runs from the first packet WoW has not answered, not from its last frame: a pause of BG3's own
        // (a loading screen, the window away) writes no packets and is no stall of WoW's.
        if (!g_lkd.unanswered_ns) g_lkd.unanswered_ns = tp1;
    }
    uint64_t deadline = g_lkd.deadline_ns;
    if (g_lkd.unanswered_ns && tp1 > g_lkd.unanswered_ns + LKD_STALE_NS) {
        if (!g_lkd.stalled) {
            g_lkd.stalled = 1; g_lkd.stall_ns = g_lkd.unanswered_ns; g_lkd.stall_frames = 0;
            logf_("wdlock: WoW has answered no packet for %.0f ms: WoW is stalled, BG3's frames stop waiting for it until a frame comes",
                  (tp1 - g_lkd.unanswered_ns) / 1e6);
        }
        g_lkd.stall_frames++; g_lkd.stall_total++;
        deadline = 0;
    }
    pthread_mutex_unlock(&g_wr.m);
    for (;;) {
        pthread_mutex_lock(&g_wr.m);
        int newest = -1;
        for (int j = 0; j < WR_N; j++) {
            WowSlot* w = &g_wr.s[j];
            if ((w->state != 2 && w->state != 3) || w->gen != g_wr.gen) continue;
            if (w->cam == want) { got = j; break; }
            if (newest < 0 || (int32_t)(w->seq - g_wr.s[newest].seq) > 0) newest = j;
        }
        if (got < 0 && now_ns() - t0 >= deadline) {
            // At most one line a second (the first 40 per session alone said nothing of a stall late in it), with a count.
            static uint64_t said, said_ns, unsaid;
            const uint64_t tn = now_ns();
            if (deadline && (said < 40 || tn - said_ns >= 1000000000ull)) {
                said++; said_ns = tn;
                if (unsaid) logf_("wdlock miss: %llu more since the last line", (unsigned long long)unsaid);
                unsaid = 0;
                char b[160]; int o = 0;
                for (int j = 0; j < WR_N; j++) o += snprintf(b + o, sizeof b - o, " %u", g_wr.s[j].cam);
                uint32_t nc = 0; pthread_mutex_lock(&g_pc.m); if (g_pc.n) nc = g_pc.r[(g_pc.head + PC_N - 1) % PC_N].seq; pthread_mutex_unlock(&g_pc.m);
                logf_("wdlock miss: want %u, newest camera record %u, packet frame %u, slots' cameras%s", want, nc, g_tav.frame, b);
            } else if (deadline) unsaid++;
            got = newest; g_lks.misses++; pthread_mutex_unlock(&g_wr.m); break; }
        if (got >= 0) { g_lks.hits++; lkd_learn(); pthread_mutex_unlock(&g_wr.m); break; }
        if (g_wr.cv_ok) {  // patch 42: woken when the reader hands a frame over (at most 1 ms per look)
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            ts.tv_nsec += 1000000;
            if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
            os_cond_wait_until(&g_wr.cv, &g_wr.m, &ts);
            pthread_mutex_unlock(&g_wr.m);
        } else { pthread_mutex_unlock(&g_wr.m); usleep(150); }
    }
    g_wr_hurry = 0;
    const uint64_t waited = now_ns() - t0;
    if (g_cc.wdtime) {
        static FILE* tf; static uint64_t n;
        if (!tf) { tf = fopen(outp("/lktime.csv"), "w"); if (tf) fprintf(tf, "pose0_ns,pose1_ns,frame,want,got_cam,got_seq,waited_ns,hit,present\n"); }
        if (tf) { fprintf(tf, "%llu,%llu,%u,%u,%u,%u,%llu,%d,%llu\n", (unsigned long long)tp0, (unsigned long long)tp1, g_tav.frame, want,
                          got >= 0 ? g_wr.s[got].cam : 0, got >= 0 ? g_wr.s[got].seq : 0, (unsigned long long)waited, got >= 0 && g_wr.s[got].cam == want,
                          (unsigned long long)pres); if (++n % 60 == 0) fflush(tf); }
    }
    {
        static FILE* tf; static uint64_t lines;
        if (!tf) { tf = fopen(outp("/wdtrail.csv"), "w"); if (tf) fprintf(tf, "present,want,newest,match,err,err2,sure,slotcam,hit,eye_m,ang_deg,gb_eye_m,gb_dt_ms,wait_ms,turn_deg,vpw,vp_x,vp_y,vp_z,b1_x,b1_y,b1_z,b2_x,b2_y,b2_z\n"); }
        if (tf) {
            float re[3], rf[3]; double vpe[4]; uint64_t rt;
            pthread_mutex_lock(&g_lkr.m); memcpy(re, g_lkr.eye, 12); memcpy(rf, g_lkr.fwd, 12); memcpy(vpe, g_lkr.vpe, sizeof vpe); rt = g_lkr.t; pthread_mutex_unlock(&g_lkr.m);
            uint32_t m = 0; float err = -1, err2 = -1;
            int mok = pace_match(best.eye, &m, &err, &err2);
            int sure = mok && err < 0.05f && err2 > err + 0.02f && err2 < 1e29f;
            uint32_t nc = 0; pthread_mutex_lock(&g_pc.m); if (g_pc.n) nc = g_pc.r[(g_pc.head + PC_N - 1) % PC_N].seq; pthread_mutex_unlock(&g_pc.m);
            uint32_t sc = got >= 0 ? g_wr.s[got].cam : 0;
            double em = -1, ad = -1;
            uint8_t crec[96]; float e[3], fw[3], ri[3], up[3], tx, ty;
            if (sc && sf_cam_rec(sc, crec) && sf_cam(crec, re, e, fw, ri, up, &tx, &ty)) {
                em = sqrt((double)e[0] * e[0] + (double)e[1] * e[1] + (double)e[2] * e[2]);
                double dt = fw[0] * rf[0] + fw[1] * rf[1] + fw[2] * rf[2]; if (dt > 1) dt = 1; if (dt < -1) dt = -1;
                ad = acos(dt) * 57.29577951308232;
            }
            static float pf[3]; static int pf_ok;
            double turn = -1;
            if (pf_ok) { double dt = pf[0] * rf[0] + pf[1] * rf[1] + pf[2] * rf[2]; if (dt > 1) dt = 1; if (dt < -1) dt = -1; turn = acos(dt) * 57.29577951308232; }
            memcpy(pf, rf, 12); pf_ok = 1;
            double ge = sqrt((double)(best.eye[0] - re[0]) * (best.eye[0] - re[0]) + (double)(best.eye[1] - re[1]) * (best.eye[1] - re[1]) + (double)(best.eye[2] - re[2]) * (best.eye[2] - re[2]));
            fprintf(tf, "%llu,%u,%u,%u,%.4f,%.4f,%d,%u,%d,%.4f,%.4f,%.4f,%.2f,%.2f,%.4f,%.6g,%.5f,%.5f,%.5f,%.5f,%.5f,%.5f,%.5f,%.5f,%.5f\n", (unsigned long long)pres, want, nc, m, err, err2, sure, sc,
                    sc == want, em, ad, ge, ((double)rt - (double)best.t) / 1e6, waited / 1e6, turn, vpe[3], vpe[3] ? vpe[0] / vpe[3] : 0, vpe[3] ? vpe[1] / vpe[3] : 0, vpe[3] ? vpe[2] / vpe[3] : 0,
                    best.eye[0], best.eye[1], best.eye[2], re[0], re[1], re[2]);
            if (++lines % 60 == 0) fflush(tf);
        }
    }
    g_lks.wait_ns += waited; if (waited > g_lks.wait_max) g_lks.wait_max = waited;
    if (++g_lks.frames % 300 == 0) {
        logf_("wdlock: %llu frames, %llu on the very camera, %llu late, %llu presents with no camera yet; wait mean %.2f ms max %.2f ms; deadline %.1f ms; "
              "%llu frames did not wait (WoW stalled), %llu new cameras with the last frame not presented (no lock for them)",
              (unsigned long long)g_lks.frames, (unsigned long long)g_lks.hits, (unsigned long long)g_lks.misses, (unsigned long long)g_lks.none,
              g_lks.wait_ns / 1e6 / 300, g_lks.wait_max / 1e6, g_lkd.deadline_ns / 1e6, (unsigned long long)g_lkd.stall_total, (unsigned long long)g_lks.unpresented);
        g_lks.wait_ns = 0; g_lks.wait_max = 0;
    }
    if (got < 0) return;
    // WoW's frame into the lock's buffer on a command context of ours, submitted to this queue before BG3's
    // command buffers of this submit: four contexts in turn, each waited for (at most 100 ms) before it is used again.
    if (!g_lks.made) {
        for (int k = 0; k < LK_N; k++)
            if (!(g_lks.cb[k] = GPU->cmd_make(hq)) || !(g_lks.f[k] = GPU->fence_make(1))) return;
        g_lks.made = 1;
    }
    WowSlot* w = &g_wr.s[got];
    const uint64_t n = (uint64_t)w->cbpr * w->wh + (uint64_t)w->dbpr * w->wh;
    if (!g_lk.b.b || g_lk.b.size < n || w->ww != g_lkg.ww || w->wh != g_lkg.wh || w->cbpr != g_lkg.cbpr || w->dbpr != g_lkg.dbpr)
        if (!lk_new_gen(w, n)) return;
    const uint32_t k = g_lks.n++ % LK_N;
    GPU->fence_wait(g_lks.f[k], 100000000ull);
    GPU->fence_reset(g_lks.f[k]);
    const wb_cmd c = g_lks.cb[k];
    GPU->cmd_begin(c);
    GPU->barrier_buf(c, w->b.b, WB_ST_HOST_WRITE, WB_ST_COPY_SRC);
    GPU->barrier_buf(c, g_lk.b.b, WB_ST_SHADER_READ, WB_ST_COPY_DST);
    GPU->copy_buf(c, w->b.b, 0, g_lk.b.b, 0, n);
    GPU->barrier_buf(c, g_lk.b.b, WB_ST_COPY_DST, WB_ST_SHADER_READ);
    if (!GPU->cmd_submit(hq, c, g_lks.f[k])) return;
    g_lk.m.ww = w->ww; g_lk.m.wh = w->wh; g_lk.m.cbpr = w->cbpr; g_lk.m.dbpr = w->dbpr; g_lk.m.code = w->code; g_lk.m.cam = w->cam ? w->cam : 1; g_lk.m.wnear = w->wnear; g_lk.m.wzoff = w->wzoff; g_lk.m.glight = w->glight;
    uint8_t crec[96]; float zero[3] = {0, 0, 0}, e[3], fw[3], ri[3], up[3], tx, ty;
    if (w->cam && sf_cam_rec(w->cam, crec) && sf_cam(crec, zero, e, fw, ri, up, &tx, &ty)) { g_lk.tx = tx; g_lk.ty = ty; g_lk.have = 1; }
}

#include "wowbg3_wdeye_spv.h"
static struct { WBuf host; uint64_t res, off, n, runs; int ready, failed; wb_layout layout; wb_pipe pipe; wb_set set; wb_cmd cb; wb_fence f;
                uint64_t set_res, set_off; } g_eye;
static void wd_eye_after(wb_cmd cb) {
    wb_host_slot sl;
    if (!GPU->host_bound(cb, 1) || !GPU->host_pipe(1) || GPU->host_shader(1, WB_STAGE_COMPUTE) != 0x7387a4a6b28ed0d9ull) return;
    if (!GPU->host_slot(1, 1, 2, &sl) || !sl.res) return;
    __atomic_store_n(&g_eye.off, sl.off - sl.dyn, __ATOMIC_RELAXED);
    __atomic_store_n(&g_eye.res, sl.res, __ATOMIC_RELEASE);
    g_eye.runs++;
}
static int wd_eye_make(uint64_t hq) {
    if (g_eye.ready) return 1;
    if (g_eye.failed) return 0;
    g_eye.failed = 1;
    // BG3's eye-state block (28 bytes of it) in, 32 bytes of ours out.
    const wb_binding b[2] = {{0, WB_BIND_STORAGE, WB_STAGE_COMPUTE, 1}, {1, WB_BIND_STORAGE, WB_STAGE_COMPUTE, 1}};
    const wb_layout_desc ld = {.b = b, .n = 2, .push_bytes = 0, .push_stages = 0};
    if (!(g_eye.layout = GPU->layout_make(&ld))) return 0;
    const wb_compute_desc cd = {.cs = {wowbg3_wdeye_comp, sizeof wowbg3_wdeye_comp, NULL, "main"}, .layout = g_eye.layout};
    if (!(g_eye.pipe = GPU->compute_make(&cd))) return 0;
    if (!(g_eye.set = GPU->set_make(g_eye.layout))) return 0;
    if (!(g_eye.cb = GPU->cmd_make(hq)) || !(g_eye.f = GPU->fence_make(1))) return 0;
    if (!wbuf_fit(&g_eye.host, 64, WB_BUF_STORAGE | WB_BUF_HOST)) return 0;
    g_eye.ready = 1; g_eye.failed = 0;
    logf_("wdeyelog: readback ready");
    return 1;
}
static void wd_eye_readback(uint64_t hq) {
    uint64_t res = __atomic_load_n(&g_eye.res, __ATOMIC_ACQUIRE), off = __atomic_load_n(&g_eye.off, __ATOMIC_RELAXED);
    if (!res || !wd_eye_make(hq)) return;
    if (!GPU->fence_wait(g_eye.f, 0)) return;  // the last copy still running: next time
    if (g_eye.n++ % 120 == 0) {
        float f[8]; memcpy(f, wbuf_map(&g_eye.host), sizeof f);
        logf_("wdeyelog: eye state (buffer %llx+%llu, %llu eye runs): %g %g %g %g %g %g %g [%g]", (unsigned long long)res, (unsigned long long)off,
              (unsigned long long)g_eye.runs, f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7]);
    }
    if (g_eye.set_res != res || g_eye.set_off != off) {
        const wb_write w[2] = {{.binding = 0, .kind = WB_BIND_STORAGE, .off = off, .range = 28, .host_buf = res},
                               {.binding = 1, .kind = WB_BIND_STORAGE, .buf = g_eye.host.b, .off = 0, .range = 32}};
        GPU->set_write(g_eye.set, w, 2);
        g_eye.set_res = res; g_eye.set_off = off;
    }
    GPU->fence_reset(g_eye.f);
    GPU->cmd_begin(g_eye.cb);
    GPU->barrier_all(g_eye.cb, WB_ST_SHADER_READ);  // what BG3's eye pass wrote, before our read of it
    GPU->bind_pipe(g_eye.cb, g_eye.pipe);
    GPU->bind_set(g_eye.cb, g_eye.layout, 0, g_eye.set);
    GPU->dispatch(g_eye.cb, 1, 1, 1);
    GPU->barrier_buf(g_eye.cb, g_eye.host.b, WB_ST_SHADER_WRITE, WB_ST_HOST_READ);
    GPU->cmd_submit(hq, g_eye.cb, g_eye.f);
}

__attribute__((visibility("hidden"))) void wd_eye_readback_(uint64_t hq) { wd_eye_readback(hq); }
