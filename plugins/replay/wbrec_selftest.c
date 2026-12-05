// wbrec_selftest: the recorder without a GPU. A backend that does nothing, the recording proxy in front of it, and
// the calls a small frame of the layer makes: objects made before the recording (the preamble), a pass of the
// layer's own, a draw inside a pass of BG3's, a compute step, a present. Writes ROOT/selftest/ for wbreplay to read.
//   wbrec_selftest ROOT
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../gpu/wowbg3_gpu.h"
#define WBREC_LOG(...) (fprintf(stderr, __VA_ARGS__), fputc('\n', stderr))
#include "../gpu/wowbg3_gpu_wbrec.h"
#define WBREC_NULL_BACKEND
#include "../gpu/wowbg3_gpu_rec_gen.h"
#define GPU (&wb_gpu_null)
#include "../gpu/wowbg3_gpu_rec.inc.c"

static const uint32_t demo_vert[] = {0x07230203, 1, 2, 3, 4}, demo_frag[] = {0x07230203, 5, 6, 7}, demo_comp[] = {0x07230203, 8, 9};
static const struct { const uint32_t* spv; const char* name; } names[] = {{demo_vert, "demo_vert"}, {demo_frag, "demo_frag"}, {demo_comp, "demo_comp"}};

int main(int argc, char** argv) {
    if (argc != 2) { fprintf(stderr, "usage: wbrec_selftest ROOT\n"); return 2; }
    const uint64_t BG3_QUEUE = 0x7f00aa00, BG3_CMD = 0x7f00bb00, BG3_GBUF = 0x7f00cc00, BG3_DEPTH = 0x7f00cc40, BG3_VIEW = 0x7f00dd00, BG3_PASS = 0x7f00ee00, BG3_PIC = 0x7f00ff00;
    wbrec_names(names, 3);
    setenv("WOWBG3_WBREC", argv[1], 1);                    // as the layer's own start reads it, at the first call
    if (GPU == &wb_gpu_null) { fprintf(stderr, "the proxy is not in front\n"); return 1; }
    // Made at start-up, long before any recording.
    const wb_binding b[2] = {{0, WB_BIND_UNIFORM, WB_STAGE_FRAGMENT, 1}, {1, WB_BIND_TEXTURE_SAMPLER, WB_STAGE_FRAGMENT, 1}};
    const wb_layout_desc ld = {b, 2, 64, WB_STAGE_FRAGMENT};
    const wb_layout layout = GPU->layout_make(&ld);
    const wb_buf ubo = GPU->buf_make(256, WB_BUF_UNIFORM | WB_BUF_HOST);
    const wb_img_desc id = {960, 540, 1, 1, 1, 1, WB_FMT_RGBA16F, WB_USE_COLOR | WB_USE_SAMPLED};
    const wb_img img = GPU->img_make(&id);
    const wb_view view = GPU->view_make(img, WB_FMT_RGBA16F, 0, 0);
    const wb_img gone = GPU->img_make(&id);
    GPU->img_free(gone);                                   // not in the preamble
    const wb_sampler samp = GPU->sampler_make(1, 1);
    const wb_set set = GPU->set_make(layout);
    wb_write w[2] = {{.binding = 0, .kind = WB_BIND_UNIFORM, .buf = ubo, .range = 256}, {.binding = 1, .kind = WB_BIND_TEXTURE_SAMPLER, .host_view = BG3_VIEW, .api_state = 6, .sampler = samp}};
    GPU->set_write(set, w, 2);
    w[1].view = view; w[1].host_view = 0; w[1].api_state = 0;
    GPU->set_write(set, &w[1], 1);                         // the same binding again: the preamble holds the last
    const wb_vattr at = {0, 0, 0, WB_FMT_RGB32F};
    const wb_vbuf vb = {0, 12, 0};
    wb_pipe_desc pd = {.vs = {demo_vert, sizeof demo_vert, "vertex text", "main"}, .fs = {demo_frag, sizeof demo_frag, NULL, "main"}, .attrs = &at, .nattrs = 1, .vbufs = &vb, .nvbufs = 1,
                       .topo = WB_TOPO_TRIANGLES, .depth_test = 1, .depth_cmp = WB_CMP_GREATER, .out = {{.write_mask = 0xf}}, .nout = 1, .layout = layout,
                       .target = {.color = {WB_FMT_RGBA16F}, .ncolor = 1, .depth = WB_FMT_NONE, .samples = 1}};
    const wb_pipe own_pipe = GPU->pipe_make(&pd);
    pd.target = (wb_target_sig){.host_pass = BG3_PASS}; pd.keep_host_state = 1;
    const wb_pipe host_pipe = GPU->pipe_make(&pd);
    const wb_compute_desc cd = {{demo_comp, sizeof demo_comp, NULL, "main"}, layout};
    const wb_pipe comp = GPU->compute_make(&cd);
    const wb_cmd own_cmd = GPU->cmd_make(BG3_QUEUE);
    const wb_fence fence = GPU->fence_make(1);

    wbrec_arm("selftest");
    wbrec_present(BG3_PIC, 960, 540);                       // the frame begins
    // A draw inside BG3's G-buffer pass.
    const uint64_t targets[2] = {BG3_GBUF, BG3_DEPTH};
    const int32_t after[2] = {2, 3};
    wbrec_host_pass_begin(BG3_CMD, targets, after, 2, 960, 540);
    GPU->bind_pipe((wb_cmd)BG3_CMD, host_pipe);
    GPU->bind_set((wb_cmd)BG3_CMD, layout, 0, set);
    const float push[4] = {1.0f, 0.5f, 0.25f, 2.0f};
    GPU->push((wb_cmd)BG3_CMD, layout, WB_STAGE_FRAGMENT, 0, sizeof push, push);
    GPU->viewport((wb_cmd)BG3_CMD, 0, 0, 960, 540);
    GPU->scissor((wb_cmd)BG3_CMD, 0, 0, 960, 540);
    GPU->draw((wb_cmd)BG3_CMD, 3, 1, 0, 0);
    GPU->host_restore((wb_cmd)BG3_CMD);
    wbrec_host_pass_end(BG3_CMD);
    // A pass of the layer's own on the same command context, then a compute step.
    const wb_attach ca = {.img = img, .view = view, .fmt = WB_FMT_RGBA16F, .w = 960, .h = 540, .samples = 1, .load = WB_LOAD_CLEAR, .store = WB_STORE_KEEP, .clear = {0, 0, 0, 1}, .after = WB_ST_SHADER_READ};
    GPU->pass_begin((wb_cmd)BG3_CMD, &ca, 1, NULL);
    GPU->bind_pipe((wb_cmd)BG3_CMD, own_pipe);
    GPU->bind_vbuf((wb_cmd)BG3_CMD, 0, ubo, 16);
    const uint32_t dyn[1] = {128};
    GPU->bind_set_dyn((wb_cmd)BG3_CMD, layout, 0, set, dyn, 1);
    GPU->draw((wb_cmd)BG3_CMD, 6, 2, 0, 0);
    GPU->pass_end((wb_cmd)BG3_CMD);
    GPU->copy_host_img((wb_cmd)BG3_CMD, BG3_GBUF, 3, img, 960, 540);
    const wb_region rg[2] = {{0, 0, 0, 64, 64, 1}, {16384, 1, 0, 32, 32, 1}};
    GPU->copy_host_img_regions((wb_cmd)BG3_CMD, BG3_GBUF, 3, ubo, rg, 2);
    wbrec_host_submit((wb_cmd)BG3_CMD);
    // Work of the layer's own on the present.
    GPU->cmd_begin_present(own_cmd, BG3_PIC);
    GPU->bind_pipe(own_cmd, comp);
    GPU->bind_set(own_cmd, layout, 0, set);
    GPU->dispatch(own_cmd, 120, 68, 1);
    const float white[4] = {1, 1, 1, 1};
    const int32_t box[4] = {0, 0, 960, 540};
    GPU->host_fill(own_cmd, BG3_PIC, 8, white, img, box, box);
    GPU->fence_reset(fence);
    if (!GPU->present_submit(BG3_PIC, own_cmd, fence)) return 1;
    const wb_img late = GPU->img_make(&id);                // made inside the frame: written where it happens
    GPU->view_free(view);
    (void)late;
    wbrec_present(BG3_PIC, 960, 540);                       // the frame ends
    GPU->draw((wb_cmd)BG3_CMD, 3, 1, 0, 0);                 // after it: not recorded
    return g_wbrec.frames == 1 ? 0 : 1;
}
