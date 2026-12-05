// ---------------------------------------------------------------- ground surfaces shown
// BG3's ground surfaces (water, grease, fire, ice, acid, poison, blood...) drawn on WoW's ground in
// the composite, with BG3's own look (the chosen route: BG3's G-buffer gets WoW's real
// ground colours, BG3's own surface systems change them, the composite shows that change).
//
// How BG3 draws a surface (harness traces): EoCSurfaceMeshGenerate (async compute) builds
// a screen grid from the linear depth and the decal normal; each surface type then draws twice with
// it: a G-buffer decal (vertex shader SF_VS_DECAL) in the deferred decal pass (scene depth, normal,
// albedo, surface and a fourth target, alpha-blended), and a forward layer (SF_VS_FWD) alpha-blended
// into BG3's pre-lighting HDR target (B10G11R11; the sky is cleared into it first), which BG3's
// lighting composite then adds to the deferred lighting. In world mode BG3's void has no light on
// the ground (WoW's ground in BG3's own frame is black), so BG3's own final pixels cannot be shown;
// and WoW's colour is already lit. So the composite takes BG3's change of the ground in linear light,
// lit like WoW's own pixel (unit light: WoW's lit colour is the albedo):
//   out = WoW + (A1 - A0) + H
//   A0 = the albedo this layer gives WoW's ground (WoW's own colour there, wowbg3_surf_alb.frag),
//   A1 = BG3's albedo after its surface decals (copied right after the decal pass),
//   H  = BG3's pre-lighting target after the forward surface layers (copied right after that pass;
//        it holds only them on WoW's ground: the void's ambient there is about 0.001).
// Per BG3 frame (slot, by the ground injection's serial): Z (the injection's 5th target: WoW's ground
// view depth, 0 where BG3's own geometry stays) and A0; A1 and H in a ring of copy slots of their own:
// BG3 records its decal and forward command buffers in parallel with (often before) the G-buffer's,
// so a copy goes to the slot of the present count it was recorded at and learns its frame when its
// command buffer is submitted (after that frame's G-buffer command buffer: surf_submit_cb). The compositor maps each WoW
// pixel to its world point (WoW's depth, the camera WoW's frame was drawn for) and looks it up in the
// presented BG3 frame where that point is WoW's ground too (wowbg3_compose.comp, surf_delta).
//
// Hooks: ground_inject picks the slot (surf_inject); the end of BG3's G-buffer command buffer runs the
// albedo pass (surf_end_cb); begin_pass / draws / end of pass find the surface draws and copy A1 and H
// (surf_pass_begin, surf_draw, surf_pass_end); void_skip keeps the surface draws; the compositor reads
// the presented frame's slot (surf_for_compose). Compose word "surf" turns all of it on (with
// "ground"); "surfdbg" paints matched surface pixels magenta and unmatched ground red, "surfpix" uses
// BG3's own pixel instead of the reprojection, "sdec=", "sfwd=" weigh the decal and forward parts
// (default 1), "sfloor=" the forward floor (0.004), "stol=" the depth match (0.15 m).
// Without surface draws for SF_IDLE presents the albedo pass and WoW's frame copy stop (sf_active):
// what remains then is the injection's fifth target.
// Included by wowbg3_capture.c after wowbg3_ground.inc.c.
#include "wowbg3_surf_spv.h"

// BG3 frames in flight between their recording and their present. Three was enough at 1280x720 with
// three swapchain images (at most one ahead seen), and too few at 3440x1440 with four: one present in
// four found its slot already taken by a later frame, the compositor then drew no surface at all for
// that frame, and BG3's ground surfaces flickered at a quarter of the frame rate (the beta's "surfaces
// flicker"; his log: `composited 225 (no surface 0, stale 75` per 300 frames, over and over). Six
// leaves room for twice the depth seen; `stale` in the surf line stays at 0 while it is enough, and
// `the deepest frame in flight` below says how close it is.
#define SF_SLOTS 6
#define SF_VS_DECAL 0x36d714a019831c05ull  // surface G-buffer decal (deferred decal pass)
#define SF_VS_FWD 0xe0eca4a6adff9a7aull    // surface forward layer (BG3's pre-lighting HDR target)
#define SF_PC 192                          // albedo pass push constants (wowbg3_surf_alb.frag)
#define SF_SETS 8                          // albedo pass descriptor sets (by injection serial: never updated while a frame in flight uses it)
#define SF_IDLE 60                         // presents without a surface draw after which the albedo pass and WoW's frame copy stop

typedef WImg SfImg;  // an image of the layer's own with its view (plugins/gpu/wowbg3_gpu_util.inc.c)
typedef struct {
    SfImg z, a0;                 // R32F, RGBA8
    uint32_t w, hgt;
    uint64_t serial;             // the ground injection (g_gr.serial) this slot belongs to
    uint64_t alb_serial;         // albedo pass recorded for that serial
    GrRec rec;                   // frame N's camera (BG3's per-view block)
    float inv[16];               // inverse of rec.vp (column-major, clip -> eye-relative world)
    uint8_t pc[SF_PC];           // albedo pass push constants, made at the injection
    int have_pc;
    int wc;                      // WoW frame K for the albedo pass: the layer's copy g_sf.wc[wc]
    uint32_t wcam;               // its camera seq
    wb_view alb_view;            // albedo pass: our view of BG3's albedo (drawn with A0)
    uint64_t fb_img;             // the image it is of
    uint64_t q_pending;          // timestamps written (bit per pair) and not read back yet
} SfSlot;
typedef struct {
    SfImg a1, h;                 // RGBA8 (BG3's albedo after its decals), R32UI (BG3's B10G11R11 target after the forward layers)
    uint32_t w, hgt;
    uint64_t key;                // the present count its copies were recorded at
    uint64_t dec_serial, fwd_serial;  // the frame (injection serial) whose decal / forward copy it holds, from the submission
} SfCopy;
#define SF_COPIES 4

static struct {
    pthread_mutex_t m;
    int ready, failed;
    int d;  // made once
    SfSlot s[SF_SLOTS];
    SfCopy c[SF_COPIES];
    uint32_t alb_fmt;            // BG3's albedo: the API's format, the table's name for it, the layout its G-buffer pass leaves it in
    wb_format alb_wfmt;
    int32_t alb_lay;
    wb_target_sig sig;           // the albedo pass's targets: BG3's albedo and A0
    wb_layout layout;
    wb_pipe pipe;
    wb_set sets[SF_SETS];        // albedo pass: Z, WoW frame
    SfImg dummy[4];              // 1x1 stand-ins for the compositor when there are no surfaces (Z, A0, A1, H)
    int dummy_init;
    uint64_t alb_img;            // BG3's G-buffer albedo (the G-buffer pass's second colour target)
    // WoW's composited frame copied by each compositor submission (surf_compose_copy), alternately:
    // the albedo pass of a BG3 frame recorded after it reads it (GPU order: that copy, BG3's frame, the
    // next copy into the other one), without holding the reader's slots.
    WBuf wc[2];
    struct { uint32_t ww, wh, cbpr, dbpr, code, cam; float wnear, wzoff; uint32_t glight; } wcm[2];
    int wc_latest;               // the copy recorded last, -1 none
    wb_query qp;                 // GPU time: per slot, pairs albedo pass / decal copy / forward copy
    struct { wb_cmd cb; int slot; uint64_t serial; } pend[16];  // G-buffer command buffers owing the albedo pass
    struct { uint64_t cb; int ci, fwd; } copies[32];  // command buffers with a decal / forward copy: their copy slot
    uint32_t copies_next;
    // statistics since the last log
    uint64_t injects, albs, nowow, nocam, decs, fwds, keeps, composed, nosurf, stale, other_frame;
    uint64_t nodec, nofwd;  // the frame had one kind of copy but not the other
    // BG3's surface draws by kind (1 decal, 2 forward), counted per draw whatever the copies do (with "wdepth" there is no
    // albedo pass and no decal copy, so only these say a surface was drawn): in a pass surf_pass_begin took, outside one,
    // and of those outside one the ones the void took out (a surface the void hides is a surface not shown)
    uint64_t sdraw[3], sout[3], sdrop[3];
    uint64_t deepest;   // the furthest a recorded frame ran ahead of the presented one (SF_SLOTS must beat it)
    uint64_t last_serial;  // the newest frame recorded (for `deepest`)
    uint64_t endwhy[8];  // 6 sf_init failed, 7 BG3's view-projection not invertible
     // owed albedo passes not recorded: 0 no owed pass found at the end, 1 slot moved on, 2 no push constants, 3 surf off or no albedo, 4 view or framebuffer, 5 no WoW copy
    uint64_t gpu_alb, gpu_dec, gpu_fwd, n_alb, n_dec, n_fwd;
    uint64_t px_sp, px_ok, px_bad, px_frames;
    int64_t kage_sum; uint64_t kage_n;
    float dot_f, dot_r, dot_u, eye_max;  // WoW frame's mapped camera vs BG3's own axes (1, 1, 1 when the mapping is right)
    uint64_t dots;
    uint64_t presents;
    uint64_t last_draw;          // present count + 1 when BG3 last recorded a surface draw (0 never)
    uint64_t idle;               // injections without the albedo pass: no surface draw in the last SF_IDLE presents
    // request "surflog<N>": one line per present to OUT_DIR/surflog.txt (research: ghosts, smear)
    FILE* lf;
    int log_left;
    uint32_t last_sp, last_ok, last_bad;
} g_sf = {.m = PTHREAD_MUTEX_INITIALIZER, .dot_f = 2, .dot_r = 2, .dot_u = 2, .wc_latest = -1};

// Surfaces drawn lately: the albedo pass and WoW's frame copy run only then (no cost without surfaces;
// a surface's first frames after a pause composite once the next BG3 frame has the albedo pass).
static int sf_active(void) {
    if (g_cc.fxbg) return 1;
    uint64_t l = __atomic_load_n(&g_sf.last_draw, __ATOMIC_RELAXED);
    return l && __atomic_load_n(&g_req.presents, __ATOMIC_RELAXED) + 1 - l < SF_IDLE;
}

// The pass being recorded on this thread (swapchain size, with BG3's scene depth): its attachments
// and the surface draws seen in it.
static __thread wb_cmd t_sf_cb;
static __thread uint32_t t_sf_n;
static __thread uint64_t t_sf_img[8];
static __thread int32_t t_sf_fin[8];
static __thread int t_sf_dec, t_sf_fwd;
static __thread uint64_t t_sf_pipe;  // last pipeline classified on this thread, and its kind
static __thread int t_sf_kind;
static __thread int t_sf_out;  // the last indexed draw's surface kind when it was outside the surfaces' pass (surf_draw)
// BG3's albedo layout on the G-buffer's command buffer after its pass (barriers update it).
static __thread wb_cmd t_sf_alb_cb;
static __thread int32_t t_sf_alb_lay;

// (sf_inverse: wowbg3_base.inc.c.)

// A WoW frame's camera in BG3's world, by the plan's mapping (wb_cam_in_bg3, wowbg3_base.inc.c). 1: done.
static int sf_cam(const uint8_t rec[96], const float eyeN[3], float eye[3], float fwd[3], float right[3], float up[3], float* tanx, float* tany) {
    if (!g_tav.seq) return 0;
    return wb_cam_in_bg3(rec, g_tav.centre, g_tav.wow, eyeN, eye, fwd, right, up, tanx, tany);
}
// The camera record with this seq (g_pc ring, filled by the reader thread and the present).
#define WDG_SEQ 0x40000000u
#define WDG_N 32
static struct { pthread_mutex_t m; uint32_t seq[WDG_N]; uint8_t rec[WDG_N][96]; uint32_t next, n; } g_wdg = {PTHREAD_MUTEX_INITIALIZER, {0}, {{0}}, 0, 0};
static int sf_cam_rec(uint32_t seq, uint8_t out[96]) {
    int ok = 0;
    if (seq & WDG_SEQ) {
        pthread_mutex_lock(&g_wdg.m);
        for (uint32_t i = 0; i < WDG_N && !ok; i++) if (g_wdg.seq[i] == seq) { memcpy(out, g_wdg.rec[i], 96); ok = 1; }
        pthread_mutex_unlock(&g_wdg.m);
        return ok;
    }
    pthread_mutex_lock(&g_pc.m);
    for (uint32_t i = 0; i < g_pc.n && !ok; i++) {
        const PaceCam* c = &g_pc.r[(g_pc.head + PC_N - 1 - i) % PC_N];
        if (c->seq == seq) { memcpy(out, c->rec, 96); ok = 1; }
    }
    pthread_mutex_unlock(&g_pc.m);
    return ok;
}

// Pipelines: the albedo pass (g_sf.m held).
static int sf_init(const wb_host_img* alb, int32_t alb_lay) {
    if (g_sf.ready) { g_sf.alb_lay = alb_lay; return g_sf.alb_fmt == alb->api_format; }
    if (g_sf.failed) return 0;
    g_sf.failed = 1;  // until everything below exists
    g_sf.d = 1;
    if (GPU->push_limit() < SF_PC) { logf_("surf: push constants limit %u < %d: off", GPU->push_limit(), SF_PC); return 0; }
    g_sf.alb_fmt = alb->api_format;
    g_sf.alb_wfmt = alb->fmt;
    g_sf.alb_lay = alb_lay;
    // The albedo pass: BG3's albedo, loaded and kept in the state it is in (its red, green and blue written), and
    // the slot's A0, cleared and left readable. The slot's Z is read as a storage image, WoW's frame as a buffer.
    g_sf.sig = (wb_target_sig){.color = {alb->fmt, WB_FMT_RGBA8}, .ncolor = 2, .samples = 1, .api_color = {alb->fmt == WB_FMT_OTHER ? alb->api_format : 0, 0}};
    const wb_binding b[2] = {{0, WB_BIND_STORAGE_IMAGE, WB_STAGE_FRAGMENT, 1}, {1, WB_BIND_STORAGE, WB_STAGE_FRAGMENT, 1}};
    const wb_layout_desc ld = {.b = b, .n = 2, .push_bytes = SF_PC, .push_stages = WB_STAGE_FRAGMENT};
    if (!(g_sf.layout = GPU->layout_make(&ld))) return 0;
    const wb_pipe_desc pd = {
        .vs = {wowbg3_surf_alb_vert, sizeof wowbg3_surf_alb_vert, NULL, "main"}, .fs = {wowbg3_surf_alb_frag, sizeof wowbg3_surf_alb_frag, NULL, "main"},
        .topo = WB_TOPO_TRIANGLES, .cull_back = 0, .front_ccw = 1, .depth_test = 0, .depth_write = 0,
        .out = {{.write_mask = 0x7}, {.write_mask = 0xf}}, .nout = 2, .layout = g_sf.layout, .target = g_sf.sig};
    if (!(g_sf.pipe = GPU->pipe_make(&pd))) { logf_("surf: pipeline not made"); return 0; }
    for (int k = 0; k < SF_SETS; k++) if (!(g_sf.sets[k] = GPU->set_make(g_sf.layout))) return 0;
    g_sf.qp = GPU->query_make(6 * SF_SLOTS);
    g_sf.ready = 1;
    g_sf.failed = 0;
    logf_("surf: ready (albedo format %u layout %d; timestamps %s)", alb->api_format, (int)alb_lay, g_sf.qp ? "on" : "off");
    return 1;
}

static void fb_retire(SfImg* i);  // wowbg3_fxbg.inc.c: freed once the GPU is past it
static void fb_retire_view(wb_view v);   // a view of ours of an image of BG3's, the same way
// The compositor's 1x1 stand-ins for frames without surfaces (g_sf.m held). 1: there.
static int sf_dummies(void) {
    if (g_sf.dummy[3].view) return 1;
    for (int k = 0; k < 4; k++) wimg_free(&g_sf.dummy[k]);
    const wb_format f[4] = {WB_FMT_R32F, WB_FMT_RGBA8, WB_FMT_RGBA8, WB_FMT_R32U};
    for (int k = 0; k < 4; k++)
        if (!wimg_make(&g_sf.dummy[k], f[k], 1, 1, WB_USE_STORAGE | WB_USE_COPY_DST)) {
            for (int j = 0; j < 4; j++) wimg_free(&g_sf.dummy[j]);
            return 0;
        }
    g_sf.dummy_init = 0;
    return 1;
}

// The slot's images at this size (g_sf.m held; a resize leaks the old ones to in-flight work).
static int sf_slot_images(SfSlot* s, uint32_t w, uint32_t h) {
    if (s->z.img && s->w == w && s->hgt == h) return 1;
    if (s->z.img) {  // a resize (BG3's scene changed size: upscaling on or off, a resolution): retired, freed once the GPU is past them
        fb_retire(&s->z); fb_retire(&s->a0);
        fb_retire_view(s->alb_view);
        s->alb_view = 0; s->fb_img = 0;
    }
    const uint32_t st = WB_USE_STORAGE;
    if (!wimg_make(&s->z, WB_FMT_R32F, w, h, st | WB_USE_COLOR | WB_USE_COPY_SRC) ||
        !wimg_make(&s->a0, WB_FMT_RGBA8, w, h, st | WB_USE_COLOR)) {
        wimg_free(&s->z); wimg_free(&s->a0);
        logf_("surf: images %ux%u not made", w, h);
        return 0;
    }
    s->w = w; s->hgt = h;
    s->alb_serial = 0;
    return 1;
}
// A copy slot's images at this size (g_sf.m held).
static int sf_copy_images(SfCopy* c, uint32_t w, uint32_t h) {
    if (c->a1.img && c->w == w && c->hgt == h) return 1;
    // A new size (BG3's scene changed size: a resolution, upscaling on or off): the old images may still be in command
    // buffers BG3 has not finished, so they are retired, not freed here.
    fb_retire(&c->a1); fb_retire(&c->h);
    const uint32_t u = WB_USE_STORAGE | WB_USE_COPY_DST;
    if (!wimg_make(&c->a1, WB_FMT_RGBA8, w, h, u) || !wimg_make(&c->h, WB_FMT_R32U, w, h, u)) {
        wimg_free(&c->a1); wimg_free(&c->h);
        logf_("surf: copy images %ux%u not made", w, h);
        return 0;
    }
    c->w = w; c->hgt = h; c->key = ~0ull; c->dec_serial = c->fwd_serial = 0;
    return 1;
}

// ground_inject (BG3's recording thread, after its G-buffer pass): this frame's slot, its Z view for
// the injection's fifth target, and what the albedo pass will need (WoW frame K, cameras). The
// albedo pass itself is recorded at the end of `cb` (surf_end_cb).
static wb_view surf_inject(wb_cmd cb, uint64_t serial, const GrRec* rec, uint32_t w, uint32_t h,
                           uint64_t alb_img, const wb_host_img* alb, int32_t alb_lay) {
    pthread_mutex_lock(&g_sf.m);
    wb_view zv = 0;
    g_sf.d = 1;
    SfSlot* s = &g_sf.s[serial % SF_SLOTS];
    if (!sf_slot_images(s, w, h)) { pthread_mutex_unlock(&g_sf.m); return 0; }
    s->serial = serial;
    if (serial > g_sf.last_serial) g_sf.last_serial = serial;
    s->rec = *rec;
    s->have_pc = 0;
    zv = s->z.view;
    g_sf.injects++;
    int want = g_cc.surf && sf_init(alb, alb_lay);
    if (g_cc.surf && !want) g_sf.endwhy[6]++;
    if (want && !sf_active()) { want = 0; g_sf.idle++; }
    if (g_cc.wdepth) want = 0;  // gate a: the placeholder stays neutral
    if (want) { want = sf_inverse(rec->vp, s->inv); if (!want) g_sf.endwhy[7]++; }
    if (want) g_sf.alb_img = alb_img;
    pthread_mutex_unlock(&g_sf.m);
    t_sf_alb_cb = cb;  // BG3's albedo as its G-buffer pass left it (barriers after it update this)
    t_sf_alb_lay = alb_lay;
    if (!want) return zv;
    // WoW frame K: the layer's copy of the frame composited last (surf_compose_copy).
    pthread_mutex_lock(&g_sf.m);
    int wc = g_sf.wc_latest;
    __typeof__(g_sf.wcm[0]) w0;
    if (wc >= 0) w0 = g_sf.wcm[wc];
    pthread_mutex_unlock(&g_sf.m);
    if (wc < 0 || !w0.cam) { __atomic_add_fetch(&g_sf.nowow, 1, __ATOMIC_RELAXED); return zv; }
    uint8_t crec[96];
    float eye[3], fwd[3], right[3], up[3], tx, ty;
    if (!sf_cam_rec(w0.cam, crec) || !sf_cam(crec, rec->eye, eye, fwd, right, up, &tx, &ty)) {
        __atomic_add_fetch(&g_sf.nocam, 1, __ATOMIC_RELAXED);
        return zv;
    }
    // Push constants (wowbg3_surf_alb.frag): inv, fwdN, eyeK (w tanx), fwdK (w tany), rightK, upK,
    // ww, wh, cbpr, dbpr, code, flags (1: decode code 2; 2: WoW's ground light given, in the
    // last word as bits), wnear, wzoff, 1/W, 1/H, gamma, ground light.
    uint8_t pc[SF_PC];
    float* f = (float*)pc;
    pthread_mutex_lock(&g_sf.m);
    memcpy(f, s->inv, 64);
    f[16] = rec->fwd[0]; f[17] = rec->fwd[1]; f[18] = rec->fwd[2]; f[19] = 0;
    f[20] = eye[0]; f[21] = eye[1]; f[22] = eye[2]; f[23] = tx;
    f[24] = fwd[0]; f[25] = fwd[1]; f[26] = fwd[2]; f[27] = ty;
    f[28] = right[0]; f[29] = right[1]; f[30] = right[2]; f[31] = 0;
    f[32] = up[0]; f[33] = up[1]; f[34] = up[2]; f[35] = 0;
    uint32_t* u = (uint32_t*)(f + 36);
    u[0] = w0.ww; u[1] = w0.wh; u[2] = w0.cbpr; u[3] = w0.dbpr; u[4] = w0.code; u[5] = (w0.code == 2 && !g_cc.wowraw) ? 1u : 0u;
    f[42] = w0.wnear; f[43] = (w0.wzoff > -100.0f && w0.wzoff < 100.0f) ? w0.wzoff : 0.0f;
    f[44] = 1.0f / (float)w; f[45] = 1.0f / (float)h;
    f[46] = g_cc.wgamma; f[47] = 0;
    if (g_cc.slight && w0.glight) { u[5] |= 2u; memcpy(&f[47], &w0.glight, 4); }
    if (s->serial == serial) {
        memcpy(s->pc, pc, SF_PC);
        s->have_pc = 1;
        s->wc = wc; s->wcam = w0.cam;
        // the end of this command buffer owes the albedo pass
        int k = 0;
        while (k < 16 && g_sf.pend[k].cb && g_sf.pend[k].cb != cb) k++;
        if (k == 16) { k = (int)(serial % 16); if (g_sf.pend[k].cb) g_sf.endwhy[0]++; }
        g_sf.pend[k].cb = cb; g_sf.pend[k].slot = (int)(serial % SF_SLOTS); g_sf.pend[k].serial = serial;
    }
    pthread_mutex_unlock(&g_sf.m);
    return zv;
}

// BG3 ends a command buffer (before the driver's End): the albedo pass when it is the G-buffer's.
static uint64_t g_sf_ends;  // command buffer ends seen (surf_end_cb), for the log line
static void surf_end_cb(wb_cmd cb) {
    __atomic_add_fetch(&g_sf_ends, 1, __ATOMIC_RELAXED);
    if (!g_sf.ready) return;
    pthread_mutex_lock(&g_sf.m);
    int k = 0;
    while (k < 16 && g_sf.pend[k].cb != cb) k++;
    if (k == 16) { pthread_mutex_unlock(&g_sf.m); return; }  // (most command buffers owe nothing)
    int si = g_sf.pend[k].slot;
    uint64_t serial = g_sf.pend[k].serial;
    g_sf.pend[k].cb = 0;
    SfSlot* s = &g_sf.s[si];
    if (s->serial != serial || !s->have_pc || !g_cc.surf || !g_sf.alb_img) {
        g_sf.endwhy[s->serial != serial ? 1 : !s->have_pc ? 2 : 3]++;
        pthread_mutex_unlock(&g_sf.m);
        return;
    }
    // Our view of BG3's albedo image
    if (!s->alb_view || s->fb_img != g_sf.alb_img) {
        // A new albedo image (BG3 keeps one G-buffer; a resize makes another): the old view may
        // still be in flight, so it is left (BG3 destroying its image frees the current one).
        if (s->alb_view) logf_("surf: BG3's albedo image changed (slot %d)", si);
        if (!(s->alb_view = GPU->host_view(g_sf.alb_img, 0, 0))) { s->fb_img = 0; g_sf.endwhy[4]++; pthread_mutex_unlock(&g_sf.m); return; }
        s->fb_img = g_sf.alb_img;
    }
    const wb_set set = g_sf.sets[serial % SF_SETS];
    const wb_buf wbuf = g_sf.wc[s->wc].b;
    if (!wbuf) { g_sf.endwhy[5]++; pthread_mutex_unlock(&g_sf.m); return; }
    const wb_write wr[2] = {{.binding = 0, .kind = WB_BIND_STORAGE_IMAGE, .view = s->z.view}, {.binding = 1, .kind = WB_BIND_STORAGE, .buf = wbuf}};
    GPU->set_write(set, wr, 2);
    const wb_pipe pipe = g_sf.pipe;
    const wb_layout lay = g_sf.layout;
    const wb_view alb_view = s->alb_view, a0_view = s->a0.view;
    const wb_img zimg = s->z.img;
    const wb_format alb_wfmt = g_sf.alb_wfmt; const uint32_t alb_api = (uint32_t)g_sf.alb_fmt;
    uint8_t pc[SF_PC];
    memcpy(pc, s->pc, SF_PC);
    uint32_t w = s->w, h = s->hgt;
    const wb_query qp = g_sf.qp;
    int timed = qp && !(s->q_pending & 1);
    if (timed) s->q_pending |= 1;
    s->alb_serial = serial;
    int32_t want_lay = g_sf.alb_lay;
    pthread_mutex_unlock(&g_sf.m);
    const wb_cmd c = (wb_cmd)(uintptr_t)cb;
    // BG3's albedo in the layout it is in now on this command buffer (as its G-buffer pass left it, or as a
    // barrier of BG3's after that pass did): the pass keeps it there.
    int32_t cur = t_sf_alb_cb == cb ? t_sf_alb_lay : want_lay;
    if (cur < 0) cur = want_lay;
    if (timed) {
        GPU->query_reset(c, qp, 6 * si, 2);
        GPU->timestamp(c, qp, 6 * si, 1);
    }
    // Z was written as a colour attachment by the injection earlier in this command buffer.
    GPU->barrier_img(c, zimg, WB_ST_COLOR_TARGET, WB_ST_SHADER_READ);
    const wb_attach ca[2] = {
        {.view = alb_view, .fmt = alb_wfmt, .api_format = alb_api, .w = w, .h = h, .samples = 1, .load = WB_LOAD_KEEP, .store = WB_STORE_KEEP, .api_state = (uint32_t)cur + 1},
        {.view = a0_view, .fmt = WB_FMT_RGBA8, .w = w, .h = h, .samples = 1, .load = WB_LOAD_CLEAR, .store = WB_STORE_KEEP, .after = WB_ST_SHADER_WRITE}};
    GPU->pass_begin(c, ca, 2, NULL);
    GPU->bind_pipe(c, pipe);
    GPU->viewport(c, 0, 0, (float)w, (float)h);
    GPU->scissor(c, 0, 0, w, h);
    GPU->bind_set(c, lay, 0, set);
    GPU->push(c, lay, WB_STAGE_FRAGMENT, 0, SF_PC, pc);
    GPU->draw(c, 3, 1, 0, 0);
    GPU->pass_end(c);
    if (timed) GPU->timestamp(c, qp, 6 * si + 1, 0);
    __atomic_add_fetch(&g_sf.albs, 1, __ATOMIC_RELAXED);
}
static void surf_kept(void) { g_sf.keeps++; }
// The void took out the draw surf_draw last looked at: count it when it was a surface draw outside the surfaces' pass.
static void surf_out_dropped(void) {
    if (g_cc.surf && t_sf_out) __atomic_add_fetch(&g_sf.sdrop[t_sf_out], 1, __ATOMIC_RELAXED);
}
// A barrier BG3 records (g_trace_lock not needed): BG3's albedo's layout on the G-buffer's command buffer.
static void surf_note_barrier(wb_cmd cb, uint64_t img, int32_t layout) {
    if (t_sf_alb_cb == cb && img && img == g_sf.alb_img) t_sf_alb_lay = layout;
}
// BG3 destroys an image (its work on it is done): our views and framebuffers over its albedo go.
static void surf_forget_image(uint64_t img) {
    if (!img) return;
    pthread_mutex_lock(&g_sf.m);
    for (int k = 0; k < SF_SLOTS; k++) {
        SfSlot* s = &g_sf.s[k];
        if (s->fb_img != img) continue;
        if (s->alb_view) GPU->view_free(s->alb_view);
        s->alb_view = 0; s->fb_img = 0;
    }
    if (g_sf.alb_img == img) g_sf.alb_img = 0;
    pthread_mutex_unlock(&g_sf.m);
}
// ground_submit (g_gr.m and g_trace_lock held): a command buffer with a surface copy is submitted
// after its frame's G-buffer command buffer, so its copy slot holds that frame's decals / forward layers.
static void surf_submit_cb(uint64_t cb, uint64_t pending_serial) {
    if (!g_sf.ready) return;
    pthread_mutex_lock(&g_sf.m);
    for (uint32_t k = 0; k < 32; k++)
        if (g_sf.copies[k].cb == cb) {
            SfCopy* c = &g_sf.c[g_sf.copies[k].ci];
            uint64_t* at = g_sf.copies[k].fwd ? &c->fwd_serial : &c->dec_serial;
            if (*at == pending_serial) g_sf.other_frame++;  // two copies of one kind for one frame (the later one counts)
            *at = pending_serial;
            g_sf.copies[k].cb = 0;
        }
    pthread_mutex_unlock(&g_sf.m);
}

static void sf_scene_copy(wb_cmd cb, uint64_t img, int32_t lay);
// begin_pass, at swapchain size (g_trace_lock held): remember the pass's attachments. The hook runs
// before BG3 records its own vkCmdBeginRenderPass, so a copy made here lands outside the pass.
static void fb_feed(wb_cmd cb, uint64_t img, int32_t lay);
static __thread wb_cmd t_fbg_cb;
static __thread uint64_t t_fbg_img;
static __thread int32_t t_fbg_lay;
static void fb_fog(wb_cmd cb);
static void fb_clr(wb_cmd cb);
static __thread wb_cmd t_pass_cb, t_fog_cb, t_cld_cb;  // wdfog: the full-size pass being recorded; the composite pass seen
static __thread uint64_t t_pass_imgs[8]; static __thread int32_t t_pass_fins[8];
static void fb_bare(wb_cmd cb);
static void fb_post(wb_cmd cb);
static void fb_post_fin(wb_cmd cb);  // wdpost's classes at BG3's exposure pass
static __thread wb_cmd t_pfin_cb; static __thread uint64_t t_pfin_img; static __thread int32_t t_pfin_lay;
static __thread wb_cmd t_post_cb;
static void fb_bmask(wb_cmd cb);
static void fb_bcut(wb_cmd cb);
static void late_pass_end(wb_cmd cb);
static void fb_ovl(wb_cmd cb);
static __thread wb_cmd t_ovl_cb;
static __thread wb_cmd t_bare_cb;
static __thread uint32_t t_pass_n; static __thread uint64_t t_pass_img0, t_fog_img, t_cld_img; static __thread int32_t t_pass_fin0, t_fog_lay, t_cld_lay;
static void surf_pass_begin(wb_cmd cb, uint32_t n, const uint64_t* imgs, const int32_t* ini, const uint8_t* load, const int32_t* fin) {
    t_pass_cb = cb; t_pass_n = n; t_pass_img0 = n ? imgs[0] : 0; t_pass_fin0 = n ? fin[0] : -1;
    for (uint32_t k = 0; k < 8; k++) { t_pass_imgs[k] = k < n ? imgs[k] : 0; t_pass_fins[k] = k < n ? fin[k] : -1; }
    t_sf_cb = 0;
    if (!g_cc.surf || !g_sf.ready || g_screen) return;  // a BG3 screen (screen_check): BG3's own picture
    int depth = 0;
    for (uint32_t k = 0; k < n; k++) depth |= imgs[k] == g_role.depth;
    // Word "surfscene": take the surfaces' look from BG3's **lit** scene instead of its
    // pre-lighting forward layer. Measured: the pre-lighting layer (H) is empty on WoW's ground in
    // the void -- 40x it with no floor and nothing appears -- so all that reached WoW's picture was
    // the decals' flat albedo change, while BG3's own picture shows the surface bright and lumpy.
    // BG3's effects pass loads the lit scene, so copying that attachment here (before the pass, so
    // before BG3's own effects are drawn into it) gives the surfaces lit as BG3 lights them, and
    // nothing else: the void's ground is black, characters are excluded by the ground depth, and
    // BG3's effects come later and are replayed by benilla instead. It goes into the same slot the
    // forward layer used, so the compositor, its flag and the "sfwd=" / "sfloor=" weights are
    // unchanged.
    t_fbg_cb = 0;
    if (depth && g_cc.fxbg) {
        // BG3's forward target: cleared here (its sky), then its surfaces and effects blend over it, and the
        // lighting composite (54fb164b) puts that over the lit scene. So WoW goes in right after the clear.
        int colors = 0, at = -1;
        for (uint32_t k = 0; k < n; k++) {
            if (imgs[k] == g_role.depth || !imgs[k]) continue;
            colors++;
            if (host_img_is(imgs[k], WB_FMT_RG11B10F, SCENE_W, SCENE_H) && load[k] == WB_LOAD_CLEAR) at = (int)k;
        }
        if (colors == 1 && at >= 0) { t_fbg_cb = cb; t_fbg_img = imgs[at]; t_fbg_lay = fin[at]; }
    }
    if (depth && g_cc.surfscene && !g_cc.surfpost) {
        int colors = 0, at = -1;
        for (uint32_t k = 0; k < n; k++) {
            if (imgs[k] == g_role.depth || !imgs[k]) continue;
            colors++;
            if (host_img_is(imgs[k], WB_FMT_RG11B10F, SCENE_W, SCENE_H) && load[k] == WB_LOAD_KEEP && ini[k] > 0)
                at = (int)k;
        }
        if (colors == 1 && at >= 0) sf_scene_copy(cb, imgs[at], ini[at]);
    }
    if (!depth) return;
    t_sf_cb = cb;
    t_sf_n = n > 8 ? 8 : n;
    for (uint32_t k = 0; k < t_sf_n; k++) { t_sf_img[k] = imgs[k]; t_sf_fin[k] = fin[k]; }
    t_sf_dec = t_sf_fwd = 0;
}
// An indexed draw: 1 (decal) or 2 (forward) when it is a surface draw of BG3's (in such a pass). A surface draw outside
// such a pass returns 0 and leaves its kind in t_sf_out, for the void's verdict (surf_out_dropped).
static int surf_draw(wb_cmd cb) {
    t_sf_out = 0;
    const uint64_t pipe = GPU->host_pipe(0);
    if (!GPU->host_bound(cb, 0) || !pipe) return 0;
    if (t_sf_pipe != pipe) {
        t_sf_pipe = pipe;
        const uint64_t vs = GPU->host_shader(0, WB_STAGE_VERTEX);
        t_sf_kind = vs == SF_VS_DECAL ? 1 : vs == SF_VS_FWD ? 2 : 0;
    }
    if (!t_sf_kind) return 0;
    if (t_sf_cb != cb) {
        __atomic_add_fetch(&g_sf.sout[t_sf_kind], 1, __ATOMIC_RELAXED);
        t_sf_out = t_sf_kind;
        return 0;
    }
    __atomic_add_fetch(&g_sf.sdraw[t_sf_kind], 1, __ATOMIC_RELAXED);
    if (t_sf_kind == 1) t_sf_dec = 1;
    if (t_sf_kind == 2) t_sf_fwd = 1;
    if (t_sf_kind) __atomic_store_n(&g_sf.last_draw, __atomic_load_n(&g_req.presents, __ATOMIC_RELAXED) + 1, __ATOMIC_RELAXED);
    return t_sf_kind;
}
// One copy of BG3's image (left in `lay` by its pass) into the slot's image, outside any pass.
static void sf_copy(wb_cmd c, uint64_t src, int32_t lay, SfImg* dst, uint32_t w, uint32_t h) {
    GPU->copy_host_img(c, src, (uint32_t)lay + 1, dst->img, w, h);
}
// BG3 ended a pass (its EndRenderPass already recorded): after the surface decals, A1; after the
// surface forward layers, H. Copies record no binding, so BG3's state is untouched.
static void post_dtf(wb_cmd cb);  // wowbg3_fxbg.inc.c: after BG3's fragment display transform
static void surf_pass_end(wb_cmd cb) {
    post_dtf(cb);
    if (t_fbg_cb == cb) { t_fbg_cb = 0; fb_feed(cb, t_fbg_img, t_fbg_lay); }
    if (t_fog_cb == cb) { t_fog_cb = 0; fb_fog(cb); }
    if (t_cld_cb == cb) { t_cld_cb = 0; fb_clr(cb); }
    if (t_bare_cb == cb) { t_bare_cb = 0; fb_bare(cb); }
    if (t_pfin_cb == cb) { t_pfin_cb = 0; fb_post_fin(cb); }
    if (t_post_cb == cb) { t_post_cb = 0; fb_post(cb); }
    if (t_blm_cb == cb) { t_blm_cb = 0; fb_bmask(cb); }
    if (t_blc_cb == cb) { t_blc_cb = 0; fb_bcut(cb); }
    late_pass_end(cb);
    if (t_ovl_cb == cb) { t_ovl_cb = 0; fb_ovl(cb); }
    if (t_pass_cb == cb) t_pass_cb = 0;  // a draw outside a full-size pass is in none of them
    if (t_sf_cb != cb) return;
    t_sf_cb = 0;
    if (g_cc.surfscene && !g_cc.surfpost) t_sf_fwd = 0;  // the lit-scene copy at the pass's start holds that slot
    // Word "surfpost" (research): take the copy at the END of BG3's effects pass instead
    // of before it, so it carries BG3's effects as well as its surfaces. Tells whether a thing that
    // is missing from WoW's picture (Grease's 3D burst blob) is drawn in that pass at all.
    if (g_cc.surfpost && !t_sf_fwd) {
        pthread_mutex_lock(&g_trace_lock);
        int colors = 0, at = -1;
        for (uint32_t k = 0; k < t_sf_n; k++) {
            if (t_sf_img[k] == g_role.depth || !t_sf_img[k]) continue;
            colors++;
            if (host_img_is(t_sf_img[k], WB_FMT_RG11B10F, SCENE_W, SCENE_H)) at = (int)k;
        }
        pthread_mutex_unlock(&g_trace_lock);
        if (colors == 1 && at >= 0) t_sf_fwd = 1;
    }
    if (!t_sf_dec && !t_sf_fwd) return;
    if (!g_cc.surf || !g_sf.ready) return;
    // the attachment to copy: BG3's albedo (decals), the swapchain-size B10G11R11 target (forward)
    uint64_t src = 0;
    int32_t lay = -1;
    pthread_mutex_lock(&g_trace_lock);
    for (uint32_t k = 0; k < t_sf_n && !src; k++) {
        if (t_sf_fwd) {
            if (host_img_is(t_sf_img[k], WB_FMT_RG11B10F, SCENE_W, SCENE_H)) { src = t_sf_img[k]; lay = t_sf_fin[k]; }
        } else if (t_sf_img[k] == g_sf.alb_img) {
            src = t_sf_img[k]; lay = t_sf_fin[k];
        }
    }
    pthread_mutex_unlock(&g_trace_lock);
    if (!src || lay <= 0) return;
    // The copy is the source image's own size: the scene's size remembered from the last G-buffer pass can be another
    // while BG3 rebuilds its targets at a new size, and a copy past the image's edge lost the GPU (a crash in BG3 when
    // FSR 2.2 was switched off, 2026-11-12).
    uint32_t w = 0, h = 0;
    pthread_mutex_lock(&g_trace_lock);
    { wb_host_img si; if (GPU->host_img(src, &si)) { w = si.w; h = si.hgt; } }
    pthread_mutex_unlock(&g_trace_lock);
    pthread_mutex_lock(&g_sf.m);
    // the copy slot of the present count this frame is recorded at (its frame: surf_submit_cb)
    const uint64_t key = __atomic_load_n(&g_req.presents, __ATOMIC_RELAXED);
    const int ci = (int)(key % SF_COPIES);
    SfCopy* c = &g_sf.c[ci];
    if (!g_sf.d || !w || !sf_copy_images(c, w, h)) { pthread_mutex_unlock(&g_sf.m); return; }
    if (c->key != key) { c->key = key; c->dec_serial = c->fwd_serial = 0; }
    SfImg* dst = t_sf_fwd ? &c->h : &c->a1;
    int pair = t_sf_fwd ? 2 : 1;
    SfSlot* s = &g_sf.s[ci % SF_SLOTS];  // timestamps only
    const wb_query qp = g_sf.qp;
    int si = ci % SF_SLOTS;
    int timed = qp && !(s->q_pending & (1u << pair));
    if (timed) s->q_pending |= 1u << pair;
    g_sf.copies[g_sf.copies_next % 32].cb = (uint64_t)(uintptr_t)cb;
    g_sf.copies[g_sf.copies_next % 32].ci = ci;
    g_sf.copies[g_sf.copies_next % 32].fwd = t_sf_fwd;
    g_sf.copies_next++;
    pthread_mutex_unlock(&g_sf.m);
    const wb_cmd cmd = (wb_cmd)(uintptr_t)cb;
    if (timed) {
        GPU->query_reset(cmd, qp, 6 * si + 2 * pair, 2);
        GPU->timestamp(cmd, qp, 6 * si + 2 * pair, 1);
    }
    sf_copy(cmd, (uint64_t)src, lay, dst, w, h);
    if (timed) GPU->timestamp(cmd, qp, 6 * si + 2 * pair + 1, 0);
    __atomic_add_fetch(t_sf_fwd ? &g_sf.fwds : &g_sf.decs, 1, __ATOMIC_RELAXED);
}

// Word "surfscene": one copy of BG3's lit scene (the effects pass's colour attachment, before the
// pass) into the copy slot the forward layer uses. Mirrors surf_pass_end's forward half.
static void sf_scene_copy(wb_cmd cb, uint64_t img, int32_t lay) {
    if (!g_sf.ready) return;
    pthread_mutex_lock(&g_sf.m);
    const uint64_t key = __atomic_load_n(&g_req.presents, __ATOMIC_RELAXED);
    const int ci = (int)(key % SF_COPIES);
    SfCopy* c = &g_sf.c[ci];
    uint32_t w = 0, h = 0;  // the source image's own size (surf_pass_end)
    { wb_host_img si; if (GPU->host_img(img, &si)) { w = si.w; h = si.hgt; } }
    if (!g_sf.d || !w || !sf_copy_images(c, w, h)) { pthread_mutex_unlock(&g_sf.m); return; }
    if (c->key != key) { c->key = key; c->dec_serial = c->fwd_serial = 0; }
    g_sf.copies[g_sf.copies_next % 32].cb = (uint64_t)(uintptr_t)cb;
    g_sf.copies[g_sf.copies_next % 32].ci = ci;
    g_sf.copies[g_sf.copies_next % 32].fwd = 1;
    g_sf.copies_next++;
    pthread_mutex_unlock(&g_sf.m);
    sf_copy((wb_cmd)(uintptr_t)cb, img, lay, &c->h, w, h);
    __atomic_add_fetch(&g_sf.fwds, 1, __ATOMIC_RELAXED);
}

// What the compositor needs for the frame it presents (g_lock and g_trace_lock held): the slot's
// images (or the 1x1 stand-ins) and the camera block (wowbg3_compose.comp, Cam). Returns the flags
// (0: no surfaces this frame). `cam_m` is the BGC1 record seq WoW's composited frame was drawn for.
static uint32_t surf_for_compose(uint64_t framed_serial, uint32_t cam_m, uint32_t glight_m, wb_view views[4], uint8_t camblk[176]) {
    memset(camblk, 0, 176);
    pthread_mutex_lock(&g_sf.m);
    int have = sf_dummies();
    for (int k = 0; k < 4; k++) views[k] = g_sf.dummy[k].view;
    if (!have || !g_cc.surf || !g_sf.ready || !framed_serial) { pthread_mutex_unlock(&g_sf.m); return have ? 0 : 0xffffffffu; }
    SfSlot* s = &g_sf.s[framed_serial % SF_SLOTS];
    uint32_t fl = 0;
    if (s->serial == framed_serial && s->alb_serial == framed_serial) {
        int dec = -1, fwd = -1;
        for (int k = 0; k < SF_COPIES; k++) {
            if (g_sf.c[k].a1.img && g_sf.c[k].dec_serial == framed_serial) dec = k;
            if (g_sf.c[k].h.img && g_sf.c[k].fwd_serial == framed_serial) fwd = k;
        }
        if (dec < 0 && fwd >= 0) g_sf.nodec++;
        if (fwd < 0 && dec >= 0) g_sf.nofwd++;
        if (dec >= 0 || fwd >= 0) {
            fl = 1u | (dec >= 0 ? 2u : 0u) | (fwd >= 0 ? 4u : 0u);
            views[0] = s->z.view; views[1] = s->a0.view;
            if (dec >= 0) views[2] = g_sf.c[dec].a1.view;
            if (fwd >= 0) views[3] = g_sf.c[fwd].h.view;
        } else {
            g_sf.nosurf++;
        }
    } else {
        g_sf.stale++;
    }
    if (g_sf.last_serial > framed_serial && g_sf.last_serial - framed_serial > g_sf.deepest) g_sf.deepest = g_sf.last_serial - framed_serial;
    GrRec rec = s->rec;
    if (g_sf.lf && g_sf.log_left > 0) {
        fprintf(g_sf.lf, "%llu,%llu,%llu,%u,%u,%u,%u,%u,%u\n", (unsigned long long)g_req.presents, (unsigned long long)now_ns(),
                (unsigned long long)framed_serial, fl, cam_m, s->wcam, g_sf.last_sp, g_sf.last_ok, g_sf.last_bad);
        if (--g_sf.log_left == 0) { fclose(g_sf.lf); g_sf.lf = NULL; }
    }
    pthread_mutex_unlock(&g_sf.m);
    if (!fl && !g_cc.fxbg) return 0;
    uint8_t crec[96];
    float eye[3], fwd[3], right[3], up[3], tx, ty;
    if (!g_cc.surfpix && (!cam_m || !sf_cam_rec(cam_m, crec) || !sf_cam(crec, rec.eye, eye, fwd, right, up, &tx, &ty))) return 0;
    if (g_cc.surfpix) fl |= 8u;
    if (g_cc.surfdbg) fl |= 16u;
    float* f = (float*)camblk;
    memcpy(f, rec.vp, 64);
    f[16] = rec.fwd[0]; f[17] = rec.fwd[1]; f[18] = rec.fwd[2]; f[19] = 0;
    if (!g_cc.surfpix) {
        f[20] = eye[0]; f[21] = eye[1]; f[22] = eye[2]; f[23] = tx;
        f[24] = fwd[0]; f[25] = fwd[1]; f[26] = fwd[2]; f[27] = ty;
        f[28] = right[0]; f[29] = right[1]; f[30] = right[2]; f[31] = 0;
        f[32] = up[0]; f[33] = up[1]; f[34] = up[2]; f[35] = 0;
    }
    f[36] = g_cc.sdec; f[37] = g_cc.sfwd; f[38] = g_cc.sfloor; f[39] = g_cc.stol;
    uint32_t* u = (uint32_t*)(f + 40);
    // WoW's light on the ground (benilla 0052): BG3's decal colours lit by it.
    if (g_cc.slight && glight_m) { fl |= 32u; u[1] = glight_m; }
    if (g_cc.fxbg) fl |= 64u;  // the camera block for the effects' lookup
    u[0] = fl;
    g_sf.composed++;
    if (!g_cc.surfpix) {  // the mapping check: WoW's camera (a few BG3 frames older) has BG3's own axes
        float df = fwd[0] * rec.fwd[0] + fwd[1] * rec.fwd[1] + fwd[2] * rec.fwd[2];
        float dr = right[0] * rec.right[0] + right[1] * rec.right[1] + right[2] * rec.right[2];
        float du = up[0] * rec.up[0] + up[1] * rec.up[1] + up[2] * rec.up[2];
        float el = sqrtf(eye[0] * eye[0] + eye[1] * eye[1] + eye[2] * eye[2]);
        if (df < g_sf.dot_f) g_sf.dot_f = df;
        if (dr < g_sf.dot_r) g_sf.dot_r = dr;
        if (du < g_sf.dot_u) g_sf.dot_u = du;
        if (el > g_sf.eye_max) g_sf.eye_max = el;
        g_sf.dots++;
    }
    // how many BG3 frames WoW's frame K (albedo) and M (composite) lag behind N
    if (cam_m && s->wcam) { g_sf.kage_sum += (int32_t)(cam_m - s->wcam); g_sf.kage_n++; }
    return fl;
}
// The compositor's command buffer, after its work (g_lock held): WoW's frame it composited, copied
// for the albedo pass of the next BG3 frame recorded (colour and depth rows, as the reader keeps them).
static int lock_frame_held(void);  // wowbg3_capture.c
// Whether this present owes the copy of WoW's frame below. Its readers: the albedo pass (off under wdepth), and the
// depth and the feed while the frame lock has no frame of its own (wd_draw, the feed). Under wdepth with the lock's own
// copy in hand nothing reads it: a 16.6 MB copy at 1920x1080 (WoW's colour and depth rows), every present with surfaces
// about, for no reader.
static int surf_copy_owed(const WowSlot* w) {
    if (!g_cc.surf || !g_sf.ready || !w->b.b || !w->cam) return 0;
    if (!sf_active()) {  // no surfaces lately: no copy (an old one is not used when they come back)
        pthread_mutex_lock(&g_sf.m);
        g_sf.wc_latest = -1;
        pthread_mutex_unlock(&g_sf.m);
        return 0;
    }
    if (g_cc.wdepth && lock_frame_held()) return 0;
    return 1;
}
static void surf_compose_copy(wb_cmd cmd, const WowSlot* w) {
    if (!surf_copy_owed(w)) return;
    const uint64_t n = (uint64_t)w->cbpr * w->wh + (uint64_t)w->dbpr * w->wh;
    pthread_mutex_lock(&g_sf.m);
    int k = g_sf.wc_latest < 0 ? 0 : 1 - g_sf.wc_latest;
    if (!wbuf_grow(&g_sf.wc[k], n, WB_BUF_STORAGE | WB_BUF_COPY_DST)) {  // BG3's frames in flight read the old one
        pthread_mutex_unlock(&g_sf.m);
        return;
    }
    const wb_buf dst = g_sf.wc[k].b;
    g_sf.wcm[k].ww = w->ww; g_sf.wcm[k].wh = w->wh; g_sf.wcm[k].cbpr = w->cbpr; g_sf.wcm[k].dbpr = w->dbpr;
    g_sf.wcm[k].code = w->code; g_sf.wcm[k].cam = w->cam; g_sf.wcm[k].wnear = w->wnear; g_sf.wcm[k].wzoff = w->wzoff;
    g_sf.wcm[k].glight = w->glight;
    g_sf.wc_latest = k;
    pthread_mutex_unlock(&g_sf.m);
    // its reads by an earlier albedo pass first; host writes (the reader) are visible at submit
    const wb_cmd c = (wb_cmd)(uintptr_t)cmd;
    GPU->barrier_buf(c, dst, WB_ST_SHADER_READ, WB_ST_COPY_DST);
    GPU->copy_buf(c, w->b.b, 0, dst, 0, n);
    GPU->barrier_buf(c, dst, WB_ST_COPY_DST, WB_ST_SHADER_READ);
}

// The compositor's surface pixel counts of a finished submission.
static void surf_counts(uint32_t sp, uint32_t ok, uint32_t bad) {
    g_sf.px_sp += sp; g_sf.px_ok += ok; g_sf.px_bad += bad; g_sf.px_frames++;
    g_sf.last_sp = sp; g_sf.last_ok = ok; g_sf.last_bad = bad;
}
static void surf_log_request(int n) {
    pthread_mutex_lock(&g_sf.m);
    if (g_sf.lf) fclose(g_sf.lf);
    g_sf.lf = fopen(outp("/surflog.txt"), "w");
    g_sf.log_left = n > 0 && n <= 36000 ? n : 600;
    if (g_sf.lf) fprintf(g_sf.lf, "present,t_ns,serial,flags,cam_m,cam_k,changed_px,matched_px,unmatched_px (counts: the submission 3 presents back)\n");
    pthread_mutex_unlock(&g_sf.m);
    logf_("surf: writing %d presents to surflog.txt", n);
}
// Before the compositor's dispatch (its command buffer): the slot images and stand-ins enter GENERAL once.
static void surf_compose_prepare(wb_cmd cmd) {
    pthread_mutex_lock(&g_sf.m);
    if (!g_sf.dummy_init && g_sf.dummy[3].img) {
        for (int k = 0; k < 4; k++)
            GPU->barrier_img((wb_cmd)(uintptr_t)cmd, g_sf.dummy[k].img, WB_ST_UNDEFINED, WB_ST_SHADER_READ);
        g_sf.dummy_init = 1;
    }
    pthread_mutex_unlock(&g_sf.m);
}
// At each present (g_lock held): GPU times and the log.
static void surf_present(void) {
    if (!g_sf.ready) return;
    g_sf.presents++;
    pthread_mutex_lock(&g_sf.m);
    if (g_sf.qp) {
        for (int si = 0; si < SF_SLOTS; si++) {
            SfSlot* s = &g_sf.s[si];
            for (int p = 0; p < 3; p++) {
                if (!(s->q_pending & (1u << p))) continue;
                uint64_t ts[2];
                const int r = GPU->query_read(g_sf.qp, 6 * si + 2 * p, 2, ts);
                if (r == 0) continue;
                s->q_pending &= ~(1u << p);
                if (r < 0 || ts[1] < ts[0]) continue;
                const uint64_t ns = ts[1] - ts[0];
                if (p == 0) { g_sf.gpu_alb += ns; g_sf.n_alb++; }
                if (p == 1) { g_sf.gpu_dec += ns; g_sf.n_dec++; }
                if (p == 2) { g_sf.gpu_fwd += ns; g_sf.n_fwd++; }
            }
        }
    }
    if (g_sf.presents % 300 == 0) {
        logf_("surf: %llu injections (%llu idle: no surface drawn lately), %llu albedo passes (%.3f ms GPU), %llu decal copies (%.3f ms), %llu forward copies (%.3f ms); "
              "no WoW frame %llu, no camera %llu; surface draws kept in the void %llu; composited %llu (no surface %llu, no decal copy %llu, no forward copy %llu, stale %llu of %d slots, deepest frame in flight %llu, a second copy of a kind in one frame %llu), "
              "WoW frame of the albedo %.1f cameras before the composited one; pixels per frame: changed %.0f, ground matched %.0f, not matched %.0f; "
              "WoW camera vs BG3's axes (min dot) forward %.4f right %.4f up %.4f, eye apart up to %.2f m (%llu frames); "
              "albedo passes owed but not recorded: slot moved on %llu, no push constants %llu, off %llu, framebuffer %llu, no WoW copy %llu; "
              "owed and not seen ending %llu; injections without the pass: setup %llu, camera not invertible %llu; command buffer ends seen %llu; "
              "surface draws in the surfaces' pass: decal %llu, forward %llu; outside it: decal %llu, forward %llu (taken out by the void: decal %llu, forward %llu)",
              (unsigned long long)g_sf.injects, (unsigned long long)g_sf.idle, (unsigned long long)g_sf.albs, g_sf.n_alb ? g_sf.gpu_alb / 1e6 / g_sf.n_alb : 0.0,
              (unsigned long long)g_sf.decs, g_sf.n_dec ? g_sf.gpu_dec / 1e6 / g_sf.n_dec : 0.0, (unsigned long long)g_sf.fwds,
              g_sf.n_fwd ? g_sf.gpu_fwd / 1e6 / g_sf.n_fwd : 0.0, (unsigned long long)g_sf.nowow, (unsigned long long)g_sf.nocam,
              (unsigned long long)g_sf.keeps, (unsigned long long)g_sf.composed, (unsigned long long)g_sf.nosurf, (unsigned long long)g_sf.nodec,
              (unsigned long long)g_sf.nofwd, (unsigned long long)g_sf.stale, SF_SLOTS,
              (unsigned long long)g_sf.deepest,
              (unsigned long long)g_sf.other_frame,
              g_sf.kage_n ? (double)g_sf.kage_sum / g_sf.kage_n : 0.0, g_sf.px_frames ? (double)g_sf.px_sp / g_sf.px_frames : 0.0,
              g_sf.px_frames ? (double)g_sf.px_ok / g_sf.px_frames : 0.0, g_sf.px_frames ? (double)g_sf.px_bad / g_sf.px_frames : 0.0,
              g_sf.dots ? g_sf.dot_f : 0.0, g_sf.dots ? g_sf.dot_r : 0.0, g_sf.dots ? g_sf.dot_u : 0.0, g_sf.eye_max, (unsigned long long)g_sf.dots,
              (unsigned long long)g_sf.endwhy[1], (unsigned long long)g_sf.endwhy[2], (unsigned long long)g_sf.endwhy[3],
              (unsigned long long)g_sf.endwhy[4], (unsigned long long)g_sf.endwhy[5], (unsigned long long)g_sf.endwhy[0],
              (unsigned long long)g_sf.endwhy[6], (unsigned long long)g_sf.endwhy[7], (unsigned long long)__atomic_exchange_n(&g_sf_ends, 0, __ATOMIC_RELAXED),
              (unsigned long long)__atomic_exchange_n(&g_sf.sdraw[1], 0, __ATOMIC_RELAXED), (unsigned long long)__atomic_exchange_n(&g_sf.sdraw[2], 0, __ATOMIC_RELAXED),
              (unsigned long long)__atomic_exchange_n(&g_sf.sout[1], 0, __ATOMIC_RELAXED), (unsigned long long)__atomic_exchange_n(&g_sf.sout[2], 0, __ATOMIC_RELAXED),
              (unsigned long long)__atomic_exchange_n(&g_sf.sdrop[1], 0, __ATOMIC_RELAXED), (unsigned long long)__atomic_exchange_n(&g_sf.sdrop[2], 0, __ATOMIC_RELAXED));
        memset(g_sf.endwhy, 0, sizeof g_sf.endwhy);
        g_sf.injects = g_sf.idle = g_sf.albs = g_sf.nowow = g_sf.nocam = g_sf.decs = g_sf.fwds = g_sf.keeps = g_sf.composed = g_sf.nosurf = g_sf.stale = 0;
        g_sf.nodec = g_sf.nofwd = 0;
        g_sf.other_frame = 0;
        g_sf.gpu_alb = g_sf.gpu_dec = g_sf.gpu_fwd = g_sf.n_alb = g_sf.n_dec = g_sf.n_fwd = 0;
        g_sf.px_sp = g_sf.px_ok = g_sf.px_bad = g_sf.px_frames = 0;
        g_sf.kage_sum = 0; g_sf.kage_n = 0;
        g_sf.dot_f = g_sf.dot_r = g_sf.dot_u = 2; g_sf.eye_max = 0; g_sf.dots = 0;
    }
    pthread_mutex_unlock(&g_sf.m);
}
