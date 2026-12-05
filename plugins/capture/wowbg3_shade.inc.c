// WOW-BG3 capture layer: WoW's ground shade on the figures BG3 draws.
//
// WoW shades a unit as a whole: it reads the baked shadow of the ground under it (trees, buildings, roofs), and its
// sunlight ramps down in a fraction of a second when it steps into shade. benilla does the same for its copies of
// the party's figures and writes their levels to link/wowshade.txt (patch 0126: "WSH1 <count>", then
// "<x y z, WoW yards> <0 lit .. 1 shadowed>" a figure). BG3 draws those figures itself, in its own light, where
// nothing of WoW's world stands between them and the sun.
// So what WoW calls shade is put where BG3's own lighting looks for it: in its sun shadow maps. After each of
// BG3's world shadow passes (in a layer a kept character's draw showed the light view of, see shade_end), a disc facing
// the light is drawn into that map between each shaded figure and the sun, with the pass's own view (set 0 binding 2,
// the layout of the camera's block: an orthographic reverse-Z light view). The sun's cascades are the layers of one image, a pass each: the disc goes into
// the layer its pass drew (into the first layer alone, only a figure the nearest cascade covers was shaded). Its radius follows the figure's level, so the shade closes over the figure
// with WoW's ramp. BG3's lighting then shadows the figure as it shadows anything: sunlight off, sky and bounce on,
// its own filtering at the edge. WoW's pixels are not BG3's to light, so the disc shows on nothing else.
// Compose word "noshade": off.
#include "wowbg3_shade_spv.h"

#define SHD_MAX 8
#define SHD_FB 16
static struct {
    pthread_mutex_t m;
    int n;
    float at[SHD_MAX][3], level[SHD_MAX];  // BG3 world metres (feet), 0..1
    uint64_t read_at;
    // A pipeline per shadow-map format: a shadow-quality change may bring maps of another depth format, and the
    // discs follow them (a format whose pipeline could not be made stays refused, logged once).
    struct { uint32_t api; wb_pipe pipe; } fmts[4];
    int nfmts;
    wb_layout layout;
    // Per map layer: its view for the discs, and the light view its last pass with a kept character's draw showed.
    struct { uint64_t img; uint32_t layer; wb_view view; uint32_t w, h; int seen; float vp[16], eye[3], fwd[3]; } t[SHD_FB];
    uint64_t passes, drawn, discs, refused, nolayout, views, remembered;
} g_shd = {.m = PTHREAD_MUTEX_INITIALIZER};
static __thread struct { wb_cmd cb; uint64_t img; uint32_t layer; int32_t fin; uint32_t w, h; int have; float vp[16], eye[3], fwd[3]; } t_shd;

// The pass on this thread: one of the world's sun shadow maps, as the void decides it (void_depth_only at the pass's
// begin, or sun_confirm at its first draw: the disc is drawn only once a kept character's draw showed its light view).
// fin: each image's state after the pass, as the host reports it (Vulkan: its layout; -1 unknown).
static void shade_pass(wb_cmd cb, uint32_t n, const uint64_t* imgs, const uint32_t* layers, const int32_t* fin, uint32_t w, uint32_t h) {
    t_shd.cb = 0;
    if (!g_cc.on || g_cc.noshade) return;
    int colors = 0; uint64_t dimg = 0; int32_t dfin = -1; uint32_t dw = 0, dh = 0, dlayer = 0, dlayers = 0;
    for (uint32_t k = 0; k < n; k++) {
        wb_host_img i;
        if (!imgs[k] || !GPU->host_img(imgs[k], &i)) continue;
        if (i.is_depth) { dimg = imgs[k]; dfin = fin[k]; dw = i.w; dh = i.hgt; dlayer = layers[k]; dlayers = i.layers; } else colors++;
    }
    if (colors || !dimg || dimg == g_role.depth || (t_shw_cb != cb && t_sun_maybe_cb != cb)) return;
    { static int said; if (said < 6) { said++; logf_("shade: a %s shadow pass, image %llx %ux%u layer %u of %u, render area %ux%u, layout after it %d", t_shw_cb == cb ? "world" : "square depth-only (the sun's if its view is orthographic)",
                                                     (unsigned long long)dimg, dw, dh, dlayer, dlayers, w, h, (int)dfin); } }
    if (dfin < 0) { __atomic_add_fetch(&g_shd.nolayout, 1, __ATOMIC_RELAXED); return; }
    t_shd.cb = cb; t_shd.img = dimg; t_shd.layer = dlayer; t_shd.fin = dfin; t_shd.w = dw; t_shd.h = dh; t_shd.have = 0;
}
// A kept character's draw in that pass: the pass's light view, from the block BG3 bound for it.
static void shade_view(wb_cmd cb) {
    if (t_shd.cb != cb || t_shd.have) return;
    const float* f = (const float*)host_slot_bytes(0, 0, 2, 224);
    if (!f) return;
    if (!light_view_ortho(f)) return;  // not an orthographic view (wowbg3_fxcap.inc.c)
    memcpy(t_shd.vp, f + 32, 64);
    t_shd.eye[0] = f[52]; t_shd.eye[1] = f[53]; t_shd.eye[2] = f[54];
    for (int i = 0; i < 3; i++) t_shd.fwd[i] = f[i * 4 + 2];
    t_shd.have = 1;
    __atomic_add_fetch(&g_shd.views, 1, __ATOMIC_RELAXED);
}
// The disc pipeline for this map's format: made the first time a format is seen, kept for the session.
static wb_pipe shade_make(const wb_host_img* map) {
    wb_pipe p = 0;
    pthread_mutex_lock(&g_shd.m);
    for (int k = 0; k < g_shd.nfmts; k++) if (g_shd.fmts[k].api == map->api_format) { p = g_shd.fmts[k].pipe; goto out; }
    if (g_shd.nfmts == (int)(sizeof g_shd.fmts / sizeof g_shd.fmts[0])) {
        static int said; if (!said++) logf_("shade: shadow maps of a fifth format (%u): refused", map->api_format);
        goto out;
    }
    const int k = g_shd.nfmts++;
    g_shd.fmts[k].api = map->api_format;  // seen: a format that fails is not tried again
    if (map->fmt == WB_FMT_OTHER) { logf_("shade: shadow maps of a format the GPU layer has no name for (%u)", map->api_format); goto out; }
    if (!g_shd.layout) {
        const wb_layout_desc ld = {.b = NULL, .n = 0, .push_bytes = 112, .push_stages = WB_STAGE_VERTEX};
        if (!(g_shd.layout = GPU->layout_make(&ld))) { logf_("shade: layout not made"); goto out; }
    }
    // Depth only. BG3's light views are reverse-Z (the nearer to the light, the larger): the disc wins where nothing
    // nearer is drawn.
    const wb_pipe_desc pd = {
        .vs = {wowbg3_shade_vert, sizeof wowbg3_shade_vert, NULL, "main"},
        .topo = WB_TOPO_TRIANGLES, .cull_back = 0, .front_ccw = 1, .depth_test = 1, .depth_write = 1, .depth_cmp = WB_CMP_GEQUAL,
        .nout = 0, .layout = g_shd.layout, .target = {.depth = map->fmt, .samples = 1}};
    if (!(p = GPU->pipe_make(&pd))) { logf_("shade: pipeline not made (shadow maps of format %u)", map->api_format); goto out; }
    g_shd.fmts[k].pipe = p;
    logf_("shade: ready (shadow maps of format %u%s)", map->api_format, k ? ", another format: a pipeline of its own" : "");
out:
    pthread_mutex_unlock(&g_shd.m);
    return p;
}
// BG3 destroyed an image: its view here goes with it.
static void shade_forget_image(uint64_t img) {
    pthread_mutex_lock(&g_shd.m);
    for (int i = 0; i < SHD_FB; i++) {
        if (g_shd.t[i].img != img) continue;
        if (g_shd.t[i].view) GPU->view_free(g_shd.t[i].view);
        memset(&g_shd.t[i], 0, sizeof g_shd.t[i]);
    }
    pthread_mutex_unlock(&g_shd.m);
}
// After BG3's shadow pass (its render pass has ended): the discs into the same map, in a pass of our own that loads
// and keeps it and leaves it in the state BG3's pass did.
static void shade_end(wb_cmd cb) {
    if (t_shd.cb != cb) return;
    t_shd.cb = 0;
    float at[SHD_MAX][3], level[SHD_MAX]; int n;
    pthread_mutex_lock(&g_shd.m);
    n = g_shd.n; memcpy(at, g_shd.at, sizeof at); memcpy(level, g_shd.level, sizeof level);
    if (t_shd.have) g_shd.passes++;
    pthread_mutex_unlock(&g_shd.m);
    int any = 0;
    for (int k = 0; k < n; k++) if (level[k] > 0.02f) any = 1;
    if (!any) return;
    wb_host_img map;
    wb_pipe pipe = 0;
    if (!GPU->host_img(t_shd.img, &map) || !(pipe = shade_make(&map))) { __atomic_add_fetch(&g_shd.refused, 1, __ATOMIC_RELAXED); return; }
    pthread_mutex_lock(&g_shd.m);
    int slot = -1;
    for (int i = 0; i < SHD_FB && slot < 0; i++) if (g_shd.t[i].img == t_shd.img && g_shd.t[i].layer == t_shd.layer) slot = i;
    if (slot < 0 && t_shd.have) {
        for (int i = 0; i < SHD_FB && slot < 0; i++) if (!g_shd.t[i].img) slot = i;
        if (slot >= 0) {
            if (!(g_shd.t[slot].view = GPU->host_view(t_shd.img, 0, t_shd.layer))) slot = -1;
            else { g_shd.t[slot].img = t_shd.img; g_shd.t[slot].layer = t_shd.layer; g_shd.t[slot].w = t_shd.w; g_shd.t[slot].h = t_shd.h; g_shd.t[slot].seen = 0; }
        }
    }
    // The disc must not hang on BG3 drawing the figure in this pass: the disc stands between the figure and the sun,
    // so BG3's caster culling finds the figure hidden in the map and leaves it out of the next passes (harness, Low
    // shadows: BG3's own draw calls in the three cascades fell from 48/68/76 to 2/14/22 with the discs, stayed at
    // 48/68/76 with discs a hundredth wide or none). A pass without a kept character's draw has no light view to
    // read (the set bound at its end is another pass's), so it takes the layer's last one: with the discs drawn only
    // after a figure's draw, BG3 dropped the figures, the discs went, the figures came back, and the party flickered
    // light and dark every 32 presents (the maintainer's report: "high brightness and low brightness switching"). The last view is
    // this cascade's while the camera holds still; once it moves, a disc off its figure no longer hides it, BG3 draws
    // the figure again and its view is read fresh.
    if (slot >= 0 && t_shd.have) {
        memcpy(g_shd.t[slot].vp, t_shd.vp, 64); memcpy(g_shd.t[slot].eye, t_shd.eye, 12); memcpy(g_shd.t[slot].fwd, t_shd.fwd, 12);
        g_shd.t[slot].seen = 1;
    } else if (slot >= 0 && g_shd.t[slot].seen) {
        memcpy(t_shd.vp, g_shd.t[slot].vp, 64); memcpy(t_shd.eye, g_shd.t[slot].eye, 12); memcpy(t_shd.fwd, g_shd.t[slot].fwd, 12);
        g_shd.remembered++;
    } else slot = -1;
    const wb_view view = slot >= 0 ? g_shd.t[slot].view : 0;
    pthread_mutex_unlock(&g_shd.m);
    if (!view) { if (t_shd.have) __atomic_add_fetch(&g_shd.refused, 1, __ATOMIC_RELAXED); return; }
    const wb_attach da = {.view = view, .fmt = map.fmt, .api_format = map.api_format, .w = t_shd.w, .h = t_shd.h, .samples = 1,
                          .load = WB_LOAD_KEEP, .store = WB_STORE_KEEP, .api_state = (uint32_t)t_shd.fin + 1};
    GPU->pass_begin(cb, NULL, 0, &da);
    GPU->bind_pipe(cb, pipe);
    GPU->viewport(cb, 0, 0, (float)t_shd.w, (float)t_shd.h);
    GPU->scissor(cb, 0, 0, t_shd.w, t_shd.h);
    uint64_t discs = 0;
    for (int k = 0; k < n; k++) {
        if (!(level[k] > 0.02f)) continue;
        // Between the figure and the light: the middle of the body, two metres towards the sun, wide enough for the
        // whole figure when the ramp is through.
        float pc[28];
        memcpy(pc, t_shd.vp, 64);
        pc[16] = t_shd.eye[0]; pc[17] = t_shd.eye[1]; pc[18] = t_shd.eye[2]; pc[19] = 1.5f * level[k];
        pc[20] = at[k][0] - 2.0f * t_shd.fwd[0]; pc[21] = at[k][1] + 1.0f - 2.0f * t_shd.fwd[1]; pc[22] = at[k][2] - 2.0f * t_shd.fwd[2]; pc[23] = 0.0f;
        pc[24] = t_shd.fwd[0]; pc[25] = t_shd.fwd[1]; pc[26] = t_shd.fwd[2]; pc[27] = 0.0f;
        GPU->push(cb, g_shd.layout, WB_STAGE_VERTEX, 0, 112, pc);
        GPU->draw(cb, 48, 1, 0, 0);
        discs++;
        if (g_cc.wdlog) {  // where the disc's centre falls in this map (clip space, inside is -1..1 and depth 0..1)
            static uint64_t said;
            if (said++ % 2400 < 8) {
                const float v[3] = {pc[20] - pc[16], pc[21] - pc[17], pc[22] - pc[18]};
                float c[4];
                for (int i = 0; i < 4; i++) c[i] = pc[i] * v[0] + pc[4 + i] * v[1] + pc[8 + i] * v[2] + pc[12 + i];
                logf_("shade: disc %d of %d in map %llx layer %u %ux%u: level %.2f at %.2f %.2f %.2f, clip %.3f %.3f %.3f (w %.3f), light forward %.2f %.2f %.2f",
                      k, n, (unsigned long long)t_shd.img, t_shd.layer, t_shd.w, t_shd.h, level[k], at[k][0], at[k][1], at[k][2], c[0], c[1], c[2], c[3], t_shd.fwd[0], t_shd.fwd[1], t_shd.fwd[2]);
            }
        }
    }
    GPU->pass_end(cb);
#ifndef WOWBG3_METAL
    if (g_trace_armed) {  // a trace shows the discs' own pass where it falls among BG3's
        CbLog* c = trace_cb((VkCommandBuffer)(uintptr_t)cb);
        if (c) { char d[96]; img_desc(d, sizeof d, t_shd.img); cb_printf(c, "  SHADE %llu discs into %s layer %u\n", (unsigned long long)discs, d, t_shd.layer); pthread_mutex_unlock(&g_trace_lock); }
    }
#endif
    __atomic_add_fetch(&g_shd.drawn, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_shd.discs, discs, __ATOMIC_RELAXED);
}
// Every sixth present: benilla's levels, into BG3's world (the packet's anchor: g_tav.centre is where g_tav.wow stands).
static void shade_present(void) {
    const uint64_t pr = __atomic_load_n(&g_req.presents, __ATOMIC_RELAXED);
    if (!g_cc.on || g_cc.noshade || pr % 6 != 0) return;
    char path[1100];
    snprintf(path, sizeof path, "%s/wowshade.txt", link_dir());
    float at[SHD_MAX][3], level[SHD_MAX]; int n = 0;
    FILE* f = fopen(path, "r");
    if (f) {
        int count = 0;
        if (fscanf(f, "WSH1 %d", &count) == 1) {
            const double yd = 0.9144;
            for (int k = 0; k < count && n < SHD_MAX; k++) {
                float x, y, z, s;
                if (fscanf(f, "%f %f %f %f", &x, &y, &z, &s) != 4) break;
                at[n][0] = (float)(g_tav.centre[0] + (y - g_tav.wow[1]) * yd);
                at[n][1] = (float)(g_tav.centre[1] + (z - g_tav.wow[2]) * yd);
                at[n][2] = (float)(g_tav.centre[2] - (x - g_tav.wow[0]) * yd);
                level[n] = s < 0 ? 0 : s > 1 ? 1 : s;
                n++;
            }
        }
        fclose(f);
    }
    pthread_mutex_lock(&g_shd.m);
    g_shd.n = g_tav.seq ? n : 0;
    memcpy(g_shd.at, at, sizeof at); memcpy(g_shd.level, level, sizeof level);
    const uint64_t passes = g_shd.passes;
    pthread_mutex_unlock(&g_shd.m);
    if (pr % 600 == 0 && n) {
        float most = 0; for (int k = 0; k < n; k++) if (level[k] > most) most = level[k];
        logf_("shade: %d figures (deepest level %.2f, first at %.1f %.1f %.1f), %llu shadow passes with a kept character (%llu views read, %llu passes without a known layout), %llu with discs (%llu discs, %llu passes on the layer's last view), %llu refused",
              n, most, at[0][0], at[0][1], at[0][2], (unsigned long long)passes, (unsigned long long)g_shd.views, (unsigned long long)g_shd.nolayout, (unsigned long long)g_shd.drawn,
              (unsigned long long)g_shd.discs, (unsigned long long)g_shd.remembered, (unsigned long long)g_shd.refused);
    }
}
