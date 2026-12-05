// ---------------------------------------------------------------- WoW's ground in BG3's G-buffer
// The chosen approach: BG3's own systems draw its ground visuals (enemies' sight overlay, ground
// surfaces, projected decals) and those work from BG3's scene depth and G-buffer, which in world mode
// hold no ground at all (Tav lives in BG3's empty void; WoW draws the world). So every frame, right
// after BG3's G-buffer pass, this draws WoW's ground into that G-buffer with BG3's own camera of that
// frame: depth (reverse-Z, BG3's own projection with its TAA jitter, depth-tested so BG3's own
// geometry still wins where nearer), the view-space normal and the material byte that makes a
// surface receive decals (see wowbg3_ground.frag). Everything BG3 derives from them afterwards (its
// linear depth, the decal normal, EoCSurfaceMeshGenerate, the sight overlay, decals, lighting, TAA)
// then sees WoW's ground.
//
// The ground is the triangle set the world bridge already gives the plugin for BG3's physics
// (wow-bg3/arena-triangles.bin: WoW's terrain mesh as WoW builds it, its WMO and M2 collision models;
// .kinds says which), placed in BG3's world with the session's mapping, so it is WoW's ground at
// BG3's frame time. Not WoW's exported frame depth: the compositor shows the WoW frame drawn for the
// camera `lag` frames back (wowbg3_pace.inc.c; 2 at 30 fps, 3 at 82), so no WoW depth exists yet for
// the camera BG3 is rendering. Synthetic walls (kind 1) and the flat floors WoW draws nothing at
// (kind 4) are left out.
//
// The compositor's "BG3 scene nearer" test must keep seeing BG3's own geometry only, so the depth is
// copied (depth aspect, to a buffer) just before the injection and compose_gpu uses that copy for the
// frame it presents (ground_pre_for_compose).
//
// The injection records into BG3's own command buffer between its G-buffer pass and the next pass, in
// a render pass of its own on BG3's images (LOAD/STORE, the layouts BG3's pass left), using only
// vertex input for its data (per-frame camera as an instance record), so no descriptor set or push
// constant state of BG3's is touched; the graphics pipeline, vertex buffers 0 and 1, viewport and
// scissor BG3 had bound are bound again afterwards.
// Compose word "ground" turns it on. Log: "ground:" lines every 300 presents (frames drawn, triangles,
// GPU time of the injection).
// The injection also writes a fifth target of the layer's own, Z: the ground's
// view depth where WoW's ground is BG3's visible surface (0 elsewhere), per BG3 frame (the slots of
// wowbg3_surf.inc.c), which the surfaces' albedo pass and the compositor read.
// Included by wowbg3_capture.c after the pacing code.
#include "wowbg3_ground_spv.h"

// WoW's triangles and their kinds, in <io> (WOWBG3_IO, see path_init).
// (gr_path, GR_TRIS, GR_KINDS and the triangles' reader gr_tris_read: wowbg3_base.inc.c.)
#define GR_VB 4        // vertex buffers kept (the newest drawn; older ones freed after GR_RETIRE presents)
#define GR_RETIRE 12
#define GR_REC 64      // per-frame camera records (ring)
#define GR_PRE 4       // pre-injection depth copies (ring)
#define GR_FB 16       // framebuffers kept (BG3 keeps one G-buffer, times the GR_PRE slots' Z; resizes make new ones)
#define GR_Q 8         // timestamp pairs (ring)
#define GR_MAP 32      // command buffers that carried an injection, and its depth copy slot

// (GrRec, BG3's camera of a frame: wowbg3_base.inc.c.)
// The injection's vertex input: a vertex its position and normal (24 bytes), an instance BG3's camera (GrRec, eight
// four-float columns).
static const wb_vbuf GR_VBUFS[2] = {{0, 24, 0}, {1, sizeof(GrRec), 1}};
static const wb_vattr GR_ATTRS[10] = {{0, 0, 0, WB_FMT_RGB32F}, {1, 0, 12, WB_FMT_RGB32F},
    {2, 1, 0, WB_FMT_RGBA32F}, {3, 1, 16, WB_FMT_RGBA32F}, {4, 1, 32, WB_FMT_RGBA32F}, {5, 1, 48, WB_FMT_RGBA32F},
    {6, 1, 64, WB_FMT_RGBA32F}, {7, 1, 80, WB_FMT_RGBA32F}, {8, 1, 96, WB_FMT_RGBA32F}, {9, 1, 112, WB_FMT_RGBA32F}};
typedef struct { uint64_t img[5]; wb_view view[4]; uint32_t w, h; uint64_t used; int live; } GrFb;  // img[4]: the slot's Z view (not ours); view: BG3's four images
typedef struct { WBuf b; uint32_t verts; uint64_t retire_at; int live; } GrVb;

static struct {
    pthread_mutex_t m;
    int ready, failed;
    uint32_t fmt_api[4];             // depth, normal, albedo, surface: the formats the pipeline was made for (the API's values)
    wb_target_sig sig;               // the injection's targets: BG3's normal, albedo and surface and the layer's Z, over BG3's depth
    wb_layout layout;
    wb_pipe pipe;
    GrVb vb[GR_VB];
    int cur;                         // vertex buffer drawn, -1 none
    WBuf rec;                        // GR_REC camera records, host visible
    uint32_t rec_next;
    WBuf pre[GR_PRE];                // depth before the injection, for the compositor
    uint32_t pre_w[GR_PRE], pre_h[GR_PRE], pre_next;
    GrFb fb[GR_FB];
    uint64_t fb_clock;
    wb_query qp;
    uint32_t q_next;
    int q_pending[GR_Q];
    struct { uint64_t cb; int pre; uint64_t serial; } map[GR_MAP];
    uint32_t map_next;
    int pending_pre, framed_pre;     // the last injected frame submitted / the one of the frame presented next
    int pending_new;                 // an injection was submitted since the last final pass
    uint64_t serial;
    uint64_t pending_serial, framed_serial;  // the same as injection serials (the surfaces' slots)
    // geometry file
    struct timespec mtime;
    off_t size;
    uint32_t tris, tris_kept;
    // statistics since the last log
    uint64_t passes, drawn, nocam, nogeo, nofb, gpu_ns, gpu_n, gpu_max, pre_used, pre_missed, loads;
    uint64_t frames_bare;            // frames presented without an injection, since the last log
    uint64_t cam_elsewhere;          // G-buffer passes that bound nothing, injected with a view block bound elsewhere
    uint64_t presents;
    uint32_t extra_dynamic;          // dynamic states (bit = the host's number for it, under 32) BG3's pipelines have besides viewport and scissor
    uint64_t binds, nobind, badview; // descriptor binds seen in G-buffer passes, without a mapped view block, rejected blocks
    uint64_t sub_same, sub_changed, sub_unread;  // camera read at recording against the same block read at BG3's submit
    double sub_deg;                  // summed view-direction change of the changed ones, degrees
} g_gr = {.m = PTHREAD_MUTEX_INITIALIZER, .cur = -1, .pending_pre = -1, .framed_pre = -1};

// wowbg3_surf.inc.c (included after this file)
static wb_view surf_inject(wb_cmd cb, uint64_t serial, const GrRec* rec, uint32_t w, uint32_t h,
                           uint64_t alb_img, const wb_host_img* alb, int32_t alb_lay);
static void surf_submit_cb(uint64_t cb, uint64_t pending_serial);
static int wd_draw(wb_cmd cb, const GrRec* rec, uint32_t w, uint32_t h, const wb_target_sig* sig);
static void wd_mask_copy(wb_cmd cb, uint64_t serial, uint32_t w, uint32_t h);
static void wd_mark(wb_cmd c, const wb_target_sig* sig, wb_buf vbuf, wb_buf recb, uint64_t recoff, uint32_t verts);

// The G-buffer pass being recorded on this thread: its command buffer, images, size; the frame's camera.
static __thread wb_cmd t_gr_cb;
static void gbs_named(wb_cmd cb, uint64_t depth, const uint64_t* col, const int32_t* cfin, uint32_t nc);  // wowbg3_fxbg.inc.c
static void gbs_copy(wb_cmd cb);
static __thread uint64_t t_gr_img[4];
static uint64_t g_gb_alb, g_gb_surf, g_gb_z;  // BG3's G-buffer albedo and surface images (wdbare) and its fourth colour target (RGBA8: not a depth; the eye depth is the lighting pass's R32F image, bare_draw)
static __thread int32_t t_gr_lay[4];
static __thread uint32_t t_gr_w, t_gr_h;
static __thread int t_gr_cam;
static __thread GrRec t_gr_rec;
static __thread uint64_t t_gr_src_res, t_gr_src_off;  // where t_gr_rec was read: BG3's view block (buffer, offset)
// Pipelines made with dynamic state other than viewport and scissor (state the injection's own
// pipeline would leave undefined for BG3's next draw): noted once, logged by ground_present.
static void ground_note_dynamic(uint32_t state) {
    __atomic_or_fetch(&g_gr.extra_dynamic, state < 32 ? 1u << state : 0x80000000u, __ATOMIC_RELAXED);
}

// BG3's per-view block (set 0 binding 2, 224 bytes) as bound on this thread now: a camera record when
// it is a perspective reverse-Z one (as rebase_view in benilla checks it).
static int ground_view_parse(const float* f, GrRec* out) {
    // floats 50, 51 and 55 are not the camera's (55 is an int)
    for (int i = 0; i < 55; i++) if (i != 50 && i != 51 && !isfinite(f[i])) { g_gr.badview++; return 0; }
    if (f[16 + 2 * 4 + 3] != 1.0f || f[16 + 3 * 4 + 3] != 0.0f || !(f[16] > 0.0f) || !(f[16 + 5] > 0.0f) || !(f[48] > 0.0f)) {
        g_gr.badview++;
        return 0;
    }
    memcpy(out->vp, f + 32, 64);
    out->eye[0] = f[52]; out->eye[1] = f[53]; out->eye[2] = f[54]; out->eye[3] = 1.0f;
    // V: float i * 4 + j is axis j's component i (rows right, up, forward).
    for (int i = 0; i < 3; i++) { out->right[i] = f[i * 4 + 0]; out->up[i] = f[i * 4 + 1]; out->fwd[i] = f[i * 4 + 2]; }
    out->right[3] = out->up[3] = out->fwd[3] = 0.0f;
    return 1;
}
static int ground_view_record(GrRec* out) {
    const float* f = (const float*)host_slot_bytes(0, 0, 2, 224);
    if (!f) { g_gr.nobind++; return 0; }
    if (!ground_view_parse(f, out)) return 0;
    // The block's buffer and offset as bound, to read it again at BG3's submit.
    wb_host_slot sl;
    const int have = GPU->host_slot(0, 0, 2, &sl);
    t_gr_src_res = have ? sl.res : 0;
    t_gr_src_off = have ? sl.off : 0;
    return 1;
}

// With nothing of BG3's in view (Tav out of frame, a stand-in not drawn yet) its G-buffer pass makes no
// descriptor bind, so the pass itself names no camera; BG3's decal and forward passes of the frame still
// bind the view block, on other threads, often before. So every view block bound anywhere is remembered,
// as its buffer and offset (BG3 may free a buffer; its bytes are then not found), newest last. Shadow views
// are blocks too: a block is the camera's when its eye is one of the plugin's camera records.
#define GR_VIEWS 24
static struct { uint64_t res, off, clock; } g_gr_views[GR_VIEWS];
static uint32_t g_gr_views_next;
static uint64_t g_gr_views_clock;
static pthread_mutex_t g_gr_views_m = PTHREAD_MUTEX_INITIALIZER;
static __thread uint64_t t_gr_view_res, t_gr_view_off;

// A graphics descriptor bind on this thread, in any pass.
static void ground_view_seen(void) {
    wb_host_slot hs;
    if (!g_cc.ground || !GPU->host_slot(0, 0, 2, &hs) || !hs.res) return;
    const wb_host_slot* sl = &hs;
    const uint64_t off = hs.off;
    if (sl->res == t_gr_view_res && off == t_gr_view_off) return;
    t_gr_view_res = sl->res;
    t_gr_view_off = off;
    pthread_mutex_lock(&g_gr_views_m);
    int k = -1;
    for (int i = 0; i < GR_VIEWS && k < 0; i++) if (g_gr_views[i].res == sl->res && g_gr_views[i].off == off) k = i;
    if (k < 0) { k = (int)g_gr_views_next; g_gr_views_next = (g_gr_views_next + 1) % GR_VIEWS; }
    g_gr_views[k].res = sl->res; g_gr_views[k].off = off; g_gr_views[k].clock = ++g_gr_views_clock;
    pthread_mutex_unlock(&g_gr_views_m);
}

// The camera of a G-buffer pass that bound nothing: the newest view block whose eye is a camera record's.
// It is this frame's when another pass of the frame has bound it already, else the frame before's.
static int ground_view_elsewhere(GrRec* out) {
    __typeof__(g_gr_views[0]) v[GR_VIEWS];
    pthread_mutex_lock(&g_gr_views_m);
    memcpy(v, g_gr_views, sizeof v);
    pthread_mutex_unlock(&g_gr_views_m);
    for (int n = 0; n < GR_VIEWS; n++) {
        int k = -1;
        for (int i = 0; i < GR_VIEWS; i++) if (v[i].res && (k < 0 || v[i].clock > v[k].clock)) k = i;
        if (k < 0) return 0;
        uint64_t left = 0, kres = v[k].res, koff = v[k].off;
        const float* f = (const float*)GPU->host_buf_bytes(kres, koff, &left);
        v[k].res = 0;
        if (!f || left < 224 || !ground_view_parse(f, out)) continue;
        uint32_t seq = 0;
        float err = -1, err2 = -1;
        if (pace_match(out->eye, &seq, &err, &err2) && err < 0.05f) { t_gr_src_res = kres; t_gr_src_off = koff; return 1; }
    }
    return 0;
}

// The camera as read while BG3 records the frame, against the same view block read again when BG3 submits that
// command buffer (by then BG3 has written the frame's constants: Vulkan wants host writes done before the submit).
// Different means BG3 fills the block after recording, and the injection drew with an older frame's camera.
#define GR_SUB 64
static struct { uint64_t cb, res, off; float vp[16], fwd[3]; } g_gr_sub[GR_SUB];
static uint32_t g_gr_sub_next;
static void ground_sub_note(wb_cmd cb) {  // g_gr.m held
    uint32_t k = g_gr_sub_next++ % GR_SUB;
    g_gr_sub[k].cb = (uint64_t)(uintptr_t)cb; g_gr_sub[k].res = t_gr_src_res; g_gr_sub[k].off = t_gr_src_off;
    memcpy(g_gr_sub[k].vp, t_gr_rec.vp, 64); memcpy(g_gr_sub[k].fwd, t_gr_rec.fwd, 12);
}
static void ground_cam_check(wb_cmd cb) {
    pthread_mutex_lock(&g_gr.m);
    for (uint32_t i = 0; i < GR_SUB; i++) {
        if (g_gr_sub[i].cb != (uint64_t)(uintptr_t)cb) continue;
        __typeof__(g_gr_sub[0]) e = g_gr_sub[i];
        g_gr_sub[i].cb = 0;
        uint64_t left = 0;
        const float* f = e.res ? (const float*)GPU->host_buf_bytes(e.res, e.off, &left) : NULL;
        GrRec r;
        if (!f || left < 224 || !ground_view_parse(f, &r)) { g_gr.sub_unread++; continue; }
        if (!memcmp(r.vp, e.vp, 64)) { g_gr.sub_same++; continue; }
        g_gr.sub_changed++;
        double dot = e.fwd[0] * r.fwd[0] + e.fwd[1] * r.fwd[1] + e.fwd[2] * r.fwd[2];
        g_gr.sub_deg += acos(dot > 1.0 ? 1.0 : dot < -1.0 ? -1.0 : dot) * 57.29577951308232;
    }
    pthread_mutex_unlock(&g_gr.m);
}

// begin_pass found a pass at swapchain size (g_trace_lock held): BG3's G-buffer pass is the scene
// depth with five colour targets cleared, the first R16G16 (normal, albedo, surface, two more).
static void ground_pass(wb_cmd cb, uint32_t n, const uint64_t* imgs, const uint8_t* load, const int32_t* fin, uint32_t w, uint32_t h) {
    if (t_gr_cb == cb) t_gr_cb = 0;
    if (!g_cc.ground || !g_role.depth || (g_screen && !g_screen_dialog)) return;
    uint64_t col[8]; int32_t cfin[8]; uint32_t nc = 0; int depth = 0, cleared = 1; int32_t dfin = -1;
    for (uint32_t k = 0; k < n; k++) {
        if (imgs[k] == g_role.depth) { depth = 1; dfin = fin[k]; continue; }
        if (nc < 8) { cfin[nc] = fin[k]; col[nc++] = imgs[k]; }
        if (load[k] != WB_LOAD_CLEAR) cleared = 0;
    }
    if (!depth || nc != 5 || !cleared) return;
    // The layouts the pass leaves its attachments in (the injection's own pass keeps them).
    if (!GPU->host_state_is((uint32_t)dfin + 1, WB_ST_DEPTH_TARGET) || !GPU->host_state_is((uint32_t)cfin[0] + 1, WB_ST_COLOR_TARGET) ||
        !GPU->host_state_is((uint32_t)cfin[1] + 1, WB_ST_COLOR_TARGET) || !GPU->host_state_is((uint32_t)cfin[2] + 1, WB_ST_COLOR_TARGET)) {
        static int said;
        if (!said++) logf_("ground: BG3's G-buffer pass leaves layouts %d %d %d %d: not injected", dfin, cfin[0], cfin[1], cfin[2]);
        return;
    }
    wb_host_img i0;
    if (!GPU->host_img(col[0], &i0) || !GPU->host_img(col[1], &(wb_host_img){0}) || !GPU->host_img(col[2], &(wb_host_img){0}) || i0.fmt != WB_FMT_RG16F || i0.samples > 1) return;
    {   // once a G-buffer: what its five colour targets are (the fourth is read as the eye depth)
        static uint64_t said_for;
        if (said_for != col[0]) {
            said_for = col[0];
            char b[256]; int n = 0;
            for (uint32_t k = 0; k < nc && k < 5; k++) { wb_host_img ik = {0}; const int ok = GPU->host_img(col[k], &ik); n += snprintf(b + n, sizeof b - (size_t)n, " %d:%ux%u", ok ? (int)ik.api_format : -1, ik.w, ik.hgt); }
            logf_("ground: BG3's G-buffer targets (format:size)%s, pass %ux%u", b, w, h);
        }
    }
    t_gr_cb = cb;
    t_gr_img[0] = g_role.depth; t_gr_img[1] = col[0]; t_gr_img[2] = col[1]; t_gr_img[3] = col[2];
    gbs_named(cb, g_role.depth, col, cfin, nc);  // g_gb_*: read through the plugin's own views (gbv_view)
    t_gr_lay[0] = dfin; t_gr_lay[1] = cfin[0]; t_gr_lay[2] = cfin[1]; t_gr_lay[3] = cfin[2];
    t_gr_w = w; t_gr_h = h;
    t_gr_cam = GPU->host_bound(cb, 0) ? ground_view_record(&t_gr_rec) : 0;
}
// A descriptor bind in the G-buffer pass: this frame's camera (the newest one bound in the pass).
static void ground_bind(wb_cmd cb) {
    if (t_gr_cb != cb) return;
    g_gr.binds++;
    GrRec r;
    uint64_t res0 = t_gr_src_res, off0 = t_gr_src_off;
    if (ground_view_record(&r)) { t_gr_rec = r; t_gr_cam = 1; }
    else { t_gr_src_res = res0; t_gr_src_off = off0; }
}

static int ground_init(const wb_host_img hi[4]) {
    uint32_t api[4];
    for (int k = 0; k < 4; k++) api[k] = hi[k].api_format;
    if (g_gr.ready) {
        if (!memcmp(g_gr.fmt_api, api, sizeof api)) return 1;
        // Other formats (never seen): a new pipeline; the old one stays.
        g_gr.ready = 0;
    }
    if (g_gr.failed > 3) return 0;
    g_gr.failed++;
    memcpy(g_gr.fmt_api, api, sizeof api);
    // The pass (ground_inject): BG3's depth and its normal, albedo and surface images, loaded and kept in the states
    // BG3's pass left them in, and the layer's Z, cleared to 0 each frame and left readable for the surfaces' readers.
    g_gr.sig = (wb_target_sig){.color = {hi[1].fmt, hi[2].fmt, hi[3].fmt, WB_FMT_R32F}, .ncolor = 4, .depth = hi[0].fmt, .samples = 1,
        .api_color = {hi[1].fmt == WB_FMT_OTHER ? hi[1].api_format : 0, hi[2].fmt == WB_FMT_OTHER ? hi[2].api_format : 0, hi[3].fmt == WB_FMT_OTHER ? hi[3].api_format : 0, 0},
        .api_depth = hi[0].fmt == WB_FMT_OTHER ? hi[0].api_format : 0};
    if (!g_gr.layout) {
        const wb_layout_desc ld = {.b = NULL, .n = 0, .push_bytes = 0, .push_stages = 0};
        if (!(g_gr.layout = GPU->layout_make(&ld))) return 0;
    }
    // Reverse-Z: nearer is greater. BG3's own geometry (stand-ins) keeps its depth where it is nearer.
    // Drawn where BG3's own pipelines drew: every dynamic state BG3's pipelines use stays BG3's (keep_host_state);
    // none of them matters to this draw (no stencil test, depth bias, blending, depth bounds or lines).
    const wb_pipe_desc pd = {
        .vs = {wowbg3_ground_vert, sizeof wowbg3_ground_vert, NULL, "main"}, .fs = {wowbg3_ground_frag, sizeof wowbg3_ground_frag, NULL, "main"},
        .attrs = GR_ATTRS, .nattrs = 10, .vbufs = GR_VBUFS, .nvbufs = 2,
        .topo = WB_TOPO_TRIANGLES, .cull_back = 0, .front_ccw = 1, .depth_test = 1, .depth_write = 1, .depth_cmp = WB_CMP_GREATER,
        .out = {{.write_mask = 0x3}, {.write_mask = 0xf}, {.write_mask = 0xf}, {.write_mask = 0x1}}, .nout = 4,
        .layout = g_gr.layout, .target = g_gr.sig, .keep_host_state = 1};
    if (!(g_gr.pipe = GPU->pipe_make(&pd))) { logf_("ground: pipeline not made"); return 0; }
    if (!g_gr.rec.b && !wbuf_fit(&g_gr.rec, sizeof(GrRec) * GR_REC, WB_BUF_VERTEX | WB_BUF_HOST)) return 0;
    if (!g_gr.qp) g_gr.qp = GPU->query_make(2 * GR_Q);
    g_gr.ready = 1;
    g_gr.failed = 0;
    logf_("ground: ready (depth format %u, normal %u, albedo %u, surface %u; timestamps %s)", api[0], api[1], api[2], api[3], g_gr.qp ? "on" : "off");
    return 1;
}

// Our views of BG3's four images for an injection into them and the slot's Z (g_gr.m held). NULL: none to be had.
static GrFb* ground_fb(const uint64_t img[4], wb_view zview, uint32_t w, uint32_t h) {
    GrFb* lru = &g_gr.fb[0];
    for (int k = 0; k < GR_FB; k++) {
        GrFb* f = &g_gr.fb[k];
        if (f->live && f->w == w && f->h == h && !memcmp(f->img, img, 4 * sizeof f->img[0]) && f->img[4] == zview) { f->used = ++g_gr.fb_clock; return f; }
        if (!f->live || f->used < lru->used) lru = f;
    }
    if (lru->live) return NULL;  // all in use: should not happen (ground_forget_image frees them)
    GrFb f = {{img[0], img[1], img[2], img[3], zview}, {0}, w, h, ++g_gr.fb_clock, 1};
    for (int k = 0; k < 4; k++) {
        if (!(f.view[k] = GPU->host_view(img[k], 0, 0))) {
            for (int j = 0; j < k; j++) GPU->view_free(f.view[j]);
            return NULL;
        }
    }
    *lru = f;
    return lru;
}
// BG3 destroys an image (it waited for its own work, ours included): drop our views of it.
static void ground_forget_image(uint64_t img) {
    pthread_mutex_lock(&g_gr.m);
    for (int k = 0; k < GR_FB; k++) {
        GrFb* f = &g_gr.fb[k];
        if (!f->live) continue;
        int hit = 0;
        for (int j = 0; j < 4; j++) hit |= f->img[j] == img;
        if (!hit) continue;
        for (int j = 0; j < 4; j++) GPU->view_free(f->view[j]);
        memset(f, 0, sizeof *f);
    }
    pthread_mutex_unlock(&g_gr.m);
}

// After BG3's G-buffer pass ended on `cb` (its EndRenderPass already recorded): WoW's ground into it.
static void ground_inject(wb_cmd cb) {
    t_gr_cb = 0;
    if (!g_cc.on || !g_cc.ground) return;
    __atomic_add_fetch(&g_gr.passes, 1, __ATOMIC_RELAXED);
    if (!t_gr_cam) {
        if (!ground_view_elsewhere(&t_gr_rec)) { __atomic_add_fetch(&g_gr.nocam, 1, __ATOMIC_RELAXED); return; }
        t_gr_cam = 1;
        __atomic_add_fetch(&g_gr.cam_elsewhere, 1, __ATOMIC_RELAXED);
    }
    wb_host_img hi[4];
    int32_t lay[4];
    int known = 1;
    pthread_mutex_lock(&g_trace_lock);
    for (int k = 0; k < 4; k++) known &= GPU->host_img(t_gr_img[k], &hi[k]);
    pthread_mutex_unlock(&g_trace_lock);
    if (!known) return;
    memcpy(lay, t_gr_lay, sizeof lay);
    pthread_mutex_lock(&g_gr.m);
    if (!ground_init(hi)) { pthread_mutex_unlock(&g_gr.m); return; }
    const int vi = g_gr.cur;
    if (vi < 0 || !g_gr.vb[vi].verts) { pthread_mutex_unlock(&g_gr.m); __atomic_add_fetch(&g_gr.nogeo, 1, __ATOMIC_RELAXED); return; }
    const wb_buf vbuf = g_gr.vb[vi].b.b;
    const uint32_t verts = g_gr.vb[vi].verts;
    const uint64_t serial = ++g_gr.serial;  // this BG3 frame (the surfaces' slot)
    pthread_mutex_unlock(&g_gr.m);
    // The slot's Z (the fifth target) and the surfaces' albedo pass, owed at the end of `cb`.
    const wb_view zview = surf_inject(cb, serial, &t_gr_rec, t_gr_w, t_gr_h, t_gr_img[2], &hi[2], lay[2]);
    if (!zview) { __atomic_add_fetch(&g_gr.nofb, 1, __ATOMIC_RELAXED); return; }
    pthread_mutex_lock(&g_gr.m);
    const GrFb* gf = ground_fb(t_gr_img, zview, t_gr_w, t_gr_h);
    if (!gf) { pthread_mutex_unlock(&g_gr.m); __atomic_add_fetch(&g_gr.nofb, 1, __ATOMIC_RELAXED); return; }
    const uint32_t ri = g_gr.rec_next++ % GR_REC;
    memcpy((uint8_t*)wbuf_map(&g_gr.rec) + (size_t)ri * sizeof(GrRec), &t_gr_rec, sizeof(GrRec));
    ground_sub_note(cb);
    if (g_cc.wdtime) {  // the camera each injection drew with: eye and view direction of BG3's view block, per BG3 frame
        static FILE* cf; static uint64_t cn;
        if (!cf) { cf = fopen(outp("/grcam.csv"), "w"); if (cf) fprintf(cf, "serial,present,t_ns,eye_x,eye_y,eye_z,fwd_x,fwd_y,fwd_z\n"); }
        if (cf) { fprintf(cf, "%llu,%llu,%llu,%.5f,%.5f,%.5f,%.6f,%.6f,%.6f\n", (unsigned long long)serial,
                          (unsigned long long)__atomic_load_n(&g_req.presents, __ATOMIC_RELAXED), (unsigned long long)now_ns(),
                          t_gr_rec.eye[0], t_gr_rec.eye[1], t_gr_rec.eye[2], t_gr_rec.fwd[0], t_gr_rec.fwd[1], t_gr_rec.fwd[2]);
                  if (++cn % 60 == 0) fflush(cf); }
    }
    // The depth as BG3 drew it, for the compositor (only when it composites on the GPU). With fxbg (wdepth sets it) the
    // compositor never reads it (compose_gpu: binding 1 is BG3's final picture then, or nothing runs, gc_kept): no copy,
    // where it was a full-screen copy of BG3's depth inside its G-buffer command buffer every frame.
    int pre = -1;
    const int db = wb_depth_bytes(hi[0].fmt);
    if (db == 4 && !g_cc.fxbg) {
        const uint32_t pk = g_gr.pre_next % GR_PRE;
        if (wbuf_grow(&g_gr.pre[pk], (uint64_t)t_gr_w * t_gr_h * 4, WB_BUF_STORAGE | WB_BUF_COPY_DST | WB_BUF_COPY_SRC)) {  // copied into by BG3's frames in flight
            pre = (int)pk;
            g_gr.pre_w[pk] = t_gr_w; g_gr.pre_h[pk] = t_gr_h;
            g_gr.pre_next++;
        }
    }
    const uint32_t qi = g_gr.q_next++ % GR_Q;
    const int timed = g_gr.qp && !g_gr.q_pending[qi];
    if (timed) g_gr.q_pending[qi] = 1;
    // Which command buffer carried which depth copy (the compositor finds its frame's by submission order).
    g_gr.map[g_gr.map_next % GR_MAP].cb = (uint64_t)(uintptr_t)cb;
    g_gr.map[g_gr.map_next % GR_MAP].pre = pre;
    g_gr.map[g_gr.map_next % GR_MAP].serial = serial;
    g_gr.map_next++;
    const wb_target_sig sig = g_gr.sig;
    wb_view hv[4];
    memcpy(hv, gf->view, sizeof hv);
    const wb_pipe pipe = g_gr.pipe;
    const wb_buf recb = g_gr.rec.b;
    const wb_buf preb = pre >= 0 ? g_gr.pre[pre].b : 0;
    const wb_query qp = g_gr.qp;
    pthread_mutex_unlock(&g_gr.m);

    const wb_cmd c = (wb_cmd)(uintptr_t)cb;
    if (timed) {
        GPU->query_reset(c, qp, 2 * qi, 2);
        GPU->timestamp(c, qp, 2 * qi, 1);
    }
    if (preb) GPU->copy_host_img_buf(c, t_gr_img[0], (uint32_t)lay[0] + 1, preb, 0, t_gr_w, t_gr_h);
    // BG3's images loaded and kept, in the states its pass left them in; only Z is cleared.
    wb_attach ca[4], da;
    memset(ca, 0, sizeof ca); memset(&da, 0, sizeof da);
    for (int k = 0; k < 3; k++)
        ca[k] = (wb_attach){.view = hv[k + 1], .fmt = hi[k + 1].fmt, .api_format = hi[k + 1].api_format, .w = t_gr_w, .h = t_gr_h, .samples = 1,
                            .load = WB_LOAD_KEEP, .store = WB_STORE_KEEP, .api_state = (uint32_t)lay[k + 1] + 1};
    ca[3] = (wb_attach){.view = zview, .fmt = WB_FMT_R32F, .w = t_gr_w, .h = t_gr_h, .samples = 1, .load = WB_LOAD_CLEAR, .store = WB_STORE_KEEP, .after = WB_ST_SHADER_WRITE};
    da = (wb_attach){.view = hv[0], .fmt = hi[0].fmt, .api_format = hi[0].api_format, .w = t_gr_w, .h = t_gr_h, .samples = 1,
                     .load = WB_LOAD_KEEP, .store = WB_STORE_KEEP, .api_state = (uint32_t)lay[0] + 1};
    GPU->pass_begin(c, ca, 4, &da);
    int wdrawn = 0;
    if (g_cc.wdepth) {
        GPU->viewport(c, 0, 0, (float)t_gr_w, (float)t_gr_h);
        GPU->scissor(c, 0, 0, t_gr_w, t_gr_h);
        wdrawn = wd_draw(cb, &t_gr_rec, t_gr_w, t_gr_h, &sig);
        if (wdrawn) wd_mark(c, &sig, vbuf, recb, (uint64_t)ri * sizeof(GrRec), verts);
    }
    if (!wdrawn) {
        GPU->bind_pipe(c, pipe);
        GPU->viewport(c, 0, 0, (float)t_gr_w, (float)t_gr_h);
        GPU->scissor(c, 0, 0, t_gr_w, t_gr_h);
        GPU->bind_vbuf(c, 0, vbuf, 0);
        GPU->bind_vbuf(c, 1, recb, (uint64_t)ri * sizeof(GrRec));
        GPU->draw(c, verts, 1, 0, 0);
    }
    GPU->pass_end(c);
    // BG3's state as it was: its sets, its graphics pipeline, vertex buffers 0 and 1, viewport and scissor.
    GPU->host_restore(c);
    if (wdrawn) wd_mask_copy(cb, serial, t_gr_w, t_gr_h);
    if (timed) GPU->timestamp(c, qp, 2 * qi + 1, 0);
    __atomic_add_fetch(&g_gr.drawn, 1, __ATOMIC_RELAXED);
}

static void ground_end(wb_cmd cb) {
    if (t_gr_cb == cb) ground_inject(cb);
    gbs_copy(cb);  // after WoW's ground is in BG3's G-buffer, as a frame's feed reads it
}

// Submission order (from role_submit, g_trace_lock held): an injected frame becomes pending; the
// final pass that follows makes it the frame presented next. A final pass with no injection since the
// last one is a frame without WoW's ground in it, and nothing of an older frame may stand in for it:
// no depth copy (the compositor reads BG3's depth image, which has no ground to exclude) and no
// surface slot. Its A1 and H say nothing about the ground (no ground there, H holds BG3's sky), and
// pairing them with an older frame's A0 and Z whitened all of WoW's ground for as long as it lasted.
static void ground_submit(uint32_t n, const wb_cmd* cbs) {
    if (!g_cc.ground) return;
    for (uint32_t i = 0; i < n; i++) ground_cam_check(cbs[i]);
    pthread_mutex_lock(&g_gr.m);
    for (uint32_t i = 0; i < n; i++) {
        uint64_t h = (uint64_t)(uintptr_t)cbs[i];
        uint64_t best = 0;
        for (uint32_t k = 0; k < GR_MAP; k++)
            if (g_gr.map[k].cb == h) {
                if (g_gr.map[k].serial > best) { best = g_gr.map[k].serial; g_gr.pending_pre = g_gr.map[k].pre; g_gr.pending_serial = best; }
                g_gr.map[k].cb = 0;  // BG3 re-records this handle: a later frame on it may have no injection
                g_gr.pending_new = 1;
            }
        surf_submit_cb(h, g_gr.pending_serial);
        if (GPU->host_cmd_final(cbs[i])) {
            g_gr.framed_pre = g_gr.pending_new ? g_gr.pending_pre : -1;
            g_gr.framed_serial = g_gr.pending_new ? g_gr.pending_serial : 0;
            if (!g_gr.pending_new) g_gr.frames_bare++;
            g_gr.pending_new = 0;
        }
    }
    pthread_mutex_unlock(&g_gr.m);
}

// compose_gpu: the injection serial (surfaces' slot) of the frame being presented, 0 none.
static uint64_t ground_framed_serial(void) {
    if (!g_cc.ground) return 0;
    pthread_mutex_lock(&g_gr.m);
    uint64_t s = g_gr.framed_serial;
    pthread_mutex_unlock(&g_gr.m);
    return s;
}

// compose_gpu (g_lock and g_trace_lock held): the depth copy of the frame being presented, taken
// before the injection, or NULL (compose then copies BG3's depth image as before).
static WBuf* ground_pre_for_compose(uint32_t w, uint32_t h, wb_format dfmt) {
    if (!g_cc.ground || wb_depth_bytes(dfmt) != 4) return NULL;
    pthread_mutex_lock(&g_gr.m);
    int k = g_gr.framed_pre;
    WBuf* b = (k >= 0 && k < GR_PRE && g_gr.pre[k].b && g_gr.pre_w[k] == w && g_gr.pre_h[k] == h) ? &g_gr.pre[k] : NULL;
    if (b) g_gr.pre_used++; else g_gr.pre_missed++;
    pthread_mutex_unlock(&g_gr.m);
    return b;
}

// At each present (g_lock held): the triangle file, GPU times, the log.
static void ground_present(void) {
    if (!g_cc.on || !g_cc.ground) return;
    g_gr.presents++;
    pthread_mutex_lock(&g_gr.m);
    // Timestamps of injections at least GR_Q / 2 presents old.
    if (g_gr.qp) {
        for (uint32_t k = 0; k < GR_Q; k++) {
            if (!g_gr.q_pending[k]) continue;
            uint64_t ts[2];
            const int r = GPU->query_read(g_gr.qp, 2 * k, 2, ts);
            if (r == 0) continue;
            g_gr.q_pending[k] = 0;
            if (r < 0) continue;
            const uint64_t ns = ts[1] - ts[0];
            g_gr.gpu_ns += ns; g_gr.gpu_n++;
            if (ns > g_gr.gpu_max) g_gr.gpu_max = ns;
        }
    }
    // Retired vertex buffers.
    for (int k = 0; k < GR_VB; k++)
        if (g_gr.vb[k].live && k != g_gr.cur && g_gr.vb[k].retire_at && g_gr.presents >= g_gr.vb[k].retire_at) {
            wbuf_free(&g_gr.vb[k].b);
            memset(&g_gr.vb[k], 0, sizeof g_gr.vb[k]);
        }
    pthread_mutex_unlock(&g_gr.m);
    // The triangles, when the bridge wrote new ones (checked every 10 presents).
    if (g_gr.presents % 10 == 1) {
        struct stat st, sk;
        if (stat(GR_TRIS, &st) == 0 && stat(GR_KINDS, &sk) == 0 &&
            (st.st_mtim.tv_sec != g_gr.mtime.tv_sec || st.st_mtim.tv_nsec != g_gr.mtime.tv_nsec || st.st_size != g_gr.size)) {
            size_t nt = 0, keep = 0;
            float* v = gr_tris_read((size_t)st.st_size, (size_t)sk.st_size, &nt, &keep);
            if (v) {
                pthread_mutex_lock(&g_gr.m);
                int slot = -1;
                for (int k = 0; k < GR_VB && slot < 0; k++) if (!g_gr.vb[k].live) slot = k;
                if (slot >= 0 && v && wbuf_fit(&g_gr.vb[slot].b, keep * 3 * 24, WB_BUF_VERTEX | WB_BUF_HOST)) {
                    memcpy(wbuf_map(&g_gr.vb[slot].b), v, keep * 3 * 24);
                    g_gr.vb[slot].verts = (uint32_t)(keep * 3);
                    g_gr.vb[slot].live = 1;
                    g_gr.vb[slot].retire_at = 0;
                    if (g_gr.cur >= 0) g_gr.vb[g_gr.cur].retire_at = g_gr.presents + GR_RETIRE;
                    g_gr.cur = slot;
                    g_gr.mtime = st.st_mtim;
                    g_gr.size = st.st_size;
                    g_gr.tris = (uint32_t)nt;
                    g_gr.tris_kept = (uint32_t)keep;
                    g_gr.loads++;
                }
                pthread_mutex_unlock(&g_gr.m);
                free(v);
            }
        }
    }
    if (g_gr.presents % 300 == 0) {
        pthread_mutex_lock(&g_gr.m);
        const uint32_t extra = g_gr.extra_dynamic & ~0x1fcu;  // beyond those the injection keeps dynamic (2..8)
        logf_("ground: %llu G-buffer passes, %llu drawn (%u of %u WoW triangles; %llu loads), %llu without BG3's camera, %llu with one bound elsewhere (%llu binds, %llu unmapped,"
              " %llu rejected), %llu without triangles, %llu without a framebuffer; GPU %.3f ms each (max %.3f, %llu timed); compositor took BG3's"
              " own depth %llu times, missed %llu; %llu frames presented without an injection; BG3 dynamic states %#x%s;"
              " camera at submit: %llu as recorded, %llu changed (view turned %.3f deg on average), %llu not read",
              (unsigned long long)g_gr.passes, (unsigned long long)g_gr.drawn, g_gr.tris_kept, g_gr.tris, (unsigned long long)g_gr.loads,
              (unsigned long long)g_gr.nocam, (unsigned long long)g_gr.cam_elsewhere, (unsigned long long)g_gr.binds, (unsigned long long)g_gr.nobind, (unsigned long long)g_gr.badview,
              (unsigned long long)g_gr.nogeo, (unsigned long long)g_gr.nofb,
              g_gr.gpu_n ? g_gr.gpu_ns / 1e6 / g_gr.gpu_n : 0.0, g_gr.gpu_max / 1e6, (unsigned long long)g_gr.gpu_n,
              (unsigned long long)g_gr.pre_used, (unsigned long long)g_gr.pre_missed, (unsigned long long)g_gr.frames_bare, g_gr.extra_dynamic,
              extra ? " (NOTE: some the injection's pipeline sets statically)" : "",
              (unsigned long long)g_gr.sub_same, (unsigned long long)g_gr.sub_changed, g_gr.sub_changed ? g_gr.sub_deg / g_gr.sub_changed : 0.0,
              (unsigned long long)g_gr.sub_unread);
        g_gr.passes = g_gr.drawn = g_gr.nocam = g_gr.nogeo = g_gr.nofb = g_gr.gpu_ns = g_gr.gpu_n = g_gr.gpu_max = g_gr.pre_used = g_gr.pre_missed = g_gr.frames_bare = g_gr.cam_elsewhere = 0;
        g_gr.loads = g_gr.binds = g_gr.nobind = g_gr.badview = 0;
        g_gr.sub_same = g_gr.sub_changed = g_gr.sub_unread = 0; g_gr.sub_deg = 0;
        pthread_mutex_unlock(&g_gr.m);
    }
}
