// ---------------------------------------------------------------- compositor on the GPU
// The CPU compositor (compose_frame) read BG3's final picture, scene depth and HUD back to host
// memory and waited for them at every present, merged per pixel on the CPU and uploaded the
// result: BG3's render thread waited for its own GPU work every frame (14 ms a frame at 720p with
// another game loading the GPU) and the merge costs about 14 ms of CPU a frame at
// 3440x1440 (synthetic benchmark). Here the same per-pixel rule runs in a compute shader
// (wowbg3_compose.comp, SPIR-V in wowbg3_compose_spv.h) inside one command buffer submitted
// before the present, without any CPU wait:
//   copy swapchain image, scene depth and HUD to device-local buffers, dispatch, copy back.
// WoW's frame (WBF1 slot files) is read by a reader thread straight into host-visible buffers
// (WR_N of them, each free, being filled, ready or read by the GPU), so the present only picks
// the newest whole one. WoW's frame may differ in size from BG3's swapchain (KWin clamping
// benilla's window): it is sampled scaled instead of skipped.
// The CPU path stays for the compose words "fx" (legacy pixel effects) and "cpu" (comparison),
// and for frames whose HUD is still guessed (no final pass seen yet).
// The shader also lays BG3's ground surfaces onto WoW's ground (bindings 5..9,
// wowbg3_surf.inc.c; compose word "surf"); the CPU path does not.
// Included by wowbg3_capture.c (shares its tables and helpers).
#include <fcntl.h>
#include "wowbg3_compose_spv.h"

static void fxj_retire_buffer(uint64_t buffer);  // wowbg3_fxcap.inc.c: effects readbacks still reading a buffer

static uint64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

// ---- frame-time accounting (perf_present logs it every PERF_EVERY presents)
#define PERF_EVERY 300
static struct {
    uint64_t n, hook, hook_max, glock, tav, fxc, compose, compose_max;  // present thread, under g_lock
    uint64_t next, next_max, submit, tlock;  // atomics: the driver's present, BG3's recording and submitting threads
} g_perf;
static void perf_add(uint64_t* at, uint64_t v) { __atomic_fetch_add(at, v, __ATOMIC_RELAXED); }
// g_trace_lock, counting the time BG3's threads wait for it (the layer's present path holds it).
static void trace_lock_timed(void) {
    if (pthread_mutex_trylock(&g_trace_lock) == 0) return;
    uint64_t t = now_ns();
    pthread_mutex_lock(&g_trace_lock);
    perf_add(&g_perf.tlock, now_ns() - t);
}

// ---- WoW's frame reader (a thread of its own; the present never touches the files' pixels)
// With frame pacing (wowbg3_pace.inc.c) every WoW frame is read, oldest unread
// first, and several stay ready: compose picks the one drawn for the camera of the BG3 frame being
// presented, which is not always the newest. WBF1 bytes 36..56 (benilla 0013): the frame packet
// (BG3 present, tavpose.bin's frame) and the camera record seq it was drawn from, flags, and
// benilla's publish time (CLOCK_MONOTONIC s). An older benilla leaves them 0: newest wins then.
#define WR_N 6
typedef struct {
    WBuf b;
    int bar;                   // b was made for the "wowbar" word (video memory through the BAR)
    int state;                 // 0 free, 1 being filled, 2 ready, 3 read by the GPU
    uint64_t use_serial;       // the compose submission that read it last
    uint32_t seq, ww, wh, code, cbpr, dbpr;
    float wnear, wzoff;
    uint32_t packet, cam, wflags;  // WBF1 36, 40, 44 (0: not given)
    double wtime;              // WBF1 48: benilla's publish time (CLOCK_MONOTONIC s), 0 not given
    uint32_t glight;           // WBF1 60 (benilla 0052): WoW's light on level sunlit ground, RGB gamma bytes, byte 3 = 1
    uint64_t ready_ns;         // when this reader finished it (CLOCK_MONOTONIC ns)
    uint32_t gen;              // benilla run (g_wr.gen when read): seqs compare within one run only
    int shared;                // b is a wrap of memory benilla shares (wr_shared's cache owns it): never freed here
} WowSlot;
static struct {
    pthread_mutex_t m;
    pthread_cond_t cv;         // signalled when a frame is ready (CLOCK_MONOTONIC timed waits)
    int cv_ok;
    pthread_t th;
    int started;
    volatile int stop;
    int d;  // a device is up: the reader may work
    WowSlot s[WR_N];
    int latest;                // newest ready slot (by seq), -1 none
    int cur;                   // the slot composited last (state 3), -1 none
    uint32_t last_seq, prev_seq;  // the last two frames read
    uint32_t gen;              // bumped when benilla restarts (its seq goes back)
    uint64_t frames, torn, full, ns, fails;  // since the last compose log
    uint64_t left;  // leftover frame files skipped (wr_header; the reader's own, racy count)
} g_wr = {.m = PTHREAD_MUTEX_INITIALIZER, .latest = -1, .cur = -1};

// The plugin's camera records seen (bg3cam.bin, one per BG3 tick), sampled by the reader thread
// every millisecond and at each present: the pacing code matches the presented frame's eye
// against them (wowbg3_pace.inc.c).
#define PC_N 256
typedef struct { uint32_t seq; float eye[3]; double t; uint64_t seen_ns; uint8_t rec[96]; } PaceCam;
static struct {
    pthread_mutex_t m;
    PaceCam r[PC_N];
    uint32_t n, head;          // head: next write index
    uint32_t last;
    uint64_t ticks;            // records seen, for the log
} g_pc = {.m = PTHREAD_MUTEX_INITIALIZER};
static void pace_cam_note(const uint8_t cam[96], uint64_t now) {
    uint32_t seq;
    memcpy(&seq, cam + 4, 4);
    pthread_mutex_lock(&g_pc.m);
    if (seq && seq != g_pc.last) {
        PaceCam* c = &g_pc.r[g_pc.head];
        c->seq = seq;
        memcpy(c->eye, cam + 8, 12);
        memcpy(&c->t, cam + 56, 8);
        memcpy(c->rec, cam, 96);
        c->seen_ns = now;
        g_pc.head = (g_pc.head + 1) % PC_N;
        if (g_pc.n < PC_N) g_pc.n++;
        g_pc.last = seq;
        g_pc.ticks++;
    }
    pthread_mutex_unlock(&g_pc.m);
}

static int wr_pread(int fd, void* out, size_t n, off_t at) {
    uint8_t* p = out;
    while (n) {
        ssize_t r = pread(fd, p, n, at);
        if (r <= 0) { if (r < 0 && errno == EINTR) continue; return 0; }
        p += r; n -= (size_t)r; at += r;
    }
    return 1;
}
// A whole header (WBF1, seq == seq2 != 0) of slot file `k`: its seq, else 0 (fd stays open).
// A frame file benilla has not rewritten for WR_LEFT_NS is a leftover, not a live frame: after a death
// and a load the WoW side restarts and counts its frames from 1 again, while its two files still held
// the last frames of the run before; with the read seqs forgotten at the load (wr_forget) they counted as
// unread and newer, and the picture stayed on one of them (a playtest: 24 to 42 s old and growing,
// seq step 0). The age is benilla's publish time (WBF1 48, CLOCK_MONOTONIC s), else the file's mtime.
#define WR_LEFT_NS 1000000000ull
#ifdef _WIN32
static int wsm_header(int k, uint8_t hdr[64]);
#endif
static uint32_t wr_header(int k, int* fd, uint8_t hdr[64]) {
#ifdef _WIN32
    *fd = -1;  // no file: the slot is shared memory (wsm_header below)
    if (!wsm_header(k, hdr)) return 0;
#else
    *fd = open(wow_frame(k), O_RDONLY | O_CLOEXEC);
    if (*fd < 0) return 0;
    if (!wr_pread(*fd, hdr, 64, 0)) return 0;
#endif
    uint32_t a, b;
    if (memcmp(hdr, "WBF1", 4)) return 0;
    memcpy(&a, hdr + 4, 4);
    memcpy(&b, hdr + 56, 4);
    if (!a || a != b) return 0;
    double wtime;
    memcpy(&wtime, hdr + 48, 8);
    if (wtime > 0) {
        double age = (double)now_ns() / 1e9 - wtime;
        if (age > (double)WR_LEFT_NS / 1e9) { g_wr.left++; return 0; }
    } else if (*fd >= 0) {
        struct stat st;
        struct timespec t;
        if (fstat(*fd, &st) == 0 && clock_gettime(CLOCK_REALTIME, &t) == 0) {
            int64_t age = ((int64_t)t.tv_sec - st.st_mtim.tv_sec) * 1000000000ll + (t.tv_nsec - st.st_mtim.tv_nsec);
            if (age > (int64_t)WR_LEFT_NS) { g_wr.left++; return 0; }
        }
    }
    return a;
}
// A slot to fill (g_wr.m held): a free one, else the oldest ready one that compose is not using.
static int wr_take_slot(void) {
    int slot = -1;
    for (int j = 0; j < WR_N && slot < 0; j++) if (g_wr.s[j].state == 0) slot = j;
    if (slot < 0) {
        for (int j = 0; j < WR_N; j++)
            if (g_wr.s[j].state == 2 && (slot < 0 || g_wr.s[j].gen != g_wr.gen ||
                                         (g_wr.s[slot].gen == g_wr.gen && (int32_t)(g_wr.s[j].seq - g_wr.s[slot].seq) < 0))) slot = j;
        if (slot >= 0) { g_wr.full++; if (g_wr.latest == slot) g_wr.latest = -1; }
    }
    if (slot >= 0) g_wr.s[slot].state = 1;
    return slot;
}
// WoW's light for BG3's gameplay light: <link>/wowlight.txt holds
// "<luma> <r> <g> <b> <n>", WoW's light on level sunlit ground from the frame header (bytes 60..64, gamma
// 0..255, benilla 0052) and a count. Rewritten when the luma moves by 4 or 2 s passed. The mod's
// WorldLight.lua turns it into BG3 light round the party: day lit, night dim, as on a normal level.
static void wowlight_note(uint32_t gl) {
    static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    static uint64_t last_ns, n;
    static int last_l = -100, logged_l = -100;
    const uint8_t* b = (const uint8_t*)&gl;
    if (b[3] != 1 || pthread_mutex_trylock(&m) != 0) return;
    int l = (299 * b[0] + 587 * b[1] + 114 * b[2] + 500) / 1000;
    uint64_t now = now_ns();
    if (abs(l - last_l) >= 4 || now - last_ns >= 2000000000ull) {
        last_l = l; last_ns = now; n++;
        char path[1100], tmp[1120];
        snprintf(path, sizeof path, "%s/wowlight.txt", link_dir());
        snprintf(tmp, sizeof tmp, "%s.tmp", path);
        FILE* f = fopen(tmp, "w");
        if (f) {
            fprintf(f, "%d %u %u %u %llu\n", l, b[0], b[1], b[2], (unsigned long long)n);
            if (fclose(f) == 0) rename(tmp, path);
        }
        if (abs(l - logged_l) >= 16) { logged_l = l; logf_("wowlight: WoW's ground light %u %u %u (luma %d) to %s", b[0], b[1], b[2], l, path); }
    }
    pthread_mutex_unlock(&m);
}
// Patch 41: WR_PAR threads read a frame's payload together (the reader thread takes the first part).
#define WR_PAR 4
// The source is a file (fd, at) or, where src is set, memory (Windows' shared memory, wsm_read).
static struct { pthread_mutex_t m; pthread_cond_t go, done; int started, fd, left, ok; uint64_t gen; uint8_t* dst; const uint8_t* src; size_t n; off_t at; } g_wrp =
    {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, PTHREAD_COND_INITIALIZER, 0, -1, 0, 1, 0, NULL, NULL, 0, 0};
static void wrp_part(int i, int fd, const uint8_t* src, uint8_t* dst, size_t n, off_t at, int* ok) {
    size_t a = n / WR_PAR * (size_t)i, b = i == WR_PAR - 1 ? n : n / WR_PAR * (size_t)(i + 1);
    a &= ~(size_t)4095; if (i != WR_PAR - 1) b &= ~(size_t)4095;
    if (b <= a) return;
    if (src) memcpy(dst + a, src + at + a, b - a);
    else if (!wr_pread(fd, dst + a, b - a, at + (off_t)a)) *ok = 0;
}
static void* wrp_main(void* arg) {
    const int i = (int)(intptr_t)arg;
    uint64_t seen = 0;
    pthread_mutex_lock(&g_wrp.m);
    for (;;) {
        while (g_wrp.gen == seen) pthread_cond_wait(&g_wrp.go, &g_wrp.m);
        seen = g_wrp.gen;
        int fd = g_wrp.fd; const uint8_t* src = g_wrp.src; uint8_t* dst = g_wrp.dst; size_t n = g_wrp.n; off_t at = g_wrp.at;
        pthread_mutex_unlock(&g_wrp.m);
        int ok = 1;
        wrp_part(i, fd, src, dst, n, at, &ok);
        pthread_mutex_lock(&g_wrp.m);
        if (!ok) g_wrp.ok = 0;
        if (--g_wrp.left == 0) pthread_cond_signal(&g_wrp.done);
    }
    return NULL;
}
// The payload read in WR_PAR parts at once (from the file fd at `at`, or from memory at src + at); one thread's read
// when the helpers are not running.
static int wr_par(int fd, const uint8_t* src, void* out, size_t n, off_t at) {
    if (!g_wrp.started) {
        g_wrp.started = -1;
        int made = 0;
        for (int i = 1; i < WR_PAR; i++) { pthread_t t; if (pthread_create(&t, NULL, wrp_main, (void*)(intptr_t)i) == 0) { pthread_detach(t); made++; } }
        if (made == WR_PAR - 1) g_wrp.started = 1;
        logf_("reader: %s", g_wrp.started == 1 ? "frames read on 4 threads (patch 41)" : "helper threads failed; frames read on one thread");
    }
    if (g_wrp.started != 1) {
        if (src) { memcpy(out, src + at, n); return 1; }
        return wr_pread(fd, out, n, at);
    }
    pthread_mutex_lock(&g_wrp.m);
    g_wrp.fd = fd; g_wrp.src = src; g_wrp.dst = out; g_wrp.n = n; g_wrp.at = at; g_wrp.ok = 1; g_wrp.left = WR_PAR - 1; g_wrp.gen++;
    pthread_cond_broadcast(&g_wrp.go);
    pthread_mutex_unlock(&g_wrp.m);
    int ok = 1;
    wrp_part(0, fd, src, out, n, at, &ok);
    pthread_mutex_lock(&g_wrp.m);
    while (g_wrp.left > 0) pthread_cond_wait(&g_wrp.done, &g_wrp.m);
    ok = ok && g_wrp.ok;
    pthread_mutex_unlock(&g_wrp.m);
    return ok;
}
static int wr_pread_par(int fd, void* out, size_t n, off_t at) { return wr_par(fd, NULL, out, n, at); }
#define WR_SHARED 4u  // WBF1 flags bit 2: the rows are in shared memory the trailer at 64 names (macOS, Windows)
#ifdef _WIN32
// Windows has no tmpfs: benilla (patch 0149) keeps each slot in named shared memory over the paging file, never in a
// file on disk. <name>.a and <name>.b hold a slot's header and, after it, the trailer macOS's slots carry too (flags
// bit 2): the id of the memory with the slot's rows (<name>.<id>), the depth rows' offset (the colour rows' bytes) and
// that memory's size. Each slot owns its rows and benilla rewrites them in place under the seq framing a file had
// (seq2 = 0 first, seq2 last), so a copy out and a look at the header after it is as safe as a file's read. <name> is
// WOWBG3_FRAMES_SHM (the launcher's), else made from the run id as the launcher makes it (wowbg3_shm.h). The views stay
// for the run (a reader's view keeps a slot's memory across a restart of benilla); a rows' memory benilla let go is
// unmapped when a ninth shows up. Both readers (wr_main, compose_frame's CPU path) come through here, one at a time.
#define WSM_ROWS 8
static struct {
    pthread_mutex_t m;
    int named;                 // 1 known, -1 none (logged once)
    char name[96];
    uint64_t retry_ns[2];      // a slot's header memory not there yet: tried again after this
    const uint8_t* head[2];
    struct { uint32_t id; uint64_t bytes, used; const uint8_t* p; } rows[WSM_ROWS];
    uint64_t n;
} g_wsm = {.m = PTHREAD_MUTEX_INITIALIZER};
// A read-only view of all of the shared memory `name`, at least `need` bytes; NULL when it is not there or shorter.
static const uint8_t* wsm_open(const char* name, uint64_t need) {
    wchar_t w[128];
    if (!MultiByteToWideChar(CP_UTF8, 0, name, -1, w, 128)) return NULL;
    HANDLE h = OpenFileMappingW(FILE_MAP_READ, FALSE, w);
    if (!h) return NULL;
    const uint8_t* p = MapViewOfFile(h, FILE_MAP_READ, 0, 0, 0);
    CloseHandle(h);  // the view keeps the memory
    if (!p) return NULL;
    MEMORY_BASIC_INFORMATION mi;
    if (!VirtualQuery(p, &mi, sizeof mi) || mi.RegionSize < need) { UnmapViewOfFile(p); return NULL; }
    return p;
}
static int wsm_named(void) {
    if (g_wsm.named) return g_wsm.named > 0;
    const char* e = getenv("WOWBG3_FRAMES_SHM");
    if (e && *e) snprintf(g_wsm.name, sizeof g_wsm.name, "%s", e);
    else if (!wowbg3_frames_shm(g_wsm.name, sizeof g_wsm.name, getenv("WOW_BG3_RUN_ID"))) {
        g_wsm.named = -1;
        logf_("reader: no WOWBG3_FRAMES_SHM and no run id: WoW's frames cannot be found");
        return 0;
    }
    g_wsm.named = 1;
    logf_("reader: WoW's frames in shared memory %s.a and .b (over the paging file: no file, no disk)", g_wsm.name);
    return 1;
}
// Slot k's header memory (g_wsm.m held); NULL until benilla has made it.
static const uint8_t* wsm_head(int k) {
    if (g_wsm.head[k] || !wsm_named()) return g_wsm.head[k];
    uint64_t t = now_ns();
    if (t < g_wsm.retry_ns[k]) return NULL;
    char n[128];
    snprintf(n, sizeof n, "%s.%c", g_wsm.name, "ab"[k]);
    g_wsm.head[k] = wsm_open(n, 64 + 16);
    if (!g_wsm.head[k]) g_wsm.retry_ns[k] = t + 100000000ull;
    return g_wsm.head[k];
}
// The rows' memory `id` of at least `bytes` (g_wsm.m held), kept by id; NULL when it cannot be had.
static const uint8_t* wsm_rows(uint32_t id, uint64_t bytes) {
    int at = -1, old = 0;
    for (int i = 0; i < WSM_ROWS; i++) {
        if (g_wsm.rows[i].p && g_wsm.rows[i].id == id && g_wsm.rows[i].bytes >= bytes) at = i;
        if (g_wsm.rows[i].used < g_wsm.rows[old].used) old = i;
    }
    if (at < 0) {
        char n[128];
        snprintf(n, sizeof n, "%s.%u", g_wsm.name, id);
        const uint8_t* p = wsm_open(n, bytes);
        if (!p) return NULL;
        at = old;
        if (g_wsm.rows[at].p) UnmapViewOfFile(g_wsm.rows[at].p);
        g_wsm.rows[at].id = id; g_wsm.rows[at].bytes = bytes; g_wsm.rows[at].p = p;
        logf_("reader: slot rows in shared memory %s (%llu bytes)", n, (unsigned long long)bytes);
    }
    g_wsm.rows[at].used = ++g_wsm.n;
    return g_wsm.rows[at].p;
}
// Slot k's header as one whole frame's (seq2 before and after the copy, and seq, all the same), else 0.
static int wsm_header(int k, uint8_t hdr[64]) {
    pthread_mutex_lock(&g_wsm.m);
    const uint8_t* h = wsm_head(k);
    uint32_t s2 = 0, again = 0, s = 0;
    if (h) {
        s2 = __atomic_load_n((const uint32_t*)(h + 56), __ATOMIC_ACQUIRE);
        memcpy(hdr, h, 64);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        again = __atomic_load_n((const uint32_t*)(h + 56), __ATOMIC_ACQUIRE);
    }
    pthread_mutex_unlock(&g_wsm.m);
    memcpy(&s, hdr + 4, 4);
    if (!h || !s2 || s2 != again || s != s2) return 0;
    memcpy(hdr + 56, &s2, 4);
    return 1;
}
// Slot k's rows of the frame whose header is `hdr` (wsm_header): `n` bytes from the start into out, its depth rows at
// `doff`. 1 when copied; *torn when benilla began rewriting the slot meanwhile.
static int wsm_read(int k, const uint8_t hdr[64], void* out, size_t n, size_t doff, int* torn) {
    uint32_t flags, seq, id, toff;
    uint64_t bytes;
    uint8_t t[16];
    memcpy(&flags, hdr + 44, 4);
    memcpy(&seq, hdr + 4, 4);
    *torn = 0;
    if (!(flags & WR_SHARED)) return 0;
    pthread_mutex_lock(&g_wsm.m);
    const uint8_t* h = g_wsm.head[k];
    int ok = 0;
    if (h) {
        memcpy(t, h + 64, 16);
        memcpy(&id, t, 4); memcpy(&toff, t + 4, 4); memcpy(&bytes, t + 8, 8);
        const uint8_t* r = id && toff == doff && bytes >= n ? wsm_rows(id, bytes) : NULL;
        ok = r && wr_par(-1, r, out, n, 0);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        uint32_t s2 = __atomic_load_n((const uint32_t*)(h + 56), __ATOMIC_ACQUIRE), s;
        memcpy(&s, h + 4, 4);
        *torn = s2 != seq || s != seq;
        if (*torn) ok = 1;
    }
    pthread_mutex_unlock(&g_wsm.m);
    return ok;
}
#endif
// For compose_frame (the CPU path): slot k's header when it is a whole frame's.
static int wow_slot_header(int k, uint8_t hdr[64]) {
#ifdef _WIN32
    return wsm_header(k, hdr);
#else
    return read_framed(wow_frame(k), hdr, 64, 4, 56);
#endif
}
// ... and the whole slot as a file holds it (header, colour rows, depth rows; `bytes` in all), unchanged while read.
static int wow_slot_read(int k, uint8_t* out, size_t bytes) {
#ifdef _WIN32
    uint32_t cbpr, wh;
    int torn = 0;
    if (bytes < 64 || !wsm_header(k, out)) return 0;
    memcpy(&cbpr, out + 20, 4); memcpy(&wh, out + 12, 4);
    return wsm_read(k, out, out + 64, bytes - 64, (size_t)cbpr * wh, &torn) && !torn;
#else
    return read_framed(wow_frame(k), out, bytes, 4, 56);
#endif
}
#ifdef __APPLE__
// macOS has no /dev/shm: benilla (patch 0139) leaves a frame's rows in a global IOSurface used as plain shared memory
// and writes only the header to the slot file, with flags bit 2 and, after the header, the surface's id (u32), the
// depth rows' offset (u32, the colour rows' byte count) and the memory's size (u64). The reader wraps the same pages
// as a buffer of BG3's device (buf_wrap): no read, no copy. benilla keeps a published surface untouched until three
// later frames are out. A wrap is kept by surface id; the oldest goes when a ninth shows up.
#include <IOSurface/IOSurfaceRef.h>
#define WRS_N 8
static struct { uint32_t id; IOSurfaceRef s; wb_buf b; uint64_t bytes, used; } g_wrs[WRS_N];
static uint64_t g_wrs_n;
// The wrap of the memory a slot file's trailer names, big enough for `payload`; 0 when it cannot be had.
static wb_buf wr_shared(int fd, size_t payload, size_t depth_at) {
    uint8_t t[16];
    uint32_t id, doff; uint64_t bytes;
    if (!wr_pread(fd, t, 16, 64)) return 0;
    memcpy(&id, t, 4); memcpy(&doff, t + 4, 4); memcpy(&bytes, t + 8, 8);
    if (!id || doff != depth_at || bytes < payload) return 0;
    int at = -1, old = 0;
    for (int i = 0; i < WRS_N; i++) {
        if (g_wrs[i].b && g_wrs[i].id == id && g_wrs[i].bytes == bytes) at = i;
        if (g_wrs[i].used < g_wrs[old].used) old = i;
    }
    if (at < 0) {
        IOSurfaceRef sf = IOSurfaceLookup(id);
        if (!sf) return 0;
        void* base = IOSurfaceGetBaseAddress(sf);
        wb_buf b = base && IOSurfaceGetAllocSize(sf) >= bytes ? GPU->buf_wrap(base, bytes, WB_BUF_STORAGE | WB_BUF_HOST) : 0;
        if (!b) { CFRelease(sf); return 0; }
        at = old;
        if (g_wrs[at].b) {
            // No slot may keep the wrap that goes (a slot being composited keeps its own until the next frame).
            pthread_mutex_lock(&g_wr.m);
            int busy = 0;
            for (int j = 0; j < WR_N; j++) {
                if (g_wr.s[j].b.b != g_wrs[at].b) continue;
                if (g_wr.s[j].state == 3 || g_wr.s[j].state == 1) busy = 1;
                else { g_wr.s[j].b = (WBuf){0}; g_wr.s[j].shared = 0; g_wr.s[j].state = 0; if (g_wr.latest == j) g_wr.latest = -1; }
            }
            pthread_mutex_unlock(&g_wr.m);
            if (busy) { GPU->buf_free(b); CFRelease(sf); return 0; }
            GPU->buf_free(g_wrs[at].b); CFRelease(g_wrs[at].s);
        }
        g_wrs[at].id = id; g_wrs[at].s = sf; g_wrs[at].b = b; g_wrs[at].bytes = bytes;
        logf_("reader: WoW's frames come in shared memory (surface %u, %llu bytes): no file read", id, (unsigned long long)bytes);
    }
    g_wrs[at].used = ++g_wrs_n;
    return g_wrs[at].b;
}
#endif
// A slot's buffer: the shaders read it, and the frame lock (wd_lock_submit) and the surfaces (surf_compose_copy) copy
// from it on the GPU, so it is a copy source too. Without that usage the copies were outside Vulkan's rules
// (vkCmdCopyBuffer needs TRANSFER_SRC on its source); RADV did them anyway, another driver need not.
#define WR_BUF_USE(bar) (WB_BUF_STORAGE | WB_BUF_COPY_SRC | ((bar) ? WB_BUF_HOST_BAR : WB_BUF_HOST))
// Patch 42: set while BG3 waits for a WoW frame in lockstep (wowbg3_wd.inc.c): look for it every 100 us.
static volatile int g_wr_hurry;
static void* wr_main(void* arg) {
    (void)arg;
    uint64_t dry_since = 0;  // the reader has found no whole frame since then (0: it has one); logged once after 5 s
    int dry_said = 0;
    while (!g_wr.stop) {
        if (!g_cc.on || !g_wr.d) { usleep(20000); continue; }
        {
            uint8_t cam[96];
            if (read_framed(bg3cam_path(), cam, sizeof cam, 4, 64)) pace_cam_note(cam, now_ns());
        }
        uint8_t h[2][64];
        int fd[2];
        uint32_t s[2] = {wr_header(0, &fd[0], h[0]), wr_header(1, &fd[1], h[1])};
        // The older unread whole slot first, so no frame is skipped while the reader keeps up (a
        // restarted benilla counts from 1 again: anything but the last two frames read is unread).
        int k = -1;
        for (int j = 0; j < 2; j++)
            if (s[j] && s[j] != g_wr.last_seq && s[j] != g_wr.prev_seq && (k < 0 || (int32_t)(s[j] - s[k]) < 0)) k = j;
        uint32_t ww = 0, wh = 0, code = 0, cbpr = 0, dbpr = 0, packet = 0, cam = 0, wflags = 0;
        float wnear = 0, wzoff = 0;
        double wtime = 0;
        uint32_t glight = 0;
        if (k >= 0) {
            memcpy(&glight, h[k] + 60, 4);
            wowlight_note(glight);
            memcpy(&ww, h[k] + 8, 4); memcpy(&wh, h[k] + 12, 4); memcpy(&code, h[k] + 16, 4);
            memcpy(&cbpr, h[k] + 20, 4); memcpy(&dbpr, h[k] + 24, 4); memcpy(&wnear, h[k] + 28, 4); memcpy(&wzoff, h[k] + 32, 4);
            memcpy(&packet, h[k] + 36, 4); memcpy(&cam, h[k] + 40, 4); memcpy(&wflags, h[k] + 44, 4); memcpy(&wtime, h[k] + 48, 8);
            uint32_t bpt = code == 5 ? 8 : 4;
            if (!ww || !wh || ww > 8192 || wh > 8192 || !code || code > 5 || cbpr < ww * bpt || dbpr < ww * 4 || (cbpr & 3) || (dbpr & 3)) k = -1;
        }
        int seen = 0;  // a whole frame is there, read already (the reader is ahead, not dry)
        for (int j = 0; j < 2; j++) seen |= s[j] && (s[j] == g_wr.last_seq || s[j] == g_wr.prev_seq);
        if (k >= 0 || seen) { dry_since = 0; dry_said = 0; }
        else if (!dry_since) dry_since = now_ns();
        else if (!dry_said && now_ns() - dry_since > 5000000000ull) {
            dry_said = 1;
#ifdef _WIN32
            logf_("reader: no whole WoW frame for 5 s in shared memory %s.a/.b (%s; %llu leftover looks: benilla's last "
                  "frames older than a second)", g_wsm.name, g_wsm.head[0] || g_wsm.head[1] ? "found" : "not made by benilla yet",
                  (unsigned long long)g_wr.left);
#else
            logf_("reader: no whole WoW frame for 5 s in %s and %s (%llu leftover looks: frames older than a second)",
                  wow_frame(0), wow_frame(1), (unsigned long long)g_wr.left);
#endif
        }
        int slot = -1;
        if (k >= 0) {
            pthread_mutex_lock(&g_wr.m);
            slot = wr_take_slot();
            pthread_mutex_unlock(&g_wr.m);
        }
        if (slot < 0) {
            for (int j = 0; j < 2; j++) if (fd[j] >= 0) close(fd[j]);
            usleep(k >= 0 ? 1000 : (g_wr_hurry ? 100 : 500));
            continue;
        }
        WowSlot* w = &g_wr.s[slot];
        size_t payload = (size_t)cbpr * wh + (size_t)dbpr * wh;
        // Compose word "wowbar": WoW's frame in video memory, written by this thread through the
        // BAR (the GPU then reads it at video memory speed instead of over PCIe in the shader).
        int bar = g_cc.wowbar;
        if (w->shared) { w->b = (WBuf){0}; w->shared = 0; }  // a wrap is the cache's, not this slot's to free or refill
        if (w->b.b && w->bar != bar) wbuf_free(&w->b);
        w->bar = bar;
        uint64_t t0 = now_ns();
        int ok;
#ifdef __APPLE__
        if (wflags & WR_SHARED) {
            wbuf_free(&w->b);
            w->b.b = wr_shared(fd[k], payload, (size_t)cbpr * wh);
            w->b.size = w->b.b ? payload : 0;
            w->shared = w->b.b != 0;
            ok = w->shared;
        } else
#endif
#ifdef _WIN32
        int torn = 0;
        ok = wbuf_grow(&w->b, payload, WR_BUF_USE(bar)) &&
             wsm_read(k, h[k], wbuf_map(&w->b), payload, (size_t)cbpr * wh, &torn);
#else
        ok = wbuf_grow(&w->b, payload, WR_BUF_USE(bar)) &&
             wr_pread_par(fd[k], wbuf_map(&w->b), payload, 64);
        uint8_t after[64];
        // Torn when benilla started rewriting this slot meanwhile (it writes seq2 = 0 first).
        int torn = ok && (!wr_pread(fd[k], after, 64, 0) || memcmp(after + 4, h[k] + 4, 4) || memcmp(after + 56, h[k] + 56, 4));
#endif
        uint64_t t1 = now_ns();
        for (int j = 0; j < 2; j++) if (fd[j] >= 0) close(fd[j]);
        if (g_cc.wdtime) {
            static FILE* tf; static uint64_t n;
            if (!tf) { tf = fopen(outp("/wrtime.csv"), "w"); if (tf) fprintf(tf, "read0_ns,ready_ns,seq,packet,cam,publish_ns,torn,ok\n"); }
            if (tf) { fprintf(tf, "%llu,%llu,%u,%u,%u,%llu,%d,%d\n", (unsigned long long)t0, (unsigned long long)t1, s[k], packet, cam,
                              (unsigned long long)(wtime * 1e9), torn, ok); if (++n % 60 == 0) fflush(tf); }
        }
        pthread_mutex_lock(&g_wr.m);
        // benilla restarted (its seq went back): frames of the old run are never newer. A torn frame counts
        // too: the first frame of a new run read torn hid the restart, and the picture stayed on the old
        // run's last frame until the new run's count passed it (a playtest: seq 70003, over 13 minutes).
        if ((ok || torn) && g_wr.last_seq && (int32_t)(s[k] - g_wr.last_seq) < 0) {
            g_wr.gen++;
            for (int j = 0; j < WR_N; j++) if (g_wr.s[j].state == 2) g_wr.s[j].state = 0;
            g_wr.latest = -1;
        }
        if (!ok || torn) {
            w->state = 0;
            if (torn) g_wr.torn++; else g_wr.fails++;
            // a torn frame is gone for good (benilla moved on): do not try it again
            if (torn) { g_wr.prev_seq = g_wr.last_seq; g_wr.last_seq = s[k]; }
        } else {
            w->gen = g_wr.gen;
            w->seq = s[k]; w->ww = ww; w->wh = wh; w->code = code; w->cbpr = cbpr; w->dbpr = dbpr; w->wnear = wnear; w->wzoff = wzoff;
            w->packet = packet; w->cam = cam; w->wflags = wflags; w->wtime = wtime; w->ready_ns = t1;
            w->glight = (glight >> 24) == 1u ? glight : 0u;
            w->state = 2;
            if (g_wr.latest < 0 || g_wr.s[g_wr.latest].state == 0 || (int32_t)(s[k] - g_wr.s[g_wr.latest].seq) > 0)
                g_wr.latest = slot;
            g_wr.prev_seq = g_wr.last_seq;
            g_wr.last_seq = s[k];
            g_wr.frames++;
            g_wr.ns += t1 - t0;
            if (g_wr.cv_ok) pthread_cond_broadcast(&g_wr.cv);
        }
        pthread_mutex_unlock(&g_wr.m);
        // Patch 42: after the hand-over (it reads video memory, 0.7 ms); only this thread refills the slot.
        if (ok && !torn) {   // Flash recorder: WoW's picture jumping in brightness between two frames goes in the log, with that
            // frame's colour rows on disk and BG3's next frames as a capture (at most 8 in a session).
            static float flash_last = -1;
            static int flash_n;
            uint64_t sum = 0, count = 0;
            for (uint32_t sy = wh / 40 + 1; sy < wh; sy += wh / 20 + 1)
                for (uint32_t sx = ww / 80 + 1; sx < ww; sx += ww / 40 + 1) {
                    uint32_t px;  // one read: the frame may be in video memory, slow to read
                    memcpy(&px, (const uint8_t*)wbuf_map(&w->b) + (size_t)sy * cbpr + (size_t)sx * 4, 4);
                    sum += (px & 255) + ((px >> 8) & 255) + ((px >> 16) & 255);
                    count += 3;
                }
            float mean = count ? (float)sum / count : 0;
            if (flash_last >= 0 && !g_cc.camp && !g_cc.camp_hold && fabsf(mean - flash_last) > 30) {
                logf_("compose: WoW frame %u jumps in brightness, %.0f to %.0f", s[k], flash_last, mean);
                if (0 && flash_n < 8) {  // fx-route: the 6-frame capture would take the recorder
                    char tag[32], path[256];
                    flash_n++;
                    snprintf(tag, sizeof tag, "wflash%d-%u", flash_n, s[k]);
                    snprintf(path, sizeof path, "/%s.bgra-%ux%u-%u", tag, ww, wh, cbpr);
                    FILE* f = fopen(outp(path), "wb");
                    if (f) { fwrite(wbuf_map(&w->b), 1, (size_t)cbpr * wh, f); fclose(f); }
                    f = fopen(outp("/request"), "w");
                    if (f) { fprintf(f, "6 1 %s\n", tag); fclose(f); }
                }
            }
            flash_last = mean;
        }
        if (!ok) usleep(20000);
    }
    return NULL;
}

// Pacing's choice for this present (wowbg3_pace.inc.c, pace_before_compose): the camera record
// the WoW frame should have been drawn from (0: just take the newest frame), and what compose
// actually used (for the pace log).
static struct {
    uint32_t want;             // camera seq wanted (0: newest)
    int newest_only;           // compose word "newest", or no camera seqs in WoW's frames
    // filled by compose_gpu
    int used;                  // a WoW frame was composited
    uint32_t seq, packet, cam;
    double wtime;
    uint64_t ready_ns;
} g_pt;

#define WR_STALE_NS 1000000000ull
// BG3 starts a load (bg3_state_check, g_lock held): every WoW frame read so far belongs to the world
// before it, never to be shown again; the next run's frames start a new generation.
static void wr_forget(void) {
    pthread_mutex_lock(&g_wr.m);
    g_wr.gen++;
    for (int j = 0; j < WR_N; j++) if (g_wr.s[j].state == 2) g_wr.s[j].state = 0;
    g_wr.cur = -1;  // a slot a submission still reads stays in use until it completes
    g_wr.latest = -1;
    g_wr.last_seq = g_wr.prev_seq = 0;
    pthread_mutex_unlock(&g_wr.m);
}
// The WoW frame to composite (g_wr.m held): the newest, or with pacing the one drawn for the
// wanted camera (the newest at or before it; the oldest after it when none is at or before).
static int wr_pick(void) {
    int best = -1, newest = -1, have_cam = 1;
    uint64_t last_read = 0;
    for (int j = 0; j < WR_N; j++) {
        WowSlot* w = &g_wr.s[j];
        if ((w->state == 2 || (w->state == 3 && j == g_wr.cur)) && w->gen == g_wr.gen && w->ready_ns > last_read) last_read = w->ready_ns;
    }
    for (int j = 0; j < WR_N; j++) {
        WowSlot* w = &g_wr.s[j];
        if (!(w->state == 2 || (w->state == 3 && j == g_wr.cur)) || w->gen != g_wr.gen) continue;
        // Long before the last frame read: not the live run, whatever its seq says.
        if (last_read - w->ready_ns > WR_STALE_NS) continue;
        if (newest < 0 || (int32_t)(w->seq - g_wr.s[newest].seq) > 0) newest = j;
        if (!w->cam) have_cam = 0;
    }
    if (newest < 0) return g_wr.cur >= 0 && g_wr.s[g_wr.cur].state == 3 ? g_wr.cur : -1;
    if (g_pt.newest_only || !g_pt.want || !have_cam) return newest;
    const uint32_t want = g_pt.want;
    const uint64_t fresh = g_wr.s[newest].ready_ns;
    for (int j = 0; j < WR_N; j++) {
        WowSlot* w = &g_wr.s[j];
        if (!(w->state == 2 || (w->state == 3 && j == g_wr.cur)) || w->gen != g_wr.gen) continue;
        // A frame read more than WR_STALE_NS before the newest is never chosen (a playtest report:
        // after a death and a load the picture stayed on the frame read just before, 150 s and
        // counting, as it was drawn "at or before" the camera wanted and the new run's were after).
        if ((int64_t)(fresh - w->ready_ns) > (int64_t)WR_STALE_NS) continue;
        int32_t d = (int32_t)(w->cam - want);
        if (best < 0) { best = j; continue; }
        int32_t bd = (int32_t)(g_wr.s[best].cam - want);
        // at or before the wanted camera beats after it; nearer beats farther; then the newer frame
        if ((d <= 0) != (bd <= 0)) { if (d <= 0) best = j; continue; }
        if (d <= 0 ? d > bd : d < bd) { best = j; continue; }
        if (d == bd && (int32_t)(w->seq - g_wr.s[best].seq) > 0) best = j;
    }
    return best;
}
// Whether a frame drawn for camera `cam` or later is ready (g_wr.m held).
__attribute__((unused)) static int wr_have_cam(uint32_t cam) {
    for (int j = 0; j < WR_N; j++) {
        WowSlot* w = &g_wr.s[j];
        if ((w->state == 2 || w->state == 3) && w->gen == g_wr.gen && w->cam && (int32_t)(w->cam - cam) >= 0) return 1;
    }
    return 0;
}

// ---- the compositor's GPU objects (one device and queue family, like the CPU path's)
#define GC_SLOTS 3
static struct {
    int ready, failed;
    uint64_t queue;                  // BG3's queue of the last present composed
    wb_cmd cmd[GC_SLOTS];
    wb_fence fence[GC_SLOTS];
    uint64_t serial[GC_SLOTS], next_serial, completed;
    wb_layout layout;
    wb_pipe pipe;
    wb_set set[GC_SLOTS];
    WBuf out, dep, ui, cnt[GC_SLOTS], cam[GC_SLOTS];  // cam: the surfaces' camera block (wowbg3_compose.comp, Cam)
    WBuf dark;                // the one-pixel backdrop frame of BG3's own screens (gc_dark_frame)
    wb_query qp;              // GPU timestamps at the start and end of each slot's work (0: none)
    uint64_t gpu_ns, gpu_max, gpu_n;
    uint32_t k;
    int cur;                  // WoW slot composited last, -1 none
    uint32_t cur_ww, cur_wh;
    uint64_t wow_px, px;      // WoW pixels counted by the shader (read back when a slot comes round)
    uint64_t kept, kept_sent;   // presents left as BG3's picture under wdepth (gc_kept), and those with a copy to send
} g_gc = {.cur = -1};

typedef struct {
    uint32_t W, H, ww, wh, cbpr, dbpr, code, flags;
    float P22, P32, P23, P33, wnear, wzoff, far, wgamma;  // wgamma: the sRGB decode (flag 64)
} GcPush;

static int gc_init(uint64_t hq) {
    if (g_gc.ready) return 1;
    if (g_gc.failed) return 0;
    g_gc.failed = 1;  // until everything below exists
    for (int k = 0; k < GC_SLOTS; k++) {
        if (!(g_gc.cmd[k] = GPU->cmd_make(hq)) || !(g_gc.fence[k] = GPU->fence_make(1))) return 0;
        if (!wbuf_fit(&g_gc.cnt[k], 256, WB_BUF_STORAGE | WB_BUF_HOST)) return 0;
        if (!wbuf_fit(&g_gc.cam[k], 256, WB_BUF_STORAGE | WB_BUF_HOST)) return 0;
        memset(wbuf_map(&g_gc.cnt[k]), 0, 16);
        memset(wbuf_map(&g_gc.cam[k]), 0, 256);
    }
    // 0..4 and 9 storage buffers, 5..8 the surfaces' storage images
    wb_binding b[10];
    for (uint32_t i = 0; i < 10; i++) b[i] = (wb_binding){i, i >= 5 && i <= 8 ? WB_BIND_STORAGE_IMAGE : WB_BIND_STORAGE, WB_STAGE_COMPUTE, 1};
    const wb_layout_desc ld = {.b = b, .n = 10, .push_bytes = sizeof(GcPush), .push_stages = WB_STAGE_COMPUTE};
    if (!(g_gc.layout = GPU->layout_make(&ld))) return 0;
    const wb_compute_desc cd = {.cs = {wowbg3_compose_spv, sizeof wowbg3_compose_spv, NULL, "main"}, .layout = g_gc.layout};
    if (!(g_gc.pipe = GPU->compute_make(&cd))) return 0;
    for (int k = 0; k < GC_SLOTS; k++) if (!(g_gc.set[k] = GPU->set_make(g_gc.layout))) return 0;
    // GPU time of the compositor's own work, for the log (optional).
    g_gc.qp = GPU->query_make(2 * GC_SLOTS);
    g_gc.ready = 1;
    g_gc.failed = 0;
    logf_("compose: GPU path ready");
    return 1;
}

// Submissions known complete (fences signal in submission order on the one queue).
static void gc_completed(void) {
    for (int k = 0; k < GC_SLOTS; k++)
        if (g_gc.serial[k] > g_gc.completed && GPU->fence_wait(g_gc.fence[k], 0))
            g_gc.completed = g_gc.serial[k];
}
static void gc_wait_all(void) {
    if (!g_gc.ready) return;
    for (int k = 0; k < GC_SLOTS; k++) GPU->fence_wait(g_gc.fence[k], 2000000000ull);
    gc_completed();
}
// BG3 destroys an image: when it is one the compositor reads, let our copies finish first.
static void gc_retire_image(uint64_t img) {
    if (!g_gc.ready || !img || (img != g_role.depth && img != g_role.ui)) return;
    pthread_mutex_lock(&g_lock);
    gc_wait_all();
    pthread_mutex_unlock(&g_lock);
}

static WBuf* ground_pre_for_compose(uint32_t w, uint32_t h, wb_format dfmt);  // wowbg3_ground.inc.c
static uint64_t ground_framed_serial(void);                                  // wowbg3_ground.inc.c
// wowbg3_surf.inc.c
static uint32_t surf_for_compose(uint64_t framed_serial, uint32_t cam_m, uint32_t glight_m, wb_view views[4], uint8_t camblk[176]);
static void surf_counts(uint32_t sp, uint32_t ok, uint32_t bad);
static void surf_compose_prepare(wb_cmd cmd);
static void surf_compose_copy(wb_cmd cmd, const WowSlot* w);

// The backdrop for BG3's own 3D screens (compose word "screenvoid", see g_screen): a WoW frame of
// one pixel in one dark colour whose depth says "nothing here", so the shader keeps BG3's picture
// where BG3's scene depth has something and paints the backdrop over every other pixel. The buffer
// is made once and holds the same two words for the rest of the session.
#define GC_DARK_BGRA 0x00120e0eu  // blue 18, green 14, red 14: nearly black, a hint of blue
static int gc_dark_frame(WowSlot* w) {
    if (!wbuf_map(&g_gc.dark)) {
        // 64 bytes for 2 words: the shader reads word 0 (the colour row) and word 1 (the depth row)
        // only, and the rest leaves no byte of the binding it could read past.
        if (!wbuf_fit(&g_gc.dark, 64, WB_BUF_STORAGE | WB_BUF_HOST) || !wbuf_map(&g_gc.dark)) return 0;
        uint32_t px[16] = {GC_DARK_BGRA, 0};  // the colour row, then the depth row (0: no WoW surface)
        memcpy(wbuf_map(&g_gc.dark), px, sizeof px);
    }
    w->b = g_gc.dark;
    w->ww = 1; w->wh = 1;
    w->cbpr = 4; w->dbpr = 4;
    w->code = 3;        // BGRA bytes as they are (no decode)
    w->wnear = 1.0f;    // never used: the depth row keeps this pixel behind everything
    return 1;
}

// A skip with its reason's words (compose_why, g_skip_why in wowbg3_capture.c), or with words of its own (GSKIPW).
#define GSKIP(r) GSKIPW(r, g_skip_why[(r) & 7])
#define GSKIPW(r, words) { g_cc.skipped++; g_cc.why[(r) & 7]++; compose_why(words); \
    if (g_cc.skipped < 200 || g_cc.skipped % 300 == 1) logf_("compose: skipping (reason %d; %llu skipped, %llu frames; depth %llx l%d ui %llx l%d ext %ux%u)", (r), \
        (unsigned long long)g_cc.skipped, (unsigned long long)g_cc.frames, (unsigned long long)g_role.depth, g_role.dlayout, \
        (unsigned long long)g_role.ui, g_role.ulayout, g_role.ew, g_role.eh); \
    return 0; }

static void gc_frame_done(const WowSlot* w, uint64_t ui, int scaled, int32_t dlayout, int32_t ulayout);
static int surf_copy_owed(const WowSlot* w);  // wowbg3_surf.inc.c

// Under wdepth (it sets the words fxbg and fxbgpass) WoW's picture is drawn inside BG3's own passes (the depth, the feed,
// wdpost, wdpostcas) and the compositor's shader writes no pixel (flag 256: "BG3's own picture as it is"), on a screen's
// backdrop and at camp alike. The full composite still copied BG3's presented picture out twice (bindings 0 and 1),
// read every pixel of that and of WoW's depth in a dispatch, and copied the unchanged picture back into the swapchain
// image: two full-screen image-to-buffer copies, a full-screen dispatch and a full-screen buffer-to-image copy, behind
// full barriers, on BG3's queue just before every present, for a present that came out bit for bit as BG3 drew it.
// Here the present is BG3's picture with none of that work. What stays is the submission itself, with the one piece of
// the old one that has a reader: the surfaces' copy of WoW's frame (surf_compose_copy, read by the depth and the feed
// while the frame lock has no frame of its own yet), when it is owed. The submission is kept even when it holds nothing
// but its barrier: the WoW frame is still picked as before, and the picked slot is handed back to the reader only when
// a submission after it has completed (use_serial). That submission comes after BG3's frame in queue order, so it also
// covers the frame lock's GPU copy out of the same slot (wd_lock_submit, before BG3's frame): without it the reader
// could refill a slot the lock's copy had not read yet. Returns as compose_gpu does.
static int gc_kept(const wb_present* pr, uint32_t k, const WowSlot* w, uint64_t ui, int32_t dlayout, int32_t ulayout) {
    static int said;
    if (!said) {
        said = 1;
        logf_("compose: under wdepth the composite writes no pixel: BG3's picture is presented as it is, without the "
              "compositor's copies and dispatch");
    }
    const int copy = surf_copy_owed(w);
    {
        const wb_cmd cmd = g_gc.cmd[k];
        GPU->cmd_begin_present(cmd, pr->present);
        GPU->barrier_all(cmd, WB_ST_UNDEFINED);  // as the full composite: everything submitted before, before the copy
        if (g_gc.qp) {
            GPU->query_reset(cmd, g_gc.qp, 2 * k, 2);
            GPU->timestamp(cmd, g_gc.qp, 2 * k, 1);
        }
        if (copy) surf_compose_copy((wb_cmd)(uintptr_t)cmd, w);
        if (g_gc.qp) GPU->timestamp(cmd, g_gc.qp, 2 * k + 1, 0);
        GPU->fence_reset(g_gc.fence[k]);
        if (!GPU->present_submit(pr->present, cmd, g_gc.fence[k])) {
            g_gc.failed = 1;
            logf_("compose: GPU submit failed; CPU path from now on");
            return -1;
        }
        g_gc.serial[k] = ++g_gc.next_serial;
        g_gc.k = (k + 1) % GC_SLOTS;
        if (copy) g_gc.kept_sent++;
    }
    g_gc.kept++;
    compose_why(NULL);
    gc_frame_done(w, ui, w->ww != pr->w || w->wh != pr->h, dlayout, ulayout);
    return 1;
}

// BG3's present is not 8-bit BGRA (HDR output: 10-bit or 16-bit float); set at each present (compose_gpu).
static volatile int g_present_hdr;
static volatile uint32_t g_present_fmt_said = 0xffffffffu;
// A source image of another size than the picture, said for the first few and then every 300th (compose_gpu).
static void gc_size_say(const char* what, uint32_t w, uint32_t h, uint32_t W, uint32_t H) {
    static uint64_t n;
    if (++n <= 8 || n % 300 == 0) logf_("compose: the %s image is %ux%u, the picture %ux%u: not copied, the frame left as BG3 drew it (%llu times)", what, w, h, W, H, (unsigned long long)n);
}

// The GPU compositor. 1: the present must wait on *sem; 0: frame left untouched; -1: use the CPU
// path. Called at present with g_lock and g_trace_lock held, like compose_frame.
// A present of BG3's (g_lock and g_trace_lock held): -1 when the GPU compositor does not apply, else whether it composed.
static int compose_gpu(const wb_present* pr) {
    // WoW's frame reader first, whatever this present is: the lockstep (wd_lock_submit) and the feed into BG3's scene read
    // WoW's frames through it, and they need no compositing at the present. It used to start below the checks, after the
    // format's: a BG3 presenting another format (an HDR swapchain: 10-bit or half floats) never read a WoW frame and its
    // world stayed BG3's void.
    if (!g_wr.started && !g_cc.cpu && !g_cc.fx) {
        g_wr.d = 1;
        if (!g_wr.cv_ok) g_wr.cv_ok = os_cond_init_mono(&g_wr.cv);
        g_wr.started = pthread_create(&g_wr.th, NULL, wr_main, NULL) == 0 ? 1 : -1;
        if (g_wr.started < 0) logf_("compose: no reader thread: no WoW frame for the feed or the GPU compositor");
    }
    // The present's format, said once and on each change; an HDR present (not 8-bit BGRA) is left as BG3 drew it, and
    // wdpostcas, which writes SDR-encoded colour, stays off while it lasts (g_present_hdr).
    g_present_hdr = pr->fmt != WB_FMT_BGRA8 && pr->fmt != WB_FMT_BGRA8_SRGB;
    if (g_present_fmt_said != (uint32_t)pr->fmt) {
        g_present_fmt_said = (uint32_t)pr->fmt;
        logf_("compose: BG3 presents %ux%u in format %u (%s)", pr->w, pr->h, (unsigned)pr->fmt,
              g_present_hdr ? "not 8-bit BGRA: HDR output; WoW's frames still reach the frame lock and the feed, the compositor "
                              "and wdpostcas leave BG3's picture as it is" : "8-bit BGRA");
    }
    // A return of -1 hands the present to the CPU path, which logs its own reason if it stops too (compose_frame).
    if (g_present_hdr) return -1;
    if (g_cc.cpu || g_cc.fx || g_gc.failed) return -1;
    const uint64_t depth = g_role.depth;
    const uint64_t ui = g_cc.ui && g_role.ulayout >= 0 ? g_role.ui : 0;
    // The HUD is still guessed: the CPU path judges it. Not where WoW is drawn inside BG3's scene (fxbg with fxbgpass, which
    // wdepth sets): the shader leaves BG3's picture as it is there (flag 256), while the CPU merge would lay WoW's frame over
    // it a second time, with BG3's scene depth copied at the screen's size (with upscaling the depth is smaller: a copy past
    // the image's edge). So a start with upscaling on copied out of bounds until BG3's final pass was seen.
    if (ui && !g_role.fin_seen && !(g_cc.fxbg && g_cc.fxbgpass)) return -1;
    // A BG3 screen with its own 3D picture (level-up, respec, the magic mirror; see g_screen):
    // WoW's frame has nothing to do with the close-up camera such a screen renders from, so the
    // backdrop frame takes its place and the picture becomes the character over one dark colour.
    // Without the HUD the frame is left alone: the backdrop must never paint over the screen itself.
    int dark = g_screen && g_cc.screenvoid && !g_screen_dialog;
    if (dark && !ui) GSKIPW(1, "a BG3 screen with its own picture and no HUD known: BG3's picture as it is")
    const int32_t dlayout = g_role.dlayout, ulayout = g_role.ulayout;
    const wb_format dfmt = g_role.dfmt, ufmt = g_role.ufmt;
    if (!depth) GSKIPW(1, "BG3's scene depth is not named yet (no G-buffer or forward pass at the scene's size seen)")
    if (g_role.dlayout < 0) GSKIPW(1, "the scene depth's layout is not known yet (no submit of a frame that used it seen)")
    if (g_role.ew != pr->w || g_role.eh != pr->h) GSKIPW(1, "the presented picture is not the size BG3's roles were found at")
    uint8_t cam[96];
    if (!read_framed(bg3cam_path(), cam, sizeof cam, 4, 64)) GSKIP(2)
    const uint64_t hq = pr->hq;
    if (!gc_init(hq)) { compose_why("the GPU compositor could not be made (see its line above): the CPU path"); return -1; }
    if (g_wr.started < 0) { g_gc.failed = 1; logf_("compose: no reader thread; CPU path"); return -1; }
    if (g_gc.queue && g_gc.queue != hq) gc_wait_all();  // another queue: no order between the two
    g_gc.queue = hq;
    const uint32_t k = g_gc.k;
    if (!GPU->fence_wait(g_gc.fence[k], 2000000000ull)) GSKIP(6)
    if (g_gc.serial[k]) {  // that submission's WoW pixel count and GPU time, for the log
        uint32_t n, sc[3];
        memcpy(&n, wbuf_map(&g_gc.cnt[k]), 4);
        memcpy(sc, (uint8_t*)wbuf_map(&g_gc.cnt[k]) + 4, 12);
        if (sc[0] || sc[1] || sc[2]) surf_counts(sc[0], sc[1], sc[2]);
        g_gc.wow_px += n;
        g_gc.px += (uint64_t)pr->w * pr->h;
        {   // A short run of frames with little of WoW in them is BG3's void flashing through: each run in the log.
            static uint64_t dip_frames;
            static uint32_t dip_low;
            uint64_t all = (uint64_t)pr->w * pr->h;
            if ((uint64_t)n * 100 < all * 97) {
                if (!dip_frames) dip_low = n;
                if (n < dip_low) dip_low = n;
                dip_frames++;
            } else if (dip_frames) {
                logf_("compose: dip over: %llu frames with under 97%% WoW, lowest %.1f%%, at frame %llu, screen %d, ui %d, WoW seq %u, %llu skipped",
                      (unsigned long long)dip_frames, 100.0 * dip_low / all, (unsigned long long)g_cc.frames, (int)g_screen,
                      (int)g_role.ulayout, (unsigned)g_pt.seq, (unsigned long long)g_cc.skipped);
                dip_frames = 0;
            }
        }
        uint64_t ts[2];
        if (g_gc.qp && GPU->query_read(g_gc.qp, 2 * k, 2, ts) == 1) {
            const uint64_t ns = ts[1] - ts[0];
            g_gc.gpu_ns += ns; g_gc.gpu_n++;
            if (ns > g_gc.gpu_max) g_gc.gpu_max = ns;
        }
    }
    memset(wbuf_map(&g_gc.cnt[k]), 0, 16);
    gc_completed();

    // WoW's frame: the newest whole one, or with pacing the one drawn for this BG3 frame's camera
    // (wr_pick; the one composited last when nothing better came). On a screen the backdrop frame
    // takes its place and no WoW frame is touched at all.
    WowSlot w;
    memset(&w, 0, sizeof w);
    if (dark) {
        if (!gc_dark_frame(&w)) GSKIP(3)
    } else {
        pthread_mutex_lock(&g_wr.m);
        // Frames the GPU has finished reading: ready again when newer than the one composited last
        // (pacing stepped back from them), else free. Never freed while a submission still reads them.
        for (int j = 0; j < WR_N; j++)
            if (g_wr.s[j].state == 3 && j != g_wr.cur && g_wr.s[j].use_serial <= g_gc.completed)
                g_wr.s[j].state = g_wr.cur >= 0 && g_wr.s[j].gen == g_wr.s[g_wr.cur].gen && (int32_t)(g_wr.s[j].seq - g_wr.s[g_wr.cur].seq) > 0 ? 2 : 0;
        int pick = wr_pick();
        if (pick >= 0 && pick != g_wr.cur) {
            int old = g_wr.cur;
            g_wr.cur = pick;
            g_wr.s[pick].state = 3;
            if (old >= 0 && g_wr.s[old].state == 3 && g_wr.s[old].use_serial <= g_gc.completed)
                g_wr.s[old].state = g_wr.s[old].gen == g_wr.s[pick].gen && (int32_t)(g_wr.s[old].seq - g_wr.s[pick].seq) > 0 ? 2 : 0;
        }
        // Ready frames older than the composited one are never shown any more.
        for (int j = 0; pick >= 0 && j < WR_N; j++)
            if (g_wr.s[j].state == 2 && (g_wr.s[j].gen != g_wr.s[pick].gen || (int32_t)(g_wr.s[j].seq - g_wr.s[pick].seq) < 0)) g_wr.s[j].state = 0;
        g_gc.cur = g_wr.cur;
        if (g_gc.cur >= 0) {
            w = g_wr.s[g_gc.cur];
            g_wr.s[g_gc.cur].use_serial = g_gc.next_serial + 1;
        }
        pthread_mutex_unlock(&g_wr.m);
        g_pt.used = g_gc.cur >= 0 && w.b.b;
        g_pt.seq = w.seq; g_pt.packet = w.packet; g_pt.cam = w.cam; g_pt.wtime = w.wtime; g_pt.ready_ns = w.ready_ns;
        if (g_gc.cur < 0 || !w.b.b) GSKIP(3)
    }
    // A trip to camp: BG3's own picture, and of WoW's frame only its interface (WBF1 flag 2: drawn
    // without the world, its alpha says where the interface is). A frame with the world, from before
    // benilla heard, is not shown.
    int ui_only = 0;
    if (g_cc.camp && !dark) {
        if (!(w.wflags & 2u)) return 0;
        ui_only = 1;
    }
    // Back from camp: WoW's camera stood still and the frames in hand were drawn for the camera BG3 had
    // when the trip began, so they show the wrong angle. The backdrop until a frame with the world
    // follows a camera record newer than the hold's start (BG3's lead is on again); never longer than
    // CAMP_HOLD_NS, should the lead not come.
#define CAMP_HOLD_NS 4000000000ull
    if (g_cc.camp_hold && !g_cc.camp && !dark) {
        if (g_cc.camp_hold == 1) {
            memcpy(&g_cc.camp_hold_seq, cam + 4, 4);
            g_cc.camp_hold_ns = now_ns();
            g_cc.camp_hold = 2;
            logf_("compose: back from camp: holding the backdrop from camera %u", g_cc.camp_hold_seq);
        }
        const int match = !(w.wflags & 2u) && w.cam && (int32_t)(w.cam - g_cc.camp_hold_seq) > 0;
        const uint64_t waited = now_ns() - g_cc.camp_hold_ns;
        if (match || waited > CAMP_HOLD_NS) {
            logf_("compose: back from camp: WoW frame %u for camera %u shown after %.0f ms%s", w.seq, w.cam, waited / 1e6, match ? "" : " (gave up waiting)");
            g_cc.camp_hold = 0;
        } else {
            if (!ui) return 0;
            if (!gc_dark_frame(&w)) GSKIP(3)
            dark = 1;
        }
    }
    // Any other frame without the world (the last of a trip, the wait given up) is never the picture.
    if (!ui_only && !dark && (w.wflags & 2u)) return 0;
    // Under wdepth (it sets fxbg with fxbgpass) the shader writes no pixel (flag 256): see gc_kept.
    if (g_cc.fxbg && g_cc.fxbgpass) return gc_kept(pr, k, &w, ui, dlayout, ulayout);

    const uint32_t W = pr->w, H = pr->h;
    const int db = wb_depth_bytes(dfmt);
    const uint32_t su = WB_BUF_STORAGE | WB_BUF_COPY_SRC | WB_BUF_COPY_DST;
    const uint64_t need[3] = {(uint64_t)W * H * 4, ((uint64_t)W * H * db + 3) & ~3ull, (uint64_t)W * H * 4};
    if (g_gc.out.size < need[0] || g_gc.dep.size < need[1] || (ui && g_gc.ui.size < need[2])) {
        gc_wait_all();  // the scratch buffers are shared by the slots
        if (!wbuf_fit(&g_gc.out, need[0], su) || !wbuf_fit(&g_gc.dep, need[1], su) || (ui && !wbuf_fit(&g_gc.ui, need[2], su)))
            GSKIP(7)
    }
    // With WoW's ground in BG3's G-buffer, the depth BG3 drew itself (copied just before the
    // injection) decides "BG3 nearer", not the depth with the ground in it.
    // On a screen no ground is injected any more, so the last pre-injection copy is an old frame's:
    // the backdrop reads BG3's depth image itself. A party dialog keeps the ground (its pre-injection
    // copy holds BG3's actors, drawn by BG3 on a screen).
    WBuf* pre = dark ? NULL : ground_pre_for_compose(W, H, dfmt);
    // Every image of BG3's copied below at W x H must be that size itself: the copies are not clamped (an upscaled scene's
    // depth is the scene's size; a HUD role from before a size change is the old size). Such a frame is left as BG3 drew it.
    {
        wb_host_img si;
        if (!pre && !g_cc.fxbg && (!GPU->host_img((uint64_t)depth, &si) || si.w != W || si.hgt != H)) {
            const int k2 = GPU->host_img((uint64_t)depth, &si);
            gc_size_say("scene depth", k2 ? si.w : 0, k2 ? si.hgt : 0, W, H);
            GSKIPW(1, "the scene depth image is not the presented picture's size: not copied (the frame left as BG3 drew it)")
        }
        if (ui && (!GPU->host_img((uint64_t)ui, &si) || si.w != W || si.hgt != H)) {
            const int k2 = GPU->host_img((uint64_t)ui, &si);
            gc_size_say("HUD", k2 ? si.w : 0, k2 ? si.hgt : 0, W, H);
            GSKIPW(1, "the HUD image is not the presented picture's size: not copied (the frame left as BG3 drew it)")
        }
    }
    // BG3's ground surfaces of the frame presented (wowbg3_surf.inc.c): its images and the cameras.
    wb_view sv[4];
    uint32_t sfl = surf_for_compose(ground_framed_serial(), w.cam, w.glight, sv, (uint8_t*)wbuf_map(&g_gc.cam[k]));
    if (sfl == 0xffffffffu) { g_gc.failed = 1; logf_("compose: no stand-in images for the surfaces; CPU path"); return -1; }
    if (dark) memset(wbuf_map(&g_gc.cam[k]), 0, 176);  // no ground surfaces over the backdrop
    const wb_buf bufs[6] = {g_gc.out.b, pre && !g_cc.fxbg ? pre->b : g_gc.dep.b, ui ? g_gc.ui.b : g_gc.out.b, w.b.b, g_gc.cnt[k].b, g_gc.cam[k].b};
    wb_write wr[10];
    memset(wr, 0, sizeof wr);
    for (uint32_t i = 0; i < 5; i++) wr[i] = (wb_write){.binding = i, .kind = WB_BIND_STORAGE, .buf = bufs[i]};
    for (uint32_t i = 0; i < 4; i++) wr[5 + i] = (wb_write){.binding = 5 + i, .kind = WB_BIND_STORAGE_IMAGE, .view = sv[i]};
    wr[9] = (wb_write){.binding = 9, .kind = WB_BIND_STORAGE, .buf = bufs[5]};
    GPU->set_write(g_gc.set[k], wr, 10);

    GcPush pc = {W, H, w.ww, w.wh, w.cbpr, w.dbpr, w.code, 0, 0, 0, 0, 0, w.wnear, w.wzoff, g_cc.far, g_cc.wgamma};
    memcpy(&pc.P22, cam + 80, 4); memcpy(&pc.P32, cam + 84, 4); memcpy(&pc.P23, cam + 88, 4); memcpy(&pc.P33, cam + 92, 4);
    if (!(pc.wzoff > -100.0f && pc.wzoff < 100.0f)) pc.wzoff = 0;
    if (ui) pc.flags |= 1u | (ufmt == WB_FMT_RGBA8 ? 2u : 0u);
    if (g_cc.light) pc.flags |= 4u;
    if (db == 2) pc.flags |= 8u;
    else if (dfmt == WB_FMT_D24X8 || dfmt == WB_FMT_D24_S8) pc.flags |= 16u;
    if (w.ww != W || w.wh != H) pc.flags |= 32u;
    if (w.code == 2 && !g_cc.wowraw) pc.flags |= 64u;  // WoW's bytes decoded once
    if (ui_only) pc.flags |= 128u;
    if (g_cc.fxbg) pc.flags |= g_cc.fxbgpass ? 256u : 512u;  // fx-route prototype: BG3's own picture as it is; or what BG3's effects changed in it

    const wb_cmd cmd = g_gc.cmd[k];
    GPU->cmd_begin_present(cmd, pr->present);
    // Everything submitted before (BG3's frame, the previous composite) before these copies.
    GPU->barrier_all(cmd, WB_ST_UNDEFINED);
    surf_compose_prepare((wb_cmd)(uintptr_t)cmd);  // the surfaces' 1x1 stand-ins enter GENERAL once
    if (g_gc.qp) {
        GPU->query_reset(cmd, g_gc.qp, 2 * k, 2);
        GPU->timestamp(cmd, g_gc.qp, 2 * k, 1);
    }
    // BG3's final picture (the image being presented), its scene depth and its HUD, as bytes.
    const uint64_t img = pr->img;
    const uint32_t shown = GPU->host_present_state();
    GPU->copy_host_img_buf(cmd, img, shown, g_gc.out.b, 0, W, H);
    if (g_cc.fxbg) GPU->copy_host_img_buf(cmd, img, shown, g_gc.dep.b, 0, W, H);  // binding 1 holds BG3's final picture
    if (!pre && !g_cc.fxbg) GPU->copy_host_img_buf(cmd, (uint64_t)depth, (uint32_t)dlayout + 1, g_gc.dep.b, 0, W, H);
    if (ui) GPU->copy_host_img_buf(cmd, (uint64_t)ui, (uint32_t)ulayout + 1, g_gc.ui.b, 0, W, H);
    GPU->barrier_all(cmd, WB_ST_SHADER_WRITE);  // the copies and the CPU's writes, before the shader
    GPU->bind_pipe(cmd, g_gc.pipe);
    GPU->bind_set(cmd, g_gc.layout, 0, g_gc.set[k]);
    GPU->push(cmd, g_gc.layout, WB_STAGE_COMPUTE, 0, sizeof pc, &pc);
    GPU->dispatch(cmd, (W + 7) / 8, (H + 7) / 8, 1);
    GPU->barrier_all(cmd, WB_ST_COPY_SRC);      // the shader's writes, before the copy back
    GPU->barrier_buf(cmd, g_gc.cnt[k].b, WB_ST_SHADER_WRITE, WB_ST_HOST_READ);
    GPU->copy_buf_host_img(cmd, g_gc.out.b, img, shown, W, H);
    surf_compose_copy((wb_cmd)(uintptr_t)cmd, &w);  // WoW's frame for the next BG3 frame's albedo pass (wowbg3_surf.inc.c)
    if (g_gc.qp) GPU->timestamp(cmd, g_gc.qp, 2 * k + 1, 0);

    GPU->fence_reset(g_gc.fence[k]);
    if (!GPU->present_submit(pr->present, cmd, g_gc.fence[k])) {
        // The fence stays unsignalled: this path is done for the session.
        g_gc.failed = 1;
        logf_("compose: GPU submit failed; CPU path from now on");
        return -1;
    }
    compose_why(NULL);
    g_gc.serial[k] = ++g_gc.next_serial;
    g_gc.k = (k + 1) % GC_SLOTS;
    gc_frame_done(&w, ui, (pc.flags & 32u) != 0, dlayout, ulayout);
    return 1;
}

// A composite done (or left as BG3's picture, gc_kept): the frame count and, every 300, the compose line.
static void gc_frame_done(const WowSlot* wp, uint64_t ui, int scaled, int32_t dlayout, int32_t ulayout) {
    const WowSlot w = *wp;
    g_gc.cur_ww = w.ww; g_gc.cur_wh = w.wh;
    if (++g_cc.frames % 300 == 1) {
        pthread_mutex_lock(&g_wr.m);
        uint64_t fr = g_wr.frames, ns = g_wr.ns, torn = g_wr.torn, full = g_wr.full, fails = g_wr.fails, left = g_wr.left;
        g_wr.frames = g_wr.ns = g_wr.torn = g_wr.full = g_wr.fails = g_wr.left = 0;
        pthread_mutex_unlock(&g_wr.m);
        logf_("compose: %llu frames (GPU, %.3f ms of GPU time each, max %.2f), %llu skipped, ui %s (%s, %llu changes), wow %.1f%% of pixels,"
              " WoW frame %ux%u%s, layouts d%d u%d; reader: %llu WoW frames, %.2f ms each, %llu torn, %llu dropped unshown (slots full), %llu failures, %llu leftover looks",
              (unsigned long long)g_cc.frames, g_gc.gpu_n ? g_gc.gpu_ns / 1e6 / g_gc.gpu_n : 0.0, g_gc.gpu_max / 1e6,
              (unsigned long long)g_cc.skipped, ui ? "yes" : "no", g_role.fin_seen ? "final pass" : "guessed",
              (unsigned long long)g_role.switches, g_gc.px ? 100.0 * g_gc.wow_px / g_gc.px : 0.0, w.ww, w.wh, scaled ? " scaled" : "",
              (int)dlayout, (int)ulayout, (unsigned long long)fr, fr ? ns / 1e6 / fr : 0.0, (unsigned long long)torn,
              (unsigned long long)full, (unsigned long long)fails, (unsigned long long)left);
        if (g_gc.kept)
            logf_("compose: %llu presents left as BG3's picture under wdepth (no copies, no dispatch), %llu of them with the "
                  "surfaces' copy of WoW's frame", (unsigned long long)g_gc.kept, (unsigned long long)g_gc.kept_sent);
        g_gc.wow_px = g_gc.px = 0;
        g_gc.gpu_ns = g_gc.gpu_max = g_gc.gpu_n = 0;
        g_gc.kept = g_gc.kept_sent = 0;
    }
}

// At present (g_lock held): the frame-time account, logged every PERF_EVERY presents.
static void perf_present(uint64_t hook, uint64_t glock, uint64_t tav, uint64_t fxc, uint64_t compose) {
    g_perf.n++;
    g_perf.hook += hook; if (hook > g_perf.hook_max) g_perf.hook_max = hook;
    g_perf.glock += glock; g_perf.tav += tav; g_perf.fxc += fxc;
    g_perf.compose += compose; if (compose > g_perf.compose_max) g_perf.compose_max = compose;
    if (g_perf.n < PERF_EVERY) return;
    double n = (double)g_perf.n;
    uint64_t submit = __atomic_exchange_n(&g_perf.submit, 0, __ATOMIC_RELAXED), tlock = __atomic_exchange_n(&g_perf.tlock, 0, __ATOMIC_RELAXED);
    uint64_t next = __atomic_exchange_n(&g_perf.next, 0, __ATOMIC_RELAXED), next_max = __atomic_exchange_n(&g_perf.next_max, 0, __ATOMIC_RELAXED);
    logf_("perf: per present (ms, %u presents): layer %.3f (max %.2f) = wait for g_lock %.3f, tav %.3f, effects %.3f, compose %.3f (max %.2f), rest;"
          " driver present %.3f (max %.2f); per frame in BG3's threads: submit hooks %.3f, waits for the trace lock %.3f",
          (unsigned)g_perf.n, g_perf.hook / n / 1e6, g_perf.hook_max / 1e6, g_perf.glock / n / 1e6, g_perf.tav / n / 1e6, g_perf.fxc / n / 1e6,
          g_perf.compose / n / 1e6, g_perf.compose_max / 1e6, next / n / 1e6, next_max / 1e6, submit / n / 1e6, tlock / n / 1e6);
    memset(&g_perf, 0, __builtin_offsetof(__typeof__(g_perf), next));
}
static void perf_next(uint64_t ns) {
    perf_add(&g_perf.next, ns);
    uint64_t m = __atomic_load_n(&g_perf.next_max, __ATOMIC_RELAXED);
    while (ns > m && !__atomic_compare_exchange_n(&g_perf.next_max, &m, ns, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
}

// The device goes away: stop the reader (its buffers die with the device).
static void gc_device_gone(void) {
    if (g_wr.started == 1 && g_wr.d) {
        g_wr.stop = 1;
        pthread_join(g_wr.th, NULL);
        g_wr.started = 0;
        g_wr.stop = 0;
        g_wr.d = 0;
    }
    if (g_gc.ready) gc_wait_all();
}
