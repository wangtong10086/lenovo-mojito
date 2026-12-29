#define _GNU_SOURCE
#include "vk_blit.h"
#include "vk_transform.h"
#include "vaapi_driver.h"

#include <dlfcn.h>
#include <drm/drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#define VK_BLIT_CACHE_SIZE 96
#define VK_BLIT_RING_SIZE  8

typedef struct {
    bool in_use;
    uint64_t ino;
    uint32_t size;
    uint32_t memory_types;
    VkBuffer buf;
    VkDeviceMemory mem;
    uint64_t last_used;
    /* The buffer and the two plane images are imported lazily. */
    VkImage y_img;
    VkImage uv_img;
    VkDeviceMemory y_mem;
    VkDeviceMemory uv_mem;
    uint32_t img_w;
    uint32_t img_h;
    uint32_t img_stride;
    uint32_t img_uv_off;
    bool img_read;
} CachedBuf;

typedef struct {
    bool active;
    uint64_t seq;
    VkCommandBuffer cmd;
    VkFence fence;
    vk_blit_done_cb_t done_cb;
    void *cb_user;
    int cap_slot;
} BlitJob;

struct MojitoVkBlit {
    void *vk_lib;
    VkInstance instance;
    VkPhysicalDevice phys;
    VkDevice dev;
    VkQueue queue;
    uint32_t queue_family;
    VkCommandPool pool;
    VkPhysicalDeviceMemoryProperties mem_props;
    bool has_drm_mod;
    bool nv12_scale_supported;
    bool can_transform;
    MojitoTransform *transform;

    PFN_vkGetInstanceProcAddr pfn_gipa;
    PFN_vkGetDeviceProcAddr pfn_gdpa;
    PFN_vkDestroyInstance pfn_destroy_inst;
    PFN_vkDestroyDevice pfn_destroy_dev;
    PFN_vkDeviceWaitIdle pfn_dev_wait_idle;
    PFN_vkCreateBuffer pfn_create_buf;
    PFN_vkDestroyBuffer pfn_destroy_buf;
    PFN_vkGetBufferMemoryRequirements pfn_get_buf_reqs;
    PFN_vkAllocateMemory pfn_alloc_mem;
    PFN_vkFreeMemory pfn_free_mem;
    PFN_vkBindBufferMemory pfn_bind_buf_mem;
    PFN_vkGetMemoryFdPropertiesKHR pfn_get_fd_props;
    PFN_vkGetMemoryFdKHR pfn_get_fd;
    PFN_vkCreateImage pfn_create_img;
    PFN_vkDestroyImage pfn_destroy_img;
    PFN_vkGetImageMemoryRequirements pfn_get_img_reqs;
    PFN_vkBindImageMemory pfn_bind_img_mem;
    PFN_vkCreateCommandPool pfn_create_pool;
    PFN_vkDestroyCommandPool pfn_destroy_pool;
    PFN_vkAllocateCommandBuffers pfn_alloc_cmds;
    PFN_vkResetCommandBuffer pfn_reset_cmd;
    PFN_vkBeginCommandBuffer pfn_begin_cmd;
    PFN_vkEndCommandBuffer pfn_end_cmd;
    PFN_vkCmdCopyBuffer pfn_cmd_copy_buf;
    PFN_vkCmdBlitImage pfn_cmd_blit_img;
    PFN_vkCmdPipelineBarrier pfn_cmd_barrier;
    PFN_vkCreateFence pfn_create_fence;
    PFN_vkDestroyFence pfn_destroy_fence;
    PFN_vkResetFences pfn_reset_fences;
    PFN_vkGetFenceStatus pfn_get_fence_status;
    PFN_vkWaitForFences pfn_wait_fences;
    PFN_vkQueueSubmit pfn_queue_submit;

    CachedBuf cache[VK_BLIT_CACHE_SIZE];
    uint64_t lru_clock;

    BlitJob ring[VK_BLIT_RING_SIZE];
    uint64_t next_seq;
    bool failed;
    uint32_t next_ring;

    VkBufferCopy *row_copies;
    uint32_t row_copies_cap;
};

static void cache_destroy_images(MojitoVkBlit *vb, CachedBuf *e) {
    if (e->y_img) {
        vb->pfn_destroy_img(vb->dev, e->y_img, NULL);
        e->y_img = VK_NULL_HANDLE;
    }
    if (e->uv_img) {
        vb->pfn_destroy_img(vb->dev, e->uv_img, NULL);
        e->uv_img = VK_NULL_HANDLE;
    }
    if (e->y_mem) vb->pfn_free_mem(vb->dev, e->y_mem, NULL);
    if (e->uv_mem) vb->pfn_free_mem(vb->dev, e->uv_mem, NULL);
    e->y_mem = e->uv_mem = VK_NULL_HANDLE;
    e->img_w = e->img_h = e->img_stride = e->img_uv_off = 0;
}

static void cache_free_entry(MojitoVkBlit *vb, CachedBuf *e) {
    if (!e->in_use) return;
    cache_destroy_images(vb, e);
    if (e->buf) vb->pfn_destroy_buf(vb->dev, e->buf, NULL);
    if (e->mem) vb->pfn_free_mem(vb->dev, e->mem, NULL);
    memset(e, 0, sizeof(*e));
}

static void complete_job(MojitoVkBlit *vb, BlitJob *j) {
    if (!j->active) return;
    vk_blit_done_cb_t cb = j->done_cb;
    void *user = j->cb_user;
    int slot = j->cap_slot;
    j->active = false;
    j->done_cb = NULL;
    j->cb_user = NULL;
    j->cap_slot = -1;
    if (cb) cb(user, slot);
}

/* A failed fence must never turn into "ready" pixels. Stop using this
 * queue after an error and retire callbacks before their decoder is freed. */
static void retire_job(MojitoVkBlit *vb, BlitJob *j, bool wait) {
    if (!j->active) return;
    VkResult result = vb->pfn_get_fence_status(vb->dev, j->fence);
    if (result == VK_NOT_READY) {
        if (!wait) return;
        result = vb->pfn_wait_fences(vb->dev, 1, &j->fence, VK_TRUE, UINT64_MAX);
    }
    if (result != VK_SUCCESS) {
        vb->failed = true;
        if (result != VK_ERROR_DEVICE_LOST)
            vb->pfn_dev_wait_idle(vb->dev);
        mojito_va_log("Vulkan completion failed: %d", result);
    }
    complete_job(vb, j);
}

void mojito_vk_blit_poll(MojitoVkBlit *vb) {
    if (!vb) return;
    for (int i = 0; i < VK_BLIT_RING_SIZE; i++)
        retire_job(vb, &vb->ring[i], false);
}

bool mojito_vk_blit_ok(MojitoVkBlit *vb) {
    return vb && !vb->failed;
}

bool mojito_vk_blit_pending(MojitoVkBlit *vb, uint64_t seq) {
    if (!vb || !seq) return false;
    for (int i = 0; i < VK_BLIT_RING_SIZE; ++i)
        if (vb->ring[i].active && vb->ring[i].seq == seq) return true;
    return false;
}

bool mojito_vk_blit_wait_seq(MojitoVkBlit *vb, uint64_t target_seq) {
    if (!target_seq) return true;
    if (!vb) return false;
    for (int i = 0; i < VK_BLIT_RING_SIZE; i++) {
        BlitJob *j = &vb->ring[i];
        if (j->seq <= target_seq)
            retire_job(vb, j, true);
    }
    return !vb->failed;
}

void mojito_vk_blit_drain_user(MojitoVkBlit *vb, void *user) {
    if (!vb) return;
    for (int i = 0; i < VK_BLIT_RING_SIZE; i++) {
        BlitJob *j = &vb->ring[i];
        if (!user || j->cb_user == user)
            retire_job(vb, j, true);
    }
}

void mojito_vk_blit_evict_ino(MojitoVkBlit *vb, uint64_t ino) {
    if (!vb || ino == 0) return;
    for (int i = 0; i < VK_BLIT_CACHE_SIZE; i++) {
        if (vb->cache[i].in_use && vb->cache[i].ino == ino) {
            /* Drain in-flight GPU work before destroying a referenced VkBuffer/VkDeviceMemory */
            mojito_vk_blit_wait_seq(vb, UINT64_MAX);
            cache_free_entry(vb, &vb->cache[i]);
            return;
        }
    }
}

/* Use ordinary Vulkan external memory when the client can allocate on the
 * GPU but cannot independently open a dma-heap. The exported dma-buf owns
 * its own reference and has no dependency on the lifetime of this device. */
int mojito_vk_export_buffer(MojitoVkBlit *vb, uint64_t bytes) {
    if (!vb || !bytes) {
        mojito_va_log("no Vulkan device available for DMA-BUF allocation");
        return -1;
    }
    VkExternalMemoryBufferCreateInfo external = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
    };
    VkBufferCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = &external,
        .size = bytes,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
    };
    VkBuffer buffer;
    VkResult result = vb->pfn_create_buf(vb->dev, &ci, NULL, &buffer);
    if (result != VK_SUCCESS) return -1;
    VkMemoryRequirements req;
    vb->pfn_get_buf_reqs(vb->dev, buffer, &req);
    VkMemoryDedicatedAllocateInfo dedicated = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
        .buffer = buffer,
    };
    VkExportMemoryAllocateInfo export = {
        .sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO,
        .pNext = &dedicated,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
    };
    int fd = -1;
    for (uint32_t i = 0; i < vb->mem_props.memoryTypeCount; ++i) {
        if (!(req.memoryTypeBits & (1u << i)) ||
            !(vb->mem_props.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT))
            continue;
        VkMemoryAllocateInfo allocation = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .pNext = &export,
            .allocationSize = req.size,
            .memoryTypeIndex = i,
        };
        VkDeviceMemory memory;
        result = vb->pfn_alloc_mem(vb->dev, &allocation, NULL, &memory);
        if (result != VK_SUCCESS) continue;
        VkMemoryGetFdInfoKHR info = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR,
            .memory = memory,
            .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
        };
        result = vb->pfn_get_fd(vb->dev, &info, &fd);
        vb->pfn_free_mem(vb->dev, memory, NULL);
        if (result == VK_SUCCESS) break;
        fd = -1;
    }
    vb->pfn_destroy_buf(vb->dev, buffer, NULL);
    if (fd < 0) mojito_va_log("Vulkan DMA-BUF export failed: %d", result);
    return fd;
}

static CachedBuf *cache_get_entry(MojitoVkBlit *vb, int dmabuf_fd, uint64_t ino, uint32_t size) {
    if (!vb || dmabuf_fd < 0 || ino == 0 || size == 0) return NULL;
    for (int i = 0; i < VK_BLIT_CACHE_SIZE; i++) {
        if (vb->cache[i].in_use && vb->cache[i].ino == ino) {
            if (vb->cache[i].size == size) {
                vb->cache[i].last_used = ++vb->lru_clock;
                return &vb->cache[i];
            }
            mojito_vk_blit_wait_seq(vb, UINT64_MAX);
            cache_free_entry(vb, &vb->cache[i]);
            break;
        }
    }

    int slot = -1;
    uint64_t oldest = UINT64_MAX;
    int oldest_idx = 0;
    for (int i = 0; i < VK_BLIT_CACHE_SIZE; i++) {
        if (!vb->cache[i].in_use) {
            slot = i;
            break;
        }
        if (vb->cache[i].last_used < oldest) {
            oldest = vb->cache[i].last_used;
            oldest_idx = i;
        }
    }
    if (slot < 0) {
        mojito_vk_blit_wait_seq(vb, UINT64_MAX);
        cache_free_entry(vb, &vb->cache[oldest_idx]);
        slot = oldest_idx;
    }

    VkMemoryFdPropertiesKHR fp = { .sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR };
    if (vb->pfn_get_fd_props(vb->dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
                             dmabuf_fd, &fp) != VK_SUCCESS || !fp.memoryTypeBits)
        return NULL;
    CachedBuf *e = &vb->cache[slot];
    *e = (CachedBuf){
        .ino = ino, .size = size, .memory_types = fp.memoryTypeBits,
        .in_use = true, .last_used = ++vb->lru_clock,
    };
    return e;
}

/* Turnip requires a dedicated allocation per external image. Each import
 * takes its own fd referencing the same DMA-BUF, without copying pixels.
 * Bind at offset zero. Each plane's offset lives in its modifier layout. */
static VkDeviceMemory import_memory(MojitoVkBlit *vb, CachedBuf *e, int fd,
                                    const VkMemoryRequirements *req, VkImage image) {
    const uint32_t types = req->memoryTypeBits & e->memory_types;
    if (!types || req->size > e->size) return VK_NULL_HANDLE;
    int copy = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (copy < 0) return VK_NULL_HANDLE;
    VkMemoryDedicatedAllocateInfo dedicate = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
        .image = image,
    };
    VkImportMemoryFdInfoKHR imp = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
        .pNext = image ? &dedicate : NULL,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
        .fd = copy,
    };
    VkMemoryAllocateInfo ai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &imp,
        .allocationSize = req->size,
        .memoryTypeIndex = (uint32_t)__builtin_ctz(types),
    };
    VkDeviceMemory mem = VK_NULL_HANDLE;
    if (vb->pfn_alloc_mem(vb->dev, &ai, NULL, &mem) != VK_SUCCESS) {
        close(copy);
        return VK_NULL_HANDLE;
    }
    return mem;
}

static CachedBuf *cache_get_or_import(MojitoVkBlit *vb, int fd, uint64_t ino, uint32_t size) {
    CachedBuf *e = cache_get_entry(vb, fd, ino, size);
    if (!e || e->buf) return e;
    VkExternalMemoryBufferCreateInfo external = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
    };
    VkBufferCreateInfo bi = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = &external, .size = size,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    if (vb->can_transform) bi.usage |= VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    VkBuffer buf = VK_NULL_HANDLE;
    if (vb->pfn_create_buf(vb->dev, &bi, NULL, &buf) == VK_SUCCESS) {
        VkMemoryRequirements req;
        vb->pfn_get_buf_reqs(vb->dev, buf, &req);
        VkDeviceMemory mem = import_memory(vb, e, fd, &req, VK_NULL_HANDLE);
        if (mem && vb->pfn_bind_buf_mem(vb->dev, buf, mem, 0) == VK_SUCCESS) {
            e->buf = buf;
            e->mem = mem;
            return e;
        }
        if (mem) vb->pfn_free_mem(vb->dev, mem, NULL);
        vb->pfn_destroy_buf(vb->dev, buf, NULL);
    }
    if (!e->y_img) e->in_use = false;
    return NULL;
}

static bool import_plane(MojitoVkBlit *vb, CachedBuf *e, int fd, VkFormat format,
                         uint32_t w, uint32_t h, uint32_t stride, uint32_t offset,
                         bool read, VkImage *image, VkDeviceMemory *memory) {
    VkExternalMemoryImageCreateInfo external = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
    };
    VkSubresourceLayout layout = { .offset = offset, .rowPitch = stride };
    VkImageDrmFormatModifierExplicitCreateInfoEXT modifier = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT,
        .pNext = &external,
        .drmFormatModifier = DRM_FORMAT_MOD_LINEAR,
        .drmFormatModifierPlaneCount = 1,
        .pPlaneLayouts = &layout,
    };
    VkImageCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = &modifier,
        .imageType = VK_IMAGE_TYPE_2D, .format = format,
        .extent = { w, h, 1 }, .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
        .usage = read ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VkImage img;
    if (vb->pfn_create_img(vb->dev, &ci, NULL, &img) != VK_SUCCESS) return false;
    VkMemoryRequirements req;
    vb->pfn_get_img_reqs(vb->dev, img, &req);
    VkDeviceMemory mem = import_memory(vb, e, fd, &req, img);
    if (!mem || vb->pfn_bind_img_mem(vb->dev, img, mem, 0) != VK_SUCCESS) {
        vb->pfn_destroy_img(vb->dev, img, NULL);
        if (mem) vb->pfn_free_mem(vb->dev, mem, NULL);
        return false;
    }
    *image = img;
    *memory = mem;
    return true;
}

static CachedBuf *cache_get_planes(MojitoVkBlit *vb, int fd, uint64_t ino, uint32_t size,
                                   uint32_t w, uint32_t h, uint32_t stride, uint32_t uv_off,
                                   bool read) {
    if (!vb->has_drm_mod || !w || !h || w > 8192 || h > 8192 ||
        stride < ((w + 1u) & ~1u) ||
        (uint64_t)stride * h > uv_off ||
        uv_off + (uint64_t)stride * ((h + 1u) / 2u) > size) return NULL;
    CachedBuf *e = cache_get_entry(vb, fd, ino, size);
    if (!e) return NULL;
    if (e->y_img && e->uv_img && e->img_w == w && e->img_h == h &&
        e->img_stride == stride && e->img_uv_off == uv_off && e->img_read == read) {
        return e;
    }
    if (e->y_img || e->uv_img) {
        mojito_vk_blit_wait_seq(vb, UINT64_MAX);
        cache_destroy_images(vb, e);
    }

    if (!import_plane(vb, e, fd, VK_FORMAT_R8_UNORM, w, h, stride, 0, read, &e->y_img, &e->y_mem) ||
        !import_plane(vb, e, fd, VK_FORMAT_R8G8_UNORM, (w + 1u) / 2u, (h + 1u) / 2u, stride, uv_off,
                      read, &e->uv_img, &e->uv_mem)) {
        cache_destroy_images(vb, e);
        if (!e->buf) e->in_use = false;
        return NULL;
    }
    e->img_w = w;
    e->img_h = h;
    e->img_stride = stride;
    e->img_uv_off = uv_off;
    e->img_read = read;
    return e;
}

static BlitJob *acquire_ring_job(MojitoVkBlit *vb) {
    mojito_vk_blit_poll(vb);
    uint32_t idx = vb->next_ring;
    vb->next_ring = (vb->next_ring + 1u) % VK_BLIT_RING_SIZE;
    BlitJob *j = &vb->ring[idx];
    retire_job(vb, j, true);
    if (vb->failed ||
        vb->pfn_reset_fences(vb->dev, 1, &j->fence) != VK_SUCCESS ||
        vb->pfn_reset_cmd(j->cmd, 0) != VK_SUCCESS)
        return NULL;
    return j;
}

static bool submit_job(MojitoVkBlit *vb, BlitJob *j, vk_blit_done_cb_t done_cb,
                       void *cb_user, int cap_slot, uint64_t *out_seq) {
    if (vb->pfn_end_cmd(j->cmd) != VK_SUCCESS) return false;

    VkSubmitInfo si;
    memset(&si, 0, sizeof(si));
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &j->cmd;
    if (vb->pfn_queue_submit(vb->queue, 1, &si, j->fence) != VK_SUCCESS) {
        return false;
    }

    j->active = true;
    j->seq = ++vb->next_seq;
    j->done_cb = done_cb;
    j->cb_user = cb_user;
    j->cap_slot = cap_slot;
    if (out_seq) *out_seq = j->seq;
    return true;
}

static bool compute_planes(MojitoVkBlit *vb,
                           int src_fd, uint64_t src_ino, uint32_t src_size,
                           int dst_fd, uint64_t dst_ino, uint32_t dst_size,
                           const TransformPlane *planes, unsigned count,
                           vk_blit_done_cb_t done_cb, void *cb_user, int cap_slot,
                           uint64_t *out_seq) {
    if (!vb->transform) {
        vb->transform = mojito_transform_create(vb->dev, vb->pfn_gdpa);
        if (!vb->transform) {
            vb->can_transform = false;
            return false;
        }
    }
    CachedBuf *a = cache_get_or_import(vb, src_fd, src_ino, src_size);
    CachedBuf *b = cache_get_or_import(vb, dst_fd, dst_ino, dst_size);
    if (!a || !b) return false;
    const VkDescriptorBufferInfo buffers[] = {
        {a->buf, 0, a->size}, {b->buf, 0, b->size},
    };
    BlitJob *job = acquire_ring_job(vb);
    if (!job) return false;
    VkCommandBufferBeginInfo begin = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    if (vb->pfn_begin_cmd(job->cmd, &begin) != VK_SUCCESS) return false;
    mojito_transform_record(vb->transform, job->cmd, buffers, planes, count);
    return submit_job(vb, job, done_cb, cb_user, cap_slot, out_seq);
}

bool mojito_vk_transform(MojitoVkBlit *vb, const MojitoSurface *src, const MojitoSurface *dst,
                         const VAProcPipelineParameterBuffer *p, uint64_t *out_seq) {
    if (!vb || vb->failed || !vb->can_transform) return false;
    TransformPlane planes[2];
    unsigned count = mojito_transform_planes(planes, src, dst, p);
    if (!count) return false;
    return compute_planes(vb, src->dmabuf_fd, src->dmabuf_ino, src->dmabuf_size,
                          dst->dmabuf_fd, dst->dmabuf_ino, dst->dmabuf_size,
                          planes, count, NULL, NULL, -1, out_seq);
}

bool mojito_vk_blit_copy(MojitoVkBlit *vb,
                        int src_fd, uint64_t src_ino, uint32_t src_size,
                        uint32_t src_stride, uint32_t src_uv_off,
                        int dst_fd, uint64_t dst_ino, uint32_t dst_size,
                        uint32_t dst_stride, uint32_t dst_uv_off,
                        uint32_t width, uint32_t height, uint32_t bpp,
                        vk_blit_done_cb_t done_cb, void *cb_user, int cap_slot,
                        uint64_t *out_seq) {
    if (!vb || src_ino == dst_ino || vb->failed || !width || !height ||
        (bpp != 1 && bpp != 2) || width > 8192 || height > 8192 ||
        src_stride < ((width + 1u) & ~1u) * bpp || dst_stride < ((width + 1u) & ~1u) * bpp ||
        (uint64_t)src_stride * height > src_uv_off || (uint64_t)dst_stride * height > dst_uv_off ||
        src_uv_off + (uint64_t)src_stride * ((height + 1u) / 2u) > src_size ||
        dst_uv_off + (uint64_t)dst_stride * ((height + 1u) / 2u) > dst_size)
        return false;
    CachedBuf *sb = cache_get_or_import(vb, src_fd, src_ino, src_size);
    CachedBuf *db = cache_get_or_import(vb, dst_fd, dst_ino, dst_size);
    if (!sb || !db) return false;

    BlitJob *j = acquire_ring_job(vb);
    if (!j) return false;
    VkCommandBufferBeginInfo cbi;
    memset(&cbi, 0, sizeof(cbi));
    cbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    cbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vb->pfn_begin_cmd(j->cmd, &cbi) != VK_SUCCESS) return false;

    /* Dependencies cover earlier Vulkan writes even when a decoder surface
     * changes roles between a VkBuffer and its separate plane imports. */
    VkMemoryBarrier dep = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
    };
    vb->pfn_cmd_barrier(j->cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT,
                        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &dep, 0, NULL, 0, NULL);
    if (src_stride == dst_stride && src_uv_off == dst_uv_off && dst_size >= src_size) {
        VkBufferCopy reg = { 0, 0, src_size };
        vb->pfn_cmd_copy_buf(j->cmd, sb->buf, db->buf, 1, &reg);
    } else if (src_stride == dst_stride) {
        /* Same row pitch, different UV plane offset -> just 2 contiguous DMA copies! */
        uint32_t y_bytes = src_stride * height;
        uint32_t uv_bytes = src_stride * ((height + 1u) / 2u);
        if (y_bytes > src_uv_off) y_bytes = src_uv_off;
        if (y_bytes > dst_uv_off) y_bytes = dst_uv_off;
        if (src_uv_off + uv_bytes > src_size) uv_bytes = src_size - src_uv_off;
        if (dst_uv_off + uv_bytes > dst_size) uv_bytes = dst_size - dst_uv_off;
        VkBufferCopy regs[2];
        uint32_t cnt = 0;
        if (y_bytes > 0) regs[cnt++] = (VkBufferCopy){ 0, 0, y_bytes };
        if (uv_bytes > 0) regs[cnt++] = (VkBufferCopy){ src_uv_off, dst_uv_off, uv_bytes };
        if (cnt == 0) {
            vb->pfn_end_cmd(j->cmd);
            return false;
        }
        vb->pfn_cmd_copy_buf(j->cmd, sb->buf, db->buf, cnt, regs);
    } else {
        uint32_t cw = width * bpp;
        uint32_t uvh = (height + 1u) / 2u;
        uint32_t need = height + uvh;
        if (need > vb->row_copies_cap) {
            VkBufferCopy *nc = (VkBufferCopy *)realloc(vb->row_copies, need * sizeof(VkBufferCopy));
            if (!nc) {
                vb->pfn_end_cmd(j->cmd);
                return false;
            }
            vb->row_copies = nc;
            vb->row_copies_cap = need;
        }
        uint32_t cnt = 0;
        for (uint32_t r = 0; r < height; r++) {
            VkDeviceSize so = (VkDeviceSize)r * src_stride;
            VkDeviceSize dof = (VkDeviceSize)r * dst_stride;
            if (so + cw <= src_size && dof + cw <= dst_size) {
                vb->row_copies[cnt++] = (VkBufferCopy){ so, dof, cw };
            }
        }
        cw = ((width + 1u) & ~1u) * bpp;
        for (uint32_t r = 0; r < uvh; r++) {
            VkDeviceSize so = (VkDeviceSize)src_uv_off + (VkDeviceSize)r * src_stride;
            VkDeviceSize dof = (VkDeviceSize)dst_uv_off + (VkDeviceSize)r * dst_stride;
            if (so + cw <= src_size && dof + cw <= dst_size) {
                vb->row_copies[cnt++] = (VkBufferCopy){ so, dof, cw };
            }
        }
        if (cnt == 0) {
            vb->pfn_end_cmd(j->cmd);
            return false;
        }
        vb->pfn_cmd_copy_buf(j->cmd, sb->buf, db->buf, cnt, vb->row_copies);
    }

    dep.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    dep.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
    vb->pfn_cmd_barrier(j->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT,
                        0, 1, &dep, 0, NULL, 0, NULL);
    return submit_job(vb, j, done_cb, cb_user, cap_slot, out_seq);
}

bool mojito_vk_blit_p010_to_nv12(MojitoVkBlit *vb,
                                int src_fd, uint64_t src_ino, uint32_t src_size,
                                uint32_t src_stride, uint32_t src_uv_off,
                                int dst_fd, uint64_t dst_ino, uint32_t dst_size,
                                uint32_t dst_stride, uint32_t dst_uv_off,
                                uint32_t width, uint32_t height,
                                vk_blit_done_cb_t done_cb, void *cb_user, int cap_slot,
                                uint64_t *out_seq) {
    if (!vb || vb->failed || !vb->can_transform || src_ino == dst_ino ||
        !width || !height || width > 8192 || height > 8192 ||
        ((src_stride | dst_stride | src_uv_off | dst_uv_off | src_size | dst_size) & 3) ||
        src_size > (128u << 20) || dst_size > (128u << 20))
        return false;
    uint32_t cw = (width + 1u) & ~1u, ch = (height + 1u) / 2u;
    if (src_stride < cw * 2u || dst_stride < cw ||
        src_uv_off < (uint64_t)src_stride * height || dst_uv_off < (uint64_t)dst_stride * height ||
        src_uv_off + (uint64_t)src_stride * ch > src_size ||
        dst_uv_off + (uint64_t)dst_stride * ch > dst_size)
        return false;
    TransformPlane planes[2];
    for (unsigned p = 0; p < 2; p++) {
        uint32_t bytes = p ? cw : width;
        planes[p] = (TransformPlane){
            .in_base = p ? src_uv_off / 4u : 0, .in_stride = src_stride / 4u,
            .out_base = p ? dst_uv_off / 4u : 0, .out_stride = dst_stride / 4u,
            .nx = (bytes + 3u) / 4u, .ny = p ? ch : height,
            .bytes = bytes, .flags = 8,  /* P010 high bits, see transform.comp */
        };
    }
    return compute_planes(vb, src_fd, src_ino, src_size, dst_fd, dst_ino, dst_size,
                          planes, 2, done_cb, cb_user, cap_slot, out_seq);
}

bool mojito_vk_scale_nv12(MojitoVkBlit *vb, const MojitoSurface *src, const MojitoSurface *dst,
                          uint32_t width, uint32_t height, uint32_t dw, uint32_t dh,
                          uint64_t *out_seq) {
    if (!vb || vb->failed || src->dmabuf_ino == dst->dmabuf_ino || !vb->nv12_scale_supported)
        return false;
    CachedBuf *sb = cache_get_planes(vb, src->dmabuf_fd, src->dmabuf_ino, src->dmabuf_size,
                                     width, height, src->stride, src->uv_offset, true);
    if (!sb) return false;
    CachedBuf *db = cache_get_planes(vb, dst->dmabuf_fd, dst->dmabuf_ino, dst->dmabuf_size,
                                     dw, dh, dst->stride, dst->uv_offset, false);
    if (!db) return false;

    BlitJob *j = acquire_ring_job(vb);
    if (!j) return false;
    VkCommandBufferBeginInfo cbi;
    memset(&cbi, 0, sizeof(cbi));
    cbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    cbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vb->pfn_begin_cmd(j->cmd, &cbi) != VK_SUCCESS) return false;

    VkImageMemoryBarrier pre[4];
    memset(pre, 0, sizeof(pre));
    VkImage imgs[4] = { sb->y_img, sb->uv_img, db->y_img, db->uv_img };
    for (int i = 0; i < 4; i++) {
        pre[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        pre[i].srcAccessMask = (i < 2) ? VK_ACCESS_MEMORY_WRITE_BIT : 0;
        pre[i].dstAccessMask = (i < 2) ? VK_ACCESS_TRANSFER_READ_BIT : VK_ACCESS_TRANSFER_WRITE_BIT;
        pre[i].oldLayout = (i < 2) ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED;
        pre[i].newLayout = (i < 2) ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        pre[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        pre[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        pre[i].image = imgs[i];
        pre[i].subresourceRange = (VkImageSubresourceRange){ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    }
    vb->pfn_cmd_barrier(j->cmd,
                        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                        0, 0, NULL, 0, NULL, 4, pre);

    VkImageBlit y_blit;
    memset(&y_blit, 0, sizeof(y_blit));
    y_blit.srcSubresource = (VkImageSubresourceLayers){ VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    y_blit.srcOffsets[1] = (VkOffset3D){ (int32_t)width, (int32_t)height, 1 };
    y_blit.dstSubresource = y_blit.srcSubresource;
    y_blit.dstOffsets[1] = (VkOffset3D){ (int32_t)dw, (int32_t)dh, 1 };
    vb->pfn_cmd_blit_img(j->cmd,
                         sb->y_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                         db->y_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                         1, &y_blit, VK_FILTER_LINEAR);

    uint32_t uvw = (width + 1u) / 2u;
    uint32_t uvh = (height + 1u) / 2u;
    VkImageBlit uv_blit = y_blit;
    uv_blit.srcOffsets[1] = (VkOffset3D){ (int32_t)uvw, (int32_t)uvh, 1 };
    uv_blit.dstOffsets[1] = (VkOffset3D){ (int32_t)((dw + 1u) / 2u), (int32_t)((dh + 1u) / 2u), 1 };
    vb->pfn_cmd_blit_img(j->cmd,
                         sb->uv_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                         db->uv_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                         1, &uv_blit, VK_FILTER_LINEAR);

    /* Return both DMA-BUFs in general layout before the next external use. */
    for (int i = 0; i < 4; i++) {
        pre[i].srcAccessMask = pre[i].dstAccessMask;
        pre[i].dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        pre[i].oldLayout = pre[i].newLayout;
        pre[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
    }
    vb->pfn_cmd_barrier(j->cmd,
                        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                        0, 0, NULL, 0, NULL, 4, pre);

    return submit_job(vb, j, NULL, NULL, -1, out_seq);
}

MojitoVkBlit *mojito_vk_blit_create(void) {
    const char *cpu_env = getenv("MOJITO_VA_CPU_COPY");
    if (cpu_env && cpu_env[0] == '1') {
        return NULL;
    }

    MojitoVkBlit *vb = (MojitoVkBlit *)calloc(1, sizeof(*vb));
    if (!vb) return NULL;

    vb->vk_lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!vb->vk_lib) {
        free(vb);
        return NULL;
    }

    vb->pfn_gipa = (PFN_vkGetInstanceProcAddr)dlsym(vb->vk_lib, "vkGetInstanceProcAddr");
    if (!vb->pfn_gipa) goto fail;

    PFN_vkCreateInstance pfn_create_inst = (PFN_vkCreateInstance)vb->pfn_gipa(VK_NULL_HANDLE, "vkCreateInstance");
    if (!pfn_create_inst) goto fail;

    VkApplicationInfo app;
    memset(&app, 0, sizeof(app));
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "mojito_vaapi_blit";
    app.apiVersion = VK_API_VERSION_1_1;

    VkInstanceCreateInfo ici;
    memset(&ici, 0, sizeof(ici));
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;

    if (pfn_create_inst(&ici, NULL, &vb->instance) != VK_SUCCESS) goto fail;

    vb->pfn_destroy_inst = (PFN_vkDestroyInstance)vb->pfn_gipa(vb->instance, "vkDestroyInstance");
    PFN_vkEnumeratePhysicalDevices pfn_enum_pd =
        (PFN_vkEnumeratePhysicalDevices)vb->pfn_gipa(vb->instance, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceProperties pfn_pd_props =
        (PFN_vkGetPhysicalDeviceProperties)vb->pfn_gipa(vb->instance, "vkGetPhysicalDeviceProperties");
    PFN_vkGetPhysicalDeviceMemoryProperties pfn_pd_mem =
        (PFN_vkGetPhysicalDeviceMemoryProperties)vb->pfn_gipa(vb->instance, "vkGetPhysicalDeviceMemoryProperties");
    PFN_vkGetPhysicalDeviceQueueFamilyProperties pfn_pd_qf =
        (PFN_vkGetPhysicalDeviceQueueFamilyProperties)vb->pfn_gipa(vb->instance, "vkGetPhysicalDeviceQueueFamilyProperties");
    PFN_vkEnumerateDeviceExtensionProperties pfn_enum_ext =
        (PFN_vkEnumerateDeviceExtensionProperties)vb->pfn_gipa(vb->instance, "vkEnumerateDeviceExtensionProperties");
    PFN_vkGetPhysicalDeviceFormatProperties2 pfn_fmt_props2 =
        (PFN_vkGetPhysicalDeviceFormatProperties2)vb->pfn_gipa(vb->instance, "vkGetPhysicalDeviceFormatProperties2");
    PFN_vkCreateDevice pfn_create_dev =
        (PFN_vkCreateDevice)vb->pfn_gipa(vb->instance, "vkCreateDevice");
    vb->pfn_gdpa = (PFN_vkGetDeviceProcAddr)vb->pfn_gipa(vb->instance, "vkGetDeviceProcAddr");

    if (!pfn_enum_pd || !pfn_pd_props || !pfn_pd_mem || !pfn_pd_qf || !pfn_enum_ext || !pfn_create_dev || !vb->pfn_gdpa) {
        goto fail;
    }

    uint32_t pd_cnt = 8;
    VkPhysicalDevice pds[8];
    if (pfn_enum_pd(vb->instance, &pd_cnt, pds) != VK_SUCCESS || pd_cnt == 0) goto fail;

    /* Pick first non-CPU GPU (Turnip Adreno 830) */
    bool workgroup_ok = false;
    vb->phys = VK_NULL_HANDLE;
    for (uint32_t i = 0; i < pd_cnt; i++) {
        VkPhysicalDeviceProperties props;
        pfn_pd_props(pds[i], &props);
        if (props.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU) {
            vb->phys = pds[i];
            workgroup_ok = props.limits.maxComputeWorkGroupInvocations >= 256 &&
                           props.limits.maxComputeWorkGroupSize[0] >= 8 &&
                           props.limits.maxComputeWorkGroupSize[1] >= 32;
            break;
        }
    }
    if (!vb->phys) goto fail;

    pfn_pd_mem(vb->phys, &vb->mem_props);

    uint32_t qf_cnt = 8;
    VkQueueFamilyProperties qfs[8];
    pfn_pd_qf(vb->phys, &qf_cnt, qfs);
    vb->queue_family = UINT32_MAX;
    for (uint32_t i = 0; i < qf_cnt; i++) {
        if (qfs[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_TRANSFER_BIT)) {
            vb->queue_family = i;
            if (qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) break;
        }
    }
    if (vb->queue_family == UINT32_MAX) goto fail;

    uint32_t ext_cnt = 0;
    pfn_enum_ext(vb->phys, NULL, &ext_cnt, NULL);
    bool push_descriptors = false, image_format_list = false;
    bool has_ext_fd = false, has_ext_dma = false, has_drm_mod = false;
    if (ext_cnt > 0) {
        VkExtensionProperties *exts = (VkExtensionProperties *)calloc(ext_cnt, sizeof(*exts));
        if (exts) {
            pfn_enum_ext(vb->phys, NULL, &ext_cnt, exts);
            for (uint32_t i = 0; i < ext_cnt; i++) {
                if (strcmp(exts[i].extensionName, "VK_KHR_external_memory_fd") == 0) has_ext_fd = true;
                else if (strcmp(exts[i].extensionName, "VK_EXT_external_memory_dma_buf") == 0) has_ext_dma = true;
                else if (!strcmp(exts[i].extensionName, "VK_KHR_push_descriptor")) push_descriptors = true;
                else if (!strcmp(exts[i].extensionName, "VK_KHR_image_format_list")) image_format_list = true;
                else if (strcmp(exts[i].extensionName, "VK_EXT_image_drm_format_modifier") == 0) has_drm_mod = true;
            }
            free(exts);
        }
    }
    if (!has_ext_fd || !has_ext_dma) goto fail;
    /* This instance targets Vulkan 1.1. Modifier images depend on
     * VK_KHR_image_format_list until it becomes core in 1.2. */
    has_drm_mod &= image_format_list;
    vb->has_drm_mod = has_drm_mod;

    if (has_drm_mod && pfn_fmt_props2 && (qfs[vb->queue_family].queueFlags & VK_QUEUE_GRAPHICS_BIT)) {
        const VkFormat fmts[] = { VK_FORMAT_R8_UNORM, VK_FORMAT_R8G8_UNORM };
        const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_BLIT_SRC_BIT |
            VK_FORMAT_FEATURE_BLIT_DST_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
        vb->nv12_scale_supported = true;
        for (unsigned f = 0; f < 2; ++f) {
            VkDrmFormatModifierPropertiesEXT mods[16];
            VkDrmFormatModifierPropertiesListEXT ml = {
                .sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT,
                .drmFormatModifierCount = 16, .pDrmFormatModifierProperties = mods,
            };
            VkFormatProperties2 fp2 = { .sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, .pNext = &ml };
            pfn_fmt_props2(vb->phys, fmts[f], &fp2);
            bool linear = false;
            for (uint32_t m = 0; m < ml.drmFormatModifierCount && m < 16; m++) {
                if (mods[m].drmFormatModifier == DRM_FORMAT_MOD_LINEAR &&
                    (mods[m].drmFormatModifierTilingFeatures & need) == need)
                    linear = true;
            }
            vb->nv12_scale_supported &= linear;
        }
    }

    const char *req_exts[5];
    uint32_t req_cnt = 0;
    req_exts[req_cnt++] = "VK_KHR_external_memory_fd";
    req_exts[req_cnt++] = "VK_EXT_external_memory_dma_buf";
    if (has_drm_mod) {
        req_exts[req_cnt++] = "VK_KHR_image_format_list";
        req_exts[req_cnt++] = "VK_EXT_image_drm_format_modifier";
    }
    if (push_descriptors && workgroup_ok && (qfs[vb->queue_family].queueFlags & VK_QUEUE_COMPUTE_BIT)) {
        vb->can_transform = true;
        req_exts[req_cnt++] = "VK_KHR_push_descriptor";
    }

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci;
    memset(&qci, 0, sizeof(qci));
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = vb->queue_family;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;

    VkDeviceCreateInfo dci;
    memset(&dci, 0, sizeof(dci));
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = req_cnt;
    dci.ppEnabledExtensionNames = req_exts;

    if (pfn_create_dev(vb->phys, &dci, NULL, &vb->dev) != VK_SUCCESS) goto fail;

#define LOAD_DEV_FN(field, name) do { \
    vb->field = (typeof(vb->field))vb->pfn_gdpa(vb->dev, #name); \
    if (!vb->field) goto fail; \
} while (0)

    PFN_vkGetDeviceQueue pfn_get_queue = (PFN_vkGetDeviceQueue)vb->pfn_gdpa(vb->dev, "vkGetDeviceQueue");
    if (!pfn_get_queue) goto fail;
    pfn_get_queue(vb->dev, vb->queue_family, 0, &vb->queue);

    LOAD_DEV_FN(pfn_destroy_dev, vkDestroyDevice);
    LOAD_DEV_FN(pfn_dev_wait_idle, vkDeviceWaitIdle);
    LOAD_DEV_FN(pfn_create_buf, vkCreateBuffer);
    LOAD_DEV_FN(pfn_destroy_buf, vkDestroyBuffer);
    LOAD_DEV_FN(pfn_get_buf_reqs, vkGetBufferMemoryRequirements);
    LOAD_DEV_FN(pfn_alloc_mem, vkAllocateMemory);
    LOAD_DEV_FN(pfn_free_mem, vkFreeMemory);
    LOAD_DEV_FN(pfn_bind_buf_mem, vkBindBufferMemory);
    LOAD_DEV_FN(pfn_get_fd_props, vkGetMemoryFdPropertiesKHR);
    LOAD_DEV_FN(pfn_get_fd, vkGetMemoryFdKHR);
    LOAD_DEV_FN(pfn_create_img, vkCreateImage);
    LOAD_DEV_FN(pfn_destroy_img, vkDestroyImage);
    LOAD_DEV_FN(pfn_get_img_reqs, vkGetImageMemoryRequirements);
    LOAD_DEV_FN(pfn_bind_img_mem, vkBindImageMemory);
    LOAD_DEV_FN(pfn_create_pool, vkCreateCommandPool);
    LOAD_DEV_FN(pfn_destroy_pool, vkDestroyCommandPool);
    LOAD_DEV_FN(pfn_alloc_cmds, vkAllocateCommandBuffers);
    LOAD_DEV_FN(pfn_reset_cmd, vkResetCommandBuffer);
    LOAD_DEV_FN(pfn_begin_cmd, vkBeginCommandBuffer);
    LOAD_DEV_FN(pfn_end_cmd, vkEndCommandBuffer);
    LOAD_DEV_FN(pfn_cmd_copy_buf, vkCmdCopyBuffer);
    LOAD_DEV_FN(pfn_cmd_blit_img, vkCmdBlitImage);
    LOAD_DEV_FN(pfn_cmd_barrier, vkCmdPipelineBarrier);
    LOAD_DEV_FN(pfn_create_fence, vkCreateFence);
    LOAD_DEV_FN(pfn_destroy_fence, vkDestroyFence);
    LOAD_DEV_FN(pfn_reset_fences, vkResetFences);
    LOAD_DEV_FN(pfn_get_fence_status, vkGetFenceStatus);
    LOAD_DEV_FN(pfn_wait_fences, vkWaitForFences);
    LOAD_DEV_FN(pfn_queue_submit, vkQueueSubmit);
#undef LOAD_DEV_FN

    VkCommandPoolCreateInfo pci;
    memset(&pci, 0, sizeof(pci));
    pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pci.queueFamilyIndex = vb->queue_family;
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    if (vb->pfn_create_pool(vb->dev, &pci, NULL, &vb->pool) != VK_SUCCESS) goto fail;

    VkCommandBuffer cmds[VK_BLIT_RING_SIZE];
    VkCommandBufferAllocateInfo cbai;
    memset(&cbai, 0, sizeof(cbai));
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = vb->pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = VK_BLIT_RING_SIZE;
    if (vb->pfn_alloc_cmds(vb->dev, &cbai, cmds) != VK_SUCCESS) goto fail;

    VkFenceCreateInfo fci;
    memset(&fci, 0, sizeof(fci));
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    for (int i = 0; i < VK_BLIT_RING_SIZE; i++) {
        vb->ring[i].cmd = cmds[i];
        vb->ring[i].cap_slot = -1;
        if (vb->pfn_create_fence(vb->dev, &fci, NULL, &vb->ring[i].fence) != VK_SUCCESS) goto fail;
    }

    mojito_va_log("vk_blit ready on Turnip GPU (drm_mod=%d compute=%d scale=%d)",
                  vb->has_drm_mod, vb->can_transform, vb->nv12_scale_supported);
    return vb;

fail:
    mojito_vk_blit_destroy(vb);
    return NULL;
}

void mojito_vk_blit_destroy(MojitoVkBlit *vb) {
    if (!vb) return;
    if (vb->dev && vb->pfn_dev_wait_idle) {
        vb->pfn_dev_wait_idle(vb->dev);
    }
    for (int i = 0; i < VK_BLIT_RING_SIZE; i++) {
        complete_job(vb, &vb->ring[i]);
        if (vb->ring[i].fence && vb->dev && vb->pfn_destroy_fence) {
            vb->pfn_destroy_fence(vb->dev, vb->ring[i].fence, NULL);
        }
    }
    if (vb->dev) {
        mojito_transform_destroy(vb->transform);
        for (int i = 0; i < VK_BLIT_CACHE_SIZE; i++) {
            cache_free_entry(vb, &vb->cache[i]);
        }
        if (vb->pool && vb->pfn_destroy_pool) vb->pfn_destroy_pool(vb->dev, vb->pool, NULL);
        if (vb->pfn_destroy_dev) vb->pfn_destroy_dev(vb->dev, NULL);
    }
    if (vb->instance && vb->pfn_destroy_inst) {
        vb->pfn_destroy_inst(vb->instance, NULL);
    }
    free(vb->row_copies);
    if (vb->vk_lib) dlclose(vb->vk_lib);
    free(vb);
}
