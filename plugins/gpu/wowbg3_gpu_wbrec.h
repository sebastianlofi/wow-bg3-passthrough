// wowbg3_gpu_wbrec.h: the wire format of a frame recording (WBREC 1; tools/wbtest/RECORDING.md), both directions
// side by side: what the recording proxy writes (wowbg3_gpu_rec.inc.c) and what the replay reads
// (plugins/replay/wbreplay.c). A field added to one direction is added to the other on the next line.
//
// The includer provides, before including this file:
//   static uint64_t wbx_out(uint64_t real);                                   a handle as its recording id (writer)
//   static uint64_t wbx_in(uint64_t id);                                      a recording id as a handle (reader)
//   static void wbx_blob_out(const void* p, size_t n, uint8_t sha[20]);       bytes into the blob store (writer)
//   static const void* wbx_blob_in(const uint8_t sha[20], size_t* n);         bytes out of it (reader; NULL: missing)
//   static const char* wbx_shader_name(const uint32_t* spv);                  the SPIR-V array's name, or "" (writer)
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "wowbg3_gpu.h"

#define WBREC_MAGIC "WBREC1\0\0"
#define WBREC_VERSION 1u
#define WBREC_HOST (1ull << 63)          // ids of BG3's own objects
#define WBREC_X 0x1000u                  // recorder records: WBREC_X + n
enum { WBX_HOST_IMG, WBX_HOST_BUF, WBX_OWN_IMG, WBX_OWN_BUF, WBX_HOST_PASS, WBX_HOST_PASS_END, WBX_TAP, WBX_HOST_STATE, WBX_SUBMIT, WBX_PRESENT, WBX_HOST_VIEW, WBX_COUNT };
#define WBI_MAGIC "WBI1"

// ---- SHA-1 (blob names). Public-domain construction, written out for this file.
typedef struct { uint32_t h[5]; uint64_t n; uint8_t buf[64]; uint32_t fill; } WbSha;
static inline uint32_t wbsha_rol(uint32_t v, int s) { return (v << s) | (v >> (32 - s)); }
static inline void wbsha_block(WbSha* s, const uint8_t* p) {
    uint32_t w[80], a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3], e = s->h[4];
    for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[i * 4] << 24 | (uint32_t)p[i * 4 + 1] << 16 | (uint32_t)p[i * 4 + 2] << 8 | p[i * 4 + 3];
    for (int i = 16; i < 80; i++) w[i] = wbsha_rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    for (int i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20) { f = (b & c) | (~b & d); k = 0x5A827999; }
        else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1; }
        else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
        else { f = b ^ c ^ d; k = 0xCA62C1D6; }
        const uint32_t t = wbsha_rol(a, 5) + f + e + k + w[i];
        e = d; d = c; c = wbsha_rol(b, 30); b = a; a = t;
    }
    s->h[0] += a; s->h[1] += b; s->h[2] += c; s->h[3] += d; s->h[4] += e;
}
static inline void wbsha_init(WbSha* s) { s->h[0] = 0x67452301; s->h[1] = 0xEFCDAB89; s->h[2] = 0x98BADCFE; s->h[3] = 0x10325476; s->h[4] = 0xC3D2E1F0; s->n = 0; s->fill = 0; }
static inline void wbsha_add(WbSha* s, const void* data, size_t n) {
    const uint8_t* p = (const uint8_t*)data;
    s->n += n;
    while (n) {
        const size_t take = 64 - s->fill < n ? 64 - s->fill : n;
        memcpy(s->buf + s->fill, p, take); s->fill += (uint32_t)take; p += take; n -= take;
        if (s->fill == 64) { wbsha_block(s, s->buf); s->fill = 0; }
    }
}
static inline void wbsha_done(WbSha* s, uint8_t out[20]) {
    const uint64_t bits = s->n * 8;
    uint8_t pad[72] = {0x80}, len[8];
    for (int i = 0; i < 8; i++) len[i] = (uint8_t)(bits >> (56 - 8 * i));
    wbsha_add(s, pad, (s->fill < 56 ? 56 : 120) - s->fill);
    wbsha_add(s, len, 8);
    for (int i = 0; i < 5; i++) { out[i * 4] = (uint8_t)(s->h[i] >> 24); out[i * 4 + 1] = (uint8_t)(s->h[i] >> 16); out[i * 4 + 2] = (uint8_t)(s->h[i] >> 8); out[i * 4 + 3] = (uint8_t)s->h[i]; }
}
static inline void wbsha(const void* p, size_t n, uint8_t out[20]) { WbSha s; wbsha_init(&s); wbsha_add(&s, p, n); wbsha_done(&s, out); }
static inline void wbsha_hex(const uint8_t sha[20], char out[41]) { for (int i = 0; i < 20; i++) { out[i * 2] = "0123456789abcdef"[sha[i] >> 4]; out[i * 2 + 1] = "0123456789abcdef"[sha[i] & 15]; } out[40] = 0; }

// ---- A record's payload, written and read (little-endian hosts only: x86-64 and arm64).
typedef struct { uint8_t* p; size_t n, cap; int bad; } WbW;
typedef struct { const uint8_t* p; size_t n, at; int bad; } WbR;
static inline void wbw_put(WbW* w, const void* d, size_t n) {
    if (w->n + n > w->cap) {
        size_t cap = w->cap ? w->cap * 2 : 256;
        while (cap < w->n + n) cap *= 2;
        uint8_t* np = (uint8_t*)realloc(w->p, cap);
        if (!np) { w->bad = 1; return; }
        w->p = np; w->cap = cap;
    }
    memcpy(w->p + w->n, d, n); w->n += n;
}
static inline void wbr_get(WbR* r, void* d, size_t n) { if (r->at + n > r->n) { r->bad = 1; memset(d, 0, n); return; } memcpy(d, r->p + r->at, n); r->at += n; }
static inline void wbw_u32(WbW* w, uint32_t v) { wbw_put(w, &v, 4); }
static inline uint32_t wbr_u32(WbR* r) { uint32_t v; wbr_get(r, &v, 4); return v; }
static inline void wbw_u64(WbW* w, uint64_t v) { wbw_put(w, &v, 8); }
static inline uint64_t wbr_u64(WbR* r) { uint64_t v; wbr_get(r, &v, 8); return v; }
static inline void wbw_f32(WbW* w, float v) { wbw_put(w, &v, 4); }
static inline float wbr_f32(WbR* r) { float v; wbr_get(r, &v, 4); return v; }
// A handle: its id in the recording.
static uint64_t wbx_out(uint64_t real);
static uint64_t wbx_in(uint64_t id);
static inline void wbw_h(WbW* w, uint64_t real) { wbw_u64(w, wbx_out(real)); }
static inline uint64_t wbr_h(WbR* r) { return wbx_in(wbr_u64(r)); }
// Bytes by reference into the blob store (20 zero bytes: none).
static void wbx_blob_out(const void* p, size_t n, uint8_t sha[20]);
static const void* wbx_blob_in(const uint8_t sha[20], size_t* n);
static inline void wbw_blob(WbW* w, const void* p, size_t n) {
    uint8_t sha[20] = {0};
    if (p && n) wbx_blob_out(p, n, sha);
    wbw_put(w, sha, 20); wbw_u64(w, p ? n : 0);
}
static inline const void* wbr_blob(WbR* r, size_t* n) {
    uint8_t sha[20], zero[20] = {0};
    wbr_get(r, sha, 20);
    const uint64_t want = wbr_u64(r);
    *n = 0;
    if (!memcmp(sha, zero, 20)) return NULL;
    size_t got = 0;
    const void* p = wbx_blob_in(sha, &got);
    if (!p || got != want) { r->bad = 1; return NULL; }
    *n = got;
    return p;
}
// Short text and small byte runs, inline.
static inline void wbw_str(WbW* w, const char* s) { const uint32_t n = s ? (uint32_t)strlen(s) : 0; wbw_u32(w, n); if (n) wbw_put(w, s, n); }
static inline const char* wbr_str(WbR* r, char* out, size_t cap) {
    const uint32_t n = wbr_u32(r);
    if (n >= cap || r->at + n > r->n) { r->bad = 1; out[0] = 0; return out; }
    wbr_get(r, out, n); out[n] = 0;
    return out;
}
static inline void wbw_f4(WbW* w, const float* f) { wbw_put(w, f, 16); }
static inline void wbr_f4(WbR* r, float* f) { wbr_get(r, f, 16); }
static inline void wbw_i4(WbW* w, const int32_t* v) { wbw_put(w, v, 16); }
static inline void wbr_i4(WbR* r, int32_t* v) { wbr_get(r, v, 16); }

// ---- The table's structs, field by field in declaration order.
static inline void wbw_img_desc(WbW* w, const wb_img_desc* d) {
    wbw_u32(w, d->w); wbw_u32(w, d->h); wbw_u32(w, d->depth); wbw_u32(w, d->mips); wbw_u32(w, d->layers); wbw_u32(w, d->samples); wbw_u32(w, (uint32_t)d->fmt); wbw_u32(w, d->usage);
}
static inline void wbr_img_desc(WbR* r, wb_img_desc* d) {
    d->w = wbr_u32(r); d->h = wbr_u32(r); d->depth = wbr_u32(r); d->mips = wbr_u32(r); d->layers = wbr_u32(r); d->samples = wbr_u32(r); d->fmt = (wb_format)wbr_u32(r); d->usage = wbr_u32(r);
}

#define WBREC_MAX_BINDINGS 64
static inline void wbw_layout_desc(WbW* w, const wb_layout_desc* d) {
    wbw_u32(w, d->n);
    for (uint32_t i = 0; i < d->n; i++) { wbw_u32(w, d->b[i].binding); wbw_u32(w, (uint32_t)d->b[i].kind); wbw_u32(w, d->b[i].stages); wbw_u32(w, d->b[i].count); }
    wbw_u32(w, d->push_bytes); wbw_u32(w, d->push_stages);
}
static inline void wbr_layout_desc(WbR* r, wb_layout_desc* d, wb_binding* store /* WBREC_MAX_BINDINGS */) {
    d->n = wbr_u32(r);
    if (d->n > WBREC_MAX_BINDINGS) { r->bad = 1; d->n = 0; }
    for (uint32_t i = 0; i < d->n; i++) { store[i].binding = wbr_u32(r); store[i].kind = (wb_bind_kind)wbr_u32(r); store[i].stages = wbr_u32(r); store[i].count = wbr_u32(r); }
    d->b = store;
    d->push_bytes = wbr_u32(r); d->push_stages = wbr_u32(r);
}

// A shader: its name (the SPIR-V array's, "" when the recorder has no name for it), SPIR-V, MSL text, entry point.
static const char* wbx_shader_name(const uint32_t* spv);
typedef struct { char name[96]; char entry[32]; } WbShaderText;
static inline void wbw_shader(WbW* w, const wb_shader* s) {
    wbw_str(w, s->spv ? wbx_shader_name(s->spv) : "");
    wbw_blob(w, s->spv, s->spv ? s->spv_bytes : 0);
    wbw_blob(w, s->msl, s->msl ? strlen(s->msl) + 1 : 0);
    wbw_str(w, s->entry);
}
static inline void wbr_shader(WbR* r, wb_shader* s, WbShaderText* t) {
    size_t n = 0;
    wbr_str(r, t->name, sizeof t->name);
    s->spv = (const uint32_t*)wbr_blob(r, &n); s->spv_bytes = n;
    s->msl = (const char*)wbr_blob(r, &n);
    wbr_str(r, t->entry, sizeof t->entry);
    s->entry = t->entry[0] ? t->entry : NULL;
}

static inline void wbw_target_sig(WbW* w, const wb_target_sig* t) {
    wbw_h(w, t->host_pass); wbw_u32(w, t->subpass); wbw_u32(w, t->ncolor);
    for (int i = 0; i < 8; i++) wbw_u32(w, (uint32_t)t->color[i]);
    wbw_u32(w, (uint32_t)t->depth); wbw_u32(w, t->samples);
    for (int i = 0; i < 8; i++) wbw_u32(w, t->api_color[i]);
    wbw_u32(w, t->api_depth);
}
static inline void wbr_target_sig(WbR* r, wb_target_sig* t) {
    t->host_pass = wbr_h(r); t->subpass = wbr_u32(r); t->ncolor = wbr_u32(r);
    for (int i = 0; i < 8; i++) t->color[i] = (wb_format)wbr_u32(r);
    t->depth = (wb_format)wbr_u32(r); t->samples = wbr_u32(r);
    for (int i = 0; i < 8; i++) t->api_color[i] = wbr_u32(r);
    t->api_depth = wbr_u32(r);
}

#define WBREC_MAX_ATTRS 32
typedef struct { WbShaderText vs, fs; wb_vattr attrs[WBREC_MAX_ATTRS]; wb_vbuf vbufs[WBREC_MAX_ATTRS]; } WbPipeStore;
static inline void wbw_pipe_desc(WbW* w, const wb_pipe_desc* d) {
    wbw_shader(w, &d->vs); wbw_shader(w, &d->fs);
    wbw_u32(w, d->nattrs);
    for (uint32_t i = 0; i < d->nattrs; i++) { wbw_u32(w, d->attrs[i].location); wbw_u32(w, d->attrs[i].binding); wbw_u32(w, d->attrs[i].offset); wbw_u32(w, (uint32_t)d->attrs[i].fmt); }
    wbw_u32(w, d->nvbufs);
    for (uint32_t i = 0; i < d->nvbufs; i++) { wbw_u32(w, d->vbufs[i].binding); wbw_u32(w, d->vbufs[i].stride); wbw_u32(w, (uint32_t)d->vbufs[i].per_instance); }
    wbw_u32(w, (uint32_t)d->topo); wbw_u32(w, (uint32_t)d->cull_back); wbw_u32(w, (uint32_t)d->front_ccw);
    wbw_u32(w, (uint32_t)d->depth_test); wbw_u32(w, (uint32_t)d->depth_write); wbw_u32(w, (uint32_t)d->depth_cmp);
    wbw_u32(w, (uint32_t)d->stencil_test); wbw_u32(w, d->stencil_ref); wbw_u32(w, d->stencil_read); wbw_u32(w, d->stencil_write); wbw_u32(w, (uint32_t)d->stencil_cmp);
    wbw_u32(w, d->nout);
    for (uint32_t i = 0; i < d->nout && i < 8; i++) {
        const wb_color_out* o = &d->out[i];
        wbw_u32(w, (uint32_t)o->blend); wbw_u32(w, (uint32_t)o->src_c); wbw_u32(w, (uint32_t)o->dst_c); wbw_u32(w, (uint32_t)o->op_c);
        wbw_u32(w, (uint32_t)o->src_a); wbw_u32(w, (uint32_t)o->dst_a); wbw_u32(w, (uint32_t)o->op_a); wbw_u32(w, o->write_mask);
    }
    wbw_h(w, d->layout); wbw_target_sig(w, &d->target); wbw_u32(w, (uint32_t)d->keep_host_state);
}
static inline void wbr_pipe_desc(WbR* r, wb_pipe_desc* d, WbPipeStore* st) {
    memset(d, 0, sizeof *d);
    wbr_shader(r, &d->vs, &st->vs); wbr_shader(r, &d->fs, &st->fs);
    d->nattrs = wbr_u32(r);
    if (d->nattrs > WBREC_MAX_ATTRS) { r->bad = 1; d->nattrs = 0; }
    for (uint32_t i = 0; i < d->nattrs; i++) { st->attrs[i].location = wbr_u32(r); st->attrs[i].binding = wbr_u32(r); st->attrs[i].offset = wbr_u32(r); st->attrs[i].fmt = (wb_format)wbr_u32(r); }
    d->attrs = st->attrs;
    d->nvbufs = wbr_u32(r);
    if (d->nvbufs > WBREC_MAX_ATTRS) { r->bad = 1; d->nvbufs = 0; }
    for (uint32_t i = 0; i < d->nvbufs; i++) { st->vbufs[i].binding = wbr_u32(r); st->vbufs[i].stride = wbr_u32(r); st->vbufs[i].per_instance = (int)wbr_u32(r); }
    d->vbufs = st->vbufs;
    d->topo = (wb_topo)wbr_u32(r); d->cull_back = (int)wbr_u32(r); d->front_ccw = (int)wbr_u32(r);
    d->depth_test = (int)wbr_u32(r); d->depth_write = (int)wbr_u32(r); d->depth_cmp = (wb_cmp)wbr_u32(r);
    d->stencil_test = (int)wbr_u32(r); d->stencil_ref = (uint8_t)wbr_u32(r); d->stencil_read = (uint8_t)wbr_u32(r); d->stencil_write = (uint8_t)wbr_u32(r); d->stencil_cmp = (wb_cmp)wbr_u32(r);
    d->nout = wbr_u32(r);
    if (d->nout > 8) { r->bad = 1; d->nout = 0; }
    for (uint32_t i = 0; i < d->nout; i++) {
        wb_color_out* o = &d->out[i];
        o->blend = (int)wbr_u32(r); o->src_c = (wb_bf)wbr_u32(r); o->dst_c = (wb_bf)wbr_u32(r); o->op_c = (wb_bop)wbr_u32(r);
        o->src_a = (wb_bf)wbr_u32(r); o->dst_a = (wb_bf)wbr_u32(r); o->op_a = (wb_bop)wbr_u32(r); o->write_mask = (uint8_t)wbr_u32(r);
    }
    d->layout = wbr_h(r); wbr_target_sig(r, &d->target); d->keep_host_state = (int)wbr_u32(r);
}

static inline void wbw_compute_desc(WbW* w, const wb_compute_desc* d) { wbw_shader(w, &d->cs); wbw_h(w, d->layout); }
static inline void wbr_compute_desc(WbR* r, wb_compute_desc* d, WbShaderText* t) { wbr_shader(r, &d->cs, t); d->layout = wbr_h(r); }

static inline void wbw_write(WbW* w, const wb_write* x) {
    wbw_u32(w, x->binding); wbw_u32(w, x->index); wbw_u32(w, (uint32_t)x->kind); wbw_h(w, x->buf); wbw_u64(w, x->off); wbw_u64(w, x->range);
    wbw_h(w, x->view); wbw_h(w, x->sampler); wbw_h(w, x->host_buf); wbw_h(w, x->host_view); wbw_u32(w, x->api_state); wbw_h(w, x->host_sampler);
}
static inline void wbr_write(WbR* r, wb_write* x) {
    x->binding = wbr_u32(r); x->index = wbr_u32(r); x->kind = (wb_bind_kind)wbr_u32(r); x->buf = wbr_h(r); x->off = wbr_u64(r); x->range = wbr_u64(r);
    x->view = wbr_h(r); x->sampler = wbr_h(r); x->host_buf = wbr_h(r); x->host_view = wbr_h(r); x->api_state = wbr_u32(r); x->host_sampler = wbr_h(r);
}
#define WBREC_WRITE_BYTES 80u            // one wb_write on the wire

static inline void wbw_attach(WbW* w, const wb_attach* a) {
    wbw_h(w, a->img); wbw_h(w, a->view); wbw_u32(w, (uint32_t)a->fmt); wbw_u32(w, a->api_format); wbw_u32(w, a->w); wbw_u32(w, a->h); wbw_u32(w, a->samples);
    wbw_u32(w, (uint32_t)a->load); wbw_u32(w, (uint32_t)a->store); wbw_f4(w, a->clear); wbw_u32(w, a->api_state); wbw_u32(w, (uint32_t)a->after);
}
static inline void wbr_attach(WbR* r, wb_attach* a) {
    a->img = wbr_h(r); a->view = wbr_h(r); a->fmt = (wb_format)wbr_u32(r); a->api_format = wbr_u32(r); a->w = wbr_u32(r); a->h = wbr_u32(r); a->samples = wbr_u32(r);
    a->load = (wb_load)wbr_u32(r); a->store = (wb_store)wbr_u32(r); wbr_f4(r, a->clear); a->api_state = wbr_u32(r); a->after = (wb_state)wbr_u32(r);
}

static inline void wbw_region(WbW* w, const wb_region* g) { wbw_u64(w, g->off); wbw_u32(w, g->mip); wbw_u32(w, g->layer); wbw_u32(w, g->w); wbw_u32(w, g->hgt); wbw_u32(w, g->depth); }
static inline void wbr_region(WbR* r, wb_region* g) { g->off = wbr_u64(r); g->mip = wbr_u32(r); g->layer = wbr_u32(r); g->w = wbr_u32(r); g->hgt = wbr_u32(r); g->depth = wbr_u32(r); }

static inline void wbw_host_img(WbW* w, const wb_host_img* i) {
    wbw_u32(w, (uint32_t)i->fmt); wbw_u32(w, i->api_format); wbw_u32(w, i->w); wbw_u32(w, i->hgt); wbw_u32(w, i->depth); wbw_u32(w, i->layers); wbw_u32(w, i->mips); wbw_u32(w, i->samples);
    wbw_u32(w, (uint32_t)i->is_depth); wbw_u32(w, i->id); wbw_u32(w, (uint32_t)i->copy_dst);
}
static inline void wbr_host_img(WbR* r, wb_host_img* i) {
    i->fmt = (wb_format)wbr_u32(r); i->api_format = wbr_u32(r); i->w = wbr_u32(r); i->hgt = wbr_u32(r); i->depth = wbr_u32(r); i->layers = wbr_u32(r); i->mips = wbr_u32(r); i->samples = wbr_u32(r);
    i->is_depth = (int)wbr_u32(r); i->id = wbr_u32(r); i->copy_dst = (int)wbr_u32(r);
}

// ---- A .wbi picture file's header (24 bytes) and the frame file's (32 bytes).
typedef struct { char magic[4]; uint32_t fmt, api_format; uint16_t w, h, depth, layers, mips, samples; } WbiHead;
typedef struct { char magic[8]; uint32_t version, entries, width, height; uint64_t reserved; } WbrecHead;
