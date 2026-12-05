// wowbg3_feed.inc.c: the feed's inputs that touch no GPU API: WoW's ambient, fog and lights for BG3's own pixels
// (from benilla's link files), the table's tail and the push constants of wowbg3_fxbg2.frag. Moved out of
// wowbg3_fxbg.inc.c as they stood, so the Vulkan layer and the Metal plugin feed by the same numbers.
// Before this file its includer defines:
//   WB_PRESENTS()                     presents so far (uint64_t)
//   WB_PLAN_SEQ(), WB_PLAN_CENTRE(), WB_PLAN_WOW()   the plan's mapping (tavplan.txt; seq 0: none; float[3] each)
//   WB_FIGURES_GET(at, level)         the party's figures (link/wowshade.txt): fills float at[SHD_MAX][3] (BG3's world,
//                                     their feet) and level[SHD_MAX] (0 lit .. 1 in WoW's shade); how many
//   WB_SHADE_GET(at, level)           the same, for the lobe that stands in for the sun on a figure the shade discs
//                                     keep the sun off: how many (0 where there are no discs)
#ifndef SHD_MAX
#define SHD_MAX 8
#endif
#define FB_PC 192  // patch61: + evk; + amb (WoW's ambient on BG3's own pixels); + fog (WoW's fog on them)
#define FB_TAB (17 * 17 * 17 * 3)
#define FB_LIT 8                       // WoW's point lights for BG3's pixels, after the table: a header of 4 floats, 8 a light
#define FB_LOBE 8                      // WoW's room light for the hero's figure: its lobes, after the point lights, 8 floats each
#define FB_TAIL (4 + FB_LIT * 8 + FB_LOBE * 8 + 4 + FB_LOBE * 4 + 4 + FB_LOBE * 4)  // then the world's up in the camera's view and 1 when BG3's G-buffer normal is bound; then, a lobe, the place in view and reach of the figure it is for; then how far WoW's light outdoors is taken toward its own luminance (the night's softening), the test view (wdzdbg) and how many figures are in view; last, a figure, its place in view
// WoW's ambient on BG3's own pixels (compose word "wdamb=K", K the share of WoW's ambient, 0 or absent: off).
// BG3 lights its characters with its sun and little else: the level of our own has no light probe, so a side turned
// from the sun is near black, where WoW lights every unit with the zone's ambient colour first. benilla writes that
// colour (link/wowsky.txt, patch 0125: the sky's ambient as WoW samples Light.dbc for the time of day; patch 0132: the
// ambient of the hero's figure, which indoors is the room's own, and that one is taken when the file has it), and the
// feed adds what WoW's ambient term is, the material's colour times the ambient, to BG3's lit scene at each of BG3's
// pixels, through the same table that brings WoW's ground into BG3's light (wowbg3_fxbg2.frag).
static struct { pthread_mutex_t m; float rgb[3]; int have; uint64_t reads; float fog[5]; int have_fog; int nlit; float lit[FB_LIT][7]; int nlobe; float lobe[FB_LOBE][6]; float sun[6]; } g_amb = {.m = PTHREAD_MUTEX_INITIALIZER};
static void amb_present(void) {
    const uint64_t pr = WB_PRESENTS();
    if (!g_cc.on || (!(g_cc.wdamb > 0.0f) && !g_cc.wdwfog) || pr % (g_cc.wdwlit ? 6 : 30) != 1) return;
    char path[1100];
    snprintf(path, sizeof path, "%s/wowsky.txt", link_dir());
    float v[17]; int ok = 0, okf = 0, oku = 0;
    FILE* f = fopen(path, "r");
    if (f) {
        ok = fscanf(f, "WSK1 %f %f %f %f %f %f %f %f %f", v, v + 1, v + 2, v + 3, v + 4, v + 5, v + 6, v + 7, v + 8) == 9;
        okf = ok && fscanf(f, "%f %f %f %f %f", v + 9, v + 10, v + 11, v + 12, v + 13) == 5;  // benilla patch 0129: fog r g b, start, end
        oku = okf && fscanf(f, "%f %f %f", v + 14, v + 15, v + 16) == 3;  // benilla patch 0132: the ambient WoW lights the hero's figure with (a room's indoors)
        fclose(f);
    }
    // WoW's point lights near the hero (benilla patch 0130: link/wowlights.txt).
    float lit[FB_LIT][7]; int nlit = 0;
    if (g_cc.wdwlit) {
        snprintf(path, sizeof path, "%s/wowlights.txt", link_dir());
        FILE* lf = fopen(path, "r");
        if (lf) {
            int count = 0;
            if (fscanf(lf, "WLT1 %d", &count) == 1)
                for (int k = 0; k < count && nlit < FB_LIT; k++) {
                    float* v7 = lit[nlit];
                    if (fscanf(lf, "%f %f %f %f %f %f %f", v7, v7 + 1, v7 + 2, v7 + 3, v7 + 4, v7 + 5, v7 + 6) != 7) break;
                    nlit++;
                }
            fclose(lf);
        }
    }
    // WoW's room light for the hero's figure (benilla patch 0132: link/wowunitlight.txt): each lobe toward its light
    // (WoW axes) and its colour. None outdoors.
    float lobe[FB_LOBE][6]; int nlobe = 0;
    snprintf(path, sizeof path, "%s/wowunitlight.txt", link_dir());
    FILE* uf = fopen(path, "r");
    if (uf) {
        int count = 0;
        if (fscanf(uf, "WUL1 %d", &count) == 1)
            for (int k = 0; k < count && nlobe < FB_LOBE; k++) {
                float* l6 = lobe[nlobe];
                if (fscanf(uf, "%f %f %f %f %f %f", l6, l6 + 1, l6 + 2, l6 + 3, l6 + 4, l6 + 5) != 6) break;
                nlobe++;
            }
        fclose(uf);
    }
    pthread_mutex_lock(&g_amb.m);
    g_amb.nlobe = nlobe; memcpy(g_amb.lobe, lobe, sizeof lobe);
    g_amb.nlit = nlit; memcpy(g_amb.lit, lit, sizeof lit);
    if (ok) { const float* a = oku ? v + 14 : v + 6; for (int i = 0; i < 3; i++) g_amb.rgb[i] = a[i] < 0 ? 0 : a[i] > 1 ? 1 : a[i]; g_amb.have = 1; }
    if (okf) { memcpy(g_amb.fog, v + 9, sizeof g_amb.fog); g_amb.have_fog = 1; }
    if (ok) memcpy(g_amb.sun, v, sizeof g_amb.sun);  // toward the sun (WoW axes), its diffuse colour
    const uint64_t n = ++g_amb.reads;
    pthread_mutex_unlock(&g_amb.m);
    if (n % (g_cc.wdwlit ? 3000 : 600) == 1) logf_("wdamb: WoW's ambient %.3f %.3f %.3f (%s), share %.2f; fog %.3f %.3f %.3f from %.1f to %.1f yd (%s)", g_amb.rgb[0], g_amb.rgb[1], g_amb.rgb[2], ok ? "read" : "kept: no wowsky.txt", g_cc.wdamb,
                         g_amb.fog[0], g_amb.fog[1], g_amb.fog[2], g_amb.fog[3], g_amb.fog[4], !g_cc.wdwfog ? "off" : okf ? "read" : "none in wowsky.txt");
    if (g_cc.wdwlit && n % 3000 == 1) logf_("wdwlit: %d of WoW's point lights near the hero", nlit);
    if (n % 600 == 1) logf_("wdamb: %d lobes of WoW's room light for the hero's figure", nlobe);
}
// WoW's fog on BG3's own pixels (compose word "wdwfog"). WoW fogs everything it draws by its eye depth, a straight
// blend towards the fog colour between a start and an end distance, in the colours it displays. BG3's characters and
// what it draws on the ground got none of it. The feed finds each of BG3's pixels' depth in BG3's G-buffer (its
// eye-depth image, metres), works out WoW's factor for it and leaves colour and factor beside WoW's own colours (wdsp,
// alpha 2 + factor); wdpostcas, after BG3's display transform, blends as WoW does.
// f[0..3]: start, end, 1 (there is fog), the colour packed 10 bits a channel.
static void wfog_get(float* f) {
    if (!g_cc.wdwfog) return;
    pthread_mutex_lock(&g_amb.m);
    if (g_amb.have_fog && g_amb.fog[4] > g_amb.fog[3]) {
        f[0] = g_amb.fog[3]; f[1] = g_amb.fog[4]; f[2] = 1.0f;
        uint32_t c = 0;
        for (int i = 0; i < 3; i++) { float v = g_amb.fog[i] < 0 ? 0 : g_amb.fog[i] > 1 ? 1 : g_amb.fog[i]; c |= (uint32_t)(v * 1023.0f + 0.5f) << (10 * i); }
        memcpy(f + 3, &c, 4);
    }
    pthread_mutex_unlock(&g_amb.m);
}
// WoW's point lights on BG3's own pixels (compose word "wdwlit"): a torch on a wall, a camp fire, a lamp post light
// WoW's units and left BG3's characters dark beside them. The feed has each of BG3's pixels' place and facing (BG3's
// G-buffer eye depth, and the facing that depth's neighbours give), and adds for it what WoW adds for a unit: its three nearest lights, each its colour
// over 0.7 d + 0.03 d^2 (d in yards) times the facing, into the same sum as the ambient.
// out: count, the ambient share, then a light each: its place in the camera's view (metres: right, up, forward),
// its range (yards), its colour.
static void wlit_put(float* out, int on, int nrm, const float* eye, const float* fwd, const float* right, const float* up) {
    out[0] = 0.0f; out[1] = g_cc.wdamb; out[2] = 0.0f; out[3] = 0.0f;
    // The world's up in the camera's view (BG3's y), and whether BG3's own normal is there to read (nrm: the feed bound it).
    { float* t = out + 4 + FB_LIT * 8 + FB_LOBE * 8; t[0] = right[1]; t[1] = up[1]; t[2] = fwd[1]; t[3] = nrm ? 1.0f : 0.0f; }
    // The party's figures in the camera's view (a metre above their feet), whatever their shade: the eye depth of
    // BG3's pixels, which WoW's fog and point lights for a pixel go by (see eye_z in wowbg3_fxbg2.frag).
    {
        float* t = out + 4 + FB_LIT * 8 + FB_LOBE * 8 + 4 + FB_LOBE * 4;
        float fat[SHD_MAX][3], flevel[SHD_MAX]; int fn = 0;
        if (WB_PLAN_SEQ()) fn = WB_FIGURES_GET(fat, flevel);
        if (fn > FB_LOBE) fn = FB_LOBE;
        for (int k = 0; k < fn; k++) {
            const double p[3] = {fat[k][0] - eye[0], fat[k][1] + 1.0 - eye[1], fat[k][2] - eye[2]};
            float* f4 = t + 4 + k * 4;
            f4[0] = (float)(p[0] * right[0] + p[1] * right[1] + p[2] * right[2]);
            f4[1] = (float)(p[0] * up[0] + p[1] * up[1] + p[2] * up[2]);
            f4[2] = (float)(p[0] * fwd[0] + p[1] * fwd[1] + p[2] * fwd[2]);
            f4[3] = 1.0f;
        }
        t[0] = 0.0f; t[1] = g_cc.wdzdbg; t[2] = (float)fn; t[3] = g_cc.wdfloorout;  // t[3]: the test dial wdfloorout
    }
    // The room's lobes (with the ambient, whatever wdwlit says): toward each light in the camera's view (right, up,
    // forward; BG3's axes are WoW's y, z, -x), then its colour.
    if (on) {
        pthread_mutex_lock(&g_amb.m);
        const int nb = g_amb.nlobe;
        for (int i = 0; i < nb; i++) {
            const float* l = g_amb.lobe[i];
            const double w[3] = {l[1], l[2], -l[0]};
            float* o8 = out + 4 + FB_LIT * 8 + i * 8;
            o8[0] = (float)(w[0] * right[0] + w[1] * right[1] + w[2] * right[2]);
            o8[1] = (float)(w[0] * up[0] + w[1] * up[1] + w[2] * up[2]);
            o8[2] = (float)(w[0] * fwd[0] + w[1] * fwd[1] + w[2] * fwd[2]);
            o8[3] = 0.0f; o8[4] = l[3]; o8[5] = l[4]; o8[6] = l[5]; o8[7] = 0.0f;
        }
        float sun[6]; memcpy(sun, g_amb.sun, sizeof sun);
        const float amb3[3] = {g_amb.rgb[0], g_amb.rgb[1], g_amb.rgb[2]};
        pthread_mutex_unlock(&g_amb.m);
        // The night's softening outdoors, from WoW's whole light there (ambient and sun, as the client takes it for
        // its own drawing of a BG3 figure): the same share for the ambient here and for the sun BG3 is given
        // (WowSky.lua), so the two stay one colour.
        {
            const float tr = fminf(amb3[0] + sun[3], 1.0f), tb = fminf(amb3[2] + sun[5], 1.0f);
            float k = (tb - tr) / fmaxf(tb, 1e-3f) * 2.0f;
            out[4 + FB_LIT * 8 + FB_LOBE * 8 + 4 + FB_LOBE * 4] = (k < 0.0f ? 0.0f : k > 1.0f ? 1.0f : k) * 0.5f;
        }
        out[2] = (float)nb;
        out[3] = nb > 0 ? 1.0f : 0.0f;  // a room's lobes: the outdoor law's point lights do not apply
        // Outdoors, in WoW's shade: the client lights a shadowed unit at intensity 0.5 where a lit one has 1 (it
        // caps the original's 2.5 at 1), half of the sun's diffuse by the facing, and the blocker that keeps BG3's
        // sun off a figure takes all of it. That half comes back as a lobe toward the sun for each of the party's
        // figures in the shade, by how far it is in, on that figure's pixels (the lobe's fourth number says so, and its
        // place in the camera's view follows the tail: the shader picks by the screen).
        // Before, there was one lobe, a fifth of the sun, and it looked for the hero at the plan's anchor, which
        // is not where the hero stands: no figure ever got it, and one in the shade, as every figure is by night,
        // showed far darker than the client draws its own units there.
        // SHADE_SUN: the client's half taken halfway to the full sun, as the whole match stands halfway between the
        // rule alone and the client's own drawing of a BG3 figure, which knows no shade (the maintainer's objective): by
        // the half alone a figure under trees at night was near black on BG3's dark materials.
        #define SHADE_SUN 0.75f
        if (nb == 0 && WB_PLAN_SEQ()) {
            float at[SHD_MAX][3], level[SHD_MAX]; int n;
            n = WB_SHADE_GET(at, level);
            const double w[3] = {sun[1], sun[2], -sun[0]};
            const float shade_sun = g_cc.wdshade > 0.0f ? g_cc.wdshade : SHADE_SUN;
            int k8 = 0;
            for (int k = 0; k < n && k8 < FB_LOBE; k++) {
                if (!(level[k] > 0.02f)) continue;
                float* o8 = out + 4 + FB_LIT * 8 + k8 * 8;
                o8[0] = (float)(w[0] * right[0] + w[1] * right[1] + w[2] * right[2]);
                o8[1] = (float)(w[0] * up[0] + w[1] * up[1] + w[2] * up[2]);
                o8[2] = (float)(w[0] * fwd[0] + w[1] * fwd[1] + w[2] * fwd[2]);
                o8[3] = 1.0f; o8[4] = sun[3] * shade_sun * level[k]; o8[5] = sun[4] * shade_sun * level[k]; o8[6] = sun[5] * shade_sun * level[k]; o8[7] = 0.0f;
                const double p[3] = {at[k][0] - eye[0], at[k][1] + 1.0 - eye[1], at[k][2] - eye[2]};  // a metre above its feet
                float* o4 = out + 4 + FB_LIT * 8 + FB_LOBE * 8 + 4 + k8 * 4;
                o4[0] = (float)(p[0] * right[0] + p[1] * right[1] + p[2] * right[2]);
                o4[1] = (float)(p[0] * up[0] + p[1] * up[1] + p[2] * up[2]);
                o4[2] = (float)(p[0] * fwd[0] + p[1] * fwd[1] + p[2] * fwd[2]);
                o4[3] = 1.8f;  // on the screen, about the figure's middle: its height and a held weapon
                k8++;
            }
            out[2] = (float)k8;
            // Test dial wdbackfill=K: a fill toward the side away from the sun, K of the sun's diffuse, on every pixel of
            // BG3's (the lobe's fourth number 0), under the outdoor law alone (out[3] stays 0).
            if (g_cc.wdbackfill > 0.0f && k8 < FB_LOBE) {
                float* o8 = out + 4 + FB_LIT * 8 + k8 * 8;
                o8[0] = (float)-(w[0] * right[0] + w[1] * right[1] + w[2] * right[2]);
                o8[1] = (float)-(w[0] * up[0] + w[1] * up[1] + w[2] * up[2]);
                o8[2] = (float)-(w[0] * fwd[0] + w[1] * fwd[1] + w[2] * fwd[2]);
                o8[3] = 0.0f; o8[4] = sun[3] * g_cc.wdbackfill; o8[5] = sun[4] * g_cc.wdbackfill; o8[6] = sun[5] * g_cc.wdbackfill; o8[7] = 0.0f;
                out[2] = (float)(k8 + 1);
            }
            { static uint64_t saidl; if (g_cc.wdlog && saidl++ % 1800 == 0) logf_("wdwlit: %d of %d figures in WoW's shade take the sun's share (first level %.2f, in view at %.2f %.2f %.2f m, lobe toward %.2f %.2f %.2f colour %.2f %.2f %.2f; eye %.1f %.1f %.1f, figure %.1f %.1f %.1f)", k8, n, n ? level[0] : 0.0f, out[4 + FB_LIT * 8 + FB_LOBE * 8 + 4], out[4 + FB_LIT * 8 + FB_LOBE * 8 + 5], out[4 + FB_LIT * 8 + FB_LOBE * 8 + 6], out[4 + FB_LIT * 8], out[4 + FB_LIT * 8 + 1], out[4 + FB_LIT * 8 + 2], out[4 + FB_LIT * 8 + 4], out[4 + FB_LIT * 8 + 5], out[4 + FB_LIT * 8 + 6], eye[0], eye[1], eye[2], n ? at[0][0] : 0.0f, n ? at[0][1] : 0.0f, n ? at[0][2] : 0.0f); }
        }
    }
    { static uint64_t said; if (g_cc.wdwlit && said++ % 1800 == 0) logf_("wdwlit: %d lights; ambient %s", g_amb.nlit, on ? "on" : "off"); }
    if (!on || !g_cc.wdwlit || !WB_PLAN_SEQ()) return;
    pthread_mutex_lock(&g_amb.m);
    const int n = g_amb.nlit;
    const double yd = 0.9144;
    for (int i = 0; i < n; i++) {
        const float* l = g_amb.lit[i];
        const double w[3] = {WB_PLAN_CENTRE()[0] + (l[1] - WB_PLAN_WOW()[1]) * yd - eye[0], WB_PLAN_CENTRE()[1] + (l[2] - WB_PLAN_WOW()[2]) * yd - eye[1],
                             WB_PLAN_CENTRE()[2] - (l[0] - WB_PLAN_WOW()[0]) * yd - eye[2]};
        float* o8 = out + 4 + i * 8;
        o8[0] = (float)(w[0] * right[0] + w[1] * right[1] + w[2] * right[2]);
        o8[1] = (float)(w[0] * up[0] + w[1] * up[1] + w[2] * up[2]);
        o8[2] = (float)(w[0] * fwd[0] + w[1] * fwd[1] + w[2] * fwd[2]);
        o8[3] = l[3]; o8[4] = l[4]; o8[5] = l[5]; o8[6] = l[6]; o8[7] = 0.0f;
    }
    pthread_mutex_unlock(&g_amb.m);
    { static uint64_t said2; if (g_cc.wdlog && n && said2++ % 600 == 0) logf_("wdwlit: nearest light in view at %.2f %.2f %.2f m (right, up, forward), colour %.2f %.2f %.2f", out[4], out[5], out[6], out[8], out[9], out[10]); }
    out[0] = (float)n;
}
// rgb: WoW's ambient times the dial; 0 when there is none to add.
static int amb_get(float* rgb) {
    if (!(g_cc.wdamb > 0.0f)) return 0;
    pthread_mutex_lock(&g_amb.m);
    const int have = g_amb.have;
    for (int i = 0; i < 3; i++) rgb[i] = g_amb.rgb[i] * g_cc.wdamb;
    pthread_mutex_unlock(&g_amb.m);
    return have;
}

// The push constants of wowbg3_fxbg2.frag (FB_PC bytes) for a pass on a target tw x th. fog: the fog pass after
// BG3's composite, else the feed. N: the newest camera record (eN its eye in BG3's world); K: the WoW frame's, its
// eye relative to N's. tail: the table's tail (after FB_TAB floats), filled here for the feed; NULL: none.
// have_alb, have_nrm: BG3's G-buffer albedo (WoW's ambient on BG3's pixels needs it) and normal are bound. wdx_fix: binding 1 holds BG3's
// newest eye state (patch61, word wdevref). The jitter (pc[37], pc[38], flag 128) is the caller's.
static void fb_pack(float pc[48], int fog, int have_alb, int have_nrm, float* tail, const float eN[3], const float fN[3], const float rN[3], const float uN[3], float txN, float tyN,
                    const float eK[3], const float fK[3], const float rK[3], const float uK[3], float txK, float tyK, uint32_t ww, uint32_t wh, uint32_t cbpr,
                    uint32_t dbpr, uint32_t code, float wnear, float wzoff, uint32_t tw, uint32_t th, uint64_t present, int wdx_fix) {
    memset(pc, 0, 48 * sizeof(float));
    if (!fog && have_alb && amb_get(pc + 40)) pc[43] = 1.0f;  // WoW's ambient, times the dial (amb_present)
    if (!fog) wfog_get(pc + 44);
    if (!fog && tail) wlit_put(tail, pc[43] > 0.5f, have_nrm, eN, fN, rN, uN);  // WoW's fog: start and end (yards of eye depth), 1 when there is one, and its colour packed
    memcpy(pc + 0, fN, 12); pc[3] = txN; memcpy(pc + 4, rN, 12); pc[7] = tyN; memcpy(pc + 8, uN, 12); pc[11] = 1.0f / (float)tw;
    memcpy(pc + 12, eK, 12); pc[15] = txK; memcpy(pc + 16, fK, 12); pc[19] = tyK; memcpy(pc + 20, rK, 12); pc[23] = 1.0f / (float)th; memcpy(pc + 24, uK, 12);
    uint32_t* u = (uint32_t*)(pc + 28);
    u[0] = ww; u[1] = wh; u[2] = cbpr; u[3] = dbpr; u[4] = code; u[5] = ((code == 2 && !g_cc.wowraw) ? 1u : 0u) | (g_cc.fxcal ? 2u | (uint32_t)(present / 10) << 8 : 0u);
    if (g_cc.wdfog && !fog) u[5] |= g_cc.wdfogst ? 64u : 4u;
    if (g_cc.wdfog && fog && g_cc.wdfogst) u[5] |= 64u;
    if (fog && g_cc.wdfogdbg) u[5] |= (uint32_t)g_cc.wdfogdbg << 4;  // 16: W off, 32: S out, 48/64/80: b2/b3/b1  // the feed only clears BG3's forward target at WoW's pixels
    if (wdx_fix) { pc[39] = 1.2f * exp2f(g_cc.wdevref); u[5] |= 8u; }  // patch61
    pc[34] = wnear; pc[35] = (wzoff > -100.0f && wzoff < 100.0f) ? wzoff : 0.0f; pc[36] = g_cc.wgamma;
}
