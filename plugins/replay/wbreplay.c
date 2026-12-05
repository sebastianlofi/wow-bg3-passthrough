// wbreplay: reads a frame recording (tools/wbtest/RECORDING.md).
//
//   wbreplay --dump RECORDING       every record as one line of text (ids as recorded); exit 0 when all were read
//   wbreplay --null RECORDING       the stream run on a backend that does nothing: every id resolves, every blob is
//                                   there and is what its name says
//
// This program has no GPU in it. Running a recording on a real backend is the host half's work, built into the
// render plugin's own code for each backend (Vulkan: the layer with its replay entry, see RECORDING.md); it uses
// the same reader (wbreplay_core.inc.c).
#include <stdio.h>
#define WBREPLAY_LOG(...) (fprintf(stderr, __VA_ARGS__), fputc('\n', stderr))
#define WBREC_NULL_BACKEND
#include "wbreplay_core.inc.c"

// The host half over the null backend: BG3's objects are numbers too.
static void rp_shader(wb_shader* s, WbShaderText* t) { (void)s; (void)t; }
static wb_pipe rp_pipe_make(const wb_gpu* G, const wb_pipe_desc* d) { return G->pipe_make(d); }
static void rp_set_write(const wb_gpu* G, wb_set s, const wb_write* w, uint32_t n) { G->set_write(s, w, n); }
static void rp_pass_begin(const wb_gpu* G, wb_cmd c, const wb_attach* color, uint32_t ncolor, const wb_attach* depth) { G->pass_begin(c, color, ncolor, depth); }
static wb_cmd rp_cmd_make(const wb_gpu* G, uint64_t q) { return G->cmd_make(q); }
static int rp_cmd_submit(const wb_gpu* G, uint64_t q, wb_cmd c, wb_fence f) { return G->cmd_submit(q, c, f); }
static int rp_present_submit(const wb_gpu* G, uint64_t p, wb_cmd c, wb_fence f) { return G->present_submit(p, c, f); }
static void rp_cmd_begin_present(const wb_gpu* G, wb_cmd c, uint64_t p) { G->cmd_begin_present(c, p); }
static wb_view rp_host_view(const wb_gpu* G, uint64_t h, uint32_t mip, uint32_t layer) { return G->host_view(h, mip, layer); }
static void rp_copy_host_img_buf(const wb_gpu* G, wb_cmd c, uint64_t h, uint32_t st, wb_buf dst, uint64_t off, uint32_t w, uint32_t hgt) { G->copy_host_img_buf(c, h, st, dst, off, w, hgt); }
static void rp_copy_host_img(const wb_gpu* G, wb_cmd c, uint64_t h, uint32_t st, wb_img dst, uint32_t w, uint32_t hgt) { G->copy_host_img(c, h, st, dst, w, hgt); }
static void rp_host_fill(const wb_gpu* G, wb_cmd c, uint64_t h, uint32_t st, const float* rgba, wb_img pic, const int32_t* src, const int32_t* dst) { G->host_fill(c, h, st, rgba, pic, src, dst); }
static void rp_copy_buf_host_img(const wb_gpu* G, wb_cmd c, wb_buf src, uint64_t h, uint32_t st, uint32_t w, uint32_t hgt) { G->copy_buf_host_img(c, src, h, st, w, hgt); }
static void rp_copy_host_buf(const wb_gpu* G, wb_cmd c, uint64_t src, uint64_t soff, wb_buf dst, uint64_t doff, uint64_t bytes) { G->copy_host_buf(c, src, soff, dst, doff, bytes); }
static void rp_copy_buf_host(const wb_gpu* G, wb_cmd c, wb_buf src, uint64_t soff, uint64_t dst, uint64_t doff, uint64_t bytes) { G->copy_buf_host(c, src, soff, dst, doff, bytes); }
static void rp_host_state(const wb_gpu* G, wb_cmd c, uint64_t h, uint32_t st, wb_state to, int back) { G->host_state(c, h, st, to, back); }
static void rp_host_restore(const wb_gpu* G, wb_cmd c) { G->host_restore(c); }
static void rp_host_restore_compute(const wb_gpu* G, wb_cmd c) { G->host_restore_compute(c); }
static void rp_copy_host_img_regions(const wb_gpu* G, wb_cmd c, uint64_t h, uint32_t st, wb_buf dst, const wb_region* r, uint32_t n) { G->copy_host_img_regions(c, h, st, dst, r, n); }
static void rp_copy_img_host(const wb_gpu* G, wb_cmd c, wb_img src, uint64_t h, uint32_t st, uint32_t w, uint32_t hgt) { G->copy_img_host(c, src, h, st, w, hgt); }
static wb_buf rp_buf_wrap(const wb_gpu* G, void* p, uint64_t bytes, uint32_t use) { (void)p; return G->buf_make(bytes, use); }
// Recorder records: BG3's objects get numbers as they are first named; nothing to run.
static int rp_x(uint32_t n, WbR* r, const wb_gpu* G) { (void)r; (void)G; return n < WBX_COUNT; }
// In the null run a host id resolves to itself: any number will do for a backend that does nothing.
static uint64_t null_host_ids;

int main(int argc, char** argv) {
    if (argc != 3 || (strcmp(argv[1], "--dump") && strcmp(argv[1], "--null"))) {
        fprintf(stderr, "usage: wbreplay --dump RECORDING | wbreplay --null RECORDING\n");
        return 2;
    }
    (void)null_host_ids;
    const int dump = !strcmp(argv[1], "--dump");
    const int rc = rp_run(argv[2], dump ? NULL : &wb_gpu_null, dump ? stdout : NULL);
    fprintf(stderr, "wbreplay: %llu records, %llu unreadable, %llu blobs missing\n", (unsigned long long)g_rp.records, (unsigned long long)g_rp.unknown, (unsigned long long)g_rp.missing_blobs);
    return rc;
}
