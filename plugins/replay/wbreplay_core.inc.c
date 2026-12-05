// wbreplay_core.inc.c: the reader of a frame recording (tools/wbtest/RECORDING.md), the same on every system.
// It reads frame.wbrec record by record and runs each on a backend of the GPU table through rp_call (generated,
// plugins/gpu/wowbg3_gpu_rec_gen.h). What names one of BG3's own objects goes to the host half of the replay, the
// rp_* functions the includer provides (one set per backend: BG3's images, views, passes and command contexts are
// stand-ins the replay makes itself):
//
//   rp_pipe_make, rp_set_write, rp_pass_begin, rp_cmd_make, rp_cmd_submit, rp_present_submit, rp_cmd_begin_present,
//   rp_host_view, rp_copy_host_img_buf, rp_copy_host_img, rp_host_fill, rp_copy_buf_host_img, rp_copy_host_buf,
//   rp_copy_buf_host, rp_copy_img_host, rp_host_state, rp_host_restore, rp_host_restore_compute, rp_copy_host_img_regions, rp_buf_wrap
//   rp_x(n, reader, G)        a recorder record (WBX_*): 1 handled, 0 this build cannot
//   rp_shader(shader, text)   the build's own shader of that name in place of the recorded bytes, where it has one
//
// The includer defines WBREPLAY_LOG(fmt, ...) and includes <stdio.h> first.
#include "../gpu/wowbg3_gpu_wbrec.h"

enum { RK_NONE, RK_BUF, RK_IMG, RK_VIEW, RK_SAMPLER, RK_LAYOUT, RK_PIPE, RK_SET, RK_CMD, RK_FENCE, RK_QUERY, RK_HOST };
static const char* const rp_kind_names[] = {"none", "buf", "img", "view", "sampler", "layout", "pipe", "set", "cmd", "fence", "query", "host"};
typedef struct { uint64_t real; uint8_t kind; } RpObj;
static struct {
    char dir[512];
    int dump;                               // ids stay ids; nothing is run
    RpObj* own; uint64_t nown;              // by id (ids count from 1)
    RpObj* host; uint64_t nhost;            // BG3's objects: by the id's low bits
    uint64_t records, unknown, missing_blobs;
    struct { uint8_t sha[20]; void* p; size_t n; }* blob; uint32_t nblob, blob_cap;
} g_rp;

// ---- ids
static RpObj* rp_obj(uint64_t id, int make) {
    const int host = (id & WBREC_HOST) != 0;
    const uint64_t i = id & ~WBREC_HOST;
    RpObj** arr = host ? &g_rp.host : &g_rp.own;
    uint64_t* n = host ? &g_rp.nhost : &g_rp.nown;
    if (!i || i > (1u << 24)) return NULL;
    if (i >= *n) {
        if (!make) return NULL;
        uint64_t nn = *n ? *n : 256;
        while (nn <= i) nn *= 2;
        RpObj* na = (RpObj*)realloc(*arr, nn * sizeof(RpObj));
        if (!na) return NULL;
        memset(na + *n, 0, (nn - *n) * sizeof(RpObj));
        *arr = na; *n = nn;
    }
    return &(*arr)[i];
}
static void rp_bind(uint64_t id, uint8_t kind, uint64_t real) {
    RpObj* o = rp_obj(id, 1);
    if (o) { o->real = real; o->kind = kind; }
    if (!real && !g_rp.dump) WBREPLAY_LOG("replay: %s %llx was not made by this backend", rp_kind_names[kind], (unsigned long long)id);
}
static uint64_t wbx_in(uint64_t id) {
    if (g_rp.dump || !id) return id;
    RpObj* o = rp_obj(id, 0);
    return o ? o->real : 0;
}
static uint64_t wbx_out(uint64_t real) { return real; }                                    // the writer's direction, unused here
static void wbx_blob_out(const void* p, size_t n, uint8_t sha[20]) { (void)p; (void)n; (void)sha; }
static const char* wbx_shader_name(const uint32_t* spv) { (void)spv; return ""; }

// ---- blobs: read once, kept until the replay ends (descs point into them)
static const void* wbx_blob_in(const uint8_t sha[20], size_t* n) {
    for (uint32_t i = 0; i < g_rp.nblob; i++) if (!memcmp(g_rp.blob[i].sha, sha, 20)) { *n = g_rp.blob[i].n; return g_rp.blob[i].p; }
    char hex[41], path[640];
    wbsha_hex(sha, hex);
    snprintf(path, sizeof path, "%s/blobs/%s", g_rp.dir, hex);
    FILE* f = fopen(path, "rb");
    if (!f) { g_rp.missing_blobs++; WBREPLAY_LOG("replay: blob %s is not in the recording", hex); return NULL; }
    fseek(f, 0, SEEK_END);
    const long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    void* p = malloc(size > 0 ? (size_t)size : 1);
    if (!p || fread(p, 1, (size_t)size, f) != (size_t)size) { fclose(f); free(p); g_rp.missing_blobs++; return NULL; }
    fclose(f);
    uint8_t check[20];
    wbsha(p, (size_t)size, check);
    if (memcmp(check, sha, 20)) { WBREPLAY_LOG("replay: blob %s does not hold what its name says", hex); free(p); g_rp.missing_blobs++; return NULL; }
    if (g_rp.nblob == g_rp.blob_cap) {
        const uint32_t nc = g_rp.blob_cap ? g_rp.blob_cap * 2 : 64;
        void* nb = realloc(g_rp.blob, nc * sizeof *g_rp.blob);
        if (!nb) { free(p); return NULL; }
        g_rp.blob = nb; g_rp.blob_cap = nc;
    }
    memcpy(g_rp.blob[g_rp.nblob].sha, sha, 20); g_rp.blob[g_rp.nblob].p = p; g_rp.blob[g_rp.nblob].n = (size_t)size; g_rp.nblob++;
    *n = (size_t)size;
    return p;
}

// The host half (see the top of this file).
static void rp_shader(wb_shader* s, WbShaderText* t);
static wb_pipe rp_pipe_make(const wb_gpu* G, const wb_pipe_desc* d);
static void rp_set_write(const wb_gpu* G, wb_set s, const wb_write* w, uint32_t n);
static void rp_pass_begin(const wb_gpu* G, wb_cmd c, const wb_attach* color, uint32_t ncolor, const wb_attach* depth);
static wb_cmd rp_cmd_make(const wb_gpu* G, uint64_t host_queue);
static int rp_cmd_submit(const wb_gpu* G, uint64_t host_queue, wb_cmd c, wb_fence f);
static int rp_present_submit(const wb_gpu* G, uint64_t present, wb_cmd c, wb_fence f);
static void rp_cmd_begin_present(const wb_gpu* G, wb_cmd c, uint64_t present);
static wb_view rp_host_view(const wb_gpu* G, uint64_t h, uint32_t mip, uint32_t layer);
static void rp_copy_host_img_buf(const wb_gpu* G, wb_cmd c, uint64_t h, uint32_t api_state, wb_buf dst, uint64_t off, uint32_t w, uint32_t hgt);
static void rp_copy_host_img(const wb_gpu* G, wb_cmd c, uint64_t h, uint32_t api_state, wb_img dst, uint32_t w, uint32_t hgt);
static void rp_host_fill(const wb_gpu* G, wb_cmd c, uint64_t h, uint32_t api_state, const float* rgba, wb_img pic, const int32_t* src, const int32_t* dst);
static void rp_copy_buf_host_img(const wb_gpu* G, wb_cmd c, wb_buf src, uint64_t h, uint32_t api_state, uint32_t w, uint32_t hgt);
static void rp_copy_host_buf(const wb_gpu* G, wb_cmd c, uint64_t src, uint64_t soff, wb_buf dst, uint64_t doff, uint64_t bytes);
static void rp_copy_buf_host(const wb_gpu* G, wb_cmd c, wb_buf src, uint64_t soff, uint64_t dst, uint64_t doff, uint64_t bytes);
static void rp_host_state(const wb_gpu* G, wb_cmd c, uint64_t h, uint32_t api_state, wb_state st, int back);
static void rp_host_restore(const wb_gpu* G, wb_cmd c);
static void rp_host_restore_compute(const wb_gpu* G, wb_cmd c);
static void rp_copy_host_img_regions(const wb_gpu* G, wb_cmd c, uint64_t h, uint32_t api_state, wb_buf dst, const wb_region* r, uint32_t n);
static void rp_copy_img_host(const wb_gpu* G, wb_cmd c, wb_img src, uint64_t h, uint32_t api_state, uint32_t w, uint32_t hgt);
static wb_buf rp_buf_wrap(const wb_gpu* G, void* p, uint64_t bytes, uint32_t use);
static int rp_x(uint32_t n, WbR* r, const wb_gpu* G);

#define WBREC_READER
#include "../gpu/wowbg3_gpu_rec_gen.h"

// A recorder record printed (dump): ids as they are.
static void rp_x_dump(uint32_t n, WbR* r, FILE* out) {
    fprintf(out, "%s", n < WBX_COUNT ? wbrec_x_names[n] : "X?");
    switch (n) {
    case WBX_HOST_PASS: {
        const uint64_t c = wbr_u64(r);
        const uint32_t n = wbr_u32(r);
        fprintf(out, " c=%llx targets %u", (unsigned long long)c, n);
        for (uint32_t i = 0; i < n && i < 8; i++) { const uint64_t img = wbr_u64(r); fprintf(out, " [%llx state %u]", (unsigned long long)img, wbr_u32(r)); }
        const uint32_t w = wbr_u32(r), h = wbr_u32(r);
        fprintf(out, " %ux%u", w, h);
        break; }
    case WBX_HOST_PASS_END: case WBX_SUBMIT: case WBX_PRESENT:
        fprintf(out, " %llx", (unsigned long long)wbr_u64(r));
        break;
    case WBX_TAP: {
        const uint32_t tap = wbr_u32(r);
        const uint64_t id = wbr_u64(r);
        const uint32_t mip = wbr_u32(r), layer = wbr_u32(r);
        char label[128];
        wbr_str(r, label, sizeof label);
        fprintf(out, " %u id=%llx mip %u layer %u %s", tap, (unsigned long long)id, mip, layer, label);
        break; }
    case WBX_HOST_VIEW: {
        const uint64_t v = wbr_u64(r), img = wbr_u64(r);
        fprintf(out, " view=%llx img=%llx layer %u", (unsigned long long)v, (unsigned long long)img, wbr_u32(r));
        break; }
    default:
        fprintf(out, " (%zu bytes)", r->n);
    }
    fprintf(out, "\n");
}

// The whole file. G NULL with dump: printed only. Returns 0 when every record was read and run.
static int rp_run(const char* dir, const wb_gpu* G, FILE* dump) {
    char path[640];
    snprintf(g_rp.dir, sizeof g_rp.dir, "%s", dir);
    g_rp.dump = G == NULL;
    snprintf(path, sizeof path, "%s/frame.wbrec", dir);
    FILE* f = fopen(path, "rb");
    if (!f) { WBREPLAY_LOG("replay: no %s", path); return 2; }
    WbrecHead head;
    if (fread(&head, sizeof head, 1, f) != 1 || memcmp(head.magic, WBREC_MAGIC, 8) || head.version != WBREC_VERSION) { WBREPLAY_LOG("replay: %s is not a WBREC %u file", path, WBREC_VERSION); fclose(f); return 2; }
    if (head.entries > WBREC_ENTRIES) WBREPLAY_LOG("replay: the recording knows %u table entries, this build %u", head.entries, WBREC_ENTRIES);
    if (dump) fprintf(dump, "WBREC %u entries %u size %ux%u\n", head.version, head.entries, head.width, head.height);
    uint8_t* buf = NULL; size_t cap = 0;
    int rc = 0;
    for (;;) {
        uint32_t h2[2]; uint64_t thread;
        if (fread(h2, 4, 2, f) != 2) break;
        if (fread(&thread, 8, 1, f) != 1) { rc = 3; break; }
        if (h2[1] > cap) { cap = h2[1] + 4096; uint8_t* nb = (uint8_t*)realloc(buf, cap); if (!nb) { rc = 3; break; } buf = nb; }
        if (h2[1] && fread(buf, 1, h2[1], f) != h2[1]) { WBREPLAY_LOG("replay: record %llu is cut short", (unsigned long long)g_rp.records); rc = 3; break; }
        WbR r = {buf, h2[1], 0, 0};
        g_rp.records++;
        int ok;
        if (h2[0] >= WBREC_X) {
            if (dump) { rp_x_dump(h2[0] - WBREC_X, &r, dump); ok = !r.bad; }
            else ok = rp_x(h2[0] - WBREC_X, &r, G);
        } else ok = rp_call(h2[0], &r, G, dump);
        if (ok && !r.bad && r.at != r.n && h2[0] < WBREC_X) { WBREPLAY_LOG("replay: record %llu (%s) has %zu bytes left over", (unsigned long long)g_rp.records, h2[0] < WBREC_ENTRIES ? wbrec_op_names[h2[0]] : "?", r.n - r.at); ok = 0; }
        if (!ok || r.bad) {
            g_rp.unknown++;
            WBREPLAY_LOG("replay: record %llu (op %u, %u bytes) could not be read", (unsigned long long)g_rp.records, h2[0], h2[1]);
            rc = 4;
        }
    }
    free(buf);
    fclose(f);
    if (g_rp.missing_blobs) rc = rc ? rc : 5;
    return rc;
}
