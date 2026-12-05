// wowbg3_base.inc.c: what the render code needs that touches no GPU API: its folders, its log, the compose
// words (OUT_DIR/compose) and the seq-framed files of the link folder. Included by the Vulkan layer
// (wowbg3_capture.c) and by the Metal plugin (plugins/render/wowbg3_render_mtl.m), so both read the same
// folders and the same words the same way.
#include <dlfcn.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#define st_mtim st_mtimespec  // the same timespec under Apple's name
#endif

// Paths: read once, from the environment the launcher plugin sets
// (it loads first). WOWBG3_CAPTURE_DIR: this layer's log, requests and dumps, compose words, fx library
// (default /logs/capture, the dev sandbox's log mount; created if missing). WOWBG3_SHM: benilla's frames
// wowframe.a.bin/.b.bin (default /wowshm). WOWBG3_IO: the mod's IO folder, the Lua's Ext.IO wow-bg3/
// (default <data>/io, Mods/WOW-BG3/data/io, as the launcher maps it with bg3le patch 0012).
// WOWBG3_LINK: the link folder, bg3cam.bin, bg3screen.txt, tavplan.txt (default <io>/link).
// Unset (a plugin bg3le starts early, before the launcher plugin sets them: bg3le patch 0005), each is found
// as the launcher's release_env() finds it, so both name the same folders: capture /logs/capture if it exists,
// else <data>/capture; frames /wowshm if it exists, else /dev/shm/wow-bg3-<uid>/<install key> when it is this user's own, else
// the runtime folder or <data>/shm (wowbg3_shm.h, the one rule both use); Tav
// /wowtav beside /wowshm, else <frames>/tav (<data>: $WOWBG3_DATA, else Mods/WOW-BG3/data, as the launcher; BG3's
// profile folder is in ~/Documents on macOS).
#include "../wowbg3_shm.h"
static struct { char out[512], fx[528], wow[2][560], io[1024], link[1040], cam[1060], shm[512], tav[530]; } g_path;
static pthread_once_t g_path_once = PTHREAD_ONCE_INIT;
static int path_is_dir(const char* p) { struct stat st; return stat(p, &st) == 0 && S_ISDIR(st.st_mode); }
static void path_mkdirs(const char* dir) {
    char b[600];
    snprintf(b, sizeof b, "%s", dir);
    for (char* p = b + 1; *p; p++)
        if (*p == '/') { *p = 0; mkdir(b, 0700); *p = '/'; }
    mkdir(b, 0700);
}
static void path_init(void) {
    // <data> is the launcher's: the mod's own folder (this plugin's, beside launcher.conf) /data, else
    // BG3's Mods/WOW-BG3/data. Nothing the mod makes lives outside its folder. BG3's profile folder is the one
    // difference between systems: $HOME/.local/share on Linux, ~/Documents on macOS.
#ifdef __APPLE__
    static const char kProfile[] = "Documents/Larian Studios/Baldur's Gate 3";
#else
    static const char kProfile[] = ".local/share/Larian Studios/Baldur's Gate 3";
#endif
    char data[400];
    const char* hm = getenv("HOME");
    const char* de = getenv("WOWBG3_DATA");
    Dl_info di;
    char conf[460];
    data[0] = 0;
    if (de && *de) snprintf(data, sizeof data, "%.390s", de);
    else if (dladdr((void*)&path_init, &di) && di.dli_fname) {
        snprintf(data, sizeof data, "%.380s", di.dli_fname);
        char* sl = strrchr(data, '/');
        if (sl) *sl = 0;
        snprintf(conf, sizeof conf, "%s/launcher.conf", data);
        if (sl && access(conf, R_OK) == 0) strcat(data, "/data");
        else data[0] = 0;
    }
    if (!data[0]) snprintf(data, sizeof data, "%.300s/%s/Mods/WOW-BG3/data", hm && *hm ? hm : "/tmp", kProfile);
    const char* e = getenv("WOWBG3_CAPTURE_DIR");
    if (e && *e) snprintf(g_path.out, sizeof g_path.out, "%s", e);
    else if (path_is_dir("/logs/capture")) snprintf(g_path.out, sizeof g_path.out, "/logs/capture");
    else snprintf(g_path.out, sizeof g_path.out, "%s/capture", data);
    path_mkdirs(g_path.out);
    snprintf(g_path.fx, sizeof g_path.fx, "%s/fx", g_path.out);
    e = getenv("WOWBG3_SHM");
    if (e && *e) snprintf(g_path.shm, sizeof g_path.shm, "%s", e);
    else if (path_is_dir("/wowshm")) snprintf(g_path.shm, sizeof g_path.shm, "/wowshm");
    else wowbg3_shm_dir(g_path.shm, sizeof g_path.shm, "/dev/shm", getenv("XDG_RUNTIME_DIR"), data, getuid());  // only a folder of our own, as the launcher
    e = getenv("WOWBG3_TAV_DIR");
    if (e && *e) snprintf(g_path.tav, sizeof g_path.tav, "%s", e);
    else if (!strcmp(g_path.shm, "/wowshm") && path_is_dir("/wowtav")) snprintf(g_path.tav, sizeof g_path.tav, "/wowtav");
    else snprintf(g_path.tav, sizeof g_path.tav, "%s/tav", g_path.shm);
    if (strcmp(g_path.shm, "/wowshm")) { path_mkdirs(g_path.shm); path_mkdirs(g_path.tav); }
    for (int k = 0; k < 2; k++)
        snprintf(g_path.wow[k], sizeof g_path.wow[k], "%s/wowframe.%c.bin", g_path.shm, "ab"[k]);
    e = getenv("WOWBG3_IO");  // the mod's IO folder (Ext.IO's wow-bg3/, bg3le patch 0012): <data>/io
    if (e && *e) snprintf(g_path.io, sizeof g_path.io, "%s", e);
    else snprintf(g_path.io, sizeof g_path.io, "%s/io", data);
    e = getenv("WOWBG3_LINK");
    if (e && *e) snprintf(g_path.link, sizeof g_path.link, "%s", e);
    else snprintf(g_path.link, sizeof g_path.link, "%s/link", g_path.io);
    snprintf(g_path.cam, sizeof g_path.cam, "%s/bg3cam.bin", g_path.link);
}
// (fxc_dir and tav_dir are the Vulkan layer's so far; the Metal plugin has no reader for them yet.)
static const char* out_dir(void) { pthread_once(&g_path_once, path_init); return g_path.out; }
__attribute__((unused)) static const char* fxc_dir(void) { out_dir(); return g_path.fx; }
static const char* wow_frame(int k) { out_dir(); return g_path.wow[k & 1]; }
static const char* bg3cam_path(void) { out_dir(); return g_path.cam; }
static const char* io_dir(void) { out_dir(); return g_path.io; }
static const char* link_dir(void) { out_dir(); return g_path.link; }
__attribute__((unused)) static const char* tav_dir(void) { out_dir(); return g_path.tav; }
// out_dir() + name, in one of eight buffers per thread (for an open, stat or a short list of names).
static const char* outp(const char* name) {
    static __thread char ring[8][600];
    static __thread unsigned i;
    char* b = ring[i++ & 7];
    snprintf(b, sizeof ring[0], "%s%s", out_dir(), name);
    return b;
}

// A handle's slot in an open-addressed table of `cap` (a power of two) entries.
__attribute__((unused)) static uint32_t hslot(uint64_t h, uint32_t cap) {
    h ^= h >> 33; h *= 0xff51afd7ed558ccdull; h ^= h >> 33;
    return (uint32_t)h & (cap - 1);
}

static void logf_(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void logf_(const char* fmt, ...) {
    FILE* f = fopen(outp("/layer.log"), "a");
    if (!f) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

// A whole record from a seq-framed file: header at 0, seq at `seqAt`, seq2 at `seq2At`.
static int read_framed(const char* path, void* out, size_t bytes, int seqAt, int seq2At) {
    FILE* f = fopen(path, "rb");
    if (!f) return 0;
    int ok = 0;
    for (int tries = 0; tries < 3 && !ok; tries++) {
        if (fseek(f, 0, SEEK_SET) || fread(out, 1, bytes, f) != bytes) break;
        uint32_t a, b, c;
        memcpy(&a, (uint8_t*)out + seqAt, 4);
        memcpy(&b, (uint8_t*)out + seq2At, 4);
        if (a == 0 || a != b) continue;
        if (fseek(f, 0, SEEK_SET) || fread(&c, 1, 4, f) != 4) break;
        uint32_t hdr[2];
        if (fseek(f, 0, SEEK_SET) || fread(hdr, 1, 8, f) != 8) break;
        ok = hdr[1] == a;  // unchanged while we read
    }
    fclose(f);
    return ok;
}

typedef struct {
    int on, ui, light, fx, bg3tav, fxcopy, void_, raw, cpu, fxsync, wowbar, fxdecals, fxsight, ground, fxwhole;
    int camp, camp_hold;           // camp_hold: 1 asked, 2 running (compose_gpu)
    uint32_t camp_hold_seq;        // bg3cam.bin's record when the hold began
    uint64_t camp_hold_ns;
    int fxsolid;   // a spell's unblended pieces in the effects pass captured too (word "fxsolid")
    int fxsolidlog;  // ... and their recipes and textures logged (research, word "fxsolidlog")
    // Research: "fxsolidonly=<hex>[,<hex>]" takes only those recipes as solid, "fxsolidskip=" leaves
    // those out, so one piece of a spell can be looked at on its own without a restart.
    uint64_t solid_only[8], solid_skip[8];
    uint32_t n_solid_only, n_solid_skip;
    int fxhl;      // a figure's hover highlight captured instead of dropped with her (word "fxhl")
    int surf, surfdbg, surfpix;  // BG3's ground surfaces on WoW's ground (wowbg3_surf.inc.c)
    int wdepth, wdfeed, wdlog, wdlock, wdgcam, wdeyelog, wdfog, wdfogdbg, wdfogst, wdlightlog, wdbare, wdbloomlog, wdbloom, wdjit, wdpost, wdpostcas, wdtable, wdpcdbg, noshade, fbstale, wdtime, wdpostdbg, wdexplog, wdexprd, wdlatelog; float wdexp, wdocc, wdevref, wdshade, wdzdbg, wdfloorout, wdbackfill; uint64_t wdskip; int fxbg, fxcal, fxbgmax, fxbgpass;  // BG3 draws its effects over WoW (wowbg3_fxbg.inc.c)
    float wdamb; int wdwfog, wdwlit;
    int fxdrop, fxkeep, fxbgfwd;  // fx-route prototypes: "fxdrop" capture all but a drop list; "fxkeep" the void drops by distance only
    int surfscene;  // ... their look taken from BG3's lit scene, not its pre-lighting layer (word "surfscene")
    int surfpost;   // ... taken AFTER BG3's effects pass instead of before it (word "surfpost", research)
    int fxwib;      // fxwhy groups a draw by its index buffer too, so each mesh is its own group (word "fxwib")
    int fxprops;    // a spell's 3D props kept in the void (word "fxprops"; see void_skip)
    int fxglow;     // a spell's glow on a figure captured, not dropped with her (word "fxglow"; see fxc_figure_extra)
    uint32_t fxpropage;  // ... while their mesh is younger than this many presents ("fxpropage=", 900)
    float sdec, sfwd, sfloor, stol;
    int fxtav;     // Effects kept only near Tav, as before (default: near Tav or BG3's eye)
    int screenvoid;  // BG3's own 3D screens: the character over one dark colour (word "screenvoid")
    int screenlevel; // BG3's own 3D screens: BG3's level drawn behind the character (word "noscreenlevel")
    int slight;    // BG3's surface decals lit by WoW's ground light (word "noslight": unlit, as before)
    int newest, lag, wait_us;  // frame pacing (wowbg3_pace.inc.c): newest WoW frame; fixed lag (-1 auto); wait bound
    float far;  // BG3 surfaces farther than this (metres) never win: Avernus far below the arena
    int wowraw;    // WoW's code-2 bytes used as they are (the old, washed-out look)
    float wgamma;  // benilla's `gamma` CVar ramp applied with the decode (1: none)
    struct timespec seen;
    uint64_t frames, skipped, why[8];
} ComposeCfg;
static ComposeCfg g_cc;

// OUT_DIR/compose present = on. Optional words: "noui" (keep BG3's final picture where WoW shows
// instead of rebuilding it from the UI target), "light" (add BG3's picture over WoW: effects in
// front of a dark void), "far=<metres>" (default 60: BG3 surfaces beyond it never cover WoW),
// "fx" (BG3's effects over WoW, experimental: BG3's level haze comes along; see the effects pass),
// "bg3tav" (BG3 keeps drawing Tav, instead of leaving her to WoW: see the Tav geometry copy),
// "fxcopy" (BG3's effects recorded for replay inside WoW: see wowbg3_fxcap.inc.c),
// "void" (BG3's map off: only characters, effects near Tav and the UI are drawn; see void_pass),
// "raw" (everything above stays on but BG3's own picture is presented: parity captures),
// "cpu" (the CPU compositor instead of the GPU one, for comparisons; wowbg3_compose_gpu.inc.c),
// "fxsync" (the effects readbacks wait at the present, as before; see fxj_main),
// "wowbar" (WoW's frame kept in video memory, written through the BAR; see wr_main).
// "camp" (a trip to BG3's camp, world_bridge.py: BG3's own picture with only WoW's interface over it,
// from frames benilla draws without the world, WBF1 flag 2; see compose_gpu). When the word goes,
// the backdrop stays until a WoW frame drawn for BG3's camera again arrives (camp_hold).
// "fxdecals" (BG3's deferred decal draws recorded too; see fxc_draw).
// "fxsolid" (a spell's unblended pieces in the effects pass captured too; see fxc_solid; "fxsolidlog"
// logs each recipe and texture it takes, research only), with
// "fxsolidonly=<hex>[,<hex>]" and "fxsolidskip=" naming recipes by a shader key for research.
// "fxhl" (a figure's hover highlight captured instead of dropped with her; see fxc_figure_extra. Off
// by default: BG3 draws that highlight on the character's own skinned meshes, which this does not
// cover, and a stand-in's BG3 body is the wrong shape for WoW's model anyway).
// "fxglow" (a spell's glow on a figure captured instead of dropped with her; see glow_draw).
// "fxwhole" (the effects capture as before: BG3's skinned vertex stream and light index
// lists copied whole instead of the parts a draw reads, see spv_meta, and draws benilla cannot
// replay kept, see fxc_unsup_draw).
// "ground" (WoW's ground drawn into BG3's G-buffer every frame, so BG3's sight overlay, surfaces and
// decals have ground to work on; see wowbg3_ground.inc.c).
// "wowraw" (WoW's frame bytes as they are: an earlier version encoded its sRGB target twice,
// the old look), "wowgamma=<g>" (benilla's `gamma` CVar, default 1; see put_pixel_from_wow).
// "surf" (with "ground": BG3's ground surfaces, water, grease, fire..., laid onto WoW's ground in the
// composite with BG3's own look; "surfdbg", "surfpix", "sdec=", "sfwd=", "sfloor=", "stol=", "surfscene", "surfpost", "fxprops", "fxpropage=": see
// wowbg3_surf.inc.c).
// "noscreenlevel" (BG3's own 3D screens keep the world mode's voiding, which is what 0.1.0 did: the
// character stands in an empty void with whatever of the host level the voiding does not reach, his
// waterfall among it. Without the word the voiding is off while such a screen is open, so BG3 draws
// the level's own scenery behind the character as stock BG3 does), "screenvoid" (neither: the
// compositor fills every pixel the character does not cover with one dark colour, see compose_gpu).
// Whether `line` has `w` as a whole word ("fx" is not in "fxcopy").
static int has_word(const char* line, const char* w) {
    size_t n = strlen(w);
    for (const char* p = strstr(line, w); p; p = strstr(p + 1, w)) {
        int start = p == line || p[-1] == ' ' || p[-1] == '\t';
        int end = p[n] == 0 || p[n] == ' ' || p[n] == '\t' || p[n] == '\n' || p[n] == '\r';
        if (start && end) return 1;
    }
    return 0;
}
static void compose_config(void) {
    struct stat st;
    char line[256] = {0};
    // No file: off, and every word off with it (an empty line is read). The words used to stay as they were, and
    // the passes that ask only for their own word (WoW's ground, WoW's depth and picture in BG3's scene) went on
    // drawing WoW's last frame into BG3's picture: seen in a BG3 level entered from world mode (the camp's level).
    const int off = stat(outp("/compose"), &st) != 0;
    if (off) {
        if (!g_cc.on) return;
        logf_("compose off");
        memset(&g_cc.seen, 0, sizeof g_cc.seen);
    } else {
        if (st.st_mtim.tv_sec == g_cc.seen.tv_sec && st.st_mtim.tv_nsec == g_cc.seen.tv_nsec) return;
        g_cc.seen = st.st_mtim;
        FILE* f = fopen(outp("/compose"), "r");
        if (!f) return;
        if (!fgets(line, sizeof line, f)) line[0] = 0;
        fclose(f);
    }
    {
        const int camp = has_word(line, "camp");
        if (g_cc.camp && !camp) g_cc.camp_hold = 1;
        if (camp) g_cc.camp_hold = 0;
        g_cc.camp = camp;
    }
    g_cc.ui = !has_word(line, "noui");
    g_cc.light = has_word(line, "light");
    g_cc.fx = has_word(line, "fx");
    g_cc.bg3tav = has_word(line, "bg3tav");
    g_cc.fxcopy = has_word(line, "fxcopy");
    g_cc.void_ = has_word(line, "void");
    g_cc.raw = has_word(line, "raw");
    g_cc.cpu = has_word(line, "cpu");
    g_cc.fxsync = has_word(line, "fxsync");
    g_cc.fxwhole = has_word(line, "fxwhole");
    g_cc.wowbar = has_word(line, "wowbar");
    g_cc.fxdecals = has_word(line, "fxdecals");
    g_cc.fxsight = has_word(line, "fxsight");
    g_cc.fxsolid = has_word(line, "fxsolid");
    g_cc.fxsolidlog = has_word(line, "fxsolidlog");
    for (int which = 0; which < 2; which++) {
        const char* w = strstr(line, which ? "fxsolidskip=" : "fxsolidonly=");
        uint64_t* out = which ? g_cc.solid_skip : g_cc.solid_only;
        uint32_t* n = which ? &g_cc.n_solid_skip : &g_cc.n_solid_only;
        *n = 0;
        for (const char* q = w ? w + 12 : NULL; q && *n < 8; ) {
            char* end = NULL;
            uint64_t v = strtoull(q, &end, 16);
            if (end == q) break;
            out[(*n)++] = v;
            q = *end == ',' ? end + 1 : NULL;
        }
    }
    g_cc.fxhl = has_word(line, "fxhl");
    g_cc.ground = has_word(line, "ground");
    g_cc.surf = g_cc.ground && has_word(line, "surf");
    g_cc.surfdbg = has_word(line, "surfdbg");
    g_cc.surfpix = has_word(line, "surfpix");
    g_cc.surfscene = has_word(line, "surfscene");
    g_cc.fxbg = has_word(line, "fxbg");
    g_cc.fxcal = has_word(line, "fxcal");
    g_cc.fxbgmax = has_word(line, "fxbgmax");
    g_cc.fxbgpass = has_word(line, "fxbgraw");  // BG3's final picture as it is, not only what its effects changed
    g_cc.fxdrop = has_word(line, "fxdrop");
    g_cc.fxkeep = (has_word(line, "fxkeep") || g_cc.fxdrop || g_cc.fxbg) && !has_word(line, "fxnokeep");
    g_cc.fxbgfwd = has_word(line, "fxbgfwd");
    g_cc.wdepth = has_word(line, "wdepth");
    g_cc.wdfeed = has_word(line, "wdfeed");
    g_cc.wdfog = has_word(line, "wdfog");
    g_cc.wdfogst = has_word(line, "wdfogst");
    g_cc.wdlightlog = has_word(line, "wdlightlog");
    g_cc.wdbloomlog = has_word(line, "wdbloomlog");
    g_cc.wdbloom = has_word(line, "wdbloom");
    g_cc.wdbare = has_word(line, "wdbare");
    g_cc.fbstale = has_word(line, "fbstale");
    g_cc.wdjit = has_word(line, "wdjit");
    g_cc.wdpost = has_word(line, "wdpost");
    g_cc.wdwlit = has_word(line, "wdwlit");  // WoW's point lights on BG3's own pixels
    g_cc.wdwfog = has_word(line, "wdwfog");  // WoW's fog on BG3's own pixels (wowbg3_fxbg.inc.c)
    g_cc.noshade = has_word(line, "noshade");  // WoW's ground shade on BG3's figures off (wowbg3_shade.inc.c)
    g_cc.wdtable = has_word(line, "wdtable");  // research: WoW's pixels only through the feed's table, never their own colour after BG3's display transform
    g_cc.wdpostcas = has_word(line, "wdpostcas");
    g_cc.wdpostdbg = has_word(line, "wdpostdbg");
    g_cc.wdlatelog = has_word(line, "wdlatelog");  // research: BG3's effects passes and the attack preview's figure (wowbg3_fxbg.inc.c)
    g_cc.wdpcdbg = has_word(line, "wdpcdbg");  // wdpostcas shows the mask's classes as colours
    { const char* oc = strstr(line, "wdocc="); g_cc.wdocc = oc ? strtof(oc + 6, NULL) : 1.0f; if (!(g_cc.wdocc >= 0.0f && g_cc.wdocc <= 1.0f)) g_cc.wdocc = 1.0f; }
    { const char* fd = strstr(line, "wdfogdbg="); g_cc.wdfogdbg = fd ? atoi(fd + 9) : 0; }
    g_cc.wdlog = has_word(line, "wdlog");
    g_cc.wdlock = has_word(line, "wdlock");
    g_cc.wdgcam = has_word(line, "wdgcam");
    g_cc.wdeyelog = has_word(line, "wdeyelog");
    g_cc.wdtime = has_word(line, "wdtime");
    g_cc.wdexplog = has_word(line, "wdexplog");  // patch60
    g_cc.wdexprd = has_word(line, "wdexprd");
    { const char* ws = strstr(line, "wdskip="); g_cc.wdskip = ws ? strtoull(ws + 7, NULL, 16) : 0; }
    { const char* we = strstr(line, "wdexp="); g_cc.wdexp = we ? (float)atof(we + 6) : 0.0f; }
    { const char* wv = strstr(line, "wdevref="); g_cc.wdevref = wv ? strtof(wv + 8, NULL) : 0.0f; }  // patch61
    { const char* wv = strstr(line, "wdshade="); g_cc.wdshade = wv ? strtof(wv + 8, NULL) : 0.0f; }  // a test dial
    // Test dials for the look of a figure's side turned from the sun where WoW's outdoor law gives it the ambient alone
    // (off unless given): wdfloorout=K a neutral floor of light on BG3's character pixels under the outdoor law as well
    // (the room law has ROOM_FLOOR); wdbackfill=K a fill from the side away from the sun, K of the sun's diffuse,
    // through the room lobes' shape (wowbg3_fxbg2.frag).
    { const char* wv = strstr(line, "wdfloorout="); g_cc.wdfloorout = wv ? strtof(wv + 11, NULL) : 0.0f; }
    { const char* wv = strstr(line, "wdbackfill="); g_cc.wdbackfill = wv ? strtof(wv + 11, NULL) : 0.0f; }
    { const char* wv = strstr(line, "wdzdbg="); g_cc.wdzdbg = wv ? strtof(wv + 7, NULL) : 0.0f; }  // a test view: BG3's pixels by the eye depth the feed reads for them  // a test dial: the sun's share for a figure in WoW's shade (0: the built-in one)
    { const char* wa = strstr(line, "wdamb="); g_cc.wdamb = wa ? strtof(wa + 6, NULL) : 0.0f; if (!(g_cc.wdamb >= 0.0f && g_cc.wdamb <= 4.0f)) g_cc.wdamb = 0.0f; }  // WoW's ambient on BG3's pixels
    if (g_cc.wdepth) { g_cc.fxbg = 1; g_cc.fxbgpass = 1; g_cc.fxbgfwd = 1; }
    g_cc.surfpost = has_word(line, "surfpost");
    g_cc.fxwib = has_word(line, "fxwib");
    g_cc.fxprops = has_word(line, "fxprops");
    g_cc.fxglow = has_word(line, "fxglow");
    g_cc.fxpropage = 900;
    { const char* w = strstr(line, "fxpropage="); if (w) { unsigned long v = strtoul(w + 10, NULL, 10); if (v) g_cc.fxpropage = (uint32_t)v; } }
    g_cc.slight = !has_word(line, "noslight");
    g_cc.screenlevel = !has_word(line, "noscreenlevel");
    g_cc.screenvoid = has_word(line, "screenvoid");
    g_cc.fxtav = has_word(line, "fxtav");
    const char* sd = strstr(line, "sdec=");
    g_cc.sdec = sd ? strtof(sd + 5, NULL) : 1.0f;
    const char* sf = strstr(line, "sfwd=");
    g_cc.sfwd = sf ? strtof(sf + 5, NULL) : 1.0f;
    const char* sl = strstr(line, "sfloor=");
    g_cc.sfloor = sl ? strtof(sl + 7, NULL) : 0.004f;
    const char* tl = strstr(line, "stol=");
    g_cc.stol = tl ? strtof(tl + 5, NULL) : 0.15f;
    if (!(g_cc.sdec >= 0.0f && g_cc.sdec <= 4.0f)) g_cc.sdec = 1.0f;
    if (!(g_cc.sfwd >= 0.0f && g_cc.sfwd <= 4.0f)) g_cc.sfwd = 1.0f;
    if (!(g_cc.sfloor >= 0.0f && g_cc.sfloor <= 1.0f)) g_cc.sfloor = 0.004f;
    if (!(g_cc.stol > 0.0f && g_cc.stol <= 10.0f)) g_cc.stol = 0.15f;
    g_cc.newest = has_word(line, "newest");
    const char* lg = strstr(line, "lag=");
    g_cc.lag = lg ? atoi(lg + 4) : -1;
    if (g_cc.lag > 3) g_cc.lag = 3;
    const char* wt = strstr(line, "wait=");
    // Default 1 ms (frame rates up to 165: a 6 ms frame cannot wait 3).
    g_cc.wait_us = wt ? (int)(strtof(wt + 5, NULL) * 1000.0f) : 1000;
    if (g_cc.wait_us < 0 || g_cc.wait_us > 20000) g_cc.wait_us = 1000;
    const char* fa = strstr(line, "far=");
    g_cc.far = fa ? strtof(fa + 4, NULL) : 60.0f;
    if (!(g_cc.far > 1.0f)) g_cc.far = 60.0f;
    g_cc.wowraw = has_word(line, "wowraw");
    const char* wg = strstr(line, "wowgamma=");
    g_cc.wgamma = wg ? strtof(wg + 9, NULL) : 1.0f;
    if (!(g_cc.wgamma >= 0.3f && g_cc.wgamma <= 3.0f)) g_cc.wgamma = 1.0f;
    g_cc.on = !off;
    if (off) return;
    logf_("compose: WoW colour %s (gamma %.2f)", g_cc.wowraw ? "raw bytes (wowraw)" : "decoded once (code 2)", g_cc.wgamma);
    logf_("compose on: ui %d light %d fx %d bg3tav %d fxcopy %d (whole %d) void %d raw %d cpu %d fxsync %d wowbar %d fxsight %d ground %d surf %d (dbg %d pix %d"
          " decal %.2f forward %.2f floor %.4f tol %.2f m light %d) far %.0f m; pacing %s lag %d wait %.1f ms; screen backdrop %d",
          g_cc.ui, g_cc.light, g_cc.fx, g_cc.bg3tav, g_cc.fxcopy, g_cc.fxwhole, g_cc.void_, g_cc.raw, g_cc.cpu, g_cc.fxsync, g_cc.wowbar, g_cc.fxsight, g_cc.ground,
          g_cc.surf, g_cc.surfdbg, g_cc.surfpix, g_cc.sdec, g_cc.sfwd, g_cc.sfloor, g_cc.stol, g_cc.slight, g_cc.far,
          g_cc.newest ? "off (newest)" : "on", g_cc.lag, g_cc.wait_us / 1000.0, g_cc.screenlevel ? 2 : g_cc.screenvoid);
}

// ---------------------------------------------------------------- cameras
// BG3's camera of a frame, as its per-view block gives it (ground_view_parse): the camera-relative view-projection,
// the eye and the axes.
typedef struct { float vp[16], eye[4], right[4], up[4], fwd[4]; } GrRec;  // 128 bytes, one instance

// 4x4 inverse of a column-major matrix (double inside). 1: done.
static int sf_inverse(const float m[16], float out[16]) {
    double a[16], inv[16];
    for (int i = 0; i < 16; i++) a[i] = m[i];
    inv[0] = a[5] * a[10] * a[15] - a[5] * a[11] * a[14] - a[9] * a[6] * a[15] + a[9] * a[7] * a[14] + a[13] * a[6] * a[11] - a[13] * a[7] * a[10];
    inv[4] = -a[4] * a[10] * a[15] + a[4] * a[11] * a[14] + a[8] * a[6] * a[15] - a[8] * a[7] * a[14] - a[12] * a[6] * a[11] + a[12] * a[7] * a[10];
    inv[8] = a[4] * a[9] * a[15] - a[4] * a[11] * a[13] - a[8] * a[5] * a[15] + a[8] * a[7] * a[13] + a[12] * a[5] * a[11] - a[12] * a[7] * a[9];
    inv[12] = -a[4] * a[9] * a[14] + a[4] * a[10] * a[13] + a[8] * a[5] * a[14] - a[8] * a[6] * a[13] - a[12] * a[5] * a[10] + a[12] * a[6] * a[9];
    inv[1] = -a[1] * a[10] * a[15] + a[1] * a[11] * a[14] + a[9] * a[2] * a[15] - a[9] * a[3] * a[14] - a[13] * a[2] * a[11] + a[13] * a[3] * a[10];
    inv[5] = a[0] * a[10] * a[15] - a[0] * a[11] * a[14] - a[8] * a[2] * a[15] + a[8] * a[3] * a[14] + a[12] * a[2] * a[11] - a[12] * a[3] * a[10];
    inv[9] = -a[0] * a[9] * a[15] + a[0] * a[11] * a[13] + a[8] * a[1] * a[15] - a[8] * a[3] * a[13] - a[12] * a[1] * a[11] + a[12] * a[3] * a[9];
    inv[13] = a[0] * a[9] * a[14] - a[0] * a[10] * a[13] - a[8] * a[1] * a[14] + a[8] * a[2] * a[13] + a[12] * a[1] * a[10] - a[12] * a[2] * a[9];
    inv[2] = a[1] * a[6] * a[15] - a[1] * a[7] * a[14] - a[5] * a[2] * a[15] + a[5] * a[3] * a[14] + a[13] * a[2] * a[7] - a[13] * a[3] * a[6];
    inv[6] = -a[0] * a[6] * a[15] + a[0] * a[7] * a[14] + a[4] * a[2] * a[15] - a[4] * a[3] * a[14] - a[12] * a[2] * a[7] + a[12] * a[3] * a[6];
    inv[10] = a[0] * a[5] * a[15] - a[0] * a[7] * a[13] - a[4] * a[1] * a[15] + a[4] * a[3] * a[13] + a[12] * a[1] * a[7] - a[12] * a[3] * a[5];
    inv[14] = -a[0] * a[5] * a[14] + a[0] * a[6] * a[13] + a[4] * a[1] * a[14] - a[4] * a[2] * a[13] - a[12] * a[1] * a[6] + a[12] * a[2] * a[5];
    inv[3] = -a[1] * a[6] * a[11] + a[1] * a[7] * a[10] + a[5] * a[2] * a[11] - a[5] * a[3] * a[10] - a[9] * a[2] * a[7] + a[9] * a[3] * a[6];
    inv[7] = a[0] * a[6] * a[11] - a[0] * a[7] * a[10] - a[4] * a[2] * a[11] + a[4] * a[3] * a[10] + a[8] * a[2] * a[7] - a[8] * a[3] * a[6];
    inv[11] = -a[0] * a[5] * a[11] + a[0] * a[7] * a[9] + a[4] * a[1] * a[11] - a[4] * a[3] * a[9] - a[8] * a[1] * a[7] + a[8] * a[3] * a[5];
    inv[15] = a[0] * a[5] * a[10] - a[0] * a[6] * a[9] - a[4] * a[1] * a[10] + a[4] * a[2] * a[9] + a[8] * a[1] * a[6] - a[8] * a[2] * a[5];
    double det = a[0] * inv[0] + a[1] * inv[4] + a[2] * inv[8] + a[3] * inv[12];
    if (!(fabs(det) > 1e-30)) return 0;
    for (int i = 0; i < 16; i++) out[i] = (float)(inv[i] / det);
    return 1;
}

// A WoW frame's camera (the plugin's BGC1 record it was drawn from: eye, forward, up in WoW yards,
// vertical fov, aspect) in BG3's world with world mode's mapping, its eye relative to `eyeN`. WoW's
// right is forward x up in WoW's (right-handed) axes; the mapping (x, y, z) -> (y, z, -x) flips
// handedness, so the axes are mapped, never crossed in BG3's. centre, wow: the plan's mapping (tavplan.txt: BG3's
// point `centre` is WoW's point `wow`). 1: done.
static int wb_cam_in_bg3(const uint8_t rec[96], const float centre[3], const float wow[3], const float eyeN[3], float eye[3], float fwd[3], float right[3],
                         float up[3], float* tanx, float* tany) {
    float e[3], f[3], u[3], fov, asp;
    memcpy(e, rec + 8, 12); memcpy(f, rec + 20, 12); memcpy(u, rec + 32, 12); memcpy(&fov, rec + 44, 4); memcpy(&asp, rec + 48, 4);
    if (!(fov > 0.05f && fov < 3.0f) || !(asp > 0.2f && asp < 8.0f)) return 0;
    double fl = sqrt((double)f[0] * f[0] + (double)f[1] * f[1] + (double)f[2] * f[2]);
    if (!(fl > 1e-6)) return 0;
    double F[3] = {f[0] / fl, f[1] / fl, f[2] / fl};
    double R[3] = {F[1] * u[2] - F[2] * u[1], F[2] * u[0] - F[0] * u[2], F[0] * u[1] - F[1] * u[0]};
    double rl = sqrt(R[0] * R[0] + R[1] * R[1] + R[2] * R[2]);
    if (!(rl > 1e-6)) return 0;
    for (int k = 0; k < 3; k++) R[k] /= rl;
    double U[3] = {R[1] * F[2] - R[2] * F[1], R[2] * F[0] - R[0] * F[2], R[0] * F[1] - R[1] * F[0]};
    const double yd = 0.9144;
    double eb[3] = {centre[0] + (e[1] - wow[1]) * yd, centre[1] + (e[2] - wow[2]) * yd,
                    centre[2] - (e[0] - wow[0]) * yd};
    for (int k = 0; k < 3; k++) eye[k] = (float)(eb[k] - eyeN[k]);
    fwd[0] = (float)F[1]; fwd[1] = (float)F[2]; fwd[2] = (float)-F[0];
    right[0] = (float)R[1]; right[1] = (float)R[2]; right[2] = (float)-R[0];
    up[0] = (float)U[1]; up[1] = (float)U[2]; up[2] = (float)-U[0];
    *tany = tanf(fov * 0.5f);
    *tanx = *tany * asp;
    return 1;
}

// The push constants of wowbg3_wd.frag (244 bytes: 61 floats) for BG3's frame `rec` (target w x h) and a WoW frame
// whose camera, in BG3's world relative to rec's eye, is eye/fwd/right/up with half-angle tangents tx, ty. 0: rec's
// view-projection has no inverse.
static int wd_pack(float pc2[64], const GrRec* rec, const float eye[3], const float fwd[3], const float right[3], const float up[3], float tx, float ty,
                   uint32_t ww, uint32_t wh, uint32_t cbpr, uint32_t dbpr, float wnear, float wzoff, uint32_t w, uint32_t h, float occ) {
    float f[48];
    if (!sf_inverse(rec->vp, f)) return 0;
    memcpy(f + 16, rec->fwd, 12); f[19] = 0; memcpy(f + 20, rec->right, 12); f[23] = 0; memcpy(f + 24, rec->up, 12); f[27] = 0;
    // The mat4's columns are vp's rows of four: the z and w rows across them.
    for (int c = 0; c < 4; c++) { f[28 + c] = rec->vp[c * 4 + 2]; f[32 + c] = rec->vp[c * 4 + 3]; }
    memcpy(pc2, f, 36 * sizeof(float));
    memcpy(pc2 + 36, eye, 12); pc2[39] = tx; memcpy(pc2 + 40, fwd, 12); pc2[43] = ty; memcpy(pc2 + 44, right, 12); pc2[47] = 0; memcpy(pc2 + 48, up, 12); pc2[51] = 0;
    uint32_t* u = (uint32_t*)(pc2 + 52);
    u[0] = ww; u[1] = wh; u[2] = cbpr; u[3] = dbpr;
    pc2[56] = wnear; pc2[57] = (wzoff > -100.0f && wzoff < 100.0f) ? wzoff : 0.0f; pc2[58] = 1.0f / (float)w; pc2[59] = 1.0f / (float)h; pc2[60] = occ;
    return 1;
}

// ---------------------------------------------------------------- WoW's collision ground
// The triangle set the world bridge gives the plugin for BG3's physics (wow-bg3/arena-triangles.bin: nine floats a
// triangle, BG3's world; .kinds: a byte each), as vertices for the ground's draws.
static const char* gr_path(int kinds) {
    static __thread char b[2][1100];
    snprintf(b[kinds], sizeof b[0], "%s/arena-triangles.%s", io_dir(), kinds ? "kinds" : "bin");
    return b[kinds];
}
#define GR_TRIS gr_path(0)
#define GR_KINDS gr_path(1)
// The files' triangles WoW draws (kinds 0 terrain, 2 WMO, 3 M2; left out: 1 synthetic walls, 4 flat floors WoW draws
// nothing at) as three vertices each, a vertex its position and the face's normal (terrain's up): 24 bytes. The files'
// sizes are the caller's (it saw them change). NULL: nothing read or nothing kept; else malloc'ed, *keep * 3 vertices.
static float* gr_tris_read(size_t tris_bytes, size_t kinds_bytes, size_t* nt_out, size_t* keep_out) {
    uint8_t* tri = NULL;
    uint8_t* kind = NULL;
    float* v = NULL;
    const size_t nt = tris_bytes / 36;
    int ok = 0;
    if (nt && nt < 2000000 && kinds_bytes == nt) {
        tri = malloc(nt * 36);
        kind = malloc(nt);
        FILE* f = tri && kind ? fopen(GR_TRIS, "rb") : NULL;
        FILE* g = f ? fopen(GR_KINDS, "rb") : NULL;
        ok = f && g && fread(tri, 36, nt, f) == nt && fread(kind, 1, nt, g) == nt;
        if (f) fclose(f);
        if (g) fclose(g);
    }
    if (ok) {
        size_t keep = 0;
        for (size_t t = 0; t < nt; t++) keep += kind[t] == 0 || kind[t] == 2 || kind[t] == 3;
        v = keep ? malloc(keep * 3 * 24) : NULL;
        size_t o = 0;
        for (size_t t = 0; v && t < nt; t++) {
            if (!(kind[t] == 0 || kind[t] == 2 || kind[t] == 3)) continue;
            float p[9];
            memcpy(p, tri + t * 36, 36);
            float ux = p[3] - p[0], uy = p[4] - p[1], uz = p[5] - p[2], wx = p[6] - p[0], wy = p[7] - p[1], wz = p[8] - p[2];
            float nx = uy * wz - uz * wy, ny = uz * wx - ux * wz, nz = ux * wy - uy * wx;
            float l = sqrtf(nx * nx + ny * ny + nz * nz);
            if (!(l > 1e-12f)) { nx = 0; ny = 1; nz = 0; l = 1; }
            nx /= l; ny /= l; nz /= l;
            if (kind[t] == 0 && ny < 0) { nx = -nx; ny = -ny; nz = -nz; }
            for (int c = 0; c < 3; c++) {
                v[o++] = p[c * 3]; v[o++] = p[c * 3 + 1]; v[o++] = p[c * 3 + 2];
                v[o++] = nx; v[o++] = ny; v[o++] = nz;
            }
        }
        *nt_out = nt;
        *keep_out = keep;
    }
    free(tri);
    free(kind);
    return v;
}

// ---------------------------------------------------------------- what differs by operating system
// A condition variable waited on until a time of the monotonic clock, and a read of this process's own memory that
// fails instead of faulting. Linux has both as calls; macOS has a relative timed wait and the Mach read.
#ifdef __APPLE__
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <time.h>
__attribute__((unused)) static int os_cond_init_mono(pthread_cond_t* cv) { return pthread_cond_init(cv, NULL) == 0; }
__attribute__((unused)) static int os_cond_wait_until(pthread_cond_t* cv, pthread_mutex_t* m, const struct timespec* until) {
    struct timespec now, rel = {0, 0};
    clock_gettime(CLOCK_MONOTONIC, &now);
    if (until->tv_sec > now.tv_sec || (until->tv_sec == now.tv_sec && until->tv_nsec > now.tv_nsec)) {
        rel.tv_sec = until->tv_sec - now.tv_sec; rel.tv_nsec = until->tv_nsec - now.tv_nsec;
        if (rel.tv_nsec < 0) { rel.tv_sec--; rel.tv_nsec += 1000000000; }
    }
    return pthread_cond_timedwait_relative_np(cv, m, &rel);
}
__attribute__((unused)) static int os_read_own(uint64_t addr, void* out, size_t n) {
    mach_vm_size_t got = 0;
    return mach_vm_read_overwrite(mach_task_self(), (mach_vm_address_t)addr, n, (mach_vm_address_t)(uintptr_t)out, &got) == KERN_SUCCESS && got == n;
}
#else
#include <sys/uio.h>
#include <time.h>
__attribute__((unused)) static int os_cond_init_mono(pthread_cond_t* cv) {
    pthread_condattr_t ca;
    return pthread_condattr_init(&ca) == 0 && pthread_condattr_setclock(&ca, CLOCK_MONOTONIC) == 0 && pthread_cond_init(cv, &ca) == 0;
}
__attribute__((unused)) static int os_cond_wait_until(pthread_cond_t* cv, pthread_mutex_t* m, const struct timespec* until) { return pthread_cond_timedwait(cv, m, until); }
__attribute__((unused)) static int os_read_own(uint64_t addr, void* out, size_t n) {
    struct iovec l = {out, n}, r = {(void*)(uintptr_t)addr, n};
    return process_vm_readv(getpid(), &l, 1, &r, 1, 0) == (ssize_t)n;
}
#endif
