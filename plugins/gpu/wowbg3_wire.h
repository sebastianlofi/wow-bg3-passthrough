// wowbg3_wire.h: for a host that is not Vulkan (the Metal plugin). The layer's records of BG3's objects, and the
// recipe and frame files benilla reads, name formats, shader stages, binding kinds and the like by Vulkan's numbers.
// Where no Vulkan header is included, this file gives those names their numbers and the handle types their shapes;
// the host translates its own API's values into them. Nothing here is a Vulkan call.
#pragma once
#include <stdint.h>

// Handles: BG3's objects as the host names them, 64 bits each. A command context keeps a pointer's shape, as the
// layer's code compares and casts it.
typedef struct VkCommandBuffer_T* VkCommandBuffer;
typedef uint64_t VkImage, VkImageView, VkFramebuffer, VkRenderPass, VkDescriptorSet, VkPipeline, VkBuffer, VkSampler;
typedef uint64_t VkDeviceSize;
#define VK_NULL_HANDLE 0
#define VK_WHOLE_SIZE (~0ull)

// Formats (the numbers the recipe and texture files carry).
typedef int32_t VkFormat;
enum {
    VK_FORMAT_UNDEFINED = 0, VK_FORMAT_R8_UNORM = 9, VK_FORMAT_R8G8_UNORM = 16, VK_FORMAT_R8G8B8A8_UNORM = 37, VK_FORMAT_R8G8B8A8_SRGB = 43,
    VK_FORMAT_B8G8R8A8_UNORM = 44, VK_FORMAT_B8G8R8A8_SRGB = 50, VK_FORMAT_A2B10G10R10_UNORM_PACK32 = 64, VK_FORMAT_R16G16_SFLOAT = 83,
    VK_FORMAT_R16G16B16A16_SFLOAT = 97, VK_FORMAT_R32_UINT = 98, VK_FORMAT_R32_SFLOAT = 100, VK_FORMAT_R32G32B32_SFLOAT = 106,
    VK_FORMAT_R32G32B32A32_SFLOAT = 109, VK_FORMAT_B10G11R11_UFLOAT_PACK32 = 122, VK_FORMAT_D16_UNORM = 124, VK_FORMAT_X8_D24_UNORM_PACK32 = 125,
    VK_FORMAT_D32_SFLOAT = 126, VK_FORMAT_S8_UINT = 127, VK_FORMAT_D16_UNORM_S8_UINT = 128, VK_FORMAT_D24_UNORM_S8_UINT = 129,
    VK_FORMAT_D32_SFLOAT_S8_UINT = 130
};
// What a binding of a set is.
enum {
    VK_DESCRIPTOR_TYPE_SAMPLER = 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER = 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE = 2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE = 3,
    VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER = 6, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER = 7, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC = 8,
    VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC = 9, VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT = 10
};
enum { VK_SHADER_STAGE_VERTEX_BIT = 0x1, VK_SHADER_STAGE_FRAGMENT_BIT = 0x10, VK_SHADER_STAGE_COMPUTE_BIT = 0x20 };
// What BG3 made an image or a buffer for.
typedef uint32_t VkImageUsageFlags;
enum {
    VK_IMAGE_USAGE_TRANSFER_SRC_BIT = 0x1, VK_IMAGE_USAGE_TRANSFER_DST_BIT = 0x2, VK_IMAGE_USAGE_SAMPLED_BIT = 0x4, VK_IMAGE_USAGE_STORAGE_BIT = 0x8,
    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT = 0x10, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT = 0x20
};
enum { VK_BUFFER_USAGE_STORAGE_BUFFER_BIT = 0x20 };
typedef int32_t VkImageType, VkSampleCountFlagBits, VkImageLayout;
enum { VK_IMAGE_TYPE_2D = 1, VK_IMAGE_TYPE_3D = 2 };
enum { VK_IMAGE_VIEW_TYPE_2D = 1, VK_IMAGE_VIEW_TYPE_3D = 2, VK_IMAGE_VIEW_TYPE_CUBE = 3 };
// A pass's attachments, a pipeline's fixed state, a draw's inputs.
enum { VK_ATTACHMENT_LOAD_OP_LOAD = 0, VK_ATTACHMENT_LOAD_OP_CLEAR = 1, VK_ATTACHMENT_LOAD_OP_DONT_CARE = 2 };
enum { VK_VERTEX_INPUT_RATE_VERTEX = 0, VK_VERTEX_INPUT_RATE_INSTANCE = 1 };
enum { VK_INDEX_TYPE_UINT16 = 0, VK_INDEX_TYPE_UINT32 = 1 };
enum { VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST = 3 };
enum { VK_COMPARE_OP_ALWAYS = 7 };
typedef struct { float x, y, width, height, minDepth, maxDepth; } VkViewport;
typedef struct { struct { int32_t x, y; } offset; struct { uint32_t width, height; } extent; } VkRect2D;
