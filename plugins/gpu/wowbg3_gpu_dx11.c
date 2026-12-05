// wowbg3_gpu_dx11.c: placeholder DX11 backend (Windows, BG3 in DX11 mode). Not implemented: every entry logs once
// and returns "none", and implemented = 0 makes shared code keep compose off. Never built into a release until
// someone fills it in. The Vulkan backend serves Windows when BG3 runs in Vulkan mode.
#include "wowbg3_gpu.h"
#include <stdio.h>

static void dx11_todo(const char* what) {
    static int said;
    if (!said) { said = 1; fprintf(stderr, "wowbg3 gpu: DX11 backend not implemented (%s); compose off\n", what); }
}
#define TODO_H(name, ...) static uint64_t name(__VA_ARGS__) { dx11_todo(#name); return 0; }
#define TODO_V(name, ...) static void name(__VA_ARGS__) { dx11_todo(#name); }

TODO_H(d_buf_make, uint64_t bytes, uint32_t use)
static void* d_buf_map(wb_buf b) { (void)b; dx11_todo("buf_map"); return NULL; }
TODO_V(d_buf_free, wb_buf b)
TODO_H(d_img_make, const wb_img_desc* d)
TODO_V(d_img_free, wb_img i)
TODO_H(d_view_make, wb_img i, wb_format fmt, uint32_t mip, uint32_t layer)
TODO_V(d_view_free, wb_view v)
TODO_H(d_sampler_make, int linear, int clamp)
TODO_H(d_buf_wrap, void* p, uint64_t bytes, uint32_t use)
TODO_H(d_layout_make, const wb_layout_desc* d)
TODO_H(d_pipe_make, const wb_pipe_desc* d)
TODO_H(d_compute_make, const wb_compute_desc* d)
TODO_V(d_pipe_free, wb_pipe p)
TODO_H(d_set_make, wb_layout l)
TODO_V(d_set_write, wb_set s, const wb_write* w, uint32_t n)
TODO_V(d_bind_pipe, wb_cmd c, wb_pipe p)
TODO_V(d_bind_set, wb_cmd c, wb_layout l, uint32_t index, wb_set s)
TODO_V(d_push, wb_cmd c, wb_layout l, uint32_t stages, uint32_t off, uint32_t bytes, const void* data)
TODO_V(d_bind_vbuf, wb_cmd c, uint32_t binding, wb_buf b, uint64_t off)
TODO_V(d_viewport, wb_cmd c, float x, float y, float w, float h)
TODO_V(d_scissor, wb_cmd c, int32_t x, int32_t y, uint32_t w, uint32_t h)
TODO_V(d_blend_const, wb_cmd c, const float rgba[4])
TODO_V(d_draw, wb_cmd c, uint32_t v, uint32_t i, uint32_t fv, uint32_t fi)
TODO_V(d_dispatch, wb_cmd c, uint32_t x, uint32_t y, uint32_t z)
TODO_V(d_pass_begin, wb_cmd c, const wb_attach* color, uint32_t ncolor, const wb_attach* depth)
TODO_V(d_pass_end, wb_cmd c)
TODO_V(d_barrier_img, wb_cmd c, wb_img i, wb_state from, wb_state to)
TODO_V(d_barrier_buf, wb_cmd c, wb_buf b, wb_state from, wb_state to)
TODO_V(d_copy_img, wb_cmd c, wb_img s, wb_img d, uint32_t w, uint32_t h)
TODO_V(d_copy_img_buf, wb_cmd c, wb_img s, wb_buf d, uint64_t off, uint32_t w, uint32_t h)
TODO_V(d_copy_buf, wb_cmd c, wb_buf s, uint64_t so, wb_buf d, uint64_t dof, uint64_t n)
TODO_V(d_host_restore, wb_cmd c)
TODO_H(d_query_make, uint32_t n)
TODO_V(d_timestamp, wb_cmd c, wb_query q, uint32_t slot, int begin)
static int d_query_read(wb_query q, uint32_t f, uint32_t n, uint64_t* ns) { (void)q; (void)f; (void)n; (void)ns; dx11_todo("query_read"); return 0; }
static wb_cmd d_cmd_make(uint64_t q) { (void)q; dx11_todo("cmd_make"); return 0; }
TODO_V(d_cmd_begin, wb_cmd c)
static int d_cmd_submit(uint64_t q, wb_cmd c, wb_fence f) { (void)q; (void)c; (void)f; dx11_todo("cmd_submit"); return 0; }
static wb_fence d_fence_make(int s) { (void)s; dx11_todo("fence_make"); return 0; }
static int d_fence_wait(wb_fence f, uint64_t t) { (void)f; (void)t; dx11_todo("fence_wait"); return 0; }
TODO_V(d_fence_reset, wb_fence f)
static int d_host_img(uint64_t h, wb_host_img* o) { (void)h; (void)o; dx11_todo("host_img"); return 0; }
TODO_V(d_copy_host_img_buf, wb_cmd c, uint64_t h, uint32_t st, wb_buf dst, uint64_t off, uint32_t w, uint32_t hgt)
TODO_V(d_query_reset, wb_cmd c, wb_query q, uint32_t first, uint32_t n)
TODO_V(d_barrier_all, wb_cmd c, wb_state to)
TODO_V(d_copy_host_img, wb_cmd c, uint64_t h, uint32_t st, wb_img dst, uint32_t w, uint32_t hgt)
static uint32_t d_push_limit(void) { dx11_todo("push_limit"); return 0; }
TODO_V(d_copy_buf_img, wb_cmd c, wb_buf s, wb_img d, uint32_t w, uint32_t hgt)
TODO_V(d_host_fill, wb_cmd c, uint64_t h, uint32_t st, const float rgba[4], wb_img pic, const int32_t src[4], const int32_t dst[4])
TODO_V(d_copy_buf_host_img, wb_cmd c, wb_buf s, uint64_t h, uint32_t st, uint32_t w, uint32_t hgt)
static int d_present_submit(uint64_t p, wb_cmd c, wb_fence f) { (void)p; (void)c; (void)f; dx11_todo("present_submit"); return 0; }
static uint32_t d_host_present_state(void) { return 0; }
TODO_V(d_bind_set_dyn, wb_cmd c, wb_layout l, uint32_t index, wb_set s, const uint32_t* offs, uint32_t n)
TODO_V(d_copy_host_buf, wb_cmd c, uint64_t s, uint64_t so, wb_buf d, uint64_t dof, uint64_t n)
TODO_V(d_copy_buf_host, wb_cmd c, wb_buf s, uint64_t so, uint64_t d, uint64_t dof, uint64_t n)
TODO_V(d_clear_img, wb_cmd c, wb_img i, const float rgba[4])
TODO_V(d_host_state, wb_cmd c, uint64_t h, uint32_t st, wb_state to, int back)
TODO_V(d_host_restore_compute, wb_cmd c)
static uint32_t d_host_sampled_state(void) { return 0; }
TODO_V(d_copy_host_img_regions, wb_cmd c, uint64_t h, uint32_t st, wb_buf d, const wb_region* r, uint32_t n)
static int d_host_bound(wb_cmd c, int k) { (void)c; (void)k; return 0; }
static uint64_t d_host_pipe(int k) { (void)k; return 0; }
static uint64_t d_host_shader(int k, wb_stage s) { (void)k; (void)s; return 0; }
static uint64_t d_host_set(int k, uint32_t s) { (void)k; (void)s; return 0; }
static int d_host_slot(int k, uint32_t s, uint32_t b, wb_host_slot* o) { (void)k; (void)s; (void)b; (void)o; return 0; }
static const uint8_t* d_host_buf_bytes(uint64_t b, uint64_t o, uint64_t* l) { (void)b; (void)o; (void)l; return NULL; }
static uint64_t d_host_view_img(uint64_t v) { (void)v; return 0; }
static uint32_t d_host_view_layer(uint64_t v) { (void)v; return 0; }
static int d_host_state_is(uint32_t a, wb_state s) { (void)a; (void)s; return 1; }
static int d_host_restorable(int k) { (void)k; return 0; }
TODO_V(d_cmd_begin_present, wb_cmd c, uint64_t present)
static int d_present_waits(void) { return 0; }
static uint64_t d_host_img_as_view(uint64_t i) { (void)i; return 0; }
TODO_V(d_blit_img, wb_cmd c, wb_img s, wb_img d, uint32_t w, uint32_t hgt)
static int d_storage_rw_ok(wb_format f) { (void)f; return 0; }
static int d_host_cmd_final(wb_cmd c) { (void)c; return 0; }
static void d_copy_img_host(wb_cmd c, wb_img s, uint64_t h, uint32_t st, uint32_t w, uint32_t hgt) { (void)c; (void)s; (void)h; (void)st; (void)w; (void)hgt; }
static wb_view d_host_view(uint64_t h, uint32_t m, uint32_t l) { (void)h; (void)m; (void)l; dx11_todo("host_view"); return 0; }

const wb_gpu wb_gpu_dx11 = {
    "dx11", 0,
    d_buf_make, d_buf_map, d_buf_free, d_img_make, d_img_free, d_view_make, d_view_free, d_sampler_make, d_buf_wrap,
    d_layout_make, d_pipe_make, d_compute_make, d_pipe_free, d_set_make, d_set_write,
    d_bind_pipe, d_bind_set, d_push, d_bind_vbuf, d_viewport, d_scissor, d_blend_const, d_draw, d_dispatch, d_pass_begin, d_pass_end,
    d_barrier_img, d_barrier_buf, d_copy_img, d_copy_img_buf, d_copy_buf, d_host_restore, d_query_make, d_timestamp, d_query_read,
    d_cmd_make, d_cmd_begin, d_cmd_submit, d_fence_make, d_fence_wait, d_fence_reset,
    d_host_img, d_host_view, d_copy_host_img_buf, d_query_reset, d_barrier_all, d_copy_host_img, d_push_limit, d_copy_buf_img, d_host_fill, d_copy_buf_host_img, d_present_submit, d_host_present_state, d_bind_set_dyn, d_copy_host_buf, d_copy_buf_host, d_clear_img, d_host_state, d_host_restore_compute,
    d_host_sampled_state, d_copy_host_img_regions,
    d_host_bound, d_host_pipe, d_host_shader, d_host_set, d_host_slot, d_host_buf_bytes, d_host_view_img, d_host_view_layer, d_host_state_is, d_host_restorable, d_cmd_begin_present, d_present_waits, d_host_img_as_view, d_blit_img, d_storage_rw_ok, d_host_cmd_final, d_copy_img_host,
};
