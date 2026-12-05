// wowbg3_gpu_vk_host.inc.c: the Vulkan backend's host_restore, included where the layer's per-thread record of
// BG3's bindings (t_bind_cb, t_pipe, t_set, t_ndyn, t_dyn, t_vb, t_vbo; the ground's t_vs_*) and its pipeline tables
// are visible. After our draws on BG3's command buffer, BG3's state goes back as BG3 set it.
static void vk_host_restore(wb_cmd c) {
    DeviceData* d = vkb_dev();
    VkCommandBuffer cb = (VkCommandBuffer)(uintptr_t)c;
    if (!d) return;
    if (t_bind_cb == WC(cb) && t_pipe) binds_restore(d, cb, 0);  // BG3's descriptor binds exactly as it made them
    // Its graphics pipeline and vertex buffers 0 and 1 (the ones our draws bind), its viewport and scissor.
    if (t_bind_cb == WC(cb)) {
        if (t_pipe) d->CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, (VkPipeline)t_pipe);
        for (uint32_t k = 0; k < 2; k++)
            if (t_vb[k]) { VkBuffer b = (VkBuffer)t_vb[k]; VkDeviceSize o = t_vbo[k]; d->CmdBindVertexBuffers(cb, k, 1, &b, &o); }
    }
    if (t_vs_cb == c) {
        if (t_vs_have & 1) d->CmdSetViewport(cb, 0, 1, &t_vs_vp);
        if (t_vs_have & 2) d->CmdSetScissor(cb, 0, 1, &t_vs_sc);
    }
}
// BG3's compute pipeline and sets, as the layer saw BG3 bind them on this thread.
static void vk_host_restore_compute(wb_cmd c) {
    DeviceData* d = vkb_dev();
    VkCommandBuffer cb = (VkCommandBuffer)(uintptr_t)c;
    if (!d || t_cbind_cb != WC(cb) || !t_cpipe) return;
    d->CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, (VkPipeline)t_cpipe);
    binds_restore(d, cb, 1);  // BG3's compute binds exactly as it made them
}

#include "wowbg3_gpu_host.inc.c"
static int vk_host_state_is(uint32_t api_state, wb_state st) {
    VkImageLayout l; VkPipelineStageFlags sg; VkAccessFlags ac;
    vkb_state(st, &l, &sg, &ac);
    return api_state && (VkImageLayout)(api_state - 1) == l;
}
static int vk_host_restorable(int compute) { return compute ? t_clayout != 0 : 1; }
