// wowbg3_gpu_host.inc.c: the table's questions about BG3's own state that are answered from the layer's record of it
// (its per-thread record of what BG3 bound, its tables of BG3's sets, pipelines, buffers and views), the same for
// every host that keeps that record. Included after the layer's record is declared, by each backend's host half.
// ---- BG3's own state, from the layer's per-thread record and its tables
static int lyr_host_bound(wb_cmd c, int compute) { return (wb_cmd)(uintptr_t)(compute ? t_cbind_cb : t_bind_cb) == c; }
static uint64_t lyr_host_pipe(int compute) { return compute ? t_cpipe : t_pipe; }
static uint64_t lyr_host_shader(int compute, wb_stage s) {
    if (compute) {
        CPipeInfo* p = g_cpipe && t_cpipe ? TABLE_FIND(g_cpipe, CPIPE_CAP, t_cpipe, 0) : NULL;
        return p && s == WB_STAGE_COMPUTE ? p->spv : 0;
    }
    RecInfo* ri = g_rec && t_pipe ? TABLE_FIND(g_rec, REC_CAP, t_pipe, 0) : NULL;
    const uint32_t want = s == WB_STAGE_VERTEX ? VK_SHADER_STAGE_VERTEX_BIT : s == WB_STAGE_FRAGMENT ? VK_SHADER_STAGE_FRAGMENT_BIT : 0;
    uint64_t key = 0;
    for (uint32_t k = 0; ri && ri->r && k < ri->r->nstages; k++) if (ri->r->st[k].stage == want) key = ri->r->st[k].key;
    return key;
}
static uint64_t lyr_host_set(int compute, uint32_t set) { return set < 8 ? (compute ? t_cset[set] : t_set[set]) : 0; }
static int lyr_host_slot(int compute, uint32_t set, uint32_t binding, wb_host_slot* out) {
    const uint64_t h = lyr_host_set(compute, set);
    if (!h || binding >= DESC_SLOTS) return 0;
    const SetInfo* si = set_find(h);
    if (!si) return 0;
    const DescSlot* sl = &si->slot[binding];
    if (!sl->res && !sl->samp) return 0;
    uint64_t dyn = 0;
    {   // dynamic offsets go in binding order, by the set's own layout where the host knows it (set_dyn_at)
        const int at = set_dyn_at(h, si, binding);
        const uint32_t n = compute ? t_cndyn[set] : t_ndyn[set];
        if (at >= 0 && (uint32_t)at < n && at < 8) dyn = compute ? t_cdyn[set][at] : t_dyn[set][at];
    }
    wb_bind_kind kind = WB_BIND_TEXTURE_SAMPLER;
    switch (sl->type) {
    case VK_DESCRIPTOR_TYPE_SAMPLER: kind = WB_BIND_SAMPLER; break;
    case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE: kind = WB_BIND_TEXTURE; break;
    case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE: kind = WB_BIND_STORAGE_IMAGE; break;
    case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER: case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC: kind = WB_BIND_UNIFORM; break;
    case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER: case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC: kind = WB_BIND_STORAGE; break;
    default: break;
    }
    *out = (wb_host_slot){kind, sl->type, sl->res, sl->off + dyn, dyn, sl->range == VK_WHOLE_SIZE ? WB_WHOLE : sl->range, sl->samp, (uint32_t)(sl->layout + 1)};
    return 1;
}
static const uint8_t* lyr_host_buf_bytes(uint64_t buf, uint64_t off, uint64_t* left) { return buf_cpu(buf, off, left); }
static uint64_t lyr_host_view_img(uint64_t view) { return view_image(view); }
static uint32_t lyr_host_view_layer(uint64_t view) { return view_layer(view); }
static int lyr_host_cmd_final(wb_cmd c) {
    const CbRole* r = TABLE_FIND(g_cbrole, CBROLE_CAP, (uint64_t)c, 0);
    return r && r->init && r->fin_ui;
}
