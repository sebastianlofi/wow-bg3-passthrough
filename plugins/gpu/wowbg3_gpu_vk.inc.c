// wowbg3_gpu_vk.inc.c: the Vulkan backend of the GPU layer (wowbg3_gpu.h). Included by wowbg3_capture.c after
// the dispatch tables and gbuf_make, so it drives BG3's device through the same tables the layer already holds.
// Handles: wb_cmd is a VkCommandBuffer (BG3's or ours); host_pass a VkRenderPass; wb_view a VkImageView;
// wb_sampler a VkSampler; wb_fence a VkFence; wb_query a VkQueryPool; the others point at small records below.
#include "../gpu/wowbg3_gpu.h"

static DeviceData* vkb_dev(void) { return g_devices[0].key ? &g_devices[0] : NULL; }

// ---- buffers and their memory
static int32_t memory_type(DeviceData* d, uint32_t bits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties props;
    d->inst->GetPhysicalDeviceMemoryProperties(d->physical, &props);
    for (uint32_t i = 0; i < props.memoryTypeCount; i++) {
        if ((bits & (1u << i)) && (props.memoryTypes[i].propertyFlags & want) == want) return (int32_t)i;
    }
    return -1;
}

// An image of BG3's from one layout to another (one mip, one layer of `aspect`).
static void barrier_aspect(DeviceData* d, VkCommandBuffer cmd, VkImage img, VkImageAspectFlags aspect,
                           VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT,
        VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, from, to, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
        img, {aspect, 0, 1, 0, 1}};
    d->CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}

// Memory type with `want`, preferring one without `avoid`.
static int32_t memory_type_pref(DeviceData* d, uint32_t bits, VkMemoryPropertyFlags want, VkMemoryPropertyFlags avoid) {
    VkPhysicalDeviceMemoryProperties props;
    d->inst->GetPhysicalDeviceMemoryProperties(d->physical, &props);
    for (int pass = 0; pass < 2; pass++)
        for (uint32_t i = 0; i < props.memoryTypeCount; i++) {
            VkMemoryPropertyFlags f = props.memoryTypes[i].propertyFlags;
            if ((bits & (1u << i)) && (f & want) == want && (pass || !(f & avoid))) return (int32_t)i;
        }
    return -1;
}

typedef struct { VkBuffer buf; VkDeviceMemory mem; void* map; VkDeviceSize size; } GBuf;
static void gbuf_free(DeviceData* d, GBuf* b) {
    if (b->buf) d->DestroyBuffer(d->device, b->buf, NULL);
    if (b->mem) d->FreeMemory(d->device, b->mem, NULL);
    memset(b, 0, sizeof *b);
}
// A buffer of at least `size` bytes: device-local (host 0), or host-visible and mapped: system
// memory, host cached preferred (host 1), or video memory the CPU writes through the BAR (host 2,
// falls back to 1).
static int gbuf_make(DeviceData* d, GBuf* b, VkDeviceSize size, VkBufferUsageFlags usage, int host) {
    if (b->buf && b->size >= size) return 1;
    gbuf_free(d, b);
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, size, usage, VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
    if (d->CreateBuffer(d->device, &bci, NULL, &b->buf) != VK_SUCCESS) { b->buf = VK_NULL_HANDLE; return 0; }
    VkMemoryRequirements req;
    d->GetBufferMemoryRequirements(d->device, b->buf, &req);
    int32_t type = host == 2 ? memory_type(d, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                                  VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) : -1;
    if (type >= 0) {
        // video memory through the BAR
    } else if (host) {
        type = memory_type_pref(d, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                VK_MEMORY_PROPERTY_HOST_CACHED_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (type < 0) type = memory_type_pref(d, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                              VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    } else {
        type = memory_type(d, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    }
    if (type < 0) { gbuf_free(d, b); return 0; }
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, req.size, (uint32_t)type};
    if (d->AllocateMemory(d->device, &mai, NULL, &b->mem) != VK_SUCCESS) {
        b->mem = VK_NULL_HANDLE;
        gbuf_free(d, b);
        return host == 2 ? gbuf_make(d, b, size, usage, 1) : 0;  // BAR full: system memory
    }
    if (d->BindBufferMemory(d->device, b->buf, b->mem, 0) != VK_SUCCESS) { gbuf_free(d, b); return 0; }
    if (host && d->MapMemory(d->device, b->mem, 0, VK_WHOLE_SIZE, 0, &b->map) != VK_SUCCESS) { b->map = NULL; gbuf_free(d, b); return 0; }
    b->size = size;
    return 1;
}


typedef struct { GBuf b; } VkbBuf;  // GBuf: the Vulkan buffer record (below)
typedef struct { VkImage img; VkDeviceMemory mem; wb_img_desc d; } VkbImg;
typedef struct { VkDescriptorSetLayout dsl; VkPipelineLayout pl; wb_binding b[16]; uint32_t n; uint32_t push_stages; } VkbLayout;
typedef struct { VkPipeline pipe; VkPipelineBindPoint point; } VkbPipe;
typedef struct { VkDescriptorPool pool; VkDescriptorSet set; } VkbSet;

static VkFormat vkb_fmt(wb_format f) {
    switch (f) {
    case WB_FMT_RGBA8: return VK_FORMAT_R8G8B8A8_UNORM;          case WB_FMT_BGRA8: return VK_FORMAT_B8G8R8A8_UNORM;
    case WB_FMT_RGBA8_SRGB: return VK_FORMAT_R8G8B8A8_SRGB;      case WB_FMT_BGRA8_SRGB: return VK_FORMAT_B8G8R8A8_SRGB;
    case WB_FMT_RGB10A2: return VK_FORMAT_A2B10G10R10_UNORM_PACK32; case WB_FMT_RG11B10F: return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    case WB_FMT_RGBA16F: return VK_FORMAT_R16G16B16A16_SFLOAT;   case WB_FMT_RGBA32F: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case WB_FMT_R32F: return VK_FORMAT_R32_SFLOAT;               case WB_FMT_RG16F: return VK_FORMAT_R16G16_SFLOAT;
    case WB_FMT_R8: return VK_FORMAT_R8_UNORM;                   case WB_FMT_RG8: return VK_FORMAT_R8G8_UNORM;
    case WB_FMT_R32U: return VK_FORMAT_R32_UINT;                 case WB_FMT_D32F: return VK_FORMAT_D32_SFLOAT;
    case WB_FMT_D32F_S8: return VK_FORMAT_D32_SFLOAT_S8_UINT;    case WB_FMT_D24_S8: return VK_FORMAT_D24_UNORM_S8_UINT;
    case WB_FMT_D16: return VK_FORMAT_D16_UNORM;                 case WB_FMT_D24X8: return VK_FORMAT_X8_D24_UNORM_PACK32;
    case WB_FMT_RGB32F: return VK_FORMAT_R32G32B32_SFLOAT;
    default: return VK_FORMAT_UNDEFINED;
    }
}
// The table's name for a format of BG3's (WB_FMT_OTHER: none; the API value travels beside it).
static wb_format vkb_wb_fmt(VkFormat f) {
    static const wb_format all[] = {WB_FMT_RGBA8, WB_FMT_BGRA8, WB_FMT_RGBA8_SRGB, WB_FMT_BGRA8_SRGB, WB_FMT_RGB10A2, WB_FMT_RG11B10F, WB_FMT_RGBA16F,
        WB_FMT_RGBA32F, WB_FMT_R32F, WB_FMT_RG16F, WB_FMT_R8, WB_FMT_RG8, WB_FMT_R32U, WB_FMT_D32F, WB_FMT_D32F_S8, WB_FMT_D24_S8, WB_FMT_D16, WB_FMT_RGB32F, WB_FMT_D24X8};
    for (size_t k = 0; k < sizeof all / sizeof all[0]; k++) if (vkb_fmt(all[k]) == f) return all[k];
    return WB_FMT_OTHER;
}
static VkShaderStageFlags vkb_stages(uint32_t s) {
    return ((s & WB_STAGE_VERTEX) ? VK_SHADER_STAGE_VERTEX_BIT : 0) | ((s & WB_STAGE_FRAGMENT) ? VK_SHADER_STAGE_FRAGMENT_BIT : 0) |
           ((s & WB_STAGE_COMPUTE) ? VK_SHADER_STAGE_COMPUTE_BIT : 0);
}
static VkDescriptorType vkb_dtype(wb_bind_kind k) {
    switch (k) {
    case WB_BIND_UNIFORM: return VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;      case WB_BIND_STORAGE: return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    case WB_BIND_TEXTURE: return VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;       case WB_BIND_STORAGE_IMAGE: return VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    case WB_BIND_SAMPLER: return VK_DESCRIPTOR_TYPE_SAMPLER;             case WB_BIND_UNIFORM_DYN: return VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
    case WB_BIND_STORAGE_DYN: return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
    default: return VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    }
}
static VkCompareOp vkb_cmp(wb_cmp c) { return (VkCompareOp)c; }  // same order as VkCompareOp
static VkBlendFactor vkb_bf(wb_bf f) {
    static const VkBlendFactor m[] = {VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        VK_BLEND_FACTOR_DST_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA, VK_BLEND_FACTOR_SRC_COLOR, VK_BLEND_FACTOR_DST_COLOR,
        VK_BLEND_FACTOR_CONSTANT_COLOR, VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR};
    return m[f];
}
static VkBlendOp vkb_bop(wb_bop o) {
    static const VkBlendOp m[] = {VK_BLEND_OP_ADD, VK_BLEND_OP_SUBTRACT, VK_BLEND_OP_REVERSE_SUBTRACT, VK_BLEND_OP_MIN, VK_BLEND_OP_MAX};
    return m[o];
}
static VkPrimitiveTopology vkb_topo(wb_topo t) {
    return t == WB_TOPO_TRIANGLE_STRIP ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP : t == WB_TOPO_LINES ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST :
           t == WB_TOPO_POINTS ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
}

// ---- resources
static wb_buf vk_buf_make(uint64_t bytes, uint32_t use) {
    DeviceData* d = vkb_dev(); if (!d) return 0;
    VkBufferUsageFlags u = ((use & WB_BUF_UNIFORM) ? VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT : 0) | ((use & WB_BUF_STORAGE) ? VK_BUFFER_USAGE_STORAGE_BUFFER_BIT : 0) |
        ((use & WB_BUF_VERTEX) ? VK_BUFFER_USAGE_VERTEX_BUFFER_BIT : 0) | ((use & WB_BUF_INDEX) ? VK_BUFFER_USAGE_INDEX_BUFFER_BIT : 0) |
        ((use & WB_BUF_COPY_SRC) ? VK_BUFFER_USAGE_TRANSFER_SRC_BIT : 0) | ((use & WB_BUF_COPY_DST) ? VK_BUFFER_USAGE_TRANSFER_DST_BIT : 0);
    VkbBuf* b = calloc(1, sizeof *b); if (!b) return 0;
    int host = (use & WB_BUF_HOST_BAR) ? 2 : (use & WB_BUF_HOST) ? 1 : 0;
    if (!gbuf_make(d, &b->b, bytes, u, host)) { free(b); return 0; }
    return (wb_buf)(uintptr_t)b;
}
static void* vk_buf_map(wb_buf h) { return h ? ((VkbBuf*)(uintptr_t)h)->b.map : NULL; }
static void vk_buf_free(wb_buf h) { DeviceData* d = vkb_dev(); if (!h || !d) return; VkbBuf* b = (VkbBuf*)(uintptr_t)h; gbuf_free(d, &b->b); free(b); }
static VkBuffer vkb_buf(wb_buf h) { return h ? ((VkbBuf*)(uintptr_t)h)->b.buf : VK_NULL_HANDLE; }

static wb_img vk_img_make(const wb_img_desc* x) {
    DeviceData* d = vkb_dev(); if (!d) return 0;
    VkImageUsageFlags u = ((x->usage & WB_USE_SAMPLED) ? VK_IMAGE_USAGE_SAMPLED_BIT : 0) | ((x->usage & WB_USE_STORAGE) ? VK_IMAGE_USAGE_STORAGE_BIT : 0) |
        ((x->usage & WB_USE_COLOR) ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : 0) | ((x->usage & WB_USE_DEPTH) ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : 0) |
        ((x->usage & WB_USE_COPY_SRC) ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0) | ((x->usage & WB_USE_COPY_DST) ? VK_IMAGE_USAGE_TRANSFER_DST_BIT : 0);
    VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, x->depth > 1 ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D, vkb_fmt(x->fmt),
        {x->w, x->h, x->depth ? x->depth : 1}, x->mips ? x->mips : 1, x->layers ? x->layers : 1, x->samples > 1 ? (VkSampleCountFlagBits)x->samples : VK_SAMPLE_COUNT_1_BIT,
        VK_IMAGE_TILING_OPTIMAL, u, VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED};
    VkbImg* i = calloc(1, sizeof *i); if (!i) return 0;
    if (d->CreateImage(d->device, &ci, NULL, &i->img) != VK_SUCCESS) { free(i); return 0; }
    VkMemoryRequirements req; d->GetImageMemoryRequirements(d->device, i->img, &req);
    int32_t type = memory_type(d, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, req.size, (uint32_t)type};
    if (type < 0 || d->AllocateMemory(d->device, &mai, NULL, &i->mem) != VK_SUCCESS || d->BindImageMemory(d->device, i->img, i->mem, 0) != VK_SUCCESS) {
        if (i->mem) d->FreeMemory(d->device, i->mem, NULL);
        d->DestroyImage(d->device, i->img, NULL); free(i); return 0;
    }
    i->d = *x;
    return (wb_img)(uintptr_t)i;
}
static void vk_img_free(wb_img h) {
    DeviceData* d = vkb_dev(); if (!h || !d) return;
    VkbImg* i = (VkbImg*)(uintptr_t)h; d->DestroyImage(d->device, i->img, NULL); d->FreeMemory(d->device, i->mem, NULL); free(i);
}
// Our views of our images that stay in the general layout (WB_USE_STORAGE): a set that samples one says so.
static VkImageView g_vkb_genview[256];
static int vkb_view_general(wb_view v) {
    for (int k = 0; k < 256; k++) if (g_vkb_genview[k] && g_vkb_genview[k] == (VkImageView)(uintptr_t)v) return 1;
    return 0;
}
static wb_view vk_view_make(wb_img h, wb_format fmt, uint32_t mip, uint32_t layer) {
    DeviceData* d = vkb_dev(); if (!h || !d) return 0;
    VkbImg* i = (VkbImg*)(uintptr_t)h;
    wb_format f = fmt ? fmt : i->d.fmt;
    VkImageAspectFlags asp = (f == WB_FMT_D32F || f == WB_FMT_D32F_S8 || f == WB_FMT_D24_S8) ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, i->img, VK_IMAGE_VIEW_TYPE_2D, vkb_fmt(f), {0, 0, 0, 0}, {asp, mip, 1, layer, 1}};
    VkImageView v = VK_NULL_HANDLE;
    if (d->CreateImageView(d->device, &vi, NULL, &v) != VK_SUCCESS) return 0;
    if (i->d.usage & (WB_USE_STORAGE | WB_USE_MIXED)) for (int k = 0; k < 256; k++) if (!g_vkb_genview[k]) { g_vkb_genview[k] = v; break; }
    return (wb_view)(uintptr_t)v;
}
static void vkb_fb_drop(DeviceData* d, VkImageView v);
static void vk_view_free(wb_view v) {
    DeviceData* d = vkb_dev();
    if (!v || !d) return;
    vkb_fb_drop(d, (VkImageView)(uintptr_t)v);  // the framebuffers of our passes over it go first
    for (int k = 0; k < 256; k++) if (g_vkb_genview[k] == (VkImageView)(uintptr_t)v) g_vkb_genview[k] = VK_NULL_HANDLE;
    d->DestroyImageView(d->device, (VkImageView)(uintptr_t)v, NULL);
}
static wb_sampler vk_sampler_make(int linear, int clamp) {
    DeviceData* d = vkb_dev(); if (!d) return 0;
    VkFilter f = linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    VkSamplerAddressMode a = clamp ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_REPEAT;
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, NULL, 0, f, f, VK_SAMPLER_MIPMAP_MODE_NEAREST, a, a, a, 0, VK_FALSE, 1, VK_FALSE,
        VK_COMPARE_OP_ALWAYS, 0, 0, VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK, VK_FALSE};
    VkSampler s = VK_NULL_HANDLE;
    if (d->CreateSampler(d->device, &si, NULL, &s) != VK_SUCCESS) return 0;
    return (wb_sampler)(uintptr_t)s;
}
// No host-pointer import yet: a host buffer the caller fills (the frame reader already copies into one).
static wb_buf vk_buf_wrap(void* p, uint64_t bytes, uint32_t use) {
    wb_buf b = vk_buf_make(bytes, use | WB_BUF_HOST);
    if (b && p) memcpy(vk_buf_map(b), p, bytes);
    return b;
}

// ---- pipelines and binding
static wb_layout vk_layout_make(const wb_layout_desc* x) {
    DeviceData* d = vkb_dev(); if (!d || x->n > 16) return 0;
    VkbLayout* l = calloc(1, sizeof *l); if (!l) return 0;
    VkDescriptorSetLayoutBinding b[16];
    for (uint32_t k = 0; k < x->n; k++) {
        b[k] = (VkDescriptorSetLayoutBinding){x->b[k].binding, vkb_dtype(x->b[k].kind), x->b[k].count ? x->b[k].count : 1, vkb_stages(x->b[k].stages), NULL};
        l->b[k] = x->b[k];
    }
    l->n = x->n; l->push_stages = x->push_stages;
    VkDescriptorSetLayoutCreateInfo dci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, x->n, b};
    if (d->CreateDescriptorSetLayout(d->device, &dci, NULL, &l->dsl) != VK_SUCCESS) { free(l); return 0; }
    VkPushConstantRange pr = {vkb_stages(x->push_stages), 0, x->push_bytes};
    VkPipelineLayoutCreateInfo lci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &l->dsl, x->push_bytes ? 1u : 0u, x->push_bytes ? &pr : NULL};
    if (d->CreatePipelineLayout(d->device, &lci, NULL, &l->pl) != VK_SUCCESS) { free(l); return 0; }
    return (wb_layout)(uintptr_t)l;
}
static VkShaderModule vkb_module(DeviceData* d, const wb_shader* s) {
    VkShaderModuleCreateInfo mi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, s->spv_bytes, s->spv};
    VkShaderModule m = VK_NULL_HANDLE;
    return d->CreateShaderModule(d->device, &mi, NULL, &m) == VK_SUCCESS ? m : VK_NULL_HANDLE;
}
static VkRenderPass vkb_own_pass(DeviceData* d, const wb_target_sig* t, const VkAttachmentLoadOp* cl, VkAttachmentLoadOp dl, const uint32_t* cstate, uint32_t dstate, const wb_state* cafter);
static wb_pipe vk_pipe_make(const wb_pipe_desc* x) {
    DeviceData* d = vkb_dev(); if (!d || !x->layout) return 0;
    VkbLayout* l = (VkbLayout*)(uintptr_t)x->layout;
    VkShaderModule vs = vkb_module(d, &x->vs), fs = x->fs.spv ? vkb_module(d, &x->fs) : VK_NULL_HANDLE;
    if (!vs || (x->fs.spv && !fs)) return 0;
    VkPipelineShaderStageCreateInfo st[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, x->vs.entry ? x->vs.entry : "main", NULL},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs, x->fs.entry ? x->fs.entry : "main", NULL}};
    VkVertexInputBindingDescription vb[8]; VkVertexInputAttributeDescription va[16];
    for (uint32_t k = 0; k < x->nvbufs && k < 8; k++) vb[k] = (VkVertexInputBindingDescription){x->vbufs[k].binding, x->vbufs[k].stride, x->vbufs[k].per_instance ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX};
    for (uint32_t k = 0; k < x->nattrs && k < 16; k++) va[k] = (VkVertexInputAttributeDescription){x->attrs[k].location, x->attrs[k].binding, vkb_fmt(x->attrs[k].fmt), x->attrs[k].offset};
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, NULL, 0, x->nvbufs, x->nvbufs ? vb : NULL, x->nattrs, x->nattrs ? va : NULL};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0, vkb_topo(x->topo), VK_FALSE};
    VkPipelineViewportStateCreateInfo vps = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0, 1, NULL, 1, NULL};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, NULL, 0, VK_FALSE, VK_FALSE, VK_POLYGON_MODE_FILL,
        x->cull_back ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE, x->front_ccw ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE, VK_FALSE, 0, 0, 0, 1.0f};
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, NULL, 0,
        x->target.samples > 1 ? (VkSampleCountFlagBits)x->target.samples : VK_SAMPLE_COUNT_1_BIT, VK_FALSE, 0, NULL, VK_FALSE, VK_FALSE};
    VkStencilOpState so = {VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, vkb_cmp(x->stencil_cmp), x->stencil_read, x->stencil_write, x->stencil_ref};
    VkPipelineDepthStencilStateCreateInfo dss = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO, NULL, 0, x->depth_test ? VK_TRUE : VK_FALSE,
        x->depth_write ? VK_TRUE : VK_FALSE, vkb_cmp(x->depth_cmp), VK_FALSE, x->stencil_test ? VK_TRUE : VK_FALSE,
        x->stencil_test ? so : (VkStencilOpState){0}, x->stencil_test ? so : (VkStencilOpState){0}, 0.0f, 1.0f};
    VkPipelineColorBlendAttachmentState cb[8];
    for (uint32_t k = 0; k < x->nout && k < 8; k++) {
        const wb_color_out* o = &x->out[k];
        cb[k] = (VkPipelineColorBlendAttachmentState){o->blend ? VK_TRUE : VK_FALSE, o->blend ? vkb_bf(o->src_c) : 0, o->blend ? vkb_bf(o->dst_c) : 0,
            o->blend ? vkb_bop(o->op_c) : 0, o->blend ? vkb_bf(o->src_a) : 0, o->blend ? vkb_bf(o->dst_a) : 0, o->blend ? vkb_bop(o->op_a) : 0,
            (VkColorComponentFlags)(o->write_mask & 0xf)};
    }
    VkPipelineColorBlendStateCreateInfo cbs = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, NULL, 0, VK_FALSE, VK_LOGIC_OP_COPY, x->nout, cb, {0, 0, 0, 0}};
    VkDynamicState dyn[10] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    uint32_t ndyn = 2;
    int bconst = 0;
    for (uint32_t k = 0; k < x->nout; k++)
        if (x->out[k].blend && (x->out[k].src_c >= WB_BF_CONSTANT_COLOR || x->out[k].dst_c >= WB_BF_CONSTANT_COLOR)) bconst = 1;
    if (x->keep_host_state) {
        const VkDynamicState more[7] = {VK_DYNAMIC_STATE_LINE_WIDTH, VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_DEPTH_BOUNDS,
                                        VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE};
        memcpy(dyn + 2, more, sizeof more); ndyn = 9;
    } else if (bconst) dyn[ndyn++] = VK_DYNAMIC_STATE_BLEND_CONSTANTS;
    VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, NULL, 0, ndyn, dyn};
    VkRenderPass rp = x->target.host_pass ? (VkRenderPass)(uintptr_t)x->target.host_pass : vkb_own_pass(d, &x->target, NULL, VK_ATTACHMENT_LOAD_OP_LOAD, NULL, 0, NULL);
    VkGraphicsPipelineCreateInfo pci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, NULL, 0, x->fs.spv ? 2u : 1u, st, &vi, &ia, NULL, &vps, &rs, &ms, &dss, &cbs, &dy,
        l->pl, rp, x->target.subpass, VK_NULL_HANDLE, -1};
    VkbPipe* p = calloc(1, sizeof *p);
    VkResult r = p && rp ? d->CreateGraphicsPipelines(d->device, VK_NULL_HANDLE, 1, &pci, NULL, &p->pipe) : VK_ERROR_INITIALIZATION_FAILED;
    d->DestroyShaderModule(d->device, vs, NULL); if (fs) d->DestroyShaderModule(d->device, fs, NULL);
    if (r != VK_SUCCESS) { logf_("gpu vk: pipeline not made (%d)", (int)r); free(p); return 0; }
    p->point = VK_PIPELINE_BIND_POINT_GRAPHICS;
    return (wb_pipe)(uintptr_t)p;
}
static wb_pipe vk_compute_make(const wb_compute_desc* x) {
    DeviceData* d = vkb_dev(); if (!d || !x->layout) return 0;
    VkShaderModule cs = vkb_module(d, &x->cs); if (!cs) return 0;
    VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0,
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, cs, x->cs.entry ? x->cs.entry : "main", NULL},
        ((VkbLayout*)(uintptr_t)x->layout)->pl, VK_NULL_HANDLE, -1};
    VkbPipe* p = calloc(1, sizeof *p);
    VkResult r = p ? d->CreateComputePipelines(d->device, VK_NULL_HANDLE, 1, &ci, NULL, &p->pipe) : VK_ERROR_OUT_OF_HOST_MEMORY;
    d->DestroyShaderModule(d->device, cs, NULL);
    if (r != VK_SUCCESS) { logf_("gpu vk: compute pipeline not made (%d)", (int)r); free(p); return 0; }
    p->point = VK_PIPELINE_BIND_POINT_COMPUTE;
    return (wb_pipe)(uintptr_t)p;
}
static void vk_pipe_free(wb_pipe h) { DeviceData* d = vkb_dev(); if (!h || !d) return; VkbPipe* p = (VkbPipe*)(uintptr_t)h; d->DestroyPipeline(d->device, p->pipe, NULL); free(p); }
static wb_set vk_set_make(wb_layout lh) {
    DeviceData* d = vkb_dev(); if (!d || !lh) return 0;
    VkbLayout* l = (VkbLayout*)(uintptr_t)lh;
    VkDescriptorPoolSize ps[16];
    for (uint32_t k = 0; k < l->n; k++) ps[k] = (VkDescriptorPoolSize){vkb_dtype(l->b[k].kind), l->b[k].count ? l->b[k].count : 1};
    VkbSet* s = calloc(1, sizeof *s); if (!s) return 0;
    VkDescriptorPoolCreateInfo dpi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 1, l->n, ps};
    if (d->CreateDescriptorPool(d->device, &dpi, NULL, &s->pool) != VK_SUCCESS) { free(s); return 0; }
    VkDescriptorSetAllocateInfo sai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, s->pool, 1, &l->dsl};
    if (d->AllocateDescriptorSets(d->device, &sai, &s->set) != VK_SUCCESS) { d->DestroyDescriptorPool(d->device, s->pool, NULL); free(s); return 0; }
    return (wb_set)(uintptr_t)s;
}
static void vk_set_write(wb_set sh, const wb_write* w, uint32_t n) {
    DeviceData* d = vkb_dev(); if (!d || !sh) return;
    VkbSet* s = (VkbSet*)(uintptr_t)sh;
    for (uint32_t k = 0; k < n; k++) {
        VkDescriptorBufferInfo bi = {w[k].buf ? vkb_buf(w[k].buf) : (VkBuffer)(uintptr_t)w[k].host_buf, w[k].off, w[k].range ? w[k].range : VK_WHOLE_SIZE};
        // An image's layout: BG3's own as the host reported it; ours general where it always is, else read-only.
        VkImageLayout lay = w[k].kind == WB_BIND_STORAGE_IMAGE ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        if (!w[k].view && w[k].host_view) { if (w[k].api_state) lay = (VkImageLayout)(w[k].api_state - 1); }
        else if (w[k].view && vkb_view_general(w[k].view)) lay = VK_IMAGE_LAYOUT_GENERAL;
        if (w[k].kind == WB_BIND_SAMPLER) lay = VK_IMAGE_LAYOUT_UNDEFINED;
        VkDescriptorImageInfo ii = {w[k].sampler ? (VkSampler)(uintptr_t)w[k].sampler : (VkSampler)(uintptr_t)w[k].host_sampler,
                                    w[k].view ? (VkImageView)(uintptr_t)w[k].view : (VkImageView)(uintptr_t)w[k].host_view, lay};
        int isbuf = w[k].kind == WB_BIND_UNIFORM || w[k].kind == WB_BIND_STORAGE || w[k].kind == WB_BIND_UNIFORM_DYN || w[k].kind == WB_BIND_STORAGE_DYN;
        VkWriteDescriptorSet wr = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, s->set, w[k].binding, w[k].index, 1, vkb_dtype(w[k].kind),
                                   isbuf ? NULL : &ii, isbuf ? &bi : NULL, NULL};
        d->UpdateDescriptorSets(d->device, 1, &wr, 0, NULL);
    }
}

// ---- recording
static void vk_bind_pipe(wb_cmd c, wb_pipe h) { VkbPipe* p = (VkbPipe*)(uintptr_t)h; vkb_dev()->CmdBindPipeline((VkCommandBuffer)(uintptr_t)c, p->point, p->pipe); }
static void vk_bind_set(wb_cmd c, wb_layout lh, uint32_t index, wb_set sh) {
    VkbLayout* l = (VkbLayout*)(uintptr_t)lh; VkbSet* s = (VkbSet*)(uintptr_t)sh;
    VkPipelineBindPoint bp = (l->push_stages & WB_STAGE_COMPUTE) || (l->n && (l->b[0].stages & WB_STAGE_COMPUTE)) ? VK_PIPELINE_BIND_POINT_COMPUTE : VK_PIPELINE_BIND_POINT_GRAPHICS;
    vkb_dev()->CmdBindDescriptorSets((VkCommandBuffer)(uintptr_t)c, bp, l->pl, index, 1, &s->set, 0, NULL);
}
static void vk_bind_set_dyn(wb_cmd c, wb_layout lh, uint32_t index, wb_set sh, const uint32_t* offs, uint32_t n) {
    VkbLayout* l = (VkbLayout*)(uintptr_t)lh; VkbSet* s = (VkbSet*)(uintptr_t)sh;
    VkPipelineBindPoint bp = (l->push_stages & WB_STAGE_COMPUTE) || (l->n && (l->b[0].stages & WB_STAGE_COMPUTE)) ? VK_PIPELINE_BIND_POINT_COMPUTE : VK_PIPELINE_BIND_POINT_GRAPHICS;
    vkb_dev()->CmdBindDescriptorSets((VkCommandBuffer)(uintptr_t)c, bp, l->pl, index, 1, &s->set, n, offs);
}
static void vk_push(wb_cmd c, wb_layout lh, uint32_t stages, uint32_t off, uint32_t bytes, const void* data) {
    vkb_dev()->CmdPushConstants((VkCommandBuffer)(uintptr_t)c, ((VkbLayout*)(uintptr_t)lh)->pl, vkb_stages(stages), off, bytes, data);
}
static void vk_bind_vbuf(wb_cmd c, uint32_t binding, wb_buf b, uint64_t off) {
    VkBuffer vb = vkb_buf(b); VkDeviceSize o = off; vkb_dev()->CmdBindVertexBuffers((VkCommandBuffer)(uintptr_t)c, binding, 1, &vb, &o);
}
static void vk_viewport(wb_cmd c, float x, float y, float w, float h) { VkViewport v = {x, y, w, h, 0.0f, 1.0f}; vkb_dev()->CmdSetViewport((VkCommandBuffer)(uintptr_t)c, 0, 1, &v); }
static void vk_scissor(wb_cmd c, int32_t x, int32_t y, uint32_t w, uint32_t h) { VkRect2D r = {{x, y}, {w, h}}; vkb_dev()->CmdSetScissor((VkCommandBuffer)(uintptr_t)c, 0, 1, &r); }
static void vk_blend_const(wb_cmd c, const float rgba[4]) { vkb_dev()->CmdSetBlendConstants((VkCommandBuffer)(uintptr_t)c, rgba); }
static void vk_draw(wb_cmd c, uint32_t v, uint32_t i, uint32_t fv, uint32_t fi) { vkb_dev()->CmdDraw((VkCommandBuffer)(uintptr_t)c, v, i, fv, fi); }
static void vk_dispatch(wb_cmd c, uint32_t x, uint32_t y, uint32_t z) { vkb_dev()->CmdDispatch((VkCommandBuffer)(uintptr_t)c, x, y, z); }

// Our own passes: a render pass per format signature and load ops, a framebuffer per set of views.
// A format of a target: the table's name, or the API's own value for an image of BG3's the table has no name for.
static VkFormat vkb_sig_fmt(wb_format f, uint32_t api) { return f == WB_FMT_OTHER ? (VkFormat)api : vkb_fmt(f); }
// cstate, dstate: wb_attach.api_state of each attachment (an image of BG3's: its layout plus one, kept over the pass).
// cafter: wb_attach.after of each colour attachment (an image of ours read right after the pass: left readable, and
// the pass says what it waits for and what waits for it).
static struct { wb_target_sig t; VkAttachmentLoadOp cl[8], dl; uint32_t cs[8], ds; wb_state ca[8]; VkRenderPass rp; } g_vkb_rp[32];
static VkRenderPass vkb_own_pass(DeviceData* d, const wb_target_sig* t, const VkAttachmentLoadOp* cl, VkAttachmentLoadOp dl, const uint32_t* cstate, uint32_t dstate, const wb_state* cafter) {
    VkAttachmentLoadOp lo[8]; uint32_t cs[8]; wb_state ca[8]; int after = 0;
    for (uint32_t k = 0; k < 8; k++) { lo[k] = cl ? cl[k] : VK_ATTACHMENT_LOAD_OP_LOAD; cs[k] = cstate ? cstate[k] : 0; ca[k] = cafter ? cafter[k] : WB_ST_UNDEFINED; after |= ca[k] != WB_ST_UNDEFINED; }
    for (int k = 0; k < 32; k++)
        if (g_vkb_rp[k].rp && !memcmp(&g_vkb_rp[k].t, t, sizeof *t) && !memcmp(g_vkb_rp[k].cl, lo, sizeof lo) && g_vkb_rp[k].dl == dl &&
            !memcmp(g_vkb_rp[k].cs, cs, sizeof cs) && g_vkb_rp[k].ds == dstate && !memcmp(g_vkb_rp[k].ca, ca, sizeof ca)) return g_vkb_rp[k].rp;
    VkAttachmentDescription a[9]; VkAttachmentReference cr[8], dr;
    uint32_t n = 0;
    VkSampleCountFlagBits sc = t->samples > 1 ? (VkSampleCountFlagBits)t->samples : VK_SAMPLE_COUNT_1_BIT;
    for (uint32_t k = 0; k < t->ncolor && k < 8; k++, n++) {
        const VkImageLayout in = ca[k] == WB_ST_SHADER_WRITE ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        const VkImageLayout out = ca[k] == WB_ST_SHADER_WRITE ? VK_IMAGE_LAYOUT_GENERAL : ca[k] == WB_ST_SHADER_READ ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        a[n] = (VkAttachmentDescription){0, vkb_sig_fmt(t->color[k], t->api_color[k]), sc, lo[k], VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
            cs[k] ? (VkImageLayout)(cs[k] - 1) : lo[k] == VK_ATTACHMENT_LOAD_OP_LOAD ? in : VK_IMAGE_LAYOUT_UNDEFINED,
            cs[k] ? (VkImageLayout)(cs[k] - 1) : out};
        cr[k] = (VkAttachmentReference){n, in};
    }
    if (t->depth) {
        a[n] = (VkAttachmentDescription){0, vkb_sig_fmt(t->depth, t->api_depth), sc, dl, VK_ATTACHMENT_STORE_OP_STORE, dl, VK_ATTACHMENT_STORE_OP_STORE,
            dstate ? (VkImageLayout)(dstate - 1) : dl == VK_ATTACHMENT_LOAD_OP_LOAD ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
            dstate ? (VkImageLayout)(dstate - 1) : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
        dr = (VkAttachmentReference){n++, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    }
    VkSubpassDescription sp = {0, VK_PIPELINE_BIND_POINT_GRAPHICS, 0, NULL, t->ncolor, cr, NULL, t->depth ? &dr : NULL, 0, NULL};
    // What a pass whose output is read right after it waits for (targets written, copies) and what waits for it
    // (shader reads, copies), as the ground's pass always declared them.
    const VkPipelineStageFlags st = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    const VkAccessFlags ac = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    const VkSubpassDependency dep[2] = {
        {VK_SUBPASS_EXTERNAL, 0, st | VK_PIPELINE_STAGE_TRANSFER_BIT, st, ac | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, ac, 0},
        {0, VK_SUBPASS_EXTERNAL, st, st | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
         ac, ac | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT, 0}};
    VkRenderPassCreateInfo ri = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, NULL, 0, n, a, 1, &sp, after ? 2u : 0u, after ? dep : NULL};
    VkRenderPass rp = VK_NULL_HANDLE;
    if (d->CreateRenderPass(d->device, &ri, NULL, &rp) != VK_SUCCESS) return VK_NULL_HANDLE;
    for (int k = 0; k < 32; k++) if (!g_vkb_rp[k].rp) { g_vkb_rp[k].t = *t; memcpy(g_vkb_rp[k].cl, lo, sizeof lo); g_vkb_rp[k].dl = dl; memcpy(g_vkb_rp[k].cs, cs, sizeof cs); g_vkb_rp[k].ds = dstate; memcpy(g_vkb_rp[k].ca, ca, sizeof ca); g_vkb_rp[k].rp = rp; break; }
    return rp;
}
static VkAttachmentLoadOp vkb_load(wb_load l) { return l == WB_LOAD_CLEAR ? VK_ATTACHMENT_LOAD_OP_CLEAR : l == WB_LOAD_DONTCARE ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_LOAD; }
static struct { VkImageView v[9]; uint32_t n, w, h; VkRenderPass rp; VkFramebuffer fb; } g_vkb_fb[64];
static void vkb_fb_drop(DeviceData* d, VkImageView v) {
    for (int k = 0; k < 64; k++) {
        if (!g_vkb_fb[k].fb) continue;
        int hit = 0;
        for (uint32_t j = 0; j < g_vkb_fb[k].n; j++) hit |= g_vkb_fb[k].v[j] == v;
        if (!hit) continue;
        d->DestroyFramebuffer(d->device, g_vkb_fb[k].fb, NULL);
        memset(&g_vkb_fb[k], 0, sizeof g_vkb_fb[k]);
    }
}
static void vk_pass_begin(wb_cmd c, const wb_attach* color, uint32_t ncolor, const wb_attach* depth) {
    DeviceData* d = vkb_dev(); if (!d || ncolor > 8) return;
    wb_target_sig t = {0}; VkAttachmentLoadOp cl[8] = {0}; uint32_t cs[8] = {0}; wb_state ca[8] = {0}; VkClearValue cv[9]; VkImageView v[9]; uint32_t n = 0, w = 0, h = 0;
    for (uint32_t k = 0; k < ncolor; k++, n++) {
        t.color[k] = color[k].fmt; t.api_color[k] = color[k].fmt == WB_FMT_OTHER ? color[k].api_format : 0;
        cl[k] = vkb_load(color[k].load); cs[k] = color[k].api_state; ca[k] = color[k].after; memcpy(cv[n].color.float32, color[k].clear, 16);
        v[n] = (VkImageView)(uintptr_t)color[k].view; w = color[k].w; h = color[k].h; t.samples = color[k].samples;
    }
    t.ncolor = ncolor;
    if (depth) { t.depth = depth->fmt; t.api_depth = depth->fmt == WB_FMT_OTHER ? depth->api_format : 0; t.samples = depth->samples; cv[n].depthStencil = (VkClearDepthStencilValue){depth->clear[0], 0}; v[n++] = (VkImageView)(uintptr_t)depth->view; w = depth->w; h = depth->h; }
    VkRenderPass rp = vkb_own_pass(d, &t, cl, depth ? vkb_load(depth->load) : VK_ATTACHMENT_LOAD_OP_DONT_CARE, cs, depth ? depth->api_state : 0, ca);
    if (!rp) return;
    VkFramebuffer fb = VK_NULL_HANDLE;
    for (int k = 0; k < 64 && !fb; k++)
        if (g_vkb_fb[k].fb && g_vkb_fb[k].rp == rp && g_vkb_fb[k].n == n && g_vkb_fb[k].w == w && g_vkb_fb[k].h == h && !memcmp(g_vkb_fb[k].v, v, n * sizeof v[0])) fb = g_vkb_fb[k].fb;
    if (!fb) {
        VkFramebufferCreateInfo fi = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, NULL, 0, rp, n, v, w, h, 1};
        if (d->CreateFramebuffer(d->device, &fi, NULL, &fb) != VK_SUCCESS) return;
        int slot = 0;
        for (int k = 0; k < 64; k++) if (!g_vkb_fb[k].fb) { slot = k; break; }
        if (g_vkb_fb[slot].fb) d->DestroyFramebuffer(d->device, g_vkb_fb[slot].fb, NULL);
        memcpy(g_vkb_fb[slot].v, v, sizeof v); g_vkb_fb[slot].n = n; g_vkb_fb[slot].w = w; g_vkb_fb[slot].h = h; g_vkb_fb[slot].rp = rp; g_vkb_fb[slot].fb = fb;
    }
    VkRenderPassBeginInfo bi = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, NULL, rp, fb, {{0, 0}, {w, h}}, n, cv};
    d->CmdBeginRenderPass((VkCommandBuffer)(uintptr_t)c, &bi, VK_SUBPASS_CONTENTS_INLINE);
}
static void vk_pass_end(wb_cmd c) { vkb_dev()->CmdEndRenderPass((VkCommandBuffer)(uintptr_t)c); }

static void vkb_state(wb_state s, VkImageLayout* lay, VkPipelineStageFlags* st, VkAccessFlags* ac) {
    switch (s) {
    case WB_ST_COLOR_TARGET: *lay = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL; *st = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT; *ac = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT; break;
    case WB_ST_DEPTH_TARGET: *lay = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL; *st = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
                             *ac = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT; break;
    case WB_ST_DEPTH_READ: *lay = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL; *st = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT; *ac = VK_ACCESS_SHADER_READ_BIT; break;
    case WB_ST_SHADER_READ: *lay = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL; *st = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT; *ac = VK_ACCESS_SHADER_READ_BIT; break;
    case WB_ST_SHADER_WRITE: *lay = VK_IMAGE_LAYOUT_GENERAL; *st = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT; *ac = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT; break;
    case WB_ST_COPY_SRC: *lay = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL; *st = VK_PIPELINE_STAGE_TRANSFER_BIT; *ac = VK_ACCESS_TRANSFER_READ_BIT; break;
    case WB_ST_COPY_DST: *lay = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; *st = VK_PIPELINE_STAGE_TRANSFER_BIT; *ac = VK_ACCESS_TRANSFER_WRITE_BIT; break;
    case WB_ST_PRESENT: *lay = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR; *st = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT; *ac = 0; break;
    case WB_ST_HOST_READ: *lay = VK_IMAGE_LAYOUT_GENERAL; *st = VK_PIPELINE_STAGE_HOST_BIT; *ac = VK_ACCESS_HOST_READ_BIT; break;
    case WB_ST_HOST_WRITE: *lay = VK_IMAGE_LAYOUT_GENERAL; *st = VK_PIPELINE_STAGE_HOST_BIT; *ac = VK_ACCESS_HOST_WRITE_BIT; break;
    case WB_ST_VERTEX_READ: *lay = VK_IMAGE_LAYOUT_GENERAL; *st = VK_PIPELINE_STAGE_VERTEX_INPUT_BIT; *ac = VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT; break;
    default: *lay = VK_IMAGE_LAYOUT_UNDEFINED; *st = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT; *ac = 0; break;
    }
}
static void vk_barrier_img(wb_cmd c, wb_img h, wb_state from, wb_state to) {
    if (!h) return;
    VkbImg* i = (VkbImg*)(uintptr_t)h;
    VkImageLayout l0, l1; VkPipelineStageFlags s0, s1; VkAccessFlags a0, a1;
    vkb_state(from, &l0, &s0, &a0); vkb_state(to, &l1, &s1, &a1);
    if (i->d.usage & (WB_USE_STORAGE | WB_USE_MIXED)) { if (from != WB_ST_UNDEFINED) l0 = VK_IMAGE_LAYOUT_GENERAL; l1 = VK_IMAGE_LAYOUT_GENERAL; }  // general throughout
    int dep = i->d.fmt == WB_FMT_D32F || i->d.fmt == WB_FMT_D32F_S8 || i->d.fmt == WB_FMT_D24_S8;
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, a0, a1, l0, l1, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, i->img,
        {dep ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS}};
    vkb_dev()->CmdPipelineBarrier((VkCommandBuffer)(uintptr_t)c, s0, s1, 0, 0, NULL, 0, NULL, 1, &b);
}
static void vk_barrier_buf(wb_cmd c, wb_buf h, wb_state from, wb_state to) {
    VkImageLayout l; VkPipelineStageFlags s0, s1; VkAccessFlags a0, a1;
    vkb_state(from, &l, &s0, &a0); vkb_state(to, &l, &s1, &a1);
    VkBufferMemoryBarrier b = {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, NULL, a0, a1, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, vkb_buf(h), 0, VK_WHOLE_SIZE};
    vkb_dev()->CmdPipelineBarrier((VkCommandBuffer)(uintptr_t)c, s0, s1, 0, 0, NULL, 1, &b, 0, NULL);
}
static void vk_copy_img(wb_cmd c, wb_img s, wb_img t, uint32_t w, uint32_t h) {
    VkbImg* si = (VkbImg*)(uintptr_t)s; VkbImg* ti = (VkbImg*)(uintptr_t)t;
    VkImageCopy r = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {w, h, 1}};
    vkb_dev()->CmdCopyImage((VkCommandBuffer)(uintptr_t)c, si->img, (si->d.usage & (WB_USE_STORAGE | WB_USE_MIXED)) ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            ti->img, (ti->d.usage & (WB_USE_STORAGE | WB_USE_MIXED)) ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
}
static void vk_copy_img_buf(wb_cmd c, wb_img s, wb_buf t, uint64_t off, uint32_t w, uint32_t h) {
    VkbImg* i = (VkbImg*)(uintptr_t)s;
    int dep = i->d.fmt == WB_FMT_D32F || i->d.fmt == WB_FMT_D32F_S8 || i->d.fmt == WB_FMT_D24_S8;
    VkBufferImageCopy r = {off, 0, 0, {dep ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {w, h, 1}};
    vkb_dev()->CmdCopyImageToBuffer((VkCommandBuffer)(uintptr_t)c, i->img, (i->d.usage & (WB_USE_STORAGE | WB_USE_MIXED)) ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                    vkb_buf(t), 1, &r);
}
static void vk_copy_buf(wb_cmd c, wb_buf s, uint64_t so, wb_buf t, uint64_t to, uint64_t n) {
    VkBufferCopy r = {so, to, n}; vkb_dev()->CmdCopyBuffer((VkCommandBuffer)(uintptr_t)c, vkb_buf(s), vkb_buf(t), 1, &r);
}
// BG3's descriptor sets back after our draws inside its pass (the bindings the layer saw it make on this thread).
static void vk_host_restore(wb_cmd c);
static void vk_host_restore_compute(wb_cmd c);
static int lyr_host_bound(wb_cmd c, int compute);
static uint64_t lyr_host_pipe(int compute);
static uint64_t lyr_host_shader(int compute, wb_stage s);
static uint64_t lyr_host_set(int compute, uint32_t set);
static int lyr_host_slot(int compute, uint32_t set, uint32_t binding, wb_host_slot* out);
static const uint8_t* lyr_host_buf_bytes(uint64_t buf, uint64_t off, uint64_t* left);
static uint64_t lyr_host_view_img(uint64_t view);
static uint32_t lyr_host_view_layer(uint64_t view);
static int vk_host_state_is(uint32_t api_state, wb_state st);
static int vk_host_restorable(int compute);
static int lyr_host_cmd_final(wb_cmd c);
// Timestamps: a pool and the device's tick, where it has timestamps on every queue.
typedef struct { VkQueryPool pool; double tick_ns; } VkbQuery;
static wb_query vk_query_make(uint32_t n) {
    DeviceData* d = vkb_dev();
    if (!d || !d->CreateQueryPool || !d->CmdResetQueryPool || !d->CmdWriteTimestamp || !d->GetQueryPoolResults) return 0;
    PFN_vkGetPhysicalDeviceProperties gpp = (PFN_vkGetPhysicalDeviceProperties)d->inst->gipa(d->inst->instance, "vkGetPhysicalDeviceProperties");
    if (!gpp) return 0;
    VkPhysicalDeviceProperties pp;
    gpp(d->physical, &pp);
    if (!pp.limits.timestampComputeAndGraphics || !(pp.limits.timestampPeriod > 0)) return 0;
    VkbQuery* q = calloc(1, sizeof *q);
    VkQueryPoolCreateInfo qi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0, VK_QUERY_TYPE_TIMESTAMP, n, 0};
    if (!q || d->CreateQueryPool(d->device, &qi, NULL, &q->pool) != VK_SUCCESS) { free(q); return 0; }
    q->tick_ns = pp.limits.timestampPeriod;
    return (wb_query)(uintptr_t)q;
}
static void vk_timestamp(wb_cmd c, wb_query q, uint32_t slot, int begin) {
    vkb_dev()->CmdWriteTimestamp((VkCommandBuffer)(uintptr_t)c, begin ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, ((VkbQuery*)(uintptr_t)q)->pool, slot);
}
static void vk_query_reset(wb_cmd c, wb_query q, uint32_t first, uint32_t n) {
    vkb_dev()->CmdResetQueryPool((VkCommandBuffer)(uintptr_t)c, ((VkbQuery*)(uintptr_t)q)->pool, first, n);
}
static int vk_query_read(wb_query h, uint32_t first, uint32_t n, uint64_t* ns) {
    DeviceData* d = vkb_dev(); if (!d || !h) return -1;
    VkbQuery* q = (VkbQuery*)(uintptr_t)h;
    VkResult r = d->GetQueryPoolResults(d->device, q->pool, first, n, n * 8, ns, 8, VK_QUERY_RESULT_64_BIT);
    if (r == VK_NOT_READY) return 0;
    if (r != VK_SUCCESS) return -1;
    for (uint32_t k = 0; k < n; k++) ns[k] = (uint64_t)((double)ns[k] * q->tick_ns);
    return 1;
}

// ---- our own work on BG3's queues
// Each command context has a pool of its own: a pool is recorded into from one thread at a time, and ours are
// recorded on whichever thread their feature runs on.
static wb_cmd vk_cmd_make(uint64_t host_queue) {
    DeviceData* d = vkb_dev();
    QueueData* q = NULL;
    for (int i = 0; i < MAX_ENTRIES; i++) if (g_queues[i].queue && (uint64_t)(uintptr_t)g_queues[i].queue == host_queue) q = &g_queues[i];
    if (!d || !q) return 0;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, q->family};
    if (d->CreateCommandPool(d->device, &pci, NULL, &pool) != VK_SUCCESS) return 0;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    if (d->AllocateCommandBuffers(d->device, &ai, &cb) != VK_SUCCESS) return 0;
    if (d->setLoaderData && d->setLoaderData(d->device, cb) != VK_SUCCESS) return 0;  // a layer's command buffers need the loader's table
    return (wb_cmd)(uintptr_t)cb;
}
static void vk_cmd_begin(wb_cmd c) {
    DeviceData* d = vkb_dev(); if (!d || !c) return;
    VkCommandBuffer cb = (VkCommandBuffer)(uintptr_t)c;
    d->ResetCommandBuffer(cb, 0);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL};
    d->BeginCommandBuffer(cb, &bi);
}
static int vk_cmd_submit(uint64_t host_queue, wb_cmd c, wb_fence f) {
    DeviceData* d = vkb_dev(); if (!d || !c) return 0;
    VkCommandBuffer cb = (VkCommandBuffer)(uintptr_t)c;
    d->EndCommandBuffer(cb);
    if (d->QueueSubmit2) {
        VkCommandBufferSubmitInfo cs = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, NULL, cb, 0};
        VkSubmitInfo2 si = {VK_STRUCTURE_TYPE_SUBMIT_INFO_2, NULL, 0, 0, NULL, 1, &cs, 0, NULL};
        return d->QueueSubmit2((VkQueue)(uintptr_t)host_queue, 1, &si, (VkFence)(uintptr_t)f) == VK_SUCCESS;
    }
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb, 0, NULL};
    return d->QueueSubmit((VkQueue)(uintptr_t)host_queue, 1, &si, (VkFence)(uintptr_t)f) == VK_SUCCESS;
}
static int vk_present_waits(void) { return 1; }
static uint64_t vk_host_img_as_view(uint64_t img) { (void)img; return 0; }
static int vk_storage_rw_ok(wb_format f) { (void)f; return 1; }
// Images kept general (WB_USE_STORAGE, WB_USE_MIXED) are blitted in that layout; others as a copy source and
// destination, which the caller's barriers have made them.
static void vk_blit_img(wb_cmd c, wb_img s, wb_img t, uint32_t w, uint32_t h) {
    DeviceData* d = vkb_dev();
    VkbImg* si = (VkbImg*)(uintptr_t)s; VkbImg* ti = (VkbImg*)(uintptr_t)t;
    if (!d || !d->CmdBlitImage || !si || !ti) return;
    VkImageBlit rg = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{0, 0, 0}, {(int32_t)w, (int32_t)h, 1}}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{0, 0, 0}, {(int32_t)w, (int32_t)h, 1}}};
    d->CmdBlitImage((VkCommandBuffer)(uintptr_t)c, si->img, (si->d.usage & (WB_USE_STORAGE | WB_USE_MIXED)) ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    ti->img, (ti->d.usage & (WB_USE_STORAGE | WB_USE_MIXED)) ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg, VK_FILTER_NEAREST);
}
static void vk_cmd_begin_present(wb_cmd c, uint64_t present) { (void)present; vk_cmd_begin(c); }
static wb_fence vk_fence_make(int signalled) {
    DeviceData* d = vkb_dev(); if (!d) return 0;
    VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, NULL, signalled ? VK_FENCE_CREATE_SIGNALED_BIT : 0};
    VkFence f = VK_NULL_HANDLE;
    return d->CreateFence(d->device, &fci, NULL, &f) == VK_SUCCESS ? (wb_fence)(uintptr_t)f : 0;
}
static int vk_fence_wait(wb_fence f, uint64_t t) { VkFence v = (VkFence)(uintptr_t)f; return vkb_dev()->WaitForFences(vkb_dev()->device, 1, &v, VK_TRUE, t) == VK_SUCCESS; }
static void vk_fence_reset(wb_fence f) { VkFence v = (VkFence)(uintptr_t)f; vkb_dev()->ResetFences(vkb_dev()->device, 1, &v); }
static void vk_barrier_all(wb_cmd c, wb_state to) {
    VkImageLayout l; VkPipelineStageFlags st; VkAccessFlags ac;
    vkb_state(to, &l, &st, &ac);
    if (to == WB_ST_UNDEFINED) { st = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT; ac = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT; }
    if (to == WB_ST_SHADER_WRITE) ac |= VK_ACCESS_SHADER_READ_BIT;
    VkMemoryBarrier b = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT, ac};
    vkb_dev()->CmdPipelineBarrier((VkCommandBuffer)(uintptr_t)c, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, st, 0, 1, &b, 0, NULL, 0, NULL);
}

// ---- BG3's own resources (the layer's image table)
static int vk_host_img(uint64_t h, wb_host_img* o) {
    ImgInfo* i = h ? TABLE_FIND(g_img, IMG_CAP, h, 0) : NULL;
    if (!i) return 0;
    *o = (wb_host_img){h, vkb_wb_fmt(i->fmt), (uint32_t)i->fmt, i->w, i->hgt, i->depth, i->layers, i->mips, (uint32_t)i->samples, is_depth_format(i->fmt), i->id,
                       (i->usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) != 0};
    return 1;
}
static wb_view vk_host_view(uint64_t h, uint32_t mip, uint32_t layer) {
    DeviceData* d = vkb_dev();
    ImgInfo* i = h ? TABLE_FIND(g_img, IMG_CAP, h, 0) : NULL;
    if (!d || !i) return 0;
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, (VkImage)h, VK_IMAGE_VIEW_TYPE_2D, i->fmt,
        {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY},
        {is_depth_format(i->fmt) ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, mip, 1, layer, 1}};
    VkImageView v = VK_NULL_HANDLE;
    return d->CreateImageView(d->device, &vi, NULL, &v) == VK_SUCCESS ? (wb_view)(uintptr_t)v : 0;
}

// BG3's image into a buffer of ours: to a copy source and back to the layout it was in.
static void vk_copy_host_img_buf(wb_cmd c, uint64_t h, uint32_t api_state, wb_buf dst, uint64_t off, uint32_t w, uint32_t hgt) {
    DeviceData* d = vkb_dev();
    ImgInfo* i = h ? TABLE_FIND(g_img, IMG_CAP, h, 0) : NULL;  // not there: a swapchain image (colour)
    if (!d || !h || !api_state) return;
    VkCommandBuffer cb = (VkCommandBuffer)(uintptr_t)c;
    const int dep = i && is_depth_format(i->fmt);
    // A layout change takes both aspects of a depth and stencil image.
    VkImageAspectFlags all = dep ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    if (i && (i->fmt == VK_FORMAT_D32_SFLOAT_S8_UINT || i->fmt == VK_FORMAT_D24_UNORM_S8_UINT || i->fmt == VK_FORMAT_D16_UNORM_S8_UINT)) all |= VK_IMAGE_ASPECT_STENCIL_BIT;
    const VkImageLayout lay = (VkImageLayout)(api_state - 1);
    barrier_aspect(d, cb, (VkImage)h, all, lay, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy r = {off, 0, 0, {dep ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {w, hgt, 1}};
    d->CmdCopyImageToBuffer(cb, (VkImage)h, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, vkb_buf(dst), 1, &r);
    barrier_aspect(d, cb, (VkImage)h, all, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, lay);
}
static void vk_copy_buf_host_img(wb_cmd c, wb_buf src, uint64_t h, uint32_t api_state, uint32_t w, uint32_t hgt) {
    DeviceData* d = vkb_dev();
    if (!d || !h || !api_state) return;
    VkCommandBuffer cb = (VkCommandBuffer)(uintptr_t)c;
    const VkImageLayout lay = (VkImageLayout)(api_state - 1);
    barrier_aspect(d, cb, (VkImage)h, VK_IMAGE_ASPECT_COLOR_BIT, lay, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy r = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {w, hgt, 1}};
    d->CmdCopyBufferToImage(cb, vkb_buf(src), (VkImage)h, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
    barrier_aspect(d, cb, (VkImage)h, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, lay);
}
// The present being hooked, as the layer's present hook describes it: BG3's queue and present info, and where the
// semaphore goes that the present then waits for instead of BG3's own.
typedef struct { VkQueue queue; const VkPresentInfoKHR* info; VkSemaphore* sem; } VkbPresent;
// Three a command context, taken in turn: one is not signalled again before the present that waited for it ran.
static struct { VkCommandBuffer cb; VkSemaphore sem[3]; uint32_t next; } g_vkb_psem[16];
static int vk_present_submit(uint64_t present, wb_cmd c, wb_fence f) {
    DeviceData* d = vkb_dev();
    const VkbPresent* p = (const VkbPresent*)(uintptr_t)present;
    if (!d || !p || !c) return 0;
    VkCommandBuffer cb = (VkCommandBuffer)(uintptr_t)c;
    VkSemaphore sem = VK_NULL_HANDLE;
    for (int k = 0; k < 16 && !sem; k++) {
        if (!g_vkb_psem[k].cb) {
            VkSemaphoreCreateInfo sci = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, NULL, 0};
            for (int s = 0; s < 3; s++)
                if (d->CreateSemaphore(d->device, &sci, NULL, &g_vkb_psem[k].sem[s]) != VK_SUCCESS) return 0;
            g_vkb_psem[k].cb = cb;
        }
        if (g_vkb_psem[k].cb == cb) sem = g_vkb_psem[k].sem[g_vkb_psem[k].next++ % 3];
    }
    if (!sem) return 0;
    d->EndCommandBuffer(cb);
    // After what BG3's present waits for (or after our work before this one for the same present); the present then
    // waits for ours.
    VkPipelineStageFlags stages[16];
    uint32_t waits = p->info->waitSemaphoreCount > 16 ? 16 : p->info->waitSemaphoreCount;
    const VkSemaphore* wait = p->info->pWaitSemaphores;
    if (*p->sem != VK_NULL_HANDLE) { waits = 1; wait = p->sem; }
    for (uint32_t i = 0; i < waits; i++) stages[i] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, waits, wait, stages, 1, &cb, 1, &sem};
    if (d->QueueSubmit(p->queue, 1, &si, (VkFence)(uintptr_t)f) != VK_SUCCESS) return 0;
    *p->sem = sem;
    return 1;
}
static void vk_copy_host_buf(wb_cmd c, uint64_t src, uint64_t so, wb_buf dst, uint64_t dof, uint64_t n) {
    VkBufferCopy r = {so, dof, n}; vkb_dev()->CmdCopyBuffer((VkCommandBuffer)(uintptr_t)c, (VkBuffer)(uintptr_t)src, vkb_buf(dst), 1, &r);
}
static void vk_copy_buf_host(wb_cmd c, wb_buf src, uint64_t so, uint64_t dst, uint64_t dof, uint64_t n) {
    VkBufferCopy r = {so, dof, n}; vkb_dev()->CmdCopyBuffer((VkCommandBuffer)(uintptr_t)c, vkb_buf(src), (VkBuffer)(uintptr_t)dst, 1, &r);
}
static void vk_clear_img(wb_cmd c, wb_img h, const float rgba[4]) {
    VkbImg* i = (VkbImg*)(uintptr_t)h;
    VkClearColorValue v = {.float32 = {rgba[0], rgba[1], rgba[2], rgba[3]}};
    VkImageSubresourceRange rg = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkb_dev()->CmdClearColorImage((VkCommandBuffer)(uintptr_t)c, i->img, (i->d.usage & (WB_USE_STORAGE | WB_USE_MIXED)) ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &v, 1, &rg);
}
static void vkb_cbarrier(DeviceData* d, VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags ss, VkAccessFlags sa,
                         VkPipelineStageFlags ds, VkAccessFlags da);
static void vk_host_state(wb_cmd c, uint64_t h, uint32_t api_state, wb_state st, int back) {
    DeviceData* d = vkb_dev();
    if (!d || !h || !api_state) return;
    VkImageLayout l; VkPipelineStageFlags sg; VkAccessFlags ac;
    vkb_state(st, &l, &sg, &ac);
    const VkImageLayout lay = (VkImageLayout)(api_state - 1);
    if (!back) vkb_cbarrier(d, (VkCommandBuffer)(uintptr_t)c, (VkImage)h, lay, l, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT, sg, ac);
    else vkb_cbarrier(d, (VkCommandBuffer)(uintptr_t)c, (VkImage)h, l, lay, sg, ac, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
}
static uint32_t vk_host_present_state(void) { return (uint32_t)VK_IMAGE_LAYOUT_PRESENT_SRC_KHR + 1; }
static uint32_t vk_host_sampled_state(void) { return (uint32_t)VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL + 1; }
static void vk_copy_host_img_regions(wb_cmd c, uint64_t h, uint32_t api_state, wb_buf dst, const wb_region* r, uint32_t n) {
    DeviceData* d = vkb_dev();
    if (!d || !h || !api_state || !n) return;
    VkCommandBuffer cb = (VkCommandBuffer)(uintptr_t)c;
    const VkImageLayout lay = (VkImageLayout)(api_state - 1);
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                              lay, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)h,
                              {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS}};
    d->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    for (uint32_t k = 0; k < n; k += 16) {
        VkBufferImageCopy rg[16];
        uint32_t m = n - k < 16 ? n - k : 16;
        for (uint32_t i = 0; i < m; i++)
            rg[i] = (VkBufferImageCopy){r[k + i].off, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, r[k + i].mip, r[k + i].layer, 1}, {0, 0, 0},
                                        {r[k + i].w, r[k + i].hgt, r[k + i].depth ? r[k + i].depth : 1}};
        d->CmdCopyImageToBuffer(cb, (VkImage)h, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, vkb_buf(dst), m, rg);
    }
    b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT; b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL; b.newLayout = lay;
    d->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}

// BG3's colour image into one of ours: BG3's to a copy source and back to the layout it was in, ours left general.
static void vkb_cbarrier(DeviceData* d, VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags ss, VkAccessFlags sa,
                         VkPipelineStageFlags ds, VkAccessFlags da) {
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, sa, da, from, to, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
                              img, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    d->CmdPipelineBarrier(cb, ss, ds, 0, 0, NULL, 0, NULL, 1, &b);
}
static void vk_copy_host_img(wb_cmd c, uint64_t h, uint32_t api_state, wb_img dsth, uint32_t w, uint32_t hgt) {
    DeviceData* d = vkb_dev();
    if (!d || !h || !api_state || !dsth) return;
    VkCommandBuffer cb = (VkCommandBuffer)(uintptr_t)c;
    const VkImage src = (VkImage)h, dst = ((VkbImg*)(uintptr_t)dsth)->img;
    const VkImageLayout lay = (VkImageLayout)(api_state - 1);
    vkb_cbarrier(d, cb, src, lay, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                 VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    vkb_cbarrier(d, cb, dst, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                 VK_ACCESS_MEMORY_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkImageCopy rg = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {w, hgt, 1}};
    d->CmdCopyImage(cb, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg);
    vkb_cbarrier(d, cb, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
                 VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT);
    vkb_cbarrier(d, cb, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, lay, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                 VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
}
// An image of ours (kept general: a storage image) over BG3's, which goes to a copy destination and back to its layout.
static void vk_copy_img_host(wb_cmd c, wb_img srch, uint64_t h, uint32_t api_state, uint32_t w, uint32_t hgt) {
    DeviceData* d = vkb_dev();
    if (!d || !h || !api_state || !srch) return;
    VkCommandBuffer cb = (VkCommandBuffer)(uintptr_t)c;
    VkbImg* si = (VkbImg*)(uintptr_t)srch;
    const VkImage dst = (VkImage)h;
    const VkImageLayout lay = (VkImageLayout)(api_state - 1);
    const VkImageLayout own = (si->d.usage & (WB_USE_STORAGE | WB_USE_MIXED)) ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    vkb_cbarrier(d, cb, si->img, own, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                 VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    vkb_cbarrier(d, cb, dst, lay, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                 VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkImageCopy rg = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {w, hgt, 1}};
    d->CmdCopyImage(cb, si->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg);
    vkb_cbarrier(d, cb, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, lay, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                 VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    vkb_cbarrier(d, cb, si->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, own, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                 VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
}
static void vk_copy_buf_img(wb_cmd c, wb_buf src, wb_img dst, uint32_t w, uint32_t hgt) {
    VkBufferImageCopy r = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {w, hgt, 1}};
    VkbImg* i = (VkbImg*)(uintptr_t)dst;
    vkb_dev()->CmdCopyBufferToImage((VkCommandBuffer)(uintptr_t)c, vkb_buf(src), i->img, (i->d.usage & (WB_USE_STORAGE | WB_USE_MIXED)) ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
}
// BG3's image to a copy destination, cleared, a box of ours (a copy source) blitted into it, and back to its layout.
static void vk_host_fill(wb_cmd c, uint64_t h, uint32_t api_state, const float rgba[4], wb_img pic, const int32_t src[4], const int32_t dst[4]) {
    DeviceData* d = vkb_dev();
    if (!d || !h || !api_state || !d->CmdBlitImage || !d->CmdClearColorImage) return;
    VkCommandBuffer cb = (VkCommandBuffer)(uintptr_t)c;
    const VkImage img = (VkImage)h;
    const VkImageLayout fin = (VkImageLayout)(api_state - 1);
    vkb_cbarrier(d, cb, img, fin, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                 VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkClearColorValue clear = {.float32 = {rgba[0], rgba[1], rgba[2], rgba[3]}};
    VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    d->CmdClearColorImage(cb, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear, 1, &all);
    if (pic) {
        vkb_cbarrier(d, cb, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
                     VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        VkImageBlit rg = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{src[0], src[1], 0}, {src[2], src[3], 1}},
                          {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{dst[0], dst[1], 0}, {dst[2], dst[3], 1}}};
        d->CmdBlitImage(cb, ((VkbImg*)(uintptr_t)pic)->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg, VK_FILTER_LINEAR);
    }
    vkb_cbarrier(d, cb, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, fin, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                 VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
}
static uint32_t vk_push_limit(void) {
    DeviceData* d = vkb_dev(); if (!d) return 0;
    PFN_vkGetPhysicalDeviceProperties gpp = (PFN_vkGetPhysicalDeviceProperties)d->inst->gipa(d->inst->instance, "vkGetPhysicalDeviceProperties");
    if (!gpp) return 0;
    VkPhysicalDeviceProperties pp;
    gpp(d->physical, &pp);
    return pp.limits.maxPushConstantsSize;
}

static const wb_gpu wb_gpu_vulkan_tab = {
    "vulkan", 1,
    vk_buf_make, vk_buf_map, vk_buf_free, vk_img_make, vk_img_free, vk_view_make, vk_view_free, vk_sampler_make, vk_buf_wrap,
    vk_layout_make, vk_pipe_make, vk_compute_make, vk_pipe_free, vk_set_make, vk_set_write,
    vk_bind_pipe, vk_bind_set, vk_push, vk_bind_vbuf, vk_viewport, vk_scissor, vk_blend_const, vk_draw, vk_dispatch, vk_pass_begin, vk_pass_end,
    vk_barrier_img, vk_barrier_buf, vk_copy_img, vk_copy_img_buf, vk_copy_buf, vk_host_restore, vk_query_make, vk_timestamp, vk_query_read,
    vk_cmd_make, vk_cmd_begin, vk_cmd_submit, vk_fence_make, vk_fence_wait, vk_fence_reset,
    vk_host_img, vk_host_view, vk_copy_host_img_buf, vk_query_reset, vk_barrier_all, vk_copy_host_img, vk_push_limit, vk_copy_buf_img, vk_host_fill, vk_copy_buf_host_img, vk_present_submit, vk_host_present_state, vk_bind_set_dyn, vk_copy_host_buf, vk_copy_buf_host, vk_clear_img, vk_host_state, vk_host_restore_compute,
    vk_host_sampled_state, vk_copy_host_img_regions,
    lyr_host_bound, lyr_host_pipe, lyr_host_shader, lyr_host_set, lyr_host_slot, lyr_host_buf_bytes, lyr_host_view_img, lyr_host_view_layer, vk_host_state_is, vk_host_restorable, vk_cmd_begin_present, vk_present_waits, vk_host_img_as_view, vk_blit_img, vk_storage_rw_ok, lyr_host_cmd_final, vk_copy_img_host,
};
// Linux has only this backend; the table is fixed at load.
static const wb_gpu* g_gpu_vk = &wb_gpu_vulkan_tab;
#define GPU g_gpu_vk
