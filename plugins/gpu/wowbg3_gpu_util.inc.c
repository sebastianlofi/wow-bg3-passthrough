// wowbg3_gpu_util.inc.c: small helpers on top of the GPU layer's table, the same for every backend. Included after
// the backend (GPU is the table in use).

// A buffer the layer keeps and grows: made again only when it has to be larger.
typedef struct { wb_buf b; uint64_t size; } WBuf;
static void wbuf_free(WBuf* w) {
    if (w->b) GPU->buf_free(w->b);
    w->b = 0; w->size = 0;
}
static int wbuf_fit(WBuf* w, uint64_t bytes, uint32_t use) {
    if (w->b && w->size >= bytes) return 1;
    wbuf_free(w);
    if (!(w->b = GPU->buf_make(bytes, use))) return 0;
    w->size = bytes;
    return 1;
}
// Its bytes, for a host-visible one (NULL otherwise).
static void* wbuf_map(const WBuf* w) { return w->b ? GPU->buf_map(w->b) : NULL; }

// An image of ours with a view of the whole of it (one mip, one layer).
typedef struct { wb_img img; wb_view view; } WImg;
static void wimg_free(WImg* i) {
    if (i->view) GPU->view_free(i->view);
    if (i->img) GPU->img_free(i->img);
    i->img = 0; i->view = 0;
}
static int wimg_make(WImg* i, wb_format f, uint32_t w, uint32_t h, uint32_t usage) {
    const wb_img_desc d = {.w = w, .h = h, .depth = 1, .mips = 1, .layers = 1, .samples = 1, .fmt = f, .usage = usage};
    if (!(i->img = GPU->img_make(&d))) return 0;
    if (!(i->view = GPU->view_make(i->img, f, 0, 0))) { wimg_free(i); return 0; }
    return 1;
}

// A command context, a fence and a mapped buffer of ours on one of BG3's queues (host_queue as in cmd_make), for a
// copy the caller records, submits and waits for; one caller at a time (the present).
typedef struct { uint64_t hq; wb_cmd cmd; wb_fence fence; WBuf buf; } WStage;
static WStage g_wstage[4];
static WStage* wstage_for(uint64_t hq, uint64_t bytes) {
    WStage* s = NULL;
    if (!hq) return NULL;
    for (int i = 0; i < 4 && !s; i++) if (g_wstage[i].hq == hq) s = &g_wstage[i];
    if (!s) {
        for (int i = 0; i < 4 && !s; i++) if (!g_wstage[i].hq) s = &g_wstage[i];
        if (!s) return NULL;
        const wb_cmd c = GPU->cmd_make(hq);
        const wb_fence f = c ? GPU->fence_make(0) : 0;
        if (!c || !f) return NULL;
        *s = (WStage){hq, c, f, {0, 0}};
    }
    return wbuf_fit(&s->buf, bytes, WB_BUF_COPY_DST | WB_BUF_HOST) ? s : NULL;
}
// Its recorded copy submitted and waited for (2 s). 1: done, the bytes are in wbuf_map(&s->buf).
static int wstage_run(WStage* s) {
    GPU->fence_reset(s->fence);
    return GPU->cmd_submit(s->hq, s->cmd, s->fence) && GPU->fence_wait(s->fence, 2000000000ull);
}
// The device goes: the buffers are freed and the entries forgotten (their command contexts and fences go with it).
static void wstage_gone(void) {
    for (int i = 0; i < 4; i++) { wbuf_free(&g_wstage[i].buf); g_wstage[i] = (WStage){0}; }
}

// The bytes of the buffer BG3 has bound at a binding of one of its sets, where the CPU can see at least `need` of
// them (NULL otherwise).
static const uint8_t* host_slot_bytes(int compute, uint32_t set, uint32_t binding, uint64_t need) {
    wb_host_slot s;
    uint64_t left = 0;
    if (!GPU->host_slot(compute, set, binding, &s) || !s.res) return NULL;
    const uint8_t* p = GPU->host_buf_bytes(s.res, s.off, &left);
    return p && left >= need ? p : NULL;
}

// A depth texel of BG3's: its bytes in a copy of the image, and its value.
static int wb_depth_bytes(wb_format f) { return f == WB_FMT_D16 ? 2 : 4; }
static float wb_depth_value(wb_format f, const uint8_t* p) {
    if (f == WB_FMT_D32F || f == WB_FMT_D32F_S8) { float v; memcpy(&v, p, 4); return v; }
    if (f == WB_FMT_D16) { uint16_t v; memcpy(&v, p, 2); return v / 65535.0f; }
    uint32_t v; memcpy(&v, p, 4); return (float)(v & 0xffffffu) / 16777215.0f;  // D24 in the low bits
}

// Whether an image of BG3's has a format (the table's name for it) and a size.
static int host_img_is(uint64_t h, wb_format f, uint32_t w, uint32_t hgt) {
    wb_host_img i;
    return h && GPU->host_img(h, &i) && i.fmt == f && i.w == w && i.hgt == hgt;
}
// `n` bytes of that buffer copied out; 0 when the CPU cannot see them.
static int host_slot_copy(int compute, uint32_t set, uint32_t binding, void* out, uint64_t n) {
    const uint8_t* p = host_slot_bytes(compute, set, binding, n);
    if (!p) return 0;
    memcpy(out, p, n);
    return 1;
}
// The image of the view BG3 has bound at a binding (0: none, or not known).
static uint64_t host_slot_img(int compute, uint32_t set, uint32_t binding) {
    wb_host_slot s;
    return GPU->host_slot(compute, set, binding, &s) && s.res ? GPU->host_view_img(s.res) : 0;
}
// A binding's image state as the features keep such states: the host's number, -1 unknown (api_state less one).
static int32_t host_slot_lay(const wb_host_slot* s) { return (int32_t)s->api_state - 1; }
