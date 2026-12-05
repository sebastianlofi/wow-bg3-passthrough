// wowbg3_keep.inc.c: the two lists the mod writes beside the Tav plan (TavPlan.PublishKeep) and what they say of an
// index buffer. No GPU calls: the Vulkan layer (wowbg3_fxcap.inc.c) and the Metal plugin (wowbg3_render_mtl.m)
// include it and keep their own draw hooks.
//   link/keep.txt   "KEEP 1", then "<hex index buffer handle> <owner x y z>" a line: the characters BG3 goes on
//                   drawing in world mode (the hero and her party). "KEEP 0" or no file: BG3's map stays.
//   link/hide.txt   "HIDE 1", then the same lines: every other character near Tav (a fight's stand-ins, NPCs),
//                   whose BG3 bodies are not drawn because WoW draws them.
// The handle is the graphics API's own name for the buffer as the draw call gets it: a VkBuffer, an id<MTLBuffer>.
// The includer gives WB_KEEP_LOCK() and WB_KEEP_UNLOCK() (held while a list is swapped) and hslot().
#define KEEP_CAP 8192
static uint64_t g_keep[KEEP_CAP];  // index buffers, open addressing, 0 empty
static uint32_t g_keep_n;
static int g_keep_active;  // world mode is running ("KEEP 1"); "KEEP 0" or no file: the map stays
static struct timespec g_keep_seen;

// Where each listed buffer's owner stands ("ib x y z" lines, TavPlan.PublishKeep): BG3 shares a mesh's
// index buffer between every character wearing it -- Gale's human male body and a human guard stand-in's
// are one buffer -- so a buffer on both lists says nothing about whose draw it is, and keep_has alone kept
// the stand-in's bare skin over WoW's NPC. For such a buffer the draw's own place decides: the nearest owner
// of that buffer, kept or hidden (shared_owner).
#define OWN_CAP 8192u
typedef struct { uint64_t ib; float x, z; } Owner;
static Owner g_keep_own[OWN_CAP], g_hide_own[OWN_CAP];
static uint64_t g_shared_kept, g_shared_hidden;  // draws of a mesh on both lists, by whose they were
static uint32_t g_keep_own_n, g_hide_own_n;
static uint32_t owners_read(FILE* f, char* line, size_t cap, uint64_t* next, uint32_t* n, Owner* own) {
    uint32_t m = 0;
    while (fgets(line, (int)cap, f) && *n < KEEP_CAP / 2) {
        char* end = NULL;
        uint64_t ib = strtoull(line, &end, 16);
        if (!ib) continue;
        float x = 0, y = 0, z = 0;
        if (m < OWN_CAP && end && sscanf(end, "%f %f %f", &x, &y, &z) == 3) own[m++] = (Owner){ib, x, z};
        uint32_t i = hslot(ib, KEEP_CAP);
        while (next[i] && next[i] != ib) i = (i + 1) & (KEEP_CAP - 1);
        if (!next[i]) { next[i] = ib; (*n)++; }
    }
    return m;
}
__attribute__((unused)) static float owner_d2(const Owner* own, uint32_t n, uint64_t ib, float x, float z) {
    float best = -1;
    for (uint32_t i = 0; i < n; i++) {
        if (own[i].ib != ib) continue;
        float dx = own[i].x - x, dz = own[i].z - z, d = dx * dx + dz * dz;
        if (best < 0 || d < best) best = d;
    }
    return best;
}

static int keep_has(uint64_t ib) {
    if (!g_keep_n || !ib) return 0;
    for (uint32_t i = hslot(ib, KEEP_CAP), n = 0; n < KEEP_CAP; n++, i = (i + 1) & (KEEP_CAP - 1)) {
        if (g_keep[i] == ib) return 1;
        if (!g_keep[i]) return 0;
    }
    return 0;
}
// keep.txt at `path`, when it changed since the last read. `born`: a file older than this run's start is left
// over from an earlier BG3 run.
static void keep_file_read(const char* path, time_t born) {
    struct stat st;
    if (stat(path, &st) != 0) return;
    if (st.st_mtim.tv_sec == g_keep_seen.tv_sec && st.st_mtim.tv_nsec == g_keep_seen.tv_nsec) return;
    if (st.st_mtim.tv_sec < born) return;
    FILE* f = fopen(path, "r");
    if (!f) return;
    g_keep_seen = st.st_mtim;
    static uint64_t next[KEEP_CAP];
    memset(next, 0, sizeof next);
    uint32_t n = 0;
    char line[96];
    if (!fgets(line, sizeof line, f) || strncmp(line, "KEEP ", 5)) { fclose(f); return; }
    int active = line[5] == '1';
    static Owner own[OWN_CAP];
    uint32_t m = owners_read(f, line, sizeof line, next, &n, own);
    fclose(f);
    WB_KEEP_LOCK();
    memcpy(g_keep, next, sizeof g_keep);
    g_keep_n = n;
    memcpy(g_keep_own, own, m * sizeof *own);
    g_keep_own_n = m;
    if (active != g_keep_active) logf_("void: BG3's map %s (%u character index buffers kept)", active ? "off" : "back", n);
    g_keep_active = active;
    WB_KEEP_UNLOCK();
}

// The other characters near Tav (link/hide.txt, TavPlan.PublishKeep): the stand-ins and NPCs whose
// BG3 bodies the void hides because WoW draws them. Read so "fxprops" never keeps them: a stand-in
// that has just spawned has young mesh slices exactly like a spell's prop (the blob is skinned too),
// and without this its BG3 body would be drawn over WoW's mob for the prop age (30 s). Characters have
// Health and spell props do not, so the mod can tell them apart exactly; the layer cannot.
static uint64_t g_hide[KEEP_CAP];
static uint32_t g_hide_n;
static struct timespec g_hide_seen;
static int hide_has(uint64_t ib) {
    if (!g_hide_n || !ib) return 0;
    for (uint32_t i = hslot(ib, KEEP_CAP), n = 0; n < KEEP_CAP; n++, i = (i + 1) & (KEEP_CAP - 1)) {
        if (g_hide[i] == ib) return 1;
        if (!g_hide[i]) return 0;
    }
    return 0;
}
// hide.txt at `path`, when it changed since the last read; 1 when a list was read.
static int hide_file_read(const char* path, time_t born) {
    struct stat st;
    if (stat(path, &st) != 0) return 0;
    if (st.st_mtim.tv_sec == g_hide_seen.tv_sec && st.st_mtim.tv_nsec == g_hide_seen.tv_nsec) return 0;
    if (st.st_mtim.tv_sec < born) return 0;  // left over from an earlier BG3 run
    FILE* f = fopen(path, "r");
    if (!f) return 0;
    g_hide_seen = st.st_mtim;
    static uint64_t next[KEEP_CAP];
    memset(next, 0, sizeof next);
    uint32_t n = 0;
    char line[96];
    if (!fgets(line, sizeof line, f) || strncmp(line, "HIDE ", 5)) { fclose(f); return 0; }
    static Owner own[OWN_CAP];
    uint32_t m = owners_read(f, line, sizeof line, next, &n, own);
    fclose(f);
    WB_KEEP_LOCK();
    memcpy(g_hide, next, sizeof g_hide);
    g_hide_n = n;
    memcpy(g_hide_own, own, m * sizeof *own);
    g_hide_own_n = m;
    WB_KEEP_UNLOCK();
    return 1;
}
