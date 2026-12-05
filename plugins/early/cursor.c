/* wowbg3-early, part 2: WoW's quest cursors when BG3 built its cursors before the plugin loaded
 * (the interaction notes "Cursors").
 *
 * BG3 imports SDL_SetCursor and SDL_CreateColorCursor from libSDL2 through lazily bound PLT slots
 * in its own writable .got.plt (no BIND_NOW; checked with readelf), so a plugin can take them over
 * by rewriting the slot. Part 1 (wowbg3_early.c) re-points the Listen cursor files at WoW's art; that
 * only counts when BG3 creates its cursors after the plugin loads. This part covers the other case:
 *  - it reports at load whether SDL_CreateColorCursor was already bound (already called);
 *  - SDL_SetCursor is hooked: the first time BG3 sets a cursor it has not set before, the hook asks
 *    the X server for the cursor image now shown (XFixesGetCursorImage, only when the X cursor serial
 *    changed, so the pointer was over BG3's window) and hashes it (FNV-1a over the 32-bit ARGB
 *    pixels). If it is BG3's own Listen, Listen pressed, ListenWarning or ListenWarning pressed
 *    (hashes taken from the X server in the test harness), that SDL cursor is
 *    swapped for ours from now on: SDL color cursors made from wow-bg3/cursors/quest-*.cur.
 *    BG3's OpenDoor cursors (no BG3 door in world mode) the same way for WoW's merchant cursor,
 *    merchant*.cur (benilla patch 0064): their hashes computed from Game.pak's Cursor_OpenDoor_*.cur
 *    as the X server shows a cursor (premultiplied ARGB; the method gives the four Listen hashes above).
 * If the X server is not reachable (Wayland, no XFixes) or no hash matches, nothing changes.
 *
 * macOS seams: BG3 for the Mac has no SDL. Its cursors are NSCursors made by cocoa::CocoaWindowManager::CreateCursor
 * from the same Cursors/<name>.cur files ([[NSImage alloc] initWithData:] on the file's bytes, then
 * initWithImage:hotSpot:), and every cursor change ends in -[LSMTLView setCursor:] (BG3's own view class: it keeps
 * the cursor and calls -[NSCursor set]). That method is the hooked "set" (an Objective-C method swap, no code
 * patched), and the "shown cursor's image" is the bitmap of the NSCursor being set: 32 x 32 RGBA, straight alpha, so
 * it hashes to the straight table Windows uses (checked against all eight of Game.pak's files, an NSCursor made the
 * way BG3 makes it). A cursor BG3 composes with an overlay (CocoaWindowManager::SetCursor's second name) has other
 * pixels and is left alone, as an unknown hash is everywhere. Ours are NSCursors made the way BG3 makes its own, at
 * the size and scale of the BG3 cursor they stand in for. */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#ifdef _WIN32
/* Windows seams: BG3's import slot in bg3.exe's import table (bound at load, not lazily), and the shown cursor's
 * image from Win32 (GetCursorInfo, GetIconInfo, GetDIBits) in place of the X server's. */
#include <windows.h>
#include <SDL.h>
#elif defined(__APPLE__)
#include <CoreGraphics/CGGeometry.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <stddef.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdlib.h>
#else
#include <dlfcn.h>
#include <elf.h>
#include <link.h>

#include <SDL.h>
#include <SDL_syswm.h>
#endif

#include "bg3le_plugin.h"
#include "cursor.h"

static const bg3le_host* g_host;
static bg3le_plugin* g_self;

/* A cursor of BG3's or ours: an SDL cursor, on macOS an NSCursor. */
#ifdef __APPLE__
typedef id cur_t;
#else
typedef SDL_Cursor* cur_t;
#endif

/* ---- BG3's PLT slots ---- */
#if !defined(_WIN32) && !defined(__APPLE__)
struct slot_query { const char* name; uintptr_t slot; uintptr_t lo, hi; int done; };

static int find_slot(struct dl_phdr_info* info, size_t size, void* data) {
    (void)size;
    struct slot_query* q = data;
    if (q->done) return 1;
    q->done = 1; /* the first object is the main program (BG3) */
    uintptr_t base = info->dlpi_addr;
    ElfW(Dyn)* dyn = NULL;
    q->lo = UINTPTR_MAX; q->hi = 0;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr)* ph = &info->dlpi_phdr[i];
        if (ph->p_type == PT_DYNAMIC) dyn = (ElfW(Dyn)*)(base + ph->p_vaddr);
        if (ph->p_type == PT_LOAD) {
            if (base + ph->p_vaddr < q->lo) q->lo = base + ph->p_vaddr;
            if (base + ph->p_vaddr + ph->p_memsz > q->hi) q->hi = base + ph->p_vaddr + ph->p_memsz;
        }
    }
    if (dyn == NULL) return 1;
    uintptr_t strtab = 0, symtab = 0, jmprel = 0, pltrelsz = 0;
    for (ElfW(Dyn)* d = dyn; d->d_tag != DT_NULL; d++) {
        switch (d->d_tag) {
        case DT_STRTAB: strtab = d->d_un.d_ptr; break;
        case DT_SYMTAB: symtab = d->d_un.d_ptr; break;
        case DT_JMPREL: jmprel = d->d_un.d_ptr; break;
        case DT_PLTRELSZ: pltrelsz = d->d_un.d_val; break;
        default: break;
        }
    }
    /* glibc relocates these in place for most objects; add the base when it did not. */
    if (strtab && strtab < base) strtab += base;
    if (symtab && symtab < base) symtab += base;
    if (jmprel && jmprel < base) jmprel += base;
    if (!strtab || !symtab || !jmprel) return 1;
    const ElfW(Rela)* r = (const ElfW(Rela)*)jmprel;
    for (size_t i = 0; i < pltrelsz / sizeof(ElfW(Rela)); i++) {
        if (ELF64_R_TYPE(r[i].r_info) != R_X86_64_JUMP_SLOT) continue;
        const ElfW(Sym)* s = (const ElfW(Sym)*)symtab + ELF64_R_SYM(r[i].r_info);
        if (strcmp((const char*)strtab + s->st_name, q->name) == 0) { q->slot = base + r[i].r_offset; break; }
    }
    return 1;
}
#endif

/* ---- our cursors ---- */
typedef void (*set_fn)(cur_t);
static set_fn real_set;
static unsigned created_after_load;
#ifndef __APPLE__
typedef SDL_Cursor* (*create_fn)(SDL_Surface*, int, int);
static create_fn real_create;
#endif

/* BG3's own Listen cursors as the X server shows them (harness). */
#define NCUR 8
static const uint64_t BG3_HASH[NCUR] = {
    0xc94c0472578073c2ull, /* Listen */
    0x6e4b37b487d0375full, /* Listen pressed */
    0x0d3c1c21de925385ull, /* ListenWarning */
    0xb814203833a59dbaull, /* ListenWarning pressed */
    0x4393e5026819e117ull, /* OpenDoor */
    0x6be727f010d45158ull, /* OpenDoor pressed */
    0x92c3a8f6b5cac498ull, /* OpenDoorWarning */
    0xc490a0ae2265c299ull, /* OpenDoorWarning pressed */
};
#if defined(_WIN32) || defined(__APPLE__)
/* The same eight from Game.pak's Cursors/Cursor_*.cur with straight alpha: an image read back without the X server's
 * premultiplying (Windows, macOS). The table above is the premultiplied one; both are checked, and the log says which. */
static const uint64_t BG3_HASH_STRAIGHT[NCUR] = {
    0x960fb709487b5231ull, 0xbbbc63d2b97d860bull, 0x984cca2cb98f17a8ull, 0xdd10de4f8c786997ull,
    0x02cd57c03fab3a67ull, 0xad239d652976115aull, 0x3a3958421f2a057full, 0xc490a0ae2265c299ull,
};
#endif
static const char* const OUR_FILE[NCUR] = {"quest-available.cur", "quest-available-pressed.cur",
                                         "quest-turnin.cur", "quest-turnin-pressed.cur",
                                         "merchant.cur", "merchant-pressed.cur",
                                         "merchant-gray.cur", "merchant-gray-pressed.cur"};
static cur_t ours[NCUR];
static char g_dir[1024];

#ifdef __APPLE__
/* Objective-C messages from C: objc_msgSend cast to each method's own type (arm64 passes these structs in registers). */
#define MSG(ret, ...) ((ret (*)(id, SEL, ##__VA_ARGS__))objc_msgSend)
static SEL sel(const char* n) { return sel_registerName(n); }
static id cls(const char* n) { return (id)objc_getClass(n); }
static IMP real_view_set;      /* BG3's -[LSMTLView setCursor:] */
static id g_view;              /* the view the set being handled is for */
static cur_t last_set;         /* the cursor last passed on to BG3's method: what "shown" means here */
static void mac_set(cur_t c) {
    last_set = c;
    ((void (*)(id, SEL, id))real_view_set)(g_view, sel("setCursor:"), c);
}
#endif

static cur_t load_cur(const char* name) {
    char path[1200];
    snprintf(path, sizeof path, "%s/cursors/%s", g_dir, name);
    FILE* f = fopen(path, "rb");
    if (f == NULL) return NULL;
    unsigned char b[4286];
    size_t n = fread(b, 1, sizeof b, f);
    fclose(f);
    /* One 32 x 32 32-bit image, as link/tools/wowcursor.py writes and BG3's own files are. */
    if (n != sizeof b || b[2] != 2 || b[6] != 32 || b[7] != 32) return NULL;
    uint32_t off = (uint32_t)b[18] | (uint32_t)b[19] << 8 | (uint32_t)b[20] << 16 | (uint32_t)b[21] << 24;
    if (off + 40 + 4096 > n) return NULL;
#ifdef __APPLE__
    /* As BG3 makes its own: an NSImage from the file's bytes and an NSCursor of it; sized like the BG3 cursor it stands
     * in for (BG3 sets its images' size to its UI scale), the hotspot scaled with it. Kept for the session. */
    if (last_set == NULL) return NULL;
    id like = MSG(id)(last_set, sel("image"));
    if (like == NULL) return NULL;
    const CGSize size = MSG(CGSize)(like, sel("size"));
    id data = MSG(id, const void*, unsigned long)(cls("NSData"), sel("dataWithBytes:length:"), b, (unsigned long)n);
    id img = data ? MSG(id, id)(MSG(id)(cls("NSImage"), sel("alloc")), sel("initWithData:"), data) : NULL;
    if (img == NULL) return NULL;
    MSG(void, CGSize)(img, sel("setSize:"), size);
    const double sx = size.width / 32.0, sy = size.height / 32.0;
    const CGPoint hot = {(double)(b[10] | b[11] << 8) * sx, (double)(b[12] | b[13] << 8) * sy};
    id c = MSG(id, id, CGPoint)(MSG(id)(cls("NSCursor"), sel("alloc")), sel("initWithImage:hotSpot:"), img, hot);
    MSG(void)(img, sel("release"));
    return c;
#else
    static uint32_t px[NCUR][32 * 32];
    static int used;
    if (used >= NCUR) return NULL;
    uint32_t* dst = px[used++];
    const unsigned char* src = b + off + 40;
    for (int y = 0; y < 32; y++) /* bottom-up BGRA rows -> top-down ARGB8888 */
        memcpy(dst + y * 32, src + (31 - y) * 128, 128);
    typedef SDL_Surface* (*surf_fn)(void*, int, int, int, int, Uint32);
    surf_fn mk = (surf_fn)g_host->sdl_function("SDL_CreateRGBSurfaceWithFormatFrom");
    if (mk == NULL || real_create == NULL) return NULL;
    SDL_Surface* s = mk(dst, 32, 32, 32, 128, SDL_PIXELFORMAT_ARGB8888);
    if (s == NULL) return NULL;
    return real_create(s, b[10] | b[11] << 8, b[12] | b[13] << 8); /* the surface stays (static pixels) */
#endif
}

#if defined(__APPLE__)
/* The hash of the cursor just set (32 x 32 RGBA, 8 bits, straight alpha, as BG3's NSCursors are: the straight table);
 * 1 (judged, none of the eight) when it has no such bitmap (a cursor BG3 composed with an overlay); 0 none set. */
static uint64_t shown_hash(void) {
    if (last_set == NULL) return 0;
    id img = MSG(id)(last_set, sel("image"));
    id reps = img ? MSG(id)(img, sel("representations")) : NULL;
    const unsigned long nrep = reps ? MSG(unsigned long)(reps, sel("count")) : 0;
    id bitmap = cls("NSBitmapImageRep");
    for (unsigned long r = 0; r < nrep; r++) {
        id rep = MSG(id, unsigned long)(reps, sel("objectAtIndex:"), r);
        if (!bitmap || !MSG(BOOL, id)(rep, sel("isKindOfClass:"), bitmap)) continue;
        if (MSG(long)(rep, sel("pixelsWide")) != 32 || MSG(long)(rep, sel("pixelsHigh")) != 32 || MSG(long)(rep, sel("bitsPerSample")) != 8
            || MSG(long)(rep, sel("samplesPerPixel")) != 4 || MSG(BOOL)(rep, sel("isPlanar")))
            continue;
        const unsigned long fmt = MSG(unsigned long)(rep, sel("bitmapFormat"));
        if (!(fmt & 2u) || (fmt & 1u)) continue; /* NSBitmapFormatAlphaNonpremultiplied, alpha last */
        const long row = MSG(long)(rep, sel("bytesPerRow"));
        const unsigned char* p = MSG(unsigned char*)(rep, sel("bitmapData"));
        if (p == NULL || row < 128) continue;
        uint64_t h = 0xcbf29ce484222325ull;
        for (int y = 0; y < 32; y++)
            for (int x = 0; x < 32; x++) {
                const unsigned char* q = p + y * row + x * 4;
                const uint32_t v = (uint32_t)q[3] << 24 | (uint32_t)q[0] << 16 | (uint32_t)q[1] << 8 | q[2];
                for (int sh = 0; sh < 32; sh += 8) { h ^= (v >> sh) & 255u; h *= 0x100000001b3ull; }
            }
        return h;
    }
    return 1;
}
#elif defined(_WIN32)
static HCURSOR last_shown;
static uint64_t fnv_pixels(const uint32_t* px, int n) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (int k = 0; k < n; k++)
        for (int sh = 0; sh < 32; sh += 8) { h ^= (px[k] >> sh) & 255u; h *= 0x100000001b3ull; }
    return h;
}
/* The shown cursor's hash (its 32-bit colour bitmap, top-down, as the X server gives it), or 0 when the shown cursor
 * did not change (the pointer not over BG3's window) or has no colour bitmap. */
static uint64_t shown_hash(void) {
    CURSORINFO ci;
    ci.cbSize = sizeof ci;
    if (!GetCursorInfo(&ci) || ci.hCursor == NULL || ci.hCursor == last_shown) return 0;
    last_shown = ci.hCursor;
    ICONINFO ii;
    if (!GetIconInfo(ci.hCursor, &ii)) return 0;
    uint64_t h = 0;
    BITMAP bm;
    if (ii.hbmColor != NULL && GetObjectA(ii.hbmColor, sizeof bm, &bm) && bm.bmWidth > 0 && bm.bmWidth <= 256
        && bm.bmHeight > 0 && bm.bmHeight <= 256) {
        static uint32_t px[256 * 256];
        BITMAPINFO bi;
        memset(&bi, 0, sizeof bi);
        bi.bmiHeader.biSize = sizeof bi.bmiHeader;
        bi.bmiHeader.biWidth = bm.bmWidth;
        bi.bmiHeader.biHeight = -bm.bmHeight; /* top-down */
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        HDC dc = GetDC(NULL);
        if (dc && GetDIBits(dc, ii.hbmColor, 0, (UINT)bm.bmHeight, px, &bi, DIB_RGB_COLORS) == bm.bmHeight)
            h = fnv_pixels(px, bm.bmWidth * bm.bmHeight);
        if (dc) ReleaseDC(NULL, dc);
    }
    if (ii.hbmColor) DeleteObject(ii.hbmColor);
    if (ii.hbmMask) DeleteObject(ii.hbmMask);
    return h;
}
#else
/* ---- X cursor image ---- */
typedef struct { short x, y; unsigned short width, height, xhot, yhot; unsigned long serial; unsigned long* pixels; } XFixesImage;
typedef XFixesImage* (*xfixes_get_fn)(void*);
typedef int (*xfree_fn)(void*);
static xfixes_get_fn x_get;
static xfree_fn x_free;
static void* x_display;
static unsigned long last_serial;

static int x_ready(void) {
    if (x_get && x_display) return 1;
    void* fx = dlopen("libXfixes.so.3", RTLD_LAZY | RTLD_LOCAL);
    void* x11 = dlopen("libX11.so.6", RTLD_LAZY | RTLD_NOLOAD);
    if (fx == NULL || x11 == NULL) return 0;
    x_get = (xfixes_get_fn)dlsym(fx, "XFixesGetCursorImage");
    x_free = (xfree_fn)dlsym(x11, "XFree");
    typedef SDL_Window* (*focus_fn)(void);
    typedef SDL_bool (*wm_fn)(SDL_Window*, SDL_SysWMinfo*);
    focus_fn focus = (focus_fn)g_host->sdl_function("SDL_GetMouseFocus");
    focus_fn kfocus = (focus_fn)g_host->sdl_function("SDL_GetKeyboardFocus");
    wm_fn wm = (wm_fn)g_host->sdl_function("SDL_GetWindowWMInfo");
    SDL_Window* w = focus ? focus() : NULL;
    if (w == NULL && kfocus) w = kfocus();
    if (w == NULL || wm == NULL) return 0;
    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    if (!wm(w, &info) || info.subsystem != SDL_SYSWM_X11) return 0;
    x_display = info.info.x11.display;
    return x_get != NULL && x_free != NULL && x_display != NULL;
}

/* The shown cursor's hash, or 0 when the X cursor did not change (pointer not over BG3). */
static uint64_t shown_hash(void) {
    if (!x_ready()) return 0;
    XFixesImage* im = x_get(x_display);
    if (im == NULL) return 0;
    uint64_t h = 0;
    if (im->serial != last_serial) {
        last_serial = im->serial;
        h = 0xcbf29ce484222325ull;
        for (int k = 0; k < im->width * im->height; k++) {
            uint32_t v = (uint32_t)im->pixels[k];
            for (int sh = 0; sh < 32; sh += 8) { h ^= (v >> sh) & 255u; h *= 0x100000001b3ull; }
        }
    }
    x_free(im);
    return h;
}
#endif

/* ---- the hooks ---- */
#define SEEN_MAX 256
static cur_t seen[SEEN_MAX];
static int nseen;
static cur_t from[NCUR];
static unsigned swaps;

static int was_seen(cur_t c) {
    for (int i = 0; i < nseen; i++) if (seen[i] == c) return 1;
    return 0;
}

static unsigned set_calls;
static void hook_set(cur_t c) {
    if (++set_calls == 20)
        g_host->log(g_self, "wowbg3-early: %u cursor(s) created after the plugin loaded", created_after_load);
    for (int k = 0; k < NCUR; k++) {
        if (c != NULL && c == from[k] && ours[k] != NULL) { swaps++; real_set(ours[k]); return; }
    }
    real_set(c);
    if (c == NULL || was_seen(c)) return;
    for (int k = 0; k < NCUR; k++) if (c == ours[k]) return;
    uint64_t h = shown_hash();
    if (h == 0) return; /* not judged yet: the next set of this cursor tries again */
    if (nseen < SEEN_MAX) seen[nseen++] = c;
    for (int k = 0; k < NCUR; k++) {
#if defined(_WIN32) || defined(__APPLE__)
        if (h != BG3_HASH[k] && h != BG3_HASH_STRAIGHT[k]) continue;
#else
        if (h != BG3_HASH[k]) continue;
#endif
        if (ours[k] == NULL) ours[k] = load_cur(OUR_FILE[k]);
        if (ours[k] == NULL) return;
        from[k] = c;
#if defined(_WIN32) || defined(__APPLE__)
        g_host->log(g_self, "wowbg3-early: BG3's cursor %d (hash %016llx, %s) shows WoW's %s from now on", k,
                    (unsigned long long)h, h == BG3_HASH[k] ? "premultiplied" : "straight alpha", OUR_FILE[k]);
#else
        g_host->log(g_self, "wowbg3-early: BG3's cursor %d (X hash %016llx) shows WoW's %s from now on", k,
                    (unsigned long long)h, OUR_FILE[k]);
#endif
        swaps++;
        real_set(ours[k]);
        return;
    }
}

#ifdef __APPLE__
/* -[LSMTLView setCursor:]: the shared hook decides, BG3's method sets (mac_set). Main thread only (AppKit). */
static unsigned view_sets;
static void h_view_set(id self, SEL cmd, id c) {
    (void)cmd;
    g_view = self;
    const unsigned n = __atomic_add_fetch(&view_sets, 1, __ATOMIC_RELAXED);
    if (n <= 3 || n % 600 == 0) g_host->log(g_self, "wowbg3-early: BG3 set its cursor through -[LSMTLView setCursor:] (%u calls so far)", n);
    hook_set(c);
}

/* Why BG3 sets no cursor, when it does not: App::Update calls cocoa::CocoaWindowManager::SetCursor (the only caller of
 * -[LSMTLView setCursor:]) while the cursor control's "shown" byte (ecl::CursorControl +16) is set, and only when the
 * cursor it picks by the control's +36 differs from the last one it applied (the control's +28): one call per change,
 * none while the pointer stays on one kind of thing (+36 = 2 is the arrow, 1 the system cursor). ls::InputManager +864
 * and gEngine +96 only matter while +864 is non-zero: then the cursor is hidden after a countdown (+20) unless +96 is
 * set. +96 is not the window focus (App::OnFocusChange writes BaseApp +322 and calls its focus listeners; nothing in
 * the focus path writes gEngine +96). These four, read once a second (by the game's own symbols), are logged when
 * they change and every 60 s, with the setCursor: count; -1 means that read failed. Reads only, and only of what
 * App::Update reads. */
typedef uintptr_t (*symbol_fn)(const char*);
static uintptr_t g_eng_p, g_cc_p, g_in_p;
/* Reads that cannot fault (a symbol of another build, an object not made yet). */
static int read_n(uintptr_t at, void* out, size_t n) {
    vm_size_t got = 0;
    return at >= 0x1000 && vm_read_overwrite(mach_task_self(), (vm_address_t)at, n, (vm_address_t)out, &got) == KERN_SUCCESS && got == n;
}
static int read_u8(uintptr_t at, unsigned* out) { unsigned char b; if (!read_n(at, &b, 1)) return 0; *out = b; return 1; }
static int read_u32(uintptr_t at, unsigned* out) { return read_n(at, out, 4); }
static uintptr_t read_ptr(uintptr_t at) { uintptr_t p = 0; return read_n(at, &p, sizeof p) ? p : 0; }
static void cursor_frame(void* user, double dt) {
    (void)user; (void)dt;
    static double acc;
    static unsigned last[4] = {0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu}, since;
    acc += dt;
    if (acc < 1.0) return;
    acc = 0;
    unsigned v[4] = {0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu};
    const uintptr_t eng = read_ptr(g_eng_p), cc = read_ptr(g_cc_p), in = read_ptr(g_in_p);
    if (eng) read_u8(eng + 96, &v[0]);
    if (cc) { read_u8(cc + 16, &v[1]); read_u32(cc + 36, &v[2]); }
    if (in) read_u32(in + 864, &v[3]);
    if (memcmp(v, last, sizeof v) != 0 || ++since >= 60) {
        since = 0;
        memcpy(last, v, sizeof v);
        g_host->log(g_self, "wowbg3-early: engine focused %d, cursor shown %d, cursor %d, input +864 %d; setCursor: calls %u (-1: not readable)",
                    (int)v[0], (int)v[1], (int)v[2], (int)v[3], __atomic_load_n(&view_sets, __ATOMIC_RELAXED));
    }
}
static void cursor_watch_start(void) {
    symbol_fn sym = (symbol_fn)dlsym(RTLD_DEFAULT, "bg3le_game_symbol");
    if (sym) {
        g_eng_p = sym("_gEngine.0");
        g_cc_p = sym("__ZN3ecl13CursorControl5m_ptrE");
        g_in_p = sym("__ZN2ls12InputManager5m_ptrE");
    }
    const int ok = g_host->size > offsetof(bg3le_host, add_frame_handler) && g_host->add_frame_handler
                   && g_host->add_frame_handler(g_self, cursor_frame, NULL) == 0;
    g_host->log(g_self, "wowbg3-early: cursor watch %s (gEngine %s, CursorControl %s, InputManager %s)", ok ? "on" : "off (no frame handler)",
                g_eng_p ? "found" : "not found", g_cc_p ? "found" : "not found", g_in_p ? "found" : "not found");
}
/* -[NSCursor initWithImage:hotSpot:] counted, as hook_create counts SDL's cursors made after the plugin loaded. */
static IMP real_cursor_init;
static id h_cursor_init(id self, SEL cmd, id img, CGPoint hot) {
    __atomic_add_fetch(&created_after_load, 1, __ATOMIC_RELAXED);
    return ((id (*)(id, SEL, id, CGPoint))real_cursor_init)(self, cmd, img, hot);
}
static int swap_method(const char* cname, const char* sname, IMP hook, IMP* original) {
    Class c = objc_getClass(cname);
    Method m = c ? class_getInstanceMethod(c, sel_registerName(sname)) : NULL;
    if (m == NULL) return 0;
    *original = method_setImplementation(m, hook);
    return *original != NULL;
}
#else
static SDL_Cursor* hook_create(SDL_Surface* s, int hx, int hy) {
    created_after_load++;
    return real_create(s, hx, hy);
}
#endif

#ifdef _WIN32
/* bg3.exe's import table slot for SDL2.dll's `name`. Windows binds every import at load, so the slot already holds
 * SDL's function: that is the original. */
static int take_slot(const char* name, void* hook, void** original, int* was_bound) {
    unsigned char* base = (unsigned char*)GetModuleHandleW(NULL);
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    IMAGE_DATA_DIRECTORY d = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (d.VirtualAddress == 0) return 0;
    for (IMAGE_IMPORT_DESCRIPTOR* imp = (IMAGE_IMPORT_DESCRIPTOR*)(base + d.VirtualAddress); imp->Name; imp++) {
        if (_stricmp((const char*)(base + imp->Name), "SDL2.dll") != 0) continue;
        IMAGE_THUNK_DATA* names = (IMAGE_THUNK_DATA*)(base + (imp->OriginalFirstThunk ? imp->OriginalFirstThunk : imp->FirstThunk));
        IMAGE_THUNK_DATA* slots = (IMAGE_THUNK_DATA*)(base + imp->FirstThunk);
        for (; names->u1.AddressOfData; names++, slots++) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
            IMAGE_IMPORT_BY_NAME* ibn = (IMAGE_IMPORT_BY_NAME*)(base + names->u1.AddressOfData);
            if (strcmp((const char*)ibn->Name, name) != 0) continue;
            void** p = (void**)&slots->u1.Function;
            DWORD old;
            if (!VirtualProtect(p, sizeof *p, PAGE_READWRITE, &old)) return 0;
            *original = __atomic_load_n(p, __ATOMIC_ACQUIRE);
            __atomic_store_n(p, hook, __ATOMIC_RELEASE);
            VirtualProtect(p, sizeof *p, old, &old);
            *was_bound = 1;
            return *original != NULL;
        }
    }
    return 0;
}
#elif !defined(__APPLE__)
static int take_slot(const char* name, void* hook, void** original, int* was_bound) {
    struct slot_query q = {name, 0, 0, 0, 0};
    dl_iterate_phdr(find_slot, &q);
    if (q.slot == 0) return 0;
    void** p = (void**)q.slot;
    void* now = __atomic_load_n(p, __ATOMIC_ACQUIRE);
    /* Lazily bound: the slot points back into BG3's own PLT until the first call. */
    *was_bound = !((uintptr_t)now >= q.lo && (uintptr_t)now < q.hi);
    *original = g_host->sdl_function(name);
    if (*original == NULL) return 0;
    __atomic_store_n(p, hook, __ATOMIC_RELEASE);
    return 1;
}
#endif

void cursor_init(const bg3le_host* host, bg3le_plugin* self, const char* dir) {
    g_host = host; g_self = self;
    snprintf(g_dir, sizeof g_dir, "%s", dir);
#ifdef __APPLE__
    real_set = mac_set;
    const int okc = swap_method("NSCursor", "initWithImage:hotSpot:", (IMP)h_cursor_init, &real_cursor_init);
    const int oks = swap_method("LSMTLView", "setCursor:", (IMP)h_view_set, &real_view_set);
    host->log(self, "wowbg3-early: -[NSCursor initWithImage:hotSpot:] %s (counted), BG3's -[LSMTLView setCursor:] %s",
              okc ? "hooked" : "not found", oks ? "hooked" : "not found: no WoW cursors");
    cursor_watch_start();
#else
    int bound_create = 0, bound_set = 0;
    int okc = take_slot("SDL_CreateColorCursor", (void*)hook_create, (void**)&real_create, &bound_create);
    int oks = take_slot("SDL_SetCursor", (void*)hook_set, (void**)&real_set, &bound_set);
    host->log(self, "wowbg3-early: BG3's SDL_CreateColorCursor %s (%s), SDL_SetCursor %s (%s)",
              okc ? "hooked" : "not found", bound_create ? "already called: cursors exist" : "not called yet",
              oks ? "hooked" : "not found", bound_set ? "already called" : "not called yet");
#endif
}

unsigned cursor_created_after_load(void) { return created_after_load; }
unsigned cursor_swaps(void) { return swaps; }
