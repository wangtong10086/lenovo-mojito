#define _GNU_SOURCE
#include "vaapi_driver.h"
#include "encode_headers.h"
#include "vidc_output.h"

#include "rgb_layout.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <limits.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <time.h>

#ifndef DRM_FORMAT_R16
#define DRM_FORMAT_R16 fourcc_code('R', '1', '6', ' ')
#endif
#ifndef DRM_FORMAT_GR1616
#define DRM_FORMAT_GR1616 fourcc_code('G', 'R', '3', '2')
#endif
#ifndef DRM_FORMAT_P010
#define DRM_FORMAT_P010 fourcc_code('P', '0', '1', '0')
#endif

static int g_dbg = -1;

int mojito_va_debug_enabled(void) {
    if (g_dbg < 0) {
        const char *e = getenv("MOJITO_VA_DEBUG");
        g_dbg = (e && e[0] >= '1' && e[0] <= '9') ? (e[0] - '0') : 0;
    }
    return g_dbg;
}

void mojito_va_trace(const char *fmt, ...) {
    if (mojito_va_debug_enabled() < 2) return;
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[mojito_va_tr] ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
}

void mojito_va_log(const char *fmt, ...) {
    if (!mojito_va_debug_enabled()) return;
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[mojito_vaapi] ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
}

static const VAProfile kSupportedProfiles[] = {
    VAProfileNone,
    VAProfileH264ConstrainedBaseline,
    VAProfileH264Main,
    VAProfileH264High,
    VAProfileHEVCMain,
    VAProfileHEVCMain10,
    VAProfileVP9Profile0,
    VAProfileVP9Profile2,
    VAProfileAV1Profile0,
};

static uint32_t rt_format_for_profile(VAProfile p) {
    if (p == VAProfileNone)
        return VA_RT_FORMAT_YUV420 | VA_RT_FORMAT_YUV420_10 | VA_RT_FORMAT_RGB32;
    if (p == VAProfileHEVCMain10 || p == VAProfileVP9Profile2 || p == VAProfileAV1Profile0)
        return VA_RT_FORMAT_YUV420 | VA_RT_FORMAT_YUV420_10;
    return VA_RT_FORMAT_YUV420;
}

static uint32_t drm_format_to_va_fourcc(uint32_t df) {
    for (int i = 0; i < RGB_FORMATS; ++i)
        if (rgb_formats[i].drm == df) return rgb_formats[i].va;
    switch (df) {
        case DRM_FORMAT_P010:     return VA_FOURCC_P010;
        case DRM_FORMAT_YUV420:   return VA_FOURCC_I420;
        case DRM_FORMAT_YVU420:   return VA_FOURCC_YV12;
        case DRM_FORMAT_NV12:     return VA_FOURCC_NV12;
        default:                  return 0;
    }
}

static uint32_t align_up(uint32_t v, uint32_t a) {
    return (v + a - 1u) & ~(a - 1u);
}

MojitoBuffer *drv_find_buffer(MojitoDriver *drv, VABufferID id) {
    if (!drv || id == VA_INVALID_ID || id == 0 || id >= MAX_BUFFERS) return NULL;
    return drv->buffers[id].in_use ? &drv->buffers[id] : NULL;
}

MojitoSurface *drv_find_surface(MojitoDriver *drv, VASurfaceID id) {
    if (!drv || id == VA_INVALID_ID || id == 0 || id >= MAX_SURFACES) return NULL;
    return drv->surfaces[id].in_use ? &drv->surfaces[id] : NULL;
}

static MojitoConfig *drv_find_config(MojitoDriver *drv, VAConfigID id) {
    if (!drv || id == VA_INVALID_ID || id == 0 || id >= MAX_CONFIGS) return NULL;
    return drv->configs[id].in_use ? &drv->configs[id] : NULL;
}

static MojitoContext *drv_find_context(MojitoDriver *drv, VAContextID id) {
    if (!drv || id == VA_INVALID_ID || id == 0 || id >= MAX_CONTEXTS) return NULL;
    return drv->contexts[id].in_use ? &drv->contexts[id] : NULL;
}

MojitoImage *drv_find_image(MojitoDriver *drv, VAImageID id) {
    if (!drv || id == VA_INVALID_ID || id == 0 || id >= MAX_IMAGES) return NULL;
    return drv->images[id].in_use ? &drv->images[id] : NULL;
}

static void surface_release_v4l2_slot(MojitoSurface *s) {
    if (!s) return;
    if (s->v4l2_cap_slot >= 0 && s->dec_ctx && s->dec_ctx->dec) {
        iris3_dec_release_slot(s->dec_ctx->dec, s->v4l2_cap_slot);
    }
    if (s->v4l2_cap_slot >= 0) {
        s->v4l2_cap_slot = -1;
        if (!s->dmabuf_owned && !s->imported_ext) {
            s->dmabuf_fd = -1;
            s->dmabuf_ino = 0;
            s->exported = false;
        }
    }
}

static uint64_t fd_get_ino(int fd) {
    if (fd < 0) return 0;
    struct stat st;
    if (fstat(fd, &st) == 0) return (uint64_t)st.st_ino;
    return 0;
}

static void surface_release_dmabuf(MojitoDriver *drv, MojitoSurface *s) {
    if (!s) return;
    if (s->dec_ctx && s->dec_ctx->dec && s->dmabuf_ino != 0) {
        Iris3Dec *dec = s->dec_ctx->dec;
        for (int t = 0; t < 20 && dec->queued_cap_is_direct &&
                        dec->queued_cap_ino == s->dmabuf_ino; t++) {
            iris3_dec_poll_drain(dec, 5);
        }
    }
    if (drv && s->dmabuf_ino != 0) {
        for (int i = 1; i < MAX_CONTEXTS; i++) {
            if (drv->contexts[i].in_use && drv->contexts[i].dec) {
                iris3_dec_forget_ino(drv->contexts[i].dec, s->dmabuf_ino);
            }
        }
    }
    if (drv && drv->vk_blit) {
        if (s->pending_gpu_seq) {
            mojito_vk_blit_wait_seq(drv->vk_blit, s->pending_gpu_seq);
            s->pending_gpu_seq = 0;
        }
        if ((s->dmabuf_owned || s->imported_ext) && s->dmabuf_ino != 0) {
            mojito_vk_blit_evict_ino(drv->vk_blit, s->dmabuf_ino);
        }
    }
    surface_release_v4l2_slot(s);
    if ((s->dmabuf_owned || s->imported_ext) && s->dmabuf_fd >= 0) {
        close(s->dmabuf_fd);
    }
    s->dmabuf_fd = -1;
    s->dmabuf_ino = 0;
    s->dmabuf_owned = false;
    s->imported_ext = false;
    s->exported = false;
    s->pending_gpu_seq = 0;
}

/* Ensure a surface has a valid CPU/GPU-accessible DMA-BUF (allocating linear NV12/P010/RGB32/I420 if needed) */
static bool surface_ensure_dmabuf(MojitoDriver *drv, MojitoSurface *s) {
    if (s->dmabuf_fd >= 0) return true;
    uint32_t stride, ah, uv_off, sz;
    if (rgb_layout(s->fourcc)) {
        stride = align_up(s->width * 4u, 256u);
        ah = align_up(s->height, 16u);
        uv_off = 0;
        sz = stride * ah;
    } else if (s->fourcc == VA_FOURCC_I420 || s->fourcc == VA_FOURCC_YV12) {
        stride = align_up(s->width, 64u);
        ah = align_up(s->height, 16u);
        uv_off = stride * ah;
        sz = uv_off + (stride / 2u) * (ah / 2u) * 2u;
    } else {
        uint32_t bpp = (s->fourcc == VA_FOURCC_P010) ? 2u : 1u;
        stride = align_up(s->width * bpp, 128u);
        ah = align_up(s->height, 32u);
        uv_off = stride * ah;
        sz = uv_off + stride * (ah / 2u);
    }
    sz = align_up(sz, 4096u);
    int fd = mojito_dmabuf_alloc(drv, sz);
    if (fd < 0) return false;
    s->dmabuf_fd = fd;
    s->dmabuf_ino = fd_get_ino(fd);
    s->dmabuf_owned = true;
    s->imported_ext = false;
    s->dmabuf_size = sz;
    s->stride = stride;
    s->aligned_h = ah;
    s->uv_offset = uv_off;
    s->crop_w = s->width;
    s->crop_h = s->height;
    return true;
}

static uint32_t va_fourcc_to_v4l2_pixfmt(uint32_t f) {
    if (f == VA_FOURCC_P010) return V4L2_PIX_FMT_P010;
    if (f == VA_FOURCC_NV12) return V4L2_PIX_FMT_NV12;
    return 0;
}

/* Allocate a DMA-BUF matching the active Iris3 CAPTURE layout when dimensions match */
static bool surface_ensure_dmabuf_for_dec(MojitoDriver *drv, MojitoSurface *s, Iris3Dec *dec) {
    if (s->dmabuf_fd >= 0) return true;
    if (dec && dec->cap_started &&
        !rgb_layout(s->fourcc) &&
        s->fourcc != VA_FOURCC_I420 && s->fourcc != VA_FOURCC_YV12 &&
        dec->cap_buf_size > 0 && dec->cap_stride > 0 && dec->cap_aligned_h > 0) {
        uint32_t bpp = (dec->cap_fourcc == V4L2_PIX_FMT_P010) ? 2u : 1u;
        bool dims_match = dec->cap_stride >= s->width * bpp &&
                          dec->cap_aligned_h >= s->height &&
                          (dec->cap_crop_w == 0 || dec->cap_crop_w == s->width) &&
                          (dec->cap_crop_h == 0 || dec->cap_crop_h == s->height);
        if (dims_match) {
            uint32_t sz = (uint32_t)dec->cap_buf_size;
            int fd = mojito_dmabuf_alloc(drv, sz);
            if (fd < 0) return false;
            s->dmabuf_fd = fd;
            s->dmabuf_ino = fd_get_ino(fd);
            s->dmabuf_owned = true;
            s->imported_ext = false;
            s->dmabuf_size = sz;
            s->stride = dec->cap_stride;
            s->aligned_h = dec->cap_aligned_h;
            s->uv_offset = dec->cap_stride * dec->cap_aligned_h;
            s->fourcc = (dec->cap_fourcc == V4L2_PIX_FMT_P010) ? VA_FOURCC_P010 : VA_FOURCC_NV12;
            s->crop_w = dec->cap_crop_w ? dec->cap_crop_w : s->width;
            s->crop_h = dec->cap_crop_h ? dec->cap_crop_h : s->height;
            return true;
        }
    }
    return surface_ensure_dmabuf(drv, s);
}

/* Promote a pinned V4L2 capture surface to an owned DMA-BUF so its V4L2 slot can return to Iris3 */
static bool surface_promote_from_v4l2(MojitoDriver *drv, MojitoSurface *s) {
    if (!s || s->v4l2_cap_slot < 0 || s->dmabuf_fd < 0 || s->dmabuf_size == 0) return false;
    int old_fd = s->dmabuf_fd;
    uint32_t sz = s->dmabuf_size;
    int new_fd = mojito_dmabuf_alloc(drv, sz);
    if (new_fd < 0) return false;

    void *src = mmap(NULL, sz, PROT_READ, MAP_SHARED, old_fd, 0);
    void *dst = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, new_fd, 0);
    if (src == MAP_FAILED || dst == MAP_FAILED) {
        if (src != MAP_FAILED) munmap(src, sz);
        if (dst != MAP_FAILED) munmap(dst, sz);
        close(new_fd);
        return false;
    }
    mojito_dmabuf_sync(old_fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
    mojito_dmabuf_sync(new_fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);
    memcpy(dst, src, sz);
    mojito_dmabuf_sync(new_fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
    mojito_dmabuf_sync(old_fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
    munmap(src, sz);
    munmap(dst, sz);

    surface_release_v4l2_slot(s);
    s->dmabuf_fd = new_fd;
    s->dmabuf_ino = fd_get_ino(new_fd);
    s->dmabuf_owned = true;
    s->imported_ext = false;
    return true;
}

static void on_vk_blit_done(void *user, int cap_slot) {
    Iris3Dec *dec = (Iris3Dec *)user;
    if (dec && cap_slot >= 0) {
        iris3_dec_release_slot(dec, cap_slot);
    }
}

static void on_iris3_cap_evict(void *user, Iris3Dec *dec) {
    MojitoDriver *drv = (MojitoDriver *)user;
    if (!drv || !drv->vk_blit || !dec) return;
    mojito_vk_blit_drain_user(drv->vk_blit, dec);
    for (uint32_t i = 0; i < dec->cap_count && i < IRIS3_MAX_CAP_BUFS; i++) {
        if (dec->cap_inos[i] != 0) {
            mojito_vk_blit_evict_ino(drv->vk_blit, dec->cap_inos[i]);
        }
    }
}

/* Called by Iris3Dec when a decoded frame completes for surface_id */
static void on_iris3_frame(void *user, uint32_t surface_id, uint32_t seq,
                           int cap_slot, int dmabuf_fd, uint32_t size,
                           uint32_t stride, uint32_t aligned_h,
                           uint32_t crop_w, uint32_t crop_h,
                           uint32_t v4l2_fourcc, uint32_t bytesused) {
    MojitoDriver *drv = (MojitoDriver *)user;
    if (drv->vk_blit) {
        mojito_vk_blit_poll(drv->vk_blit);
    }
    MojitoSurface *s = drv_find_surface(drv, surface_id);
    if (!s) {
        /* Surface was destroyed before decode finished -> release slot immediately */
        if (cap_slot >= 0) {
            for (int i = 1; i < MAX_CONTEXTS; i++) {
                if (drv->contexts[i].in_use && drv->contexts[i].dec) {
                    Iris3Dec *dec = drv->contexts[i].dec;
                    if ((uint32_t)cap_slot < dec->cap_count && dec->cap_fds[cap_slot] == dmabuf_fd) {
                        iris3_dec_release_slot(dec, cap_slot);
                        break;
                    }
                }
            }
        }
        return;
    }

    if (bytesused == 0 || dmabuf_fd < 0 ||
        (cap_slot < 0 && cap_slot != IRIS3_CAP_SLOT_DIRECT_HIT &&
         cap_slot != IRIS3_CAP_SLOT_DIRECT_MISS)) {
        s->decoded_seq = seq;
        s->hidden_done = true;
        return;
    }

    Iris3Dec *dec = (s->dec_ctx && s->dec_ctx->dec) ? s->dec_ctx->dec : NULL;

    /* Fast path: Iris3 VPU decoded directly into s->dmabuf_fd (0 copy, 0 vk_blit!) */
    if (cap_slot == IRIS3_CAP_SLOT_DIRECT_HIT && s->dmabuf_fd >= 0 &&
        (dmabuf_fd == s->dmabuf_fd ||
         (s->dmabuf_ino != 0 && fd_get_ino(dmabuf_fd) == s->dmabuf_ino))) {
        s->v4l2_cap_slot = -1;
        s->crop_w = crop_w ? crop_w : s->width;
        s->crop_h = crop_h ? crop_h : s->height;
        s->decoded_seq = seq;
        s->hidden_done = false;
        return;
    }

    bool is_direct_miss = (cap_slot == IRIS3_CAP_SLOT_DIRECT_MISS ||
                           cap_slot == IRIS3_CAP_SLOT_DIRECT_HIT);
    bool must_copy_in_place = is_direct_miss ||
                              ((s->exported || s->imported_ext || s->derived_count) &&
                               s->dmabuf_fd >= 0 && s->v4l2_cap_slot < 0) ||
                              (dec && dec->direct_mode);

    /*
     * Copy/convert decoded pixels IN-PLACE into s->dmabuf_fd when:
     *  - surface was exported/imported externally (e.g. P010->NV12 or stride fallback), or
     *  - direct_mode fell back to a scratch slot / reorder miss (never pin scratch slots!).
     * For exported/imported surfaces on scratch slots, offload to Turnip Vulkan vk_blit.
     * On 8-bit NV12 direct hits above, this entire block (and vk_blit init) is bypassed!
     */
    if (must_copy_in_place) {
        if (!s->exported && !s->imported_ext && !s->derived_count &&
            v4l2_fourcc == V4L2_PIX_FMT_P010 && s->fourcc != VA_FOURCC_P010) {
            surface_release_dmabuf(drv, s);
            s->fourcc = VA_FOURCC_P010;
        }
        if (s->dmabuf_fd < 0 && !surface_ensure_dmabuf_for_dec(drv, s, dec)) {
            if (cap_slot >= 0 && dec) iris3_dec_release_slot(dec, cap_slot);
            s->decoded_seq = seq;
            return;
        }

        uint32_t src_uv_off = stride * aligned_h;
        if (!is_direct_miss && cap_slot >= 0 && (s->exported || s->imported_ext)) {
            uint64_t src_ino = (dec && (uint32_t)cap_slot < dec->cap_count && dec->cap_inos[cap_slot])
                ? dec->cap_inos[cap_slot]
                : fd_get_ino(dmabuf_fd);
            if (s->dmabuf_ino == 0) s->dmabuf_ino = fd_get_ino(s->dmabuf_fd);

            if (!drv->vk_blit && !drv->vk_blit_tried) {
                drv->vk_blit_tried = true;
                drv->vk_blit = mojito_vk_blit_create();
            }

            bool gpu_done = false;
            if (drv->vk_blit && dec) {
                uint64_t gseq = 0;
                uint32_t cw = crop_w ? crop_w : s->width;
                uint32_t ch = crop_h ? crop_h : s->height;
                if (cw > s->width) cw = s->width;
                if (ch > s->height) ch = s->height;

                if (v4l2_fourcc == V4L2_PIX_FMT_P010 && s->fourcc == VA_FOURCC_NV12) {
                    if (cw > s->stride) cw = s->stride;
                    if (cw * 2u > stride) cw = stride / 2u;
                    gpu_done = mojito_vk_blit_p010_to_nv12(
                        drv->vk_blit,
                        dmabuf_fd, src_ino, size, stride, src_uv_off,
                        s->dmabuf_fd, s->dmabuf_ino, s->dmabuf_size, s->stride, s->uv_offset,
                        cw, ch, on_vk_blit_done, dec, cap_slot, &gseq);
                } else {
                    uint32_t bpp = (v4l2_fourcc == V4L2_PIX_FMT_P010) ? 2u : 1u;
                    gpu_done = mojito_vk_blit_copy(
                        drv->vk_blit,
                        dmabuf_fd, src_ino, size, stride, src_uv_off,
                        s->dmabuf_fd, s->dmabuf_ino, s->dmabuf_size, s->stride, s->uv_offset,
                        cw, ch, bpp, on_vk_blit_done, dec, cap_slot, &gseq);
                }
                if (gpu_done) {
                    s->pending_gpu_seq = gseq;
                    s->v4l2_cap_slot = -1;
                    s->crop_w = crop_w ? crop_w : s->width;
                    s->crop_h = crop_h ? crop_h : s->height;
                    s->decoded_seq = seq;
                    s->hidden_done = false;
                    return;
                }
            }
        }

        /* Synchronous CPU fallback (non-exported scratch fallback, reorder miss, or no vk_blit) */
        if (dmabuf_fd != s->dmabuf_fd) {
            uint8_t *src = (uint8_t *)mmap(NULL, size, PROT_READ, MAP_SHARED, dmabuf_fd, 0);
            uint8_t *dst = (uint8_t *)mmap(NULL, s->dmabuf_size, PROT_READ | PROT_WRITE, MAP_SHARED, s->dmabuf_fd, 0);
            if (src != MAP_FAILED && dst != MAP_FAILED) {
                mojito_dmabuf_sync(dmabuf_fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
                mojito_dmabuf_sync(s->dmabuf_fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);
                if (v4l2_fourcc == V4L2_PIX_FMT_P010 && s->fourcc == VA_FOURCC_NV12) {
                    uint32_t cw = crop_w ? crop_w : s->width;
                    uint32_t ch = crop_h ? crop_h : s->height;
                    if (cw > s->width) cw = s->width;
                    if (ch > s->height) ch = s->height;
                    if (cw > s->stride) cw = s->stride;
                    if (cw * 2u > stride) cw = stride / 2u;
                    mojito_p010_to_nv12_planes(src, stride, src + src_uv_off,
                                              dst, s->stride, dst + s->uv_offset, cw, ch);
                } else if (s->stride == stride && s->uv_offset == src_uv_off && s->dmabuf_size >= size) {
                    memcpy(dst, src, size);
                } else {
                    uint32_t bpp = (v4l2_fourcc == V4L2_PIX_FMT_P010) ? 2u : 1u;
                    uint32_t width = crop_w && crop_w < s->width ? crop_w : s->width;
                    uint32_t cw = width * bpp;
                    if (cw > s->stride) cw = s->stride;
                    if (cw > stride) cw = stride;
                    uint32_t ch = crop_h ? crop_h : s->height;
                    if (ch > s->height) ch = s->height;
                    for (uint32_t r = 0; r < ch; r++) {
                        size_t so = (size_t)r * stride;
                        size_t dof = (size_t)r * s->stride;
                        if (so + cw <= size && dof + cw <= s->dmabuf_size)
                            memcpy(dst + dof, src + so, cw);
                    }
                    uint32_t uvh = (ch + 1) / 2;
                    cw = ((width + 1u) & ~1u) * bpp;
                    if (cw > s->stride) cw = s->stride;
                    if (cw > stride) cw = stride;
                    for (uint32_t r = 0; r < uvh; r++) {
                        size_t so = (size_t)src_uv_off + (size_t)r * stride;
                        size_t dof = (size_t)s->uv_offset + (size_t)r * s->stride;
                        if (so + cw <= size && dof + cw <= s->dmabuf_size)
                            memcpy(dst + dof, src + so, cw);
                    }
                }
                mojito_dmabuf_sync(s->dmabuf_fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
                mojito_dmabuf_sync(dmabuf_fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
            }
            if (src != MAP_FAILED) munmap(src, size);
            if (dst != MAP_FAILED) munmap(dst, s->dmabuf_size);
        }

        if (cap_slot >= 0 && dec) {
            iris3_dec_release_slot(dec, cap_slot);
        }
        s->v4l2_cap_slot = -1;
        s->crop_w = crop_w ? crop_w : s->width;
        s->crop_h = crop_h ? crop_h : s->height;
        s->decoded_seq = seq;
        s->hidden_done = false;
        return;
    }

    /* Release any old buffer or V4L2 slot owned by this surface */
    surface_release_dmabuf(drv, s);

    s->dmabuf_fd = dmabuf_fd;
    s->dmabuf_ino = fd_get_ino(dmabuf_fd);
    s->dmabuf_owned = false;
    s->imported_ext = false;
    s->v4l2_cap_slot = cap_slot;
    s->dmabuf_size = size;
    s->stride = stride;
    s->aligned_h = aligned_h;
    s->uv_offset = stride * aligned_h;
    s->crop_w = crop_w ? crop_w : s->width;
    s->crop_h = crop_h ? crop_h : s->height;
    s->fourcc = (v4l2_fourcc == V4L2_PIX_FMT_P010) ? VA_FOURCC_P010 : VA_FOURCC_NV12;
    s->decoded_seq = seq;
    s->hidden_done = false;
    s->pin_order = ++drv->pin_seq;
}

/* Called by Iris3Dec when capture slot pool is running low or tearing down */
static bool on_iris3_reclaim(void *user, Iris3Dec *dec) {
    MojitoDriver *drv = (MojitoDriver *)user;
    if (drv->vk_blit) {
        uint32_t before = dec->cap_queued_cnt;
        mojito_vk_blit_poll(drv->vk_blit);
        if (dec->direct_mode) {
            uint32_t first = dec->scratch_first < dec->cap_count ? dec->scratch_first : 0;
            for (uint32_t i = first; i < dec->cap_count; i++) {
                if (!dec->cap_in_v4l2[i] && !dec->cap_pinned[i]) return true;
            }
            mojito_vk_blit_drain_user(drv->vk_blit, dec);
            for (uint32_t i = first; i < dec->cap_count; i++) {
                if (!dec->cap_in_v4l2[i] && !dec->cap_pinned[i]) return true;
            }
            return false;
        }
        if (dec->cap_queued_cnt > before) return true;
        mojito_vk_blit_drain_user(drv->vk_blit, dec);
        if (dec->cap_queued_cnt > before) return true;
    }
    if (dec->direct_mode) return false;
    MojitoSurface *oldest = NULL;
    for (int i = 1; i < MAX_SURFACES; i++) {
        MojitoSurface *s = &drv->surfaces[i];
        if (!s->in_use || s->v4l2_cap_slot < 0) continue;
        if (!s->dec_ctx || s->dec_ctx->dec != dec) continue;
        if (!oldest || s->pin_order < oldest->pin_order) {
            oldest = s;
        }
    }
    if (!oldest) return false;
    if (!surface_promote_from_v4l2(drv, oldest)) {
        /* Fallback: release slot directly so VPU never deadlocks */
        surface_release_v4l2_slot(oldest);
    }
    return true;
}

static void enc_retire(MojitoContext *c, bool failed) {
    MojitoEncode *job = &c->enc_pending[c->enc_head];
    MojitoBuffer *b = job->coded;
    b->coded_len = failed ? 0 : job->prefix + job->packet.used;
    b->coded_keyframe = !failed && job->packet.key;
    b->encoder = job->source->encoder = NULL;
    b->encode_failed = job->source->encode_failed = failed;
    c->enc_head = (c->enc_head + 1) % MOJITO_ENC_DEPTH;
    --c->enc_queued;
}

/* STREAMOFF and close precede releasing *any* queued surface. */
static VAStatus enc_abort(MojitoContext *c) {
    iris3_enc_destroy(c->enc);
    c->enc = NULL;
    while (c->enc_queued) enc_retire(c, true);
    return VA_STATUS_ERROR_ENCODING_ERROR;
}

/* Under drv->lock. Stop at the requested buffer instead of draining later
 * frames. Without a target, retire at most count frames. */
static VAStatus enc_complete(MojitoContext *c, MojitoContext **target, unsigned count, bool wait) {
    while (c && c->enc_queued && count-- && (!target || *target == c)) {
        MojitoEncode *job = &c->enc_pending[c->enc_head];
        MojitoBuffer *b = job->coded;
        int rc = iris3_enc_receive(c->enc, &job->packet, b->coded_data + job->prefix,
                                   b->coded_cap - job->prefix, wait);
        if (rc < 0) return enc_abort(c);
        if (!rc) return VA_STATUS_ERROR_TIMEDOUT;
        enc_retire(c, false);
    }
    return VA_STATUS_SUCCESS;
}

static VAStatus enc_sync(MojitoContext **owner, bool wait) {
    return *owner ? enc_complete(*owner, owner, MOJITO_ENC_DEPTH, wait) : VA_STATUS_SUCCESS;
}

static bool submit_av1_frame_locked(MojitoDriver *drv, MojitoContext *c, const Av1PendingFrame *pf,
                                    uint8_t refresh_flags, bool emit_show_frame, bool commit_dpb) {
    if (!drv || !c || !c->dec || !pf) return false;
    bb_reset(&c->bs_buf);
    if (!synth_av1_serialize(c, pf, refresh_flags, emit_show_frame, commit_dpb, &c->bs_buf) ||
        c->bs_buf.error || c->bs_buf.len == 0) {
        mojito_va_log("EndPicture AV1 serialize failed len=%zu", c->bs_buf.len);
        return false;
    }

    if (!emit_show_frame) {
        /* DPB-only hidden re-commit: no display surface attached (sid=0) */
        uint32_t seq = 0;
        return iris3_dec_submit_direct(c->dec, c->bs_buf.data, c->bs_buf.len,
                                       0, true, -1, 0, 0, 0, 0, 0, &seq) == 0;
    }

    MojitoSurface *target = drv_find_surface(drv, pf->target_id);
    MojitoSurface *out_target = drv_find_surface(drv, pf->display_target_id);
    if (!out_target) out_target = target;
    if (!out_target) {
        uint32_t seq = 0;
        return iris3_dec_submit_direct(c->dec, c->bs_buf.data, c->bs_buf.len,
                                       0, true, -1, 0, 0, 0, 0, 0, &seq) == 0;
    }

    /* Delayed AV1 submission can name a separate display surface. */
    if (out_target->borrower || enc_sync(&out_target->encoder, true)) return false;
    out_target->encode_failed = false;
    if (out_target != target) {
        if (drv->vk_blit && out_target->pending_gpu_seq != 0) {
            if (!mojito_vk_blit_wait_seq(drv->vk_blit, out_target->pending_gpu_seq)) return false;
            out_target->pending_gpu_seq = 0;
        }
        surface_release_v4l2_slot(out_target);
        out_target->dec_ctx = c;
    }

    bool want_p010 = (out_target->fourcc == VA_FOURCC_P010 ||
                      out_target->rt_format == VA_RT_FORMAT_YUV420_10);
    c->dec->pix_fourcc = want_p010 ? V4L2_PIX_FMT_P010 : V4L2_PIX_FMT_NV12;

    if (c->dec->direct_mode && out_target->dmabuf_fd < 0) {
        surface_ensure_dmabuf_for_dec(drv, out_target, c->dec);
    }

    uint32_t seq = 0;
    if (iris3_dec_submit_direct(c->dec, c->bs_buf.data, c->bs_buf.len,
                                out_target->id, false,
                                out_target->dmabuf_fd, out_target->dmabuf_ino,
                                out_target->dmabuf_size, out_target->stride,
                                out_target->aligned_h,
                                va_fourcc_to_v4l2_pixfmt(out_target->fourcc),
                                &seq) < 0) {
        return false;
    }
    out_target->submitted_seq = seq;
    if (target && out_target != target) {
        target->submitted_seq = seq;
        target->decoded_seq = seq;
        target->hidden_done = true;
    }
    return true;
}

static void maybe_flush_av1_pending_locked(MojitoDriver *drv, MojitoSurface *s) {
    if (!s || !s->dec_ctx) return;
    MojitoContext *c = s->dec_ctx;
    if (c->profile != VAProfileAV1Profile0) return;
    if (!c->av1.pending.valid || c->av1.pending.displayed) return;
    if (s->id != c->av1.pending.display_target_id &&
        s->id != c->av1.pending.target_id &&
        s->id != c->av1.pending.ref_surf) {
        return;
    }
    /*
     * Early display flush before next frame's ref_frame_map is known:
     * submit with refresh_frame_flags=0 so Iris3 produces exact display pixels
     * without evicting any of the 8 DPB slots. When the next frame arrives, if
     * ref_frame_map actually references this frame, we commit its exact DPB slot(s)
     * with a hidden show_frame=0 re-submit before decoding the next frame.
     */
    if (submit_av1_frame_locked(drv, c, &c->av1.pending, 0x00u, true, false)) {
        c->av1.pending.displayed = true;
    }
}

/* DMA_BUF_IOCTL_SYNC handles CPU cache maintenance only. KGSL and Iris
 * submit independently, so observe the latest dma_resv writer before giving
 * an exported/imported buffer to a reader. Private surfaces stay syscall-free. */
static uint64_t monotonic_ns(void);
static VAStatus sync_writer(const MojitoSurface *s, bool wait) {
    if ((!s->exported && !s->imported_ext && !s->borrower) || s->dmabuf_fd < 0)
        return VA_STATUS_SUCCESS;
    short ready = s->borrower ? POLLOUT : POLLIN;
    struct pollfd p = { .fd = s->dmabuf_fd, .events = ready };
    uint64_t deadline = 0;
    int timeout = 0;
    for (;;) {
        int rc = poll(&p, 1, timeout);
        if (rc > 0) {
            if (p.revents & (POLLERR | POLLHUP | POLLNVAL))
                return VA_STATUS_ERROR_OPERATION_FAILED;
            if (p.revents & ready) return VA_STATUS_SUCCESS;
            return VA_STATUS_ERROR_OPERATION_FAILED;
        }
        if (rc < 0 && errno != EINTR) return VA_STATUS_ERROR_OPERATION_FAILED;
        if (!wait) return VA_STATUS_ERROR_TIMEDOUT;
        uint64_t now = monotonic_ns();
        if (!deadline) {
            deadline = now + 3000000000ull;
            mojito_va_trace("wait external writer surface=%#x", s->id);
        }
        if (now >= deadline) return VA_STATUS_ERROR_TIMEDOUT;
        timeout = (int)((deadline - now + 999999ull) / 1000000ull);
    }
}

static VAStatus sync_surface_locked(MojitoDriver *drv, MojitoSurface *s) {
    if (!s) return VA_STATUS_SUCCESS;
    if (s->borrower) return VA_STATUS_ERROR_SURFACE_BUSY;
    VAStatus st = enc_sync(&s->encoder, true);
    if (st || s->encode_failed) return VA_STATUS_ERROR_ENCODING_ERROR;
    maybe_flush_av1_pending_locked(drv, s);
    if (s->dec_ctx && s->dec_ctx->dec && s->submitted_seq != 0 && s->decoded_seq < s->submitted_seq) {
        Iris3Dec *dec = s->dec_ctx->dec;
        /* Fast poll loop (typical decode latency is 1-5ms) */
        for (int i = 0; i < 40; i++) {
            iris3_dec_poll_drain(dec, 5);
            if (s->decoded_seq >= s->submitted_seq) break;
        }
        if (s->decoded_seq < s->submitted_seq) {
            /* If still held in hardware reorder buffer (e.g. EOS on B-frame HEVC), flush */
            mojito_va_log("sync_surface(%u) pending (sub=%u dec=%u) -> flushing VPU",
                         s->id, s->submitted_seq, s->decoded_seq);
            iris3_dec_flush(dec);
            for (int i = 0; i < 20 && s->decoded_seq < s->submitted_seq; i++) {
                iris3_dec_poll_drain(dec, 10);
            }
        }
    }
    if (s->decoded_seq < s->submitted_seq) return VA_STATUS_ERROR_DECODING_ERROR;
    if (drv && s->pending_gpu_seq != 0) {
        if (!mojito_vk_blit_wait_seq(drv->vk_blit, s->pending_gpu_seq))
            return VA_STATUS_ERROR_OPERATION_FAILED;
        s->pending_gpu_seq = 0;
    }
    return sync_writer(s, true);
}

/* ==================== VA-API VTABLE ==================== */

static VAStatus mojito_QueryConfigProfiles(VADriverContextP ctx, VAProfile *list, int *num_profiles) {
    (void)ctx;
    int cnt = (int)(sizeof(kSupportedProfiles) / sizeof(kSupportedProfiles[0]));
    memcpy(list, kSupportedProfiles, sizeof(kSupportedProfiles));
    *num_profiles = cnt;
    return VA_STATUS_SUCCESS;
}

static VAStatus mojito_QueryConfigEntrypoints(VADriverContextP ctx, VAProfile profile,
                                             VAEntrypoint *entrypoints, int *num_entrypoints) {
    MojitoDriver *drv = ctx->pDriverData;
    int c = 0;
    switch (profile) {
        case VAProfileNone:
            entrypoints[c++] = VAEntrypointVideoProc;
            break;
        case VAProfileH264ConstrainedBaseline:
        case VAProfileH264Main:
        case VAProfileH264High:
        case VAProfileHEVCMain:
            entrypoints[c++] = VAEntrypointVLD;
            /* Preallocated displays only own decoder sessions. */
            if (!drv->pool) entrypoints[c++] = VAEntrypointEncSlice;
            break;
        case VAProfileHEVCMain10:
        case VAProfileVP9Profile0:
        case VAProfileVP9Profile2:
        case VAProfileAV1Profile0:
            entrypoints[c++] = VAEntrypointVLD;
            break;
        default:
            mojito_va_trace("QueryConfigEntrypoints unsupported prof=%d", profile);
            *num_entrypoints = 0;
            return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
    }
    *num_entrypoints = c;
    return VA_STATUS_SUCCESS;
}

static VAStatus check_entrypoint(VADriverContextP ctx, VAProfile profile, VAEntrypoint entrypoint) {
    VAEntrypoint supported[2];
    int n = 0;
    VAStatus status = mojito_QueryConfigEntrypoints(ctx, profile, supported, &n);
    if (status != VA_STATUS_SUCCESS) return status;
    for (int i = 0; i < n; ++i)
        if (supported[i] == entrypoint) return VA_STATUS_SUCCESS;
    return VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT;
}

/* Borrowed handles can outlive the context and retain their controls. Only
 * change the priority on independent encoder and decoder sessions. */
static bool supports_priority(const MojitoDriver *drv, VAEntrypoint ep) {
    return drv->video_fd < 0 && (ep == VAEntrypointVLD || ep == VAEntrypointEncSlice);
}

static unsigned default_priority(const MojitoDriver *drv, VAEntrypoint ep) {
    const char *value = getenv("MOJITO_VA_PRIORITY");
    if (!supports_priority(drv, ep) || !value || value[0] < '0' ||
        value[0] > '0' + (int)IRIS3_MAX_PRIORITY || value[1]) return 0;
    return (unsigned)(value[0] - '0');
}

static VAStatus mojito_GetConfigAttributes(VADriverContextP ctx, VAProfile profile,
                                          VAEntrypoint entrypoint,
                                          VAConfigAttrib *attrib_list, int num_attribs) {
    VAStatus status = check_entrypoint(ctx, profile, entrypoint);
    if (status != VA_STATUS_SUCCESS) return status;
    for (int i = 0; i < num_attribs; i++) {
        switch (attrib_list[i].type) {
            case VAConfigAttribContextPriority:
                attrib_list[i].value = supports_priority(ctx->pDriverData, entrypoint) ?
                                       IRIS3_MAX_PRIORITY : VA_ATTRIB_NOT_SUPPORTED;
                break;
            case VAConfigAttribRTFormat:
                attrib_list[i].value = (entrypoint == VAEntrypointEncSlice)
                    ? VA_RT_FORMAT_YUV420
                    : rt_format_for_profile(profile);
                break;
            case VAConfigAttribRateControl:
                attrib_list[i].value = VA_RC_CBR | VA_RC_VBR | VA_RC_CQP;
                break;
            case VAConfigAttribEncPackedHeaders:
                /* Iris owns the actual slice headers and its own set of
                 * parameter IDs. We can also carry client sequence headers. */
                attrib_list[i].value = entrypoint == VAEntrypointEncSlice ?
                                       VA_ENC_PACKED_HEADER_SEQUENCE : VA_ATTRIB_NOT_SUPPORTED;
                break;
            case VAConfigAttribEncMaxRefFrames:
                attrib_list[i].value = 1u | (0u << 16);
                break;
            case VAConfigAttribEncMaxSlices:
                attrib_list[i].value = 1;
                break;
            case VAConfigAttribEncSliceStructure:
                attrib_list[i].value = VA_ENC_SLICE_STRUCTURE_ARBITRARY_MACROBLOCKS;
                break;
            case VAConfigAttribEncQualityRange:
                attrib_list[i].value = 1;
                break;
            case VAConfigAttribEncHEVCFeatures: {
                VAConfigAttribValEncHEVCFeatures f = { .value = 0 };
                f.bits.separate_colour_planes = VA_FEATURE_NOT_SUPPORTED;
                f.bits.scaling_lists = VA_FEATURE_SUPPORTED;
                f.bits.amp = VA_FEATURE_SUPPORTED;
                f.bits.sao = VA_FEATURE_SUPPORTED;
                f.bits.pcm = VA_FEATURE_NOT_SUPPORTED;
                f.bits.temporal_mvp = VA_FEATURE_SUPPORTED;
                f.bits.strong_intra_smoothing = VA_FEATURE_SUPPORTED;
                f.bits.dependent_slices = VA_FEATURE_NOT_SUPPORTED;
                f.bits.sign_data_hiding = VA_FEATURE_NOT_SUPPORTED;
                f.bits.constrained_intra_pred = VA_FEATURE_SUPPORTED;
                f.bits.transform_skip = VA_FEATURE_NOT_SUPPORTED;
                f.bits.cu_qp_delta = VA_FEATURE_SUPPORTED;
                f.bits.weighted_prediction = VA_FEATURE_NOT_SUPPORTED;
                f.bits.transquant_bypass = VA_FEATURE_NOT_SUPPORTED;
                f.bits.deblocking_filter_disable = VA_FEATURE_NOT_SUPPORTED;
                attrib_list[i].value = f.value;
                break;
            }
            case VAConfigAttribEncHEVCBlockSizes: {
                VAConfigAttribValEncHEVCBlockSizes bs = { .value = 0 };
                bs.bits.log2_max_coding_tree_block_size_minus3 = 2; /* 32x32 CTU */
                bs.bits.log2_min_coding_tree_block_size_minus3 = 2;
                bs.bits.log2_min_luma_coding_block_size_minus3 = 0; /* 8x8 */
                bs.bits.log2_max_luma_transform_block_size_minus2 = 3; /* 32x32 */
                bs.bits.log2_min_luma_transform_block_size_minus2 = 0; /* 4x4 */
                bs.bits.max_max_transform_hierarchy_depth_inter = 2;
                bs.bits.min_max_transform_hierarchy_depth_inter = 0;
                bs.bits.max_max_transform_hierarchy_depth_intra = 2;
                bs.bits.min_max_transform_hierarchy_depth_intra = 0;
                attrib_list[i].value = bs.value;
                break;
            }
            case VAConfigAttribDecSliceMode:
                attrib_list[i].value = VA_DEC_SLICE_MODE_NORMAL;
                break;
            case VAConfigAttribMaxPictureWidth:
                attrib_list[i].value = 8192;
                break;
            case VAConfigAttribMaxPictureHeight:
                attrib_list[i].value = 8192;
                break;
            default:
                attrib_list[i].value = VA_ATTRIB_NOT_SUPPORTED;
                break;
        }
    }
    return VA_STATUS_SUCCESS;
}

static VAStatus mojito_CreateConfig(VADriverContextP ctx, VAProfile profile,
                                   VAEntrypoint entrypoint, VAConfigAttrib *attrib_list,
                                   int num_attribs, VAConfigID *config_id) {
    if (num_attribs < 0 || (num_attribs && !attrib_list)) return VA_STATUS_ERROR_INVALID_PARAMETER;
    if (num_attribs > MAX_CONFIG_ATTRIBS) return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
    VAStatus status = check_entrypoint(ctx, profile, entrypoint);
    if (status != VA_STATUS_SUCCESS) return status;
    MojitoDriver *drv = (MojitoDriver *)ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    int idx = -1;
    for (int i = 1; i < MAX_CONFIGS; i++) {
        if (!drv->configs[i].in_use) { idx = i; break; }
    }
    if (idx < 0) {
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    MojitoConfig *cfg = &drv->configs[idx];
    memset(cfg, 0, sizeof(*cfg));
    cfg->in_use = true;
    cfg->profile = profile;
    cfg->entrypoint = entrypoint;
    cfg->rt_format = (entrypoint == VAEntrypointEncSlice) ? VA_RT_FORMAT_YUV420 : rt_format_for_profile(profile);
    cfg->rc_mode = VA_RC_CBR;
    cfg->priority = default_priority(drv, entrypoint);

    int c = 0;
    bool has_rt = false;
    if (attrib_list && num_attribs > 0) {
        for (int i = 0; i < num_attribs; i++) {
            cfg->attribs[c++] = attrib_list[i];
            if (attrib_list[i].type == VAConfigAttribRTFormat) {
                has_rt = true;
                cfg->rt_format = attrib_list[i].value;
            } else if (attrib_list[i].type == VAConfigAttribContextPriority) {
                if (!supports_priority(drv, entrypoint) || attrib_list[i].value > IRIS3_MAX_PRIORITY) {
                    cfg->in_use = false;
                    pthread_mutex_unlock(&drv->lock);
                    return VA_STATUS_ERROR_ATTR_NOT_SUPPORTED;
                }
                cfg->priority = attrib_list[i].value;
            } else if (entrypoint == VAEntrypointEncSlice &&
                       attrib_list[i].type == VAConfigAttribEncPackedHeaders &&
                       (attrib_list[i].value & ~VA_ENC_PACKED_HEADER_SEQUENCE)) {
                cfg->in_use = false;
                pthread_mutex_unlock(&drv->lock);
                return VA_STATUS_ERROR_ATTR_NOT_SUPPORTED;
            } else if (attrib_list[i].type == VAConfigAttribRateControl) {
                cfg->rc_mode = attrib_list[i].value;
            }
        }
    }
    if (entrypoint == VAEntrypointEncSlice &&
        (cfg->rt_format != VA_RT_FORMAT_YUV420 ||
         (cfg->rc_mode != VA_RC_CBR && cfg->rc_mode != VA_RC_VBR && cfg->rc_mode != VA_RC_CQP))) {
        VAStatus failure = cfg->rt_format != VA_RT_FORMAT_YUV420 ?
                           VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT : VA_STATUS_ERROR_ATTR_NOT_SUPPORTED;
        cfg->in_use = false;
        pthread_mutex_unlock(&drv->lock);
        return failure;
    }
    if (!has_rt && c < MAX_CONFIG_ATTRIBS) {
        cfg->attribs[c++] = (VAConfigAttrib){
            .type = VAConfigAttribRTFormat,
            .value = cfg->rt_format,
        };
    }
    if (entrypoint == VAEntrypointEncSlice && num_attribs == 0 && c < MAX_CONFIG_ATTRIBS) {
        cfg->attribs[c++] = (VAConfigAttrib){
            .type = VAConfigAttribRateControl,
            .value = cfg->rc_mode,
        };
    }
    cfg->num_attribs = c;
    *config_id = (VAConfigID)idx;
    mojito_va_trace("CreateConfig id=%u prof=%d ep=%d rt=0x%x rc=0x%x", *config_id, profile, entrypoint, cfg->rt_format, cfg->rc_mode);
    pthread_mutex_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus mojito_DestroyConfig(VADriverContextP ctx, VAConfigID config_id) {
    MojitoDriver *drv = (MojitoDriver *)ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    MojitoConfig *cfg = drv_find_config(drv, config_id);
    if (cfg) cfg->in_use = false;
    pthread_mutex_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus mojito_QueryConfigAttributes(VADriverContextP ctx, VAConfigID config_id,
                                            VAProfile *profile, VAEntrypoint *entrypoint,
                                            VAConfigAttrib *attrib_list, int *num_attribs) {
    MojitoDriver *drv = (MojitoDriver *)ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    MojitoConfig *cfg = drv_find_config(drv, config_id);
    if (!cfg) {
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_ERROR_INVALID_CONFIG;
    }
    if (profile) *profile = cfg->profile;
    if (entrypoint) *entrypoint = cfg->entrypoint;
    if (attrib_list) memcpy(attrib_list, cfg->attribs, (size_t)cfg->num_attribs * sizeof(VAConfigAttrib));
    if (num_attribs) *num_attribs = cfg->num_attribs;
    pthread_mutex_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus mojito_QuerySurfaceAttributes(VADriverContextP ctx, VAConfigID config_id,
                                             VASurfaceAttrib *attrib_list, unsigned int *num_attribs) {
    MojitoDriver *drv = (MojitoDriver *)ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    MojitoConfig *cfg = drv_find_config(drv, config_id);
    VAProfile prof = cfg ? cfg->profile : VAProfileH264Main;
    VAEntrypoint ep = cfg ? cfg->entrypoint : VAEntrypointVLD;
    pthread_mutex_unlock(&drv->lock);

    VASurfaceAttrib out[20];
    int c = 0;
    if (ep == VAEntrypointVideoProc) {
        static const uint32_t kVppFourccs[] = {
            VA_FOURCC_NV12, VA_FOURCC_P010, VA_FOURCC_I420, VA_FOURCC_YV12,
            VA_FOURCC_BGRX, VA_FOURCC_BGRA, VA_FOURCC_RGBX, VA_FOURCC_RGBA,
            VA_FOURCC_XRGB, VA_FOURCC_ARGB, VA_FOURCC_XBGR, VA_FOURCC_ABGR,
        };
        for (size_t i = 0; i < sizeof(kVppFourccs) / sizeof(kVppFourccs[0]); i++) {
            out[c++] = (VASurfaceAttrib){
                .type = VASurfaceAttribPixelFormat,
                .flags = VA_SURFACE_ATTRIB_GETTABLE | VA_SURFACE_ATTRIB_SETTABLE,
                .value = { .type = VAGenericValueTypeInteger, .value = { .i = (int)kVppFourccs[i] } }
            };
        }
    } else {
        out[c++] = (VASurfaceAttrib){
            .type = VASurfaceAttribPixelFormat,
            .flags = VA_SURFACE_ATTRIB_GETTABLE | VA_SURFACE_ATTRIB_SETTABLE,
            .value = { .type = VAGenericValueTypeInteger, .value = { .i = VA_FOURCC_NV12 } }
        };
        if (ep == VAEntrypointVLD &&
            (prof == VAProfileHEVCMain10 || prof == VAProfileVP9Profile2 || prof == VAProfileAV1Profile0)) {
            out[c++] = (VASurfaceAttrib){
                .type = VASurfaceAttribPixelFormat,
                .flags = VA_SURFACE_ATTRIB_GETTABLE | VA_SURFACE_ATTRIB_SETTABLE,
                .value = { .type = VAGenericValueTypeInteger, .value = { .i = VA_FOURCC_P010 } }
            };
        }
    }
    int min_dim = (ep == VAEntrypointVideoProc) ? 16 : ((ep == VAEntrypointEncSlice) ? 128 : 96);
    out[c++] = (VASurfaceAttrib){
        .type = VASurfaceAttribMinWidth,
        .flags = VA_SURFACE_ATTRIB_GETTABLE,
        .value = { .type = VAGenericValueTypeInteger, .value = { .i = min_dim } }
    };
    out[c++] = (VASurfaceAttrib){
        .type = VASurfaceAttribMaxWidth,
        .flags = VA_SURFACE_ATTRIB_GETTABLE,
        .value = { .type = VAGenericValueTypeInteger, .value = { .i = 8192 } }
    };
    out[c++] = (VASurfaceAttrib){
        .type = VASurfaceAttribMinHeight,
        .flags = VA_SURFACE_ATTRIB_GETTABLE,
        .value = { .type = VAGenericValueTypeInteger, .value = { .i = min_dim } }
    };
    out[c++] = (VASurfaceAttrib){
        .type = VASurfaceAttribMaxHeight,
        .flags = VA_SURFACE_ATTRIB_GETTABLE,
        .value = { .type = VAGenericValueTypeInteger, .value = { .i = 8192 } }
    };
    out[c++] = (VASurfaceAttrib){
        .type = VASurfaceAttribMemoryType,
        .flags = VA_SURFACE_ATTRIB_GETTABLE | VA_SURFACE_ATTRIB_SETTABLE,
        .value = { .type = VAGenericValueTypeInteger, .value = { .i = VA_SURFACE_ATTRIB_MEM_TYPE_VA | VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME | VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2 } }
    };

    if (!attrib_list) {
        *num_attribs = (unsigned int)c;
        return VA_STATUS_SUCCESS;
    }
    if (*num_attribs < (unsigned int)c) {
        *num_attribs = (unsigned int)c;
        return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
    }
    memcpy(attrib_list, out, (size_t)c * sizeof(VASurfaceAttrib));
    *num_attribs = (unsigned int)c;
    return VA_STATUS_SUCCESS;
}

static unsigned prime_planes(uint32_t f) {
    if (rgb_layout(f)) return 1;
    if (f == VA_FOURCC_NV12 || f == VA_FOURCC_P010) return 2;
    if (f == VA_FOURCC_I420 || f == VA_FOURCC_YV12) return 3;
    return 0;
}

static uint32_t layer_format(uint32_t f, unsigned plane) {
    if (f == VA_FOURCC_P010) return plane ? DRM_FORMAT_GR1616 : DRM_FORMAT_R16;
    return f == VA_FOURCC_NV12 && plane ? DRM_FORMAT_GR88 : DRM_FORMAT_R8;
}

/* Iris3 uses one linear dma-buf per frame. Normalise composed and separate
 * descriptors before validating against the layouts used by VPP and V4L2.
 * Keep our own close-on-exec reference. The client still owns its handles. */
static bool import_prime(MojitoSurface *s, uint32_t memory, const void *descriptors, unsigned n) {
    int fd;
    uint32_t size, format, count;
    uint32_t offsets[3] = {0}, pitches[3] = {0};
    if (memory == VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME) {
        const VASurfaceAttribExternalBuffers *d = descriptors;
        if (!d->buffers || n >= d->num_buffers || d->buffers[n] > INT_MAX ||
            d->width != s->width || d->height != s->height ||
            (d->flags & (VA_SURFACE_EXTBUF_DESC_PROTECTED | VA_SURFACE_EXTBUF_DESC_ENABLE_TILING)))
            return false;
        fd = (int)d->buffers[n];
        size = d->data_size;
        format = d->pixel_format;
        count = prime_planes(format);
        if (!count || d->num_planes != count) return false;
        for (unsigned p = 0; p < count; p++) {
            offsets[p] = d->offsets[p];
            pitches[p] = d->pitches[p];
        }
    } else {
        const VADRMPRIMESurfaceDescriptor *d = &((const VADRMPRIMESurfaceDescriptor *)descriptors)[n];
        if (d->num_objects != 1 || !d->num_layers || d->num_layers > 3 ||
            d->width != s->width || d->height != s->height ||
            d->objects[0].drm_format_modifier != DRM_FORMAT_MOD_LINEAR)
            return false;
        fd = d->objects[0].fd;
        size = d->objects[0].size;
        bool separate = d->num_layers > 1;
        format = separate ? d->fourcc : drm_format_to_va_fourcc(d->layers[0].drm_format);
        count = prime_planes(format);
        if (!count || (separate && d->num_layers != count)) return false;
        for (unsigned p = 0; p < count; p++) {
            unsigned j = separate ? p : 0, k = separate ? 0 : p;
            if (d->layers[j].num_planes != (separate ? 1u : count) ||
                d->layers[j].object_index[k] != 0 ||
                (separate && d->layers[j].drm_format != layer_format(format, p)))
                return false;
            offsets[p] = d->layers[j].offset[k];
            pitches[p] = d->layers[j].pitch[k];
        }
    }
    uint32_t pitch = pitches[0], uv = offsets[1];
    uint32_t bpp = count == 1 ? 4 : (format == VA_FOURCC_P010 ? 2 : 1);
    if (fd < 0 || offsets[0] || pitch < bpp * (count == 1 ? s->width : align_up(s->width, 2)) ||
        pitch % bpp != 0 || pitch > 65536)
        return false;
    uint64_t required = (uint64_t)pitch * s->height;
    if (count > 1) {
        if (uv < required || uv % pitch != 0) return false;
        if (count == 2) {
            if (pitches[1] != pitch) return false;
        } else {
            uint64_t plane_height = ((uint64_t)uv / pitch + 1) / 2;
            if (pitch % 2 || pitches[1] != pitch / 2 || pitches[2] != pitch / 2 ||
                offsets[2] != uv + plane_height * pitches[1])
                return false;
        }
        required = offsets[count - 1] + (uint64_t)pitches[count - 1] * ((s->height + 1) / 2);
    }
    struct stat st;
    if (fstat(fd, &st) || st.st_size <= 0 || st.st_size > UINT32_MAX)
        return false;
    if (!size) size = (uint32_t)st.st_size;
    if (size > st.st_size || size < required) return false;
    s->dmabuf_fd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (s->dmabuf_fd < 0) return false;
    s->dmabuf_ino = st.st_ino;
    s->imported_ext = true;
    s->dmabuf_size = size;
    s->fourcc = format;
    s->stride = pitch;
    s->uv_offset = uv;
    s->aligned_h = count == 1 ? s->height : uv / pitch;
    return true;
}

static VAStatus mojito_CreateSurfaces2(VADriverContextP ctx, unsigned int format,
                                      unsigned int width, unsigned int height,
                                      VASurfaceID *surfaces, unsigned int num_surfaces,
                                      VASurfaceAttrib *attrib_list, unsigned int num_attribs) {
    if (!surfaces || !num_surfaces || num_surfaces >= MAX_SURFACES ||
        (!attrib_list && num_attribs))
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    if (!width || !height || width > 8192 || height > 8192)
        return VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
    if (format != VA_RT_FORMAT_YUV420 && format != VA_RT_FORMAT_YUV420_10 &&
        format != VA_RT_FORMAT_RGB32)
        return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
    MojitoDriver *drv = (MojitoDriver *)ctx->pDriverData;
    uint32_t req_fourcc = VA_FOURCC_NV12;
    if (format == VA_RT_FORMAT_YUV420_10) req_fourcc = VA_FOURCC_P010;
    else if (format == VA_RT_FORMAT_RGB32) req_fourcc = VA_FOURCC_BGRA;
    uint32_t mem_type = VA_SURFACE_ATTRIB_MEM_TYPE_VA;
    void *ext_desc_ptr = NULL;

    for (unsigned int i = 0; i < num_attribs; i++) {
        if (attrib_list[i].type == VASurfaceAttribPixelFormat) {
            req_fourcc = (uint32_t)attrib_list[i].value.value.i;
        } else if (attrib_list[i].type == VASurfaceAttribMemoryType) {
            mem_type = (uint32_t)attrib_list[i].value.value.i;
        } else if (attrib_list[i].type == VASurfaceAttribExternalBufferDescriptor) {
            ext_desc_ptr = attrib_list[i].value.value.p;
        }
    }

    if (mem_type != VA_SURFACE_ATTRIB_MEM_TYPE_VA &&
        mem_type != VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2 &&
        mem_type != VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME)
        return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
    if ((mem_type != VA_SURFACE_ATTRIB_MEM_TYPE_VA) != (ext_desc_ptr != NULL))
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    if (req_fourcc != VA_FOURCC_NV12 && req_fourcc != VA_FOURCC_P010 &&
        req_fourcc != VA_FOURCC_I420 && req_fourcc != VA_FOURCC_YV12 &&
        !rgb_layout(req_fourcc))
        return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;

    VAStatus status = VA_STATUS_SUCCESS;
    pthread_mutex_lock(&drv->lock);
    unsigned int created = 0;
    unsigned int idx = 1;
    for (unsigned int n = 0; n < num_surfaces; n++) {
        /* IDs remain owned by the VA client until vaDestroySurfaces. */
        while (idx < MAX_SURFACES && drv->surfaces[idx].in_use) idx++;
        if (idx == MAX_SURFACES) {
            status = VA_STATUS_ERROR_ALLOCATION_FAILED;
            break;
        }
        MojitoSurface *s = &drv->surfaces[idx];
        memset(s, 0, sizeof(*s));
        s->in_use = true;
        s->id = (VASurfaceID)idx;
        s->width = width;
        s->height = height;
        s->rt_format = format;
        s->fourcc = req_fourcc;
        s->dmabuf_fd = -1;
        s->v4l2_cap_slot = -1;
        s->crop_w = width;
        s->crop_h = height;
        if (ext_desc_ptr && !import_prime(s, mem_type, ext_desc_ptr, n)) {
            s->in_use = false;
            status = VA_STATUS_ERROR_INVALID_PARAMETER;
            break;
        }
        surfaces[n] = s->id;
        created++;
        idx++;
    }
    if (status != VA_STATUS_SUCCESS) {
        for (unsigned k = 0; k < created; k++) {
            MojitoSurface *s = &drv->surfaces[surfaces[k]];
            surface_release_dmabuf(drv, s);
            s->in_use = false;
            surfaces[k] = VA_INVALID_SURFACE;
        }
        pthread_mutex_unlock(&drv->lock);
        return status;
    }
    mojito_va_trace("CreateSurfaces2 n=%u %ux%u fmt=0x%x fourcc=%.4s mem=%u first=%u",
                   num_surfaces, width, height, format, (char *)&req_fourcc, mem_type, num_surfaces ? surfaces[0] : 0);
    pthread_mutex_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus mojito_CreateSurfaces(VADriverContextP ctx, int width, int height, int format,
                                     int num_surfaces, VASurfaceID *surfaces) {
    return mojito_CreateSurfaces2(ctx, (unsigned int)format, (unsigned int)width,
                                 (unsigned int)height, surfaces, (unsigned int)num_surfaces,
                                 NULL, 0);
}

static VAStatus mojito_DestroySurfaces(VADriverContextP ctx, VASurfaceID *surface_list, int num_surfaces) {
    MojitoDriver *drv = (MojitoDriver *)ctx->pDriverData;
    if (num_surfaces < 0 || (num_surfaces && !surface_list)) return VA_STATUS_ERROR_INVALID_PARAMETER;
    pthread_mutex_lock(&drv->lock);
    /* Check the whole list before freeing anything. A surviving derived
     * image must never start referring to a later reuse of this ID. */
    for (int i = 0; i < num_surfaces; i++) {
        MojitoSurface *s = drv_find_surface(drv, surface_list[i]);
        if (!s || s->derived_count) {
            pthread_mutex_unlock(&drv->lock);
            return s ? VA_STATUS_ERROR_SURFACE_BUSY : VA_STATUS_ERROR_INVALID_SURFACE;
        }
    }
    for (int i = 0; i < num_surfaces; i++) {
        MojitoSurface *s = drv_find_surface(drv, surface_list[i]);
        if (s) {
            enc_sync(&s->encoder, true);
            surface_release_dmabuf(drv, s);
            s->dec_ctx = NULL;
            s->in_use = false;
        }
    }
    pthread_mutex_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static uint32_t va_profile_to_v4l2_codec(VAProfile p) {
    switch (p) {
        case VAProfileH264ConstrainedBaseline:
        case VAProfileH264Main:
        case VAProfileH264High:
            return V4L2_PIX_FMT_H264;
        case VAProfileHEVCMain:
        case VAProfileHEVCMain10:
            return V4L2_PIX_FMT_HEVC;
        case VAProfileVP9Profile0:
        case VAProfileVP9Profile2:
            return V4L2_PIX_FMT_VP9;
        case VAProfileAV1Profile0:
            return V4L2_PIX_FMT_AV1;
        default:
            return 0;
    }
}

static VAStatus mojito_CreateContext(VADriverContextP ctx, VAConfigID config_id,
                                    int picture_width, int picture_height, int flag,
                                    VASurfaceID *render_targets, int num_render_targets,
                                    VAContextID *context_id) {
    (void)flag; (void)render_targets; (void)num_render_targets;
    MojitoDriver *drv = (MojitoDriver *)ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    MojitoConfig *cfg = drv_find_config(drv, config_id);
    if (!cfg) {
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_ERROR_INVALID_CONFIG;
    }

    int idx = -1;
    for (int i = 1; i < MAX_CONTEXTS; i++) {
        if (!drv->contexts[i].in_use) { idx = i; break; }
    }
    if (idx < 0) {
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }

    MojitoContext *c = &drv->contexts[idx];
    memset(c, 0, sizeof(*c));
    c->in_use = true;
    c->id = (VAContextID)idx;
    c->config_id = config_id;
    c->profile = cfg->profile;
    c->entrypoint = cfg->entrypoint;
    c->priority = cfg->priority;
    c->width = (uint32_t)(picture_width > 0 ? picture_width : 1280);
    c->height = (uint32_t)(picture_height > 0 ? picture_height : 720);
    c->rt_format = cfg->rt_format;
    c->enc_rate = (struct Iris3Rate){ .mode = cfg->rc_mode, .peak = 2000000, .qp_i = 26, .qp_p = 26 };
    c->enc_target_percent = 100;
    c->enc_fps_num = 30;
    c->enc_fps_den = 1;
    c->enc_gop = 60;
    bb_init(&c->bs_buf, 65536);

    /* VA clients often create a provisional context before parsing the
     * sequence header. Acquire a stateful decoder only on the first picture. */

    *context_id = c->id;
    mojito_va_log("CreateContext id=%u profile=%d ep=%d %ux%u", c->id, c->profile, c->entrypoint, c->width, c->height);
    pthread_mutex_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus mojito_DestroyContext(VADriverContextP ctx, VAContextID context_id) {
    MojitoDriver *drv = (MojitoDriver *)ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    MojitoContext *c = drv_find_context(drv, context_id);
    if (c) {
        /* Flush any deferred AV1 frame and drain all in-flight decoded surfaces BEFORE
         * tearing down Iris3Dec (prevents losing tail frames on mid-stream ABR DRC!). */
        if (c->dec) {
            if (c->profile == VAProfileAV1Profile0 &&
                c->av1.pending.valid && !c->av1.pending.displayed) {
                if (submit_av1_frame_locked(drv, c, &c->av1.pending, 0x00u, true, false)) {
                    c->av1.pending.displayed = true;
                }
            }
            bool any_pending = false;
            for (int i = 1; i < MAX_SURFACES; i++) {
                MojitoSurface *s = &drv->surfaces[i];
                if (s->in_use && s->dec_ctx == c &&
                    s->submitted_seq != 0 && s->decoded_seq < s->submitted_seq) {
                    any_pending = true;
                    break;
                }
            }
            if (any_pending) {
                iris3_dec_flush(c->dec);
                for (int tries = 0; tries < 30; tries++) {
                    bool still = false;
                    for (int i = 1; i < MAX_SURFACES; i++) {
                        MojitoSurface *s = &drv->surfaces[i];
                        if (s->in_use && s->dec_ctx == c &&
                            s->submitted_seq != 0 && s->decoded_seq < s->submitted_seq) {
                            still = true;
                            break;
                        }
                    }
                    if (!still) break;
                    iris3_dec_poll_drain(c->dec, 10);
                }
            }
        }
        /* Promote any surfaces still pinning V4L2 slots of this context before destroying dec */
        for (int i = 1; i < MAX_SURFACES; i++) {
            MojitoSurface *s = &drv->surfaces[i];
            if (s->in_use && s->dec_ctx == c) {
                if (s->v4l2_cap_slot >= 0) {
                    if (!surface_promote_from_v4l2(drv, s)) {
                        surface_release_v4l2_slot(s);
                    }
                }
                s->dec_ctx = NULL;
            }
        }
        if (c->dec) { iris3_dec_destroy(c->dec); c->dec = NULL; }
        if (c->enc) {
            enc_complete(c, NULL, MOJITO_ENC_DEPTH, true);
            mojito_va_log("encoder queue high water %u", c->enc_high_water);
            iris3_enc_destroy(c->enc);
            c->enc = NULL;
        }
        av1_synth_cleanup(&c->av1);
        bb_free(&c->bs_buf);
        c->in_use = false;
    }
    pthread_mutex_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus mojito_CreateBuffer(VADriverContextP ctx, VAContextID context, VABufferType type,
                                   unsigned int size, unsigned int num_elements, void *data,
                                   VABufferID *buf_id) {
    MojitoDriver *drv = (MojitoDriver *)ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    int idx = -1;
    for (int i = 1; i < MAX_BUFFERS; i++) {
        if (!drv->buffers[i].in_use) { idx = i; break; }
    }
    if (idx < 0) {
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    MojitoBuffer *b = &drv->buffers[idx];
    memset(b, 0, sizeof(*b));
    b->in_use = true;
    b->id = (VABufferID)idx;
    b->ctx_id = context;
    b->type = type;
    b->size = size;
    b->num_elements = num_elements ? num_elements : 1;
    b->mapped_fd = -1;

    size_t total = (size_t)size * (size_t)b->num_elements;
    if (type == VAEncCodedBufferType) {
        if (!total || total > UINT32_MAX) {
            b->in_use = false;
            pthread_mutex_unlock(&drv->lock);
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        }
        size_t cap = total;
        b->coded_data = (uint8_t *)calloc(1, cap);
        if (!b->coded_data) {
            b->in_use = false;
            pthread_mutex_unlock(&drv->lock);
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
        }
        b->coded_cap = cap;
        b->coded_seg.buf = b->coded_data;
        b->coded_seg.size = 0;
        b->coded_seg.next = NULL;
    } else if (total > 0) {
        b->data = (uint8_t *)calloc(1, total);
        if (!b->data) {
            b->in_use = false;
            pthread_mutex_unlock(&drv->lock);
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
        }
        b->alloc_size = total;
        if (data) memcpy(b->data, data, total);
    }

    *buf_id = b->id;
    mojito_va_trace("CreateBuffer id=%u ctx=%u type=%d sz=%u ne=%u", b->id, context, type, size, b->num_elements);
    pthread_mutex_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus mojito_BufferSetNumElements(VADriverContextP ctx, VABufferID buf_id, unsigned int num_elements) {
    MojitoDriver *drv = (MojitoDriver *)ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    MojitoBuffer *b = drv_find_buffer(drv, buf_id);
    if (!b) {
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_ERROR_INVALID_BUFFER;
    }
    b->num_elements = num_elements;
    pthread_mutex_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus map_derived_locked(MojitoDriver *drv, MojitoBuffer *b, unsigned flags) {
    MojitoSurface *s = drv_find_surface(drv, b->derived_surface_id);
    if (!s) return VA_STATUS_ERROR_INVALID_SURFACE;
    unsigned access = DMA_BUF_SYNC_RW;
    if (flags == VA_MAPBUFFER_FLAG_READ) access = DMA_BUF_SYNC_READ;
    else if (flags == VA_MAPBUFFER_FLAG_WRITE) access = DMA_BUF_SYNC_WRITE;
    if (b->map_count) {
        if ((access & ~b->mapped_access) || b->map_count == UINT_MAX)
            return VA_STATUS_ERROR_SURFACE_BUSY;
        ++b->map_count;
        return VA_STATUS_SUCCESS;
    }
    VAStatus st = sync_surface_locked(drv, s);
    if (st) return st;
    if (s->dmabuf_fd < 0 || s->dmabuf_size != b->size)
        return VA_STATUS_ERROR_OPERATION_FAILED;
    void *p = mmap(NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, s->dmabuf_fd, 0);
    if (p == MAP_FAILED) return VA_STATUS_ERROR_OPERATION_FAILED;
    mojito_dmabuf_sync(s->dmabuf_fd, DMA_BUF_SYNC_START | access);
    b->mapped_ptr = p;
    b->mapped_len = b->size;
    b->mapped_fd = s->dmabuf_fd;
    b->mapped_access = access;
    b->map_count = 1;
    s->borrower = b->id;
    return VA_STATUS_SUCCESS;
}

static void unmap_derived_locked(MojitoDriver *drv, MojitoBuffer *b, bool destroy) {
    if (!b->map_count) return;
    if (!destroy && --b->map_count) return;
    mojito_dmabuf_sync(b->mapped_fd, DMA_BUF_SYNC_END | b->mapped_access);
    munmap(b->mapped_ptr, b->mapped_len);
    MojitoSurface *s = drv_find_surface(drv, b->derived_surface_id);
    if (s && s->borrower == b->id) s->borrower = 0;
    b->mapped_ptr = NULL;
    b->mapped_len = b->map_count = 0;
    b->mapped_fd = -1;
}

/* Older EGL and OpenCL clients acquire the derived image buffer directly.
 * The application borrows this fd. Unlike vaExportSurfaceHandle, VA owns
 * and closes it when vaReleaseBufferHandle returns. */
static VAStatus acquire_locked(MojitoDriver *drv, MojitoBuffer *b, VABufferInfo *info) {
    if (!info) return VA_STATUS_ERROR_INVALID_PARAMETER;
    if (!b) return VA_STATUS_ERROR_INVALID_BUFFER;
    if (!b->is_derived_image) return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
    if (info->mem_type && !(info->mem_type & VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME))
        return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
    MojitoSurface *s = drv_find_surface(drv, b->derived_surface_id);
    if (!s) return VA_STATUS_ERROR_INVALID_SURFACE;
    for (unsigned i = 1; i < MAX_CONTEXTS; ++i) {
        const MojitoContext *c = &drv->contexts[i];
        if (c->in_use && c->in_picture && c->cur_target == s->id)
            return VA_STATUS_ERROR_SURFACE_BUSY;
    }
    VAStatus st = sync_surface_locked(drv, s);
    if (st) return st;
    if (s->dmabuf_fd < 0 || s->dmabuf_size != b->size)
        return VA_STATUS_ERROR_OPERATION_FAILED;
    int fd = fcntl(s->dmabuf_fd, F_DUPFD_CLOEXEC, 0);
    if (fd < 0) return VA_STATUS_ERROR_ALLOCATION_FAILED;
    *info = (VABufferInfo) {
        .handle = (uintptr_t)fd,
        .type = VAImageBufferType,
        .mem_type = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME,
        .mem_size = s->dmabuf_size,
    };
    b->handle_fd = fd;
    s->borrower = b->id;
    return VA_STATUS_SUCCESS;
}

static VAStatus mojito_AcquireBufferHandle(VADriverContextP ctx, VABufferID id, VABufferInfo *info) {
    MojitoDriver *drv = ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    VAStatus st = acquire_locked(drv, drv_find_buffer(drv, id), info);
    pthread_mutex_unlock(&drv->lock);
    return st;
}

static VAStatus mojito_ReleaseBufferHandle(VADriverContextP ctx, VABufferID id) {
    MojitoDriver *drv = ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    MojitoBuffer *b = drv_find_buffer(drv, id);
    VAStatus st = VA_STATUS_ERROR_INVALID_BUFFER;
    if (b && !b->is_derived_image) st = VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
    if (b && b->is_derived_image && b->handle_fd >= 0) {
        MojitoSurface *s = drv_find_surface(drv, b->derived_surface_id);
        st = s && s->borrower == id ? sync_writer(s, true) : VA_STATUS_ERROR_INVALID_SURFACE;
        if (st == VA_STATUS_SUCCESS) {
            close(b->handle_fd);
            b->handle_fd = -1;
            s->borrower = 0;
        }
    }
    pthread_mutex_unlock(&drv->lock);
    return st;
}

static VAStatus mojito_MapBuffer2(VADriverContextP ctx, VABufferID buf_id, void **pbuf, uint32_t flags) {
    if (!pbuf || (flags & ~(VA_MAPBUFFER_FLAG_READ | VA_MAPBUFFER_FLAG_WRITE)))
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    MojitoDriver *drv = (MojitoDriver *)ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    MojitoBuffer *b = drv_find_buffer(drv, buf_id);
    if (!b) {
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_ERROR_INVALID_BUFFER;
    }
    if (b->type == VAEncCodedBufferType) {
        if (enc_sync(&b->encoder, true) || b->encode_failed) {
            pthread_mutex_unlock(&drv->lock);
            return VA_STATUS_ERROR_ENCODING_ERROR;
        }
        b->coded_seg.size = (uint32_t)b->coded_len;
        b->coded_seg.bit_offset = 0;
        b->coded_seg.status = 0;
        b->coded_seg.buf = b->coded_data;
        b->coded_seg.next = NULL;
        *pbuf = &b->coded_seg;
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_SUCCESS;
    }
    if (b->is_derived_image) {
        VAStatus st = map_derived_locked(drv, b, flags);
        if (!st) *pbuf = b->mapped_ptr;
        pthread_mutex_unlock(&drv->lock);
        return st;
    }
    *pbuf = b->data;
    pthread_mutex_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus mojito_MapBuffer(VADriverContextP ctx, VABufferID buf_id, void **pbuf) {
    return mojito_MapBuffer2(ctx, buf_id, pbuf, VA_MAPBUFFER_FLAG_DEFAULT);
}

static VAStatus mojito_UnmapBuffer(VADriverContextP ctx, VABufferID buf_id) {
    MojitoDriver *drv = (MojitoDriver *)ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    MojitoBuffer *b = drv_find_buffer(drv, buf_id);
    if (b) unmap_derived_locked(drv, b, false);
    pthread_mutex_unlock(&drv->lock);
    return b ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_INVALID_BUFFER;
}

static void free_buffer_locked(MojitoDriver *drv, MojitoBuffer *b) {
    enc_sync(&b->encoder, true);
    unmap_derived_locked(drv, b, true);
    free(b->data);
    free(b->coded_data);
    memset(b, 0, sizeof(*b));
}

static VAStatus mojito_DestroyBuffer(VADriverContextP ctx, VABufferID buffer_id) {
    MojitoDriver *drv = (MojitoDriver *)ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    MojitoBuffer *b = drv_find_buffer(drv, buffer_id);
    /* An image owns its buffer. Avoid leaving a reusable ID in a live image. */
    VAStatus st = b && !b->image_id ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_INVALID_BUFFER;
    if (!st) free_buffer_locked(drv, b);
    pthread_mutex_unlock(&drv->lock);
    return st;
}

static VAStatus mojito_BufferInfo(VADriverContextP ctx, VABufferID buf_id, VABufferType *type,
                                 unsigned int *size, unsigned int *num_elements) {
    MojitoDriver *drv = (MojitoDriver *)ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    MojitoBuffer *b = drv_find_buffer(drv, buf_id);
    if (!b) {
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_ERROR_INVALID_BUFFER;
    }
    if (type) *type = b->type;
    if (size) *size = b->size;
    if (num_elements) *num_elements = b->num_elements;
    pthread_mutex_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus mojito_BeginPicture(VADriverContextP ctx, VAContextID context, VASurfaceID render_target) {
    MojitoDriver *drv = (MojitoDriver *)ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    MojitoContext *c = drv_find_context(drv, context);
    MojitoSurface *s = drv_find_surface(drv, render_target);
    if (!c || !s) {
        pthread_mutex_unlock(&drv->lock);
        return !c ? VA_STATUS_ERROR_INVALID_CONTEXT : VA_STATUS_ERROR_INVALID_SURFACE;
    }
    if (s->borrower) {
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_ERROR_SURFACE_BUSY;
    }
    if (enc_sync(&s->encoder, true)) {
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_ERROR_ENCODING_ERROR;
    }
    s->encode_failed = false;
    c->in_picture = true;
    c->cur_target = render_target;
    c->pic_param_buf = VA_INVALID_ID;
    c->iq_matrix_buf = VA_INVALID_ID;
    c->vpp_param_buf = VA_INVALID_ID;
    c->num_slice_param_bufs = 0;
    c->num_slice_data_bufs = 0;
    c->enc_seq_buf = VA_INVALID_ID;
    c->enc_pic_buf = VA_INVALID_ID;
    c->enc_slice_buf = VA_INVALID_ID;
    c->num_enc_misc_bufs = 0;
    c->enc_packed_pending = false;
    if (c->entrypoint == VAEntrypointEncSlice) bb_reset(&c->bs_buf);

    if (c->entrypoint == VAEntrypointVLD) {
        /* Recycle any previous V4L2 capture slot held by this target surface */
        if (s->pending_gpu_seq != 0) {
            if (!mojito_vk_blit_wait_seq(drv->vk_blit, s->pending_gpu_seq)) {
                c->in_picture = false;
                pthread_mutex_unlock(&drv->lock);
                return VA_STATUS_ERROR_OPERATION_FAILED;
            }
            s->pending_gpu_seq = 0;
        }
        if (s->dec_ctx && s->dec_ctx->dec && s->dmabuf_ino != 0) {
            Iris3Dec *pdec = s->dec_ctx->dec;
            for (int t = 0; t < 20 && pdec->queued_cap_is_direct &&
                            pdec->queued_cap_ino == s->dmabuf_ino; t++) {
                iris3_dec_poll_drain(pdec, 5);
            }
        }
        surface_release_v4l2_slot(s);
        s->dec_ctx = c;
    }
    mojito_va_trace("BeginPicture ctx=%u target=%u ep=%d", context, render_target, c->entrypoint);
    pthread_mutex_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus update_context(MojitoDriver *drv, MojitoContext *c, const MojitoBuffer *b) {
    if (!supports_priority(drv, c->entrypoint))
        return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
    if (b->ctx_id != c->id || !b->data || b->num_elements != 1 ||
        b->size != sizeof(VAContextParameterUpdateBuffer) || b->alloc_size < b->size)
        return VA_STATUS_ERROR_INVALID_BUFFER;
    const VAContextParameterUpdateBuffer *update = (const void *)b->data;
    if (update->flags.bits.reserved) return VA_STATUS_ERROR_INVALID_PARAMETER;
    for (unsigned i = 0; i < VA_PADDING_MEDIUM; ++i)
        if (update->reserved[i]) return VA_STATUS_ERROR_INVALID_PARAMETER;
    if (!update->flags.bits.context_priority_update) return VA_STATUS_SUCCESS;
    unsigned priority = update->context_priority.value;
    if (priority > IRIS3_MAX_PRIORITY) return VA_STATUS_ERROR_INVALID_PARAMETER;
    if (priority == c->priority) return VA_STATUS_SUCCESS;
    /* Before the first picture the device has yet to be opened. Apply the
     * priority at creation, including when an encoder needs to be reopened. */
    if ((c->dec && (c->dec->borrowed || iris3_set_priority(c->dec->fd, priority) < 0)) ||
        (c->enc && iris3_set_priority(c->enc->fd, priority) < 0))
        return VA_STATUS_ERROR_OPERATION_FAILED;
    c->priority = priority;
    return VA_STATUS_SUCCESS;
}

static VAStatus mojito_RenderPicture(VADriverContextP ctx, VAContextID context,
                                    VABufferID *buffers, int num_buffers) {
    MojitoDriver *drv = (MojitoDriver *)ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    MojitoContext *c = drv_find_context(drv, context);
    if (!c || !c->in_picture) {
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    }

    for (int i = 0; i < num_buffers; i++) {
        MojitoBuffer *b = drv_find_buffer(drv, buffers[i]);
        if (!b) continue;
        switch (b->type) {
            case VAContextParameterUpdateBufferType: {
                VAStatus status = update_context(drv, c, b);
                if (status != VA_STATUS_SUCCESS) {
                    pthread_mutex_unlock(&drv->lock);
                    return status;
                }
                break;
            }
            case VAPictureParameterBufferType:
                c->pic_param_buf = b->id;
                break;
            case VAIQMatrixBufferType:
                c->iq_matrix_buf = b->id;
                break;
            case VASliceParameterBufferType:
                if (c->num_slice_param_bufs < MAX_PENDING_SLICES)
                    c->slice_param_bufs[c->num_slice_param_bufs++] = b->id;
                break;
            case VASliceDataBufferType:
                if (c->num_slice_data_bufs < MAX_PENDING_SLICES)
                    c->slice_data_bufs[c->num_slice_data_bufs++] = b->id;
                break;
            case VAEncSequenceParameterBufferType:
                c->enc_seq_buf = b->id;
                break;
            case VAEncPictureParameterBufferType:
                c->enc_pic_buf = b->id;
                break;
            case VAEncSliceParameterBufferType:
                c->enc_slice_buf = b->id;
                break;
            case VAEncPackedHeaderParameterBufferType:
                if (c->entrypoint != VAEntrypointEncSlice || c->enc_packed_pending ||
                    !b->data || b->alloc_size < sizeof(c->enc_packed)) {
                    pthread_mutex_unlock(&drv->lock);
                    return VA_STATUS_ERROR_INVALID_BUFFER;
                }
                memcpy(&c->enc_packed, b->data, sizeof(c->enc_packed));
                c->enc_packed_pending = true;
                break;
            case VAEncPackedHeaderDataBufferType: {
                bool hevc = va_profile_to_v4l2_codec(c->profile) == V4L2_PIX_FMT_HEVC;
                size_t bytes = c->enc_packed.bit_length / 8;
                if (!c->enc_packed_pending || !b->data || bytes > b->alloc_size ||
                    c->enc_packed.type != VAEncPackedHeaderSequence || c->enc_packed.bit_length % 8 ||
                    !enc_append_sequence(&c->bs_buf, hevc, b->data, bytes, c->enc_packed.has_emulation_bytes)) {
                    pthread_mutex_unlock(&drv->lock);
                    return VA_STATUS_ERROR_INVALID_PARAMETER;
                }
                c->enc_packed_pending = false;
                break;
            }
            case VAEncMiscParameterBufferType:
                if (c->num_enc_misc_bufs < 16)
                    c->enc_misc_bufs[c->num_enc_misc_bufs++] = b->id;
                break;
            case VAProcPipelineParameterBufferType:
                c->vpp_param_buf = b->id;
                break;
            default:
                break;
        }
    }
    pthread_mutex_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

/* All Vulkan paths share one buffer cache, submission ring and set of fences. */
static bool gpu_vpp_locked(MojitoDriver *drv, MojitoSurface *src, MojitoSurface *dst,
                           const VAProcPipelineParameterBuffer *p) {
    const bool transform = p->rotation_state || p->mirror_state;
    const bool reduce = src->fourcc == VA_FOURCC_P010 && dst->fourcc == VA_FOURCC_NV12;
    const char *mode = getenv(transform || reduce ? "MOJITO_VA_VK_TRANSFORM" : "MOJITO_VA_VK_SCALE");
    if (!mode || strcmp(mode, "1")) return false;

    const VARectangle *from = p->surface_region, *to = p->output_region;
    if ((from && (from->x || from->y)) || (to && (to->x || to->y)))
        return false;
    uint32_t sw = from ? from->width : src->crop_w ? src->crop_w : src->width;
    uint32_t sh = from ? from->height : src->crop_h ? src->crop_h : src->height;
    uint32_t dw = to ? to->width : dst->width;
    uint32_t dh = to ? to->height : dst->height;
    if (!sw || !sh || !dw || !dh || sw > src->width || sh > src->height ||
        dw != dst->width || dh != dst->height)
        return false;
    if (!transform && reduce && (sw != dw || sh != dh)) return false;
    if (!transform && !reduce &&
        (src->fourcc != VA_FOURCC_NV12 || dst->fourcc != VA_FOURCC_NV12 ||
         (p->filter_flags & VA_FILTER_SCALING_MASK) == VA_FILTER_SCALING_FAST ||
         ((sw | sh | dw | dh) & 1) || (sw == dw && sh == dh)))
        return false;

    if (!drv->vk_blit && !drv->vk_blit_tried) {
        drv->vk_blit_tried = true;
        drv->vk_blit = mojito_vk_blit_create();
    }
    if (!drv->vk_blit) return false;
    uint64_t seq;
    if (transform) {
        if (!mojito_vk_transform(drv->vk_blit, src, dst, p, &seq)) return false;
        mojito_va_trace("VPP Vulkan transform rotation=%u mirror=%u -> %ux%u",
                        p->rotation_state, p->mirror_state, dw, dh);
    } else if (reduce) {
        if (!mojito_vk_blit_p010_to_nv12(drv->vk_blit,
                src->dmabuf_fd, src->dmabuf_ino, src->dmabuf_size, src->stride, src->uv_offset,
                dst->dmabuf_fd, dst->dmabuf_ino, dst->dmabuf_size, dst->stride, dst->uv_offset,
                dw, dh, NULL, NULL, -1, &seq))
            return false;
        mojito_va_trace("VPP Vulkan P010 -> NV12 %ux%u", dw, dh);
    } else {
        if (!mojito_vk_scale_nv12(drv->vk_blit, src, dst, sw, sh, dw, dh, &seq)) return false;
        mojito_va_trace("VPP Vulkan scale %ux%u -> %ux%u", sw, sh, dw, dh);
    }
    /* Neither the capture slot nor the target can be recycled while the GPU
     * reads/writes them. All later consumers wait on the same submission. */
    src->pending_gpu_seq = dst->pending_gpu_seq = seq;
    dst->crop_w = dw;
    dst->crop_h = dh;
    return true;
}

/* Only this display can schedule writes to an unexported, privately
 * allocated surface. The source must have finished both decode and GPU
 * processing. Pinned scratch slots and external or derived handles can
 * be reused outside our encoder and are always retired synchronously. */
static bool enc_can_defer(const MojitoSurface *s) {
    if (!s->dmabuf_owned || s->v4l2_cap_slot >= 0 || s->pending_gpu_seq ||
        s->imported_ext || s->exported) return false;
    if (s->dec_ctx) {
        Iris3Dec *dec = s->dec_ctx->dec;
        if (!dec || !dec->direct_mode || !s->dmabuf_ino || s->hidden_done ||
            !s->submitted_seq || s->decoded_seq != s->submitted_seq ||
            (dec->queued_cap_is_direct && dec->queued_cap_ino == s->dmabuf_ino) ||
            (dec->pend_valid && dec->pend_direct_ino == s->dmabuf_ino)) return false;
    }
    return !s->derived_count;
}

static VAStatus execute_encode_locked(MojitoDriver *drv, MojitoContext *c, MojitoSurface *src_surf) {
    if (src_surf->fourcc != VA_FOURCC_NV12) return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
    VABufferID coded_buf_id = VA_INVALID_ID;
    bool force_idr = false;
    uint32_t codec_fourcc = va_profile_to_v4l2_codec(c->profile);
    int h264_prof = 1;
    if (c->profile == VAProfileH264ConstrainedBaseline) h264_prof = 0;
    else if (c->profile == VAProfileH264High) h264_prof = 2;

    uint32_t visible_w = c->width, visible_h = c->height;
    /* Extract sequence params */
    MojitoBuffer *sb = drv_find_buffer(drv, c->enc_seq_buf);
    if (sb && sb->data) {
        if (codec_fourcc == V4L2_PIX_FMT_H264 && sb->alloc_size >= sizeof(VAEncSequenceParameterBufferH264)) {
            const VAEncSequenceParameterBufferH264 *seq = (const VAEncSequenceParameterBufferH264 *)sb->data;
            /* FFmpeg requests whole macroblocks. Iris writes its own SPS,
             * so pass the intended progressive 4:2:0 dimensions to V4L2.
             * Keep the VA allocation and source plane strides unchanged. */
            if (seq->frame_cropping_flag && seq->seq_fields.bits.frame_mbs_only_flag &&
                seq->seq_fields.bits.chroma_format_idc == 1 &&
                !seq->frame_crop_left_offset && !seq->frame_crop_top_offset &&
                seq->frame_crop_right_offset < 8 && seq->frame_crop_bottom_offset < 8 &&
                visible_w == 16u * seq->picture_width_in_mbs &&
                visible_h == 16u * seq->picture_height_in_mbs) {
                visible_w -= 2u * seq->frame_crop_right_offset;
                visible_h -= 2u * seq->frame_crop_bottom_offset;
            }
            if (seq->bits_per_second > 0) c->enc_rate.peak = seq->bits_per_second;
            if (seq->intra_idr_period > 0) c->enc_gop = seq->intra_idr_period;
            else if (seq->intra_period > 0) c->enc_gop = seq->intra_period;
        } else if (codec_fourcc == V4L2_PIX_FMT_HEVC && sb->alloc_size >= sizeof(VAEncSequenceParameterBufferHEVC)) {
            const VAEncSequenceParameterBufferHEVC *seq = (const VAEncSequenceParameterBufferHEVC *)sb->data;
            if (seq->bits_per_second > 0) c->enc_rate.peak = seq->bits_per_second;
            if (seq->intra_idr_period > 0) c->enc_gop = seq->intra_idr_period;
            else if (seq->intra_period > 0) c->enc_gop = seq->intra_period;
        }
    }

    /* Extract misc params (dynamic bitrate / framerate) */
    for (int i = 0; i < c->num_enc_misc_bufs; i++) {
        MojitoBuffer *mb = drv_find_buffer(drv, c->enc_misc_bufs[i]);
        if (!mb || !mb->data || mb->alloc_size < sizeof(VAEncMiscParameterBuffer)) continue;
        const VAEncMiscParameterBuffer *hdr = (const VAEncMiscParameterBuffer *)mb->data;
        if (hdr->type == VAEncMiscParameterTypeRateControl &&
            mb->alloc_size >= sizeof(VAEncMiscParameterBuffer) + sizeof(VAEncMiscParameterRateControl)) {
            const VAEncMiscParameterRateControl *rc = (const VAEncMiscParameterRateControl *)hdr->data;
            if (rc->bits_per_second > 0) c->enc_rate.peak = rc->bits_per_second;
            /* VA supplies a ceiling. The average VBR target is a percentage
             * of it. CBR ignores target_percentage per the VA API. */
            if (c->enc_rate.mode == VA_RC_VBR) {
                if (rc->target_percentage > 100) return VA_STATUS_ERROR_INVALID_PARAMETER;
                c->enc_target_percent = rc->target_percentage ? rc->target_percentage : 100;
            }
        } else if (hdr->type == VAEncMiscParameterTypeFrameRate &&
                   mb->alloc_size >= sizeof(VAEncMiscParameterBuffer) + sizeof(VAEncMiscParameterFrameRate)) {
            const VAEncMiscParameterFrameRate *fr = (const VAEncMiscParameterFrameRate *)hdr->data;
            uint32_t num = fr->framerate & 0xffffu;
            uint32_t den = (fr->framerate >> 16) & 0xffffu;
            if (den == 0) den = 1;
            if (num > 0) { c->enc_fps_num = num; c->enc_fps_den = den; }
        }
    }

    c->enc_rate.target = ((uint64_t)c->enc_rate.peak * c->enc_target_percent + 50) / 100;
    int qp = 26;
    MojitoBuffer *slice = drv_find_buffer(drv, c->enc_slice_buf);
    /* Extract picture params (coded_buf + IDR flag) */
    MojitoBuffer *pb = drv_find_buffer(drv, c->enc_pic_buf);
    if (pb && pb->data) {
        if (codec_fourcc == V4L2_PIX_FMT_H264 && pb->alloc_size >= sizeof(VAEncPictureParameterBufferH264)) {
            const VAEncPictureParameterBufferH264 *pic = (const VAEncPictureParameterBufferH264 *)pb->data;
            coded_buf_id = pic->coded_buf;
            if (pic->pic_fields.bits.idr_pic_flag) force_idr = true;
            qp = pic->pic_init_qp;
            if (slice && slice->data && slice->alloc_size >= sizeof(VAEncSliceParameterBufferH264))
                qp += ((const VAEncSliceParameterBufferH264 *)slice->data)->slice_qp_delta;
        } else if (codec_fourcc == V4L2_PIX_FMT_HEVC && pb->alloc_size >= sizeof(VAEncPictureParameterBufferHEVC)) {
            const VAEncPictureParameterBufferHEVC *pic = (const VAEncPictureParameterBufferHEVC *)pb->data;
            coded_buf_id = pic->coded_buf;
            if (pic->pic_fields.bits.idr_pic_flag) force_idr = true;
            qp = pic->pic_init_qp;
            if (slice && slice->data && slice->alloc_size >= sizeof(VAEncSliceParameterBufferHEVC))
                qp += ((const VAEncSliceParameterBufferHEVC *)slice->data)->slice_qp_delta;
        }
    }
    if (c->enc_rate.mode == VA_RC_CQP) {
        if (qp < 0 || qp > 51) return VA_STATUS_ERROR_INVALID_PARAMETER;
        if (force_idr || !c->enc) c->enc_rate.qp_i = qp;
        if (!force_idr || !c->enc) c->enc_rate.qp_p = qp;
    }

    MojitoBuffer *cb = drv_find_buffer(drv, coded_buf_id);
    if (!cb || cb->type != VAEncCodedBufferType || cb->encoder) {
        return VA_STATUS_ERROR_INVALID_BUFFER;
    }

    if (c->enc_packed_pending || c->bs_buf.error || c->bs_buf.len >= cb->coded_cap)
        return VA_STATUS_ERROR_INVALID_BUFFER;
    /* The sequence parameter buffer describes the coded dimensions.
     * FFmpeg conveys visible HEVC dimensions via the packed SPS. Give
     * Iris the unpadded size so its own active SPS crops in every GOP. */
    size_t prefix = c->bs_buf.len;
    EncDisplay display = c->enc ? c->enc->display : (EncDisplay){0};
    if (prefix) {
        if (c->enc && c->enc->frame_idx && !c->enc->separate_ids && !force_idr)
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        if (!enc_read_display(&display, codec_fourcc == V4L2_PIX_FMT_HEVC, &c->bs_buf))
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        if (display.coded_w == visible_w && display.coded_h == visible_h) {
            visible_w -= display.pad_w;
            visible_h -= display.pad_h;
        }
    }
    if (c->enc_queued &&
        (force_idr || c->enc->fps_num != c->enc_fps_num || c->enc->fps_den != c->enc_fps_den ||
         memcmp(&c->enc_rate, &c->enc->rate, sizeof(c->enc_rate)))) {
        VAStatus st = enc_complete(c, NULL, MOJITO_ENC_DEPTH, true);
        if (st) return st;
    }
    if (!c->enc) {
        c->enc = iris3_enc_create(drv, codec_fourcc, visible_w, visible_h, c->priority,
                                  &c->enc_rate, c->enc_fps_num, c->enc_fps_den,
                                  c->enc_gop, h264_prof);
        if (!c->enc) return VA_STATUS_ERROR_OPERATION_FAILED;
        /* An upper bound, never a minimum. Submit immediately and let
         * client synchronization determine actual parallelism. */
        const char *depth = getenv("MOJITO_VA_ENCODE_DEPTH");
        c->enc_depth = MOJITO_ENC_DEPTH;
        if (depth)
            c->enc_depth = depth[0] >= '1' && depth[0] <= '0' + MOJITO_ENC_DEPTH && !depth[1] ?
                           depth[0] - '0' : 1;
        if (c->enc_depth > c->enc->out_count) c->enc_depth = c->enc->out_count;
        if (c->enc_depth > c->enc->cap_count) c->enc_depth = c->enc->cap_count;
    } else if (iris3_enc_update_params(c->enc, &c->enc_rate, c->enc_fps_num, c->enc_fps_den) < 0) {
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }

    VAStatus synced = sync_surface_locked(drv, src_surf);
    if (synced != VA_STATUS_SUCCESS) return synced;
    if (!surface_ensure_dmabuf(drv, src_surf)) {
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }

    bool defer = c->enc_depth > 1 && enc_can_defer(src_surf);
    if (c->enc_queued >= c->enc_depth) {
        VAStatus st = enc_complete(c, NULL, 1, true);
        if (st) return st;
    }
    if (prefix) {
        c->enc->display = display;
        memcpy(cb->coded_data, c->bs_buf.data, prefix);
        c->enc->separate_ids = true;
    }
    MojitoEncode *job = &c->enc_pending[(c->enc_head + c->enc_queued) % MOJITO_ENC_DEPTH];
    job->source = src_surf;
    job->coded = cb;
    job->prefix = prefix;
    cb->encoder = src_surf->encoder = c;
    cb->encode_failed = false;
    cb->coded_len = 0;
    if (++c->enc_queued > c->enc_high_water) c->enc_high_water = c->enc_queued;
    if (iris3_enc_submit(c->enc, &job->packet, src_surf->dmabuf_fd, src_surf->dmabuf_size,
                         src_surf->stride, src_surf->uv_offset, force_idr) < 0)
        return enc_abort(c);
    return defer ? VA_STATUS_SUCCESS : enc_sync(&cb->encoder, true);
}

/* Serialize VA operations while synchronizing the source, all outstanding
 * aliases and the target. X11 presentation happens after releasing this lock. */
static VAStatus prepare_vpp_locked(MojitoDriver *drv, MojitoSurface *src, MojitoSurface *target) {
    if (src == target) return VA_STATUS_ERROR_OPERATION_FAILED;
    VAStatus st = sync_surface_locked(drv, src);
    if (!st) st = sync_surface_locked(drv, target);
    if (st) return st;
    if (src->dmabuf_ino) {
        for (int i = 1; i < MAX_SURFACES; i++) {
            MojitoSurface *ps = &drv->surfaces[i];
            if (ps->in_use && ps != src && ps->dmabuf_ino == src->dmabuf_ino &&
                (ps->pending_gpu_seq || ps->submitted_seq > ps->decoded_seq)) {
                VAStatus status = sync_surface_locked(drv, ps);
                if (status != VA_STATUS_SUCCESS) return status;
            }
        }
    }
    if (!surface_ensure_dmabuf(drv, src) || !surface_ensure_dmabuf(drv, target))
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    if (src->dmabuf_ino && src->dmabuf_ino == target->dmabuf_ino)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    return VA_STATUS_SUCCESS;
}

static VAStatus render_x11(VADriverContextP ctx, VASurfaceID source, VARectangle crop,
                           VASurfaceID dest, unsigned color) {
    MojitoDriver *drv = ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    MojitoSurface *src = drv_find_surface(drv, source);
    MojitoSurface *target = drv_find_surface(drv, dest);
    VAStatus status = VA_STATUS_ERROR_INVALID_SURFACE;
    if (!src || !target || target->fourcc != VA_FOURCC_BGRX)
        goto done;
    status = prepare_vpp_locked(drv, src, target);
    if (status) goto done;
    unsigned width = src->crop_w ? src->crop_w : src->width;
    unsigned height = src->crop_h ? src->crop_h : src->height;
    if (crop.x < 0 || crop.y < 0 || !crop.width || !crop.height ||
        (unsigned)crop.x + crop.width > width || (unsigned)crop.y + crop.height > height) {
        status = VA_STATUS_ERROR_INVALID_PARAMETER;
        goto done;
    }
    if (!color) color = height > 576 ? VA_SRC_BT709 : VA_SRC_BT601;
    VAProcPipelineParameterBuffer param = {
        .surface = source,
        .surface_region = &crop,
        .surface_color_standard = color == VA_SRC_BT601 ? VAProcColorStandardBT601 :
                                                         VAProcColorStandardBT709,
    };
    if (!mojito_vpp_process(src, target, &param, drv))
        status = VA_STATUS_ERROR_OPERATION_FAILED;
done:
    pthread_mutex_unlock(&drv->lock);
    return status;
}

static VAStatus mojito_EndPicture(VADriverContextP ctx, VAContextID context) {
    MojitoDriver *drv = (MojitoDriver *)ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    MojitoContext *c = drv_find_context(drv, context);
    if (!c || !c->in_picture) {
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    }
    MojitoSurface *target = drv_find_surface(drv, c->cur_target);
    if (!target) {
        c->in_picture = false;
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }

    /* Another context may have submitted the surface since BeginPicture. */
    VAStatus st = target->borrower ? VA_STATUS_ERROR_SURFACE_BUSY : enc_sync(&target->encoder, true);
    if (st) {
        c->in_picture = false;
        pthread_mutex_unlock(&drv->lock);
        return st;
    }

    if (c->entrypoint == VAEntrypointEncSlice) {
        mojito_va_trace("EndPicture ENC ctx=%u target=%u", context, c->cur_target);
        st = execute_encode_locked(drv, c, target);
        c->in_picture = false;
        pthread_mutex_unlock(&drv->lock);
        return st;
    }

    if (c->entrypoint == VAEntrypointVideoProc) {
        mojito_va_trace("EndPicture VPP ctx=%u target=%u", context, c->cur_target);
        MojitoBuffer *vpb = drv_find_buffer(drv, c->vpp_param_buf);
        if (!vpb || !vpb->data || vpb->alloc_size < sizeof(VAProcPipelineParameterBuffer)) {
            c->in_picture = false;
            pthread_mutex_unlock(&drv->lock);
            return VA_STATUS_ERROR_INVALID_BUFFER;
        }
        const VAProcPipelineParameterBuffer *param = (const VAProcPipelineParameterBuffer *)vpb->data;
        MojitoSurface *src = drv_find_surface(drv, param->surface);
        if (!src) {
            c->in_picture = false;
            pthread_mutex_unlock(&drv->lock);
            return VA_STATUS_ERROR_INVALID_SURFACE;
        }
        if (param->num_filters || param->num_additional_outputs ||
            param->rotation_state > VA_ROTATION_270 || param->mirror_state > VA_MIRROR_VERTICAL ||
            param->blend_state) {
            c->in_picture = false;
            pthread_mutex_unlock(&drv->lock);
            return VA_STATUS_ERROR_UNSUPPORTED_FILTER;
        }
        st = prepare_vpp_locked(drv, src, target);
        if (!st && !gpu_vpp_locked(drv, src, target, param) &&
            !mojito_vpp_process(src, target, param, NULL))
            st = VA_STATUS_ERROR_OPERATION_FAILED;
        c->in_picture = false;
        pthread_mutex_unlock(&drv->lock);
        return st;
    }

    if (!c->dec) {
        bool p010 = c->profile == VAProfileHEVCMain10 || c->profile == VAProfileVP9Profile2 ||
                    c->rt_format == VA_RT_FORMAT_YUV420_10 ||
                    target->rt_format == VA_RT_FORMAT_YUV420_10 || target->fourcc == VA_FOURCC_P010;
        c->dec = iris3_dec_create(drv, va_profile_to_v4l2_codec(c->profile),
                                  p010 ? V4L2_PIX_FMT_P010 : V4L2_PIX_FMT_NV12,
                                  c->width, c->height, c->priority, on_iris3_frame, on_iris3_reclaim,
                                  on_iris3_cap_evict, drv);
        if (!c->dec) {
            c->in_picture = false;
            pthread_mutex_unlock(&drv->lock);
            return VA_STATUS_ERROR_OPERATION_FAILED;
        }
    }

    /* AV1 exact 1:1 DPB path (1-frame deferred refresh_frame_flags resolution) */
    if (c->profile == VAProfileAV1Profile0) {
        MojitoBuffer *pb = drv_find_buffer(drv, c->pic_param_buf);
        if (!pb || !pb->data || pb->alloc_size < sizeof(VADecPictureParameterBufferAV1)) {
            c->in_picture = false;
            pthread_mutex_unlock(&drv->lock);
            return VA_STATUS_ERROR_DECODING_ERROR;
        }
        const VADecPictureParameterBufferAV1 *new_pic =
            (const VADecPictureParameterBufferAV1 *)pb->data;

        /* 1. Resolve & commit previous pending AV1 frame using new_pic->ref_frame_map[0..7] */
        if (c->av1.pending.valid) {
            uint8_t exact_refresh = 0;
            uint32_t new_ft = new_pic->pic_info_fields.bits.frame_type;
            bool new_overwrites_all = (new_ft == 0 && new_pic->pic_info_fields.bits.show_frame) ||
                                      (new_ft == 3);
            if (!new_overwrites_all &&
                c->av1.pending.ref_surf != 0 &&
                c->av1.pending.ref_surf != VA_INVALID_SURFACE) {
                for (int j = 0; j < 8; j++) {
                    if (new_pic->ref_frame_map[j] == c->av1.pending.ref_surf) {
                        exact_refresh |= (uint8_t)(1u << j);
                    }
                }
            }
            bool prev_ok = true;
            if (!c->av1.pending.displayed) {
                /* Path A: pipelined / hidden frame -> single submit with exact refresh_flags */
                bool is_same_surf = (c->av1.pending.display_target_id == target->id);
                prev_ok = submit_av1_frame_locked(drv, c, &c->av1.pending, exact_refresh,
                                                  !is_same_surf, true);
            } else if (exact_refresh != 0) {
                /* Path B: was displayed early with refresh=0, now commit exact DPB slot(s) */
                prev_ok = submit_av1_frame_locked(drv, c, &c->av1.pending, exact_refresh,
                                                  false, true);
            }
            c->av1.pending.valid = false;
            c->av1.pending.displayed = false;
            if (!prev_ok) {
                c->in_picture = false;
                pthread_mutex_unlock(&drv->lock);
                return VA_STATUS_ERROR_DECODING_ERROR;
            }
        }

        /* 2. Capture new AV1 frame into pending buffer */
        if (!av1_capture_pending(drv, c, &c->av1.pending)) {
            mojito_va_log("EndPicture AV1 capture failed");
            c->in_picture = false;
            pthread_mutex_unlock(&drv->lock);
            return VA_STATUS_ERROR_DECODING_ERROR;
        }

        uint32_t ft = c->av1.pending.pic.pic_info_fields.bits.frame_type;
        bool known_full_refresh = (ft == 0 && c->av1.pending.pic.pic_info_fields.bits.show_frame) ||
                                  (ft == 3);
        if (known_full_refresh) {
            /* Visible KEY_FRAME or SWITCH_FRAME: refresh_flags is always 0xff -> submit now */
            bool ok_now = submit_av1_frame_locked(drv, c, &c->av1.pending, 0xffu, true, true);
            c->av1.pending.valid = false;
            c->av1.pending.displayed = false;
            c->in_picture = false;
            pthread_mutex_unlock(&drv->lock);
            return ok_now ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_DECODING_ERROR;
        }

        /* Defer non-KEY frame until next vaEndPicture (for exact refresh_flags) or sync_surface */
        target->dec_ctx = c;
        target->submitted_seq = 0;
        target->decoded_seq = 0;
        target->hidden_done = false;
        if (c->av1.pending.display_target_id != target->id) {
            MojitoSurface *ds = drv_find_surface(drv, c->av1.pending.display_target_id);
            if (ds) {
                ds->dec_ctx = c;
                ds->submitted_seq = 0;
                ds->decoded_seq = 0;
                ds->hidden_done = false;
            }
        }
        c->in_picture = false;
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_SUCCESS;
    }

    /* Decode path (H.264 / HEVC / VP9) */
    bb_reset(&c->bs_buf);
    bool is_hidden = false;
    bool ok = false;
    switch (c->profile) {
        case VAProfileH264ConstrainedBaseline:
        case VAProfileH264Main:
        case VAProfileH264High:
            ok = synth_h264_frame(drv, c, &c->bs_buf);
            break;
        case VAProfileHEVCMain:
        case VAProfileHEVCMain10:
            ok = synth_hevc_frame(drv, c, &c->bs_buf);
            break;
        case VAProfileVP9Profile0:
        case VAProfileVP9Profile2:
            ok = synth_vp9_frame(drv, c, &c->bs_buf, &is_hidden);
            break;
        default:
            ok = false;
            break;
    }

    if (!ok || c->bs_buf.error || c->bs_buf.len == 0) {
        mojito_va_log("EndPicture synth failed profile=%d len=%zu", c->profile, c->bs_buf.len);
        c->in_picture = false;
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_ERROR_DECODING_ERROR;
    }

    if (c->dec) {
        bool want_p010 = (target->fourcc == VA_FOURCC_P010 ||
                          target->rt_format == VA_RT_FORMAT_YUV420_10);
        c->dec->pix_fourcc = want_p010 ? V4L2_PIX_FMT_P010 : V4L2_PIX_FMT_NV12;
        if (!is_hidden && c->dec->direct_mode && target->dmabuf_fd < 0) {
            surface_ensure_dmabuf_for_dec(drv, target, c->dec);
        }
    }

    uint32_t seq = 0;
    if (iris3_dec_submit_direct(c->dec, c->bs_buf.data, c->bs_buf.len,
                                target->id, is_hidden,
                                is_hidden ? -1 : target->dmabuf_fd,
                                is_hidden ? 0 : target->dmabuf_ino,
                                is_hidden ? 0 : target->dmabuf_size,
                                is_hidden ? 0 : target->stride,
                                is_hidden ? 0 : target->aligned_h,
                                is_hidden ? 0 : va_fourcc_to_v4l2_pixfmt(target->fourcc),
                                &seq) < 0) {
        c->in_picture = false;
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_ERROR_DECODING_ERROR;
    }
    target->submitted_seq = seq;
    if (is_hidden) {
        /* Hidden altref frame may not emit a visible capture frame */
        target->decoded_seq = seq;
        target->hidden_done = true;
    }

    c->in_picture = false;
    pthread_mutex_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus mojito_SyncSurface(VADriverContextP ctx, VASurfaceID render_target) {
    MojitoDriver *drv = (MojitoDriver *)ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    MojitoSurface *s = drv_find_surface(drv, render_target);
    VAStatus st = s ? sync_surface_locked(drv, s) : VA_STATUS_ERROR_INVALID_SURFACE;
    pthread_mutex_unlock(&drv->lock);
    return st;
}

static VAStatus poll_surface_locked(MojitoDriver *drv, MojitoSurface *s, VASurfaceStatus *status) {
    if (!s) return VA_STATUS_ERROR_INVALID_SURFACE;
    if (s->borrower) return VA_STATUS_ERROR_SURFACE_BUSY;
    VAStatus st = enc_sync(&s->encoder, false);
    if (st == VA_STATUS_ERROR_TIMEDOUT) {
        *status = VASurfaceRendering;
        return VA_STATUS_SUCCESS;
    }
    if (st || s->encode_failed) return VA_STATUS_ERROR_ENCODING_ERROR;
    mojito_vk_blit_poll(drv->vk_blit);
    maybe_flush_av1_pending_locked(drv, s);
    if (s->dec_ctx && s->dec_ctx->dec && s->decoded_seq < s->submitted_seq &&
        iris3_dec_poll_drain(s->dec_ctx->dec, 0) < 0)
        return VA_STATUS_ERROR_DECODING_ERROR;
    if (s->pending_gpu_seq && !mojito_vk_blit_pending(drv->vk_blit, s->pending_gpu_seq)) {
        /* The exact job has retired. Its queue may have failed. */
        if (!mojito_vk_blit_ok(drv->vk_blit))
            return VA_STATUS_ERROR_OPERATION_FAILED;
        s->pending_gpu_seq = 0;
    }
    *status = !s->pending_gpu_seq && s->decoded_seq >= s->submitted_seq
        ? VASurfaceReady : VASurfaceRendering;
    if (*status == VASurfaceReady) {
        st = sync_writer(s, false);
        if (st == VA_STATUS_ERROR_TIMEDOUT) *status = VASurfaceRendering;
        else if (st) return st;
    }
    return VA_STATUS_SUCCESS;
}

static VAStatus mojito_QuerySurfaceStatus(VADriverContextP ctx, VASurfaceID render_target,
                                         VASurfaceStatus *status) {
    if (!status) return VA_STATUS_ERROR_INVALID_PARAMETER;
    MojitoDriver *drv = (MojitoDriver *)ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    VAStatus st = poll_surface_locked(drv, drv_find_surface(drv, render_target), status);
    pthread_mutex_unlock(&drv->lock);
    return st;
}

static uint64_t monotonic_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + ts.tv_nsec;
}

/* A zero timeout is a poll. Finite waits never hold the display lock
 * while sleeping or flush a decoder to force a frame to become ready. */
static VAStatus sync_object(MojitoDriver *drv, VAGenericID id, bool surface, uint64_t timeout_ns) {
    bool wait = timeout_ns == VA_TIMEOUT_INFINITE;
    uint64_t start = wait ? 0 : monotonic_ns();
    for (;;) {
        int rc = wait ? pthread_mutex_lock(&drv->lock) : pthread_mutex_trylock(&drv->lock);
        if (rc == 0) {
            VAStatus st;
            if (surface) {
                VASurfaceStatus status = VASurfaceRendering;
                st = poll_surface_locked(drv, drv_find_surface(drv, id), &status);
                if (!st && status != VASurfaceReady) st = VA_STATUS_ERROR_TIMEDOUT;
            } else {
                MojitoBuffer *b = drv_find_buffer(drv, id);
                st = b ? enc_sync(&b->encoder, wait) : VA_STATUS_ERROR_INVALID_BUFFER;
                if (b && b->encode_failed) st = VA_STATUS_ERROR_ENCODING_ERROR;
            }
            pthread_mutex_unlock(&drv->lock);
            if (wait || st != VA_STATUS_ERROR_TIMEDOUT) return st;
        } else if (wait || rc != EBUSY) {
            return VA_STATUS_ERROR_OPERATION_FAILED;
        }
        uint64_t elapsed = monotonic_ns() - start;
        if (elapsed >= timeout_ns) return VA_STATUS_ERROR_TIMEDOUT;
        uint64_t remain = timeout_ns - elapsed;
        struct timespec pause = { 0, remain < 500000 ? (long)remain : 500000 };
        nanosleep(&pause, NULL);
    }
}

static VAStatus mojito_SyncSurface2(VADriverContextP ctx, VASurfaceID surface, uint64_t timeout_ns) {
    if (timeout_ns == VA_TIMEOUT_INFINITE) return mojito_SyncSurface(ctx, surface);
    return sync_object(ctx->pDriverData, surface, true, timeout_ns);
}

static VAStatus mojito_SyncBuffer(VADriverContextP ctx, VABufferID id, uint64_t timeout_ns) {
    return sync_object(ctx->pDriverData, id, false, timeout_ns);
}

static VAImage surface_image(const MojitoSurface *s) {
    VAImage im = {
        .format = { .fourcc = s->fourcc, .byte_order = VA_LSB_FIRST },
        .width = s->crop_w ? s->crop_w : s->width,
        .height = s->crop_h ? s->crop_h : s->height,
        .data_size = s->dmabuf_size,
        .pitches = { s->stride },
    };
    const RGBLayout *rgb = rgb_layout(s->fourcc);
    if (rgb) {
        im.format = rgb_image_format(rgb);
        im.num_planes = 1;
    } else if (s->fourcc == VA_FOURCC_I420 || s->fourcc == VA_FOURCC_YV12) {
        im.format.bits_per_pixel = 12;
        im.num_planes = 3;
        im.pitches[1] = im.pitches[2] = s->stride / 2;
        im.offsets[1] = s->uv_offset;
        im.offsets[2] = s->uv_offset + (s->stride / 2) * ((s->aligned_h + 1) / 2);
    } else {
        im.format.bits_per_pixel = s->fourcc == VA_FOURCC_P010 ? 24 : 12;
        im.num_planes = 2;
        im.pitches[1] = s->stride;
        im.offsets[1] = s->uv_offset;
    }
    return im;
}

static VAStatus export_prime_locked(MojitoDriver *drv, VASurfaceID surface_id, uint32_t flags,
                                    VADRMPRIMESurfaceDescriptor *desc) {
    MojitoSurface *s = drv_find_surface(drv, surface_id);
    if (!s) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }

    VAStatus synced = sync_surface_locked(drv, s);
    if (synced != VA_STATUS_SUCCESS) {
        return synced;
    }
    /* An export must preserve the negotiated bit depth and lifetime.
     * Applications can explicitly request an NV12 conversion via VPP. */
    if (!surface_ensure_dmabuf(drv, s)) {
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    int dup_fd = fcntl(s->dmabuf_fd, F_DUPFD_CLOEXEC, 0);
    if (dup_fd < 0) {
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }

    s->exported = true;
    memset(desc, 0, sizeof(*desc));
    desc->fourcc = s->fourcc;
    desc->width = s->crop_w ? s->crop_w : s->width;
    desc->height = s->crop_h ? s->crop_h : s->height;
    desc->num_objects = 1;
    desc->objects[0].fd = dup_fd;
    desc->objects[0].size = s->dmabuf_size;
    desc->objects[0].drm_format_modifier = DRM_FORMAT_MOD_LINEAR;

    VAImage image = surface_image(s);
    const RGBLayout *rgb = rgb_layout(s->fourcc);
    bool separate = image.num_planes > 1 && (flags & VA_EXPORT_SURFACE_SEPARATE_LAYERS);
    desc->num_layers = separate ? image.num_planes : 1;
    for (unsigned p = 0; p < image.num_planes; p++) {
        unsigned j = separate ? p : 0, k = separate ? 0 : p;
        desc->layers[j].drm_format =
            separate ? layer_format(s->fourcc, p) :
            rgb ? rgb->drm :
            s->fourcc == VA_FOURCC_I420 ? DRM_FORMAT_YUV420 :
            s->fourcc == VA_FOURCC_YV12 ? DRM_FORMAT_YVU420 :
            s->fourcc == VA_FOURCC_P010 ? DRM_FORMAT_P010 : DRM_FORMAT_NV12;
        desc->layers[j].num_planes = separate ? 1 : image.num_planes;
        desc->layers[j].object_index[k] = 0;
        desc->layers[j].offset[k] = image.offsets[p];
        desc->layers[j].pitch[k] = image.pitches[p];
    }

    mojito_va_trace("ExportSurfaceHandle sid=%u mem=%u flags=0x%x -> %ux%u %.4s fd=%d",
                   surface_id, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2, flags, desc->width, desc->height, (char *)&desc->fourcc, dup_fd);
    return VA_STATUS_SUCCESS;
}

static VAStatus mojito_ExportSurfaceHandle(VADriverContextP ctx, VASurfaceID surface_id,
                                          uint32_t mem_type, uint32_t flags, void *descriptor) {
    if (mem_type != VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2) {
        return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
    }
    if (!descriptor) return VA_STATUS_ERROR_INVALID_PARAMETER;

    MojitoDriver *drv = (MojitoDriver *)ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    VAStatus st = export_prime_locked(drv, surface_id, flags, descriptor);
    pthread_mutex_unlock(&drv->lock);
    return st;
}

static VAStatus wayland_export_prime(VADriverContextP ctx, uint32_t id, int is_image,
                                     VADRMPRIMESurfaceDescriptor *desc) {
    MojitoDriver *drv = ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    VAStatus st = VA_STATUS_SUCCESS;
    if (is_image) {
        MojitoImage *image = drv_find_image(drv, id);
        if (!image) {
            st = VA_STATUS_ERROR_INVALID_IMAGE;
        } else if (!image->derived) {
            // A standalone VAImage has ordinary memory, no DMA-BUF.
            st = VA_STATUS_ERROR_UNIMPLEMENTED;
        } else {
            id = image->derived_surface;
        }
    }
    for (unsigned i = 1; !st && i < MAX_CONTEXTS; ++i) {
        const MojitoContext *c = &drv->contexts[i];
        if (c->in_use && c->in_picture && c->cur_target == id)
            st = VA_STATUS_ERROR_SURFACE_BUSY;
    }
    if (!st)
        st = export_prime_locked(drv, id, VA_EXPORT_SURFACE_READ_ONLY |
                                 VA_EXPORT_SURFACE_COMPOSED_LAYERS, desc);
    pthread_mutex_unlock(&drv->lock);
    return st;
}

static VAStatus mojito_QueryImageFormats(VADriverContextP ctx, VAImageFormat *format_list, int *num_formats) {
    (void)ctx;
    int c = 0;
    format_list[c++] = (VAImageFormat){ .fourcc = VA_FOURCC_NV12, .byte_order = VA_LSB_FIRST, .bits_per_pixel = 12 };
    format_list[c++] = (VAImageFormat){ .fourcc = VA_FOURCC_P010, .byte_order = VA_LSB_FIRST, .bits_per_pixel = 24 };
    format_list[c++] = (VAImageFormat){ .fourcc = VA_FOURCC_I420, .byte_order = VA_LSB_FIRST, .bits_per_pixel = 12 };
    format_list[c++] = (VAImageFormat){ .fourcc = VA_FOURCC_YV12, .byte_order = VA_LSB_FIRST, .bits_per_pixel = 12 };
    for (int i = 0; i < RGB_FORMATS; ++i)
        format_list[c++] = rgb_image_format(&rgb_formats[i]);
    *num_formats = c;
    return VA_STATUS_SUCCESS;
}

static VAStatus mojito_CreateImage(VADriverContextP ctx, VAImageFormat *format, int width, int height, VAImage *image) {
    MojitoDriver *drv = (MojitoDriver *)ctx->pDriverData;
    if (!format || !image || width < 1 || height < 1 || width > 8192 || height > 8192)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    uint32_t fourcc = format->fourcc ? format->fourcc : VA_FOURCC_NV12;
    const RGBLayout *rgb = rgb_layout(fourcc);
    if (!rgb && fourcc != VA_FOURCC_I420 && fourcc != VA_FOURCC_YV12 &&
        fourcc != VA_FOURCC_P010 && fourcc != VA_FOURCC_NV12)
        return VA_STATUS_ERROR_INVALID_IMAGE_FORMAT;
    uint32_t stride, ah, uv_off = 0, v_off = 0, uv_stride = 0, total, nplanes;
    if (rgb) {
        stride = align_up((uint32_t)width * 4u, 64u);
        ah = (uint32_t)height;
        total = stride * ah;
        nplanes = 1;
    } else if (fourcc == VA_FOURCC_I420 || fourcc == VA_FOURCC_YV12) {
        stride = align_up((uint32_t)width, 64u);
        ah = align_up((uint32_t)height, 2u);
        uv_stride = stride / 2u;
        uv_off = stride * ah;
        v_off = uv_off + uv_stride * (ah / 2u);
        total = v_off + uv_stride * (ah / 2u);
        nplanes = 3;
    } else {
        uint32_t bpp = (fourcc == VA_FOURCC_P010) ? 2u : 1u;
        stride = align_up((uint32_t)width * bpp, 64u);
        ah = align_up((uint32_t)height, 2u);
        uv_stride = stride;
        uv_off = stride * ah;
        total = uv_off + stride * (ah / 2u);
        nplanes = 2;
    }

    VABufferID bid = VA_INVALID_ID;
    VAStatus st = mojito_CreateBuffer(ctx, VA_INVALID_ID, VAImageBufferType, total, 1, NULL, &bid);
    if (st != VA_STATUS_SUCCESS) return st;

    pthread_mutex_lock(&drv->lock);
    int idx = -1;
    for (int i = 1; i < MAX_IMAGES; i++) {
        if (!drv->images[i].in_use) { idx = i; break; }
    }
    if (idx < 0) {
        pthread_mutex_unlock(&drv->lock);
        mojito_DestroyBuffer(ctx, bid);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    MojitoImage *im = &drv->images[idx];
    memset(im, 0, sizeof(*im));
    im->in_use = true;
    im->id = (VAImageID)idx;
    im->image.image_id = im->id;
    im->image.format = rgb ? rgb_image_format(rgb) : *format;
    im->image.format.fourcc = fourcc;
    im->image.buf = bid;
    drv->buffers[bid].image_id = im->id;
    im->image.width = (uint16_t)width;
    im->image.height = (uint16_t)height;
    im->image.data_size = total;
    im->image.num_planes = nplanes;
    im->image.pitches[0] = stride;
    im->image.offsets[0] = 0;
    if (nplanes >= 2) {
        im->image.pitches[1] = uv_stride;
        im->image.offsets[1] = uv_off;
    }
    if (nplanes >= 3) {
        im->image.pitches[2] = uv_stride;
        im->image.offsets[2] = v_off;
    }
    *image = im->image;
    mojito_va_trace("CreateImage id=%u %dx%d %.4s", im->id, width, height, (char *)&fourcc);
    pthread_mutex_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus mojito_DeriveImage(VADriverContextP ctx, VASurfaceID surface, VAImage *image) {
    if (!image) return VA_STATUS_ERROR_INVALID_PARAMETER;
    MojitoDriver *drv = (MojitoDriver *)ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    MojitoSurface *s = drv_find_surface(drv, surface);
    if (!s) {
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    VAStatus synced = sync_surface_locked(drv, s);
    if (synced != VA_STATUS_SUCCESS) {
        pthread_mutex_unlock(&drv->lock);
        return synced;
    }
    /* Direct surfaces already own their allocation. A legacy pinned
     * decoder slot may be reclaimed before a derived image is released. */
    if (!surface_ensure_dmabuf(drv, s) ||
        (s->v4l2_cap_slot >= 0 && !surface_promote_from_v4l2(drv, s))) {
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }

    int bidx = -1;
    for (int i = 1; i < MAX_BUFFERS; i++) {
        if (!drv->buffers[i].in_use) { bidx = i; break; }
    }
    int iidx = -1;
    for (int i = 1; i < MAX_IMAGES; i++) {
        if (!drv->images[i].in_use) { iidx = i; break; }
    }
    if (bidx < 0 || iidx < 0) {
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }

    MojitoBuffer *b = &drv->buffers[bidx];
    memset(b, 0, sizeof(*b));
    b->in_use = true;
    b->id = (VABufferID)bidx;
    b->type = VAImageBufferType;
    b->size = s->dmabuf_size;
    b->num_elements = 1;
    b->is_derived_image = true;
    b->derived_surface_id = s->id;
    ++s->derived_count;
    b->handle_fd = -1;
    b->image_id = (VAImageID)iidx;
    b->mapped_fd = -1;

    MojitoImage *im = &drv->images[iidx];
    memset(im, 0, sizeof(*im));
    im->in_use = true;
    im->id = (VAImageID)iidx;
    im->derived = true;
    im->derived_surface = s->id;
    im->image = surface_image(s);
    im->image.image_id = im->id;
    im->image.buf = b->id;
    *image = im->image;
    mojito_va_trace("DeriveImage id=%u sid=%u %.4s", im->id, s->id, (char *)&s->fourcc);
    pthread_mutex_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}

static VAStatus mojito_DestroyImage(VADriverContextP ctx, VAImageID image_id) {
    MojitoDriver *drv = (MojitoDriver *)ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    MojitoImage *im = drv_find_image(drv, image_id);
    MojitoBuffer *b = im ? drv_find_buffer(drv, im->image.buf) : NULL;
    VAStatus st = VA_STATUS_ERROR_INVALID_IMAGE;
    if (b && b->image_id == image_id) {
        if (b->is_derived_image && b->handle_fd >= 0) {
            st = VA_STATUS_ERROR_SURFACE_BUSY;
        } else {
            if (im->derived) {
                MojitoSurface *s = drv_find_surface(drv, im->derived_surface);
                if (s && s->derived_count) --s->derived_count;
            }
            mojito_forget_image(drv, image_id);
            im->in_use = false;
            free_buffer_locked(drv, b);
            st = VA_STATUS_SUCCESS;
        }
    }
    pthread_mutex_unlock(&drv->lock);
    return st;
}

/* VA images and surfaces can have different pitches, chroma plane order,
 * padding and origins. Check the whole rectangle before changing any rows. */
typedef struct {
    uint8_t *y, *u, *v;
    unsigned pitch, uv_pitch, step, bytes;
    const RGBLayout *rgb;
} ImageRect;

static uint8_t *plane_at(const VAImage *im, uint8_t *data, unsigned i,
                         unsigned x, unsigned y, unsigned bytes, unsigned rows) {
    if (i >= im->num_planes || x + bytes > im->pitches[i]) return NULL;
    size_t off = im->offsets[i] + (size_t)y * im->pitches[i] + x;
    if (off + (size_t)(rows - 1) * im->pitches[i] + bytes > im->data_size) return NULL;
    return data + off;
}

static bool image_rect(const VAImage *im, uint8_t *data, unsigned x, unsigned y,
                       unsigned w, unsigned h, ImageRect *p) {
    p->rgb = rgb_layout(im->format.fourcc);
    p->bytes = p->rgb ? 4 : im->format.fourcc == VA_FOURCC_P010 ? 2 : 1;
    p->pitch = im->pitches[0];
    p->y = plane_at(im, data, 0, x * p->bytes, y, w * p->bytes, h);
    if (!p->y) return false;
    if (p->rgb) return true;
    unsigned cw = (w + 1) / 2, ch = (h + 1) / 2;
    p->uv_pitch = im->pitches[1];
    if (im->num_planes == 3) {
        bool yv = im->format.fourcc == VA_FOURCC_YV12;
        p->step = 1;
        p->u = plane_at(im, data, yv ? 2 : 1, x / 2, y / 2, cw, ch);
        p->v = plane_at(im, data, yv ? 1 : 2, x / 2, y / 2, cw, ch);
        return p->u && p->v && im->pitches[1] == im->pitches[2];
    }
    p->step = 2 * p->bytes;
    p->u = plane_at(im, data, 1, (x / 2) * p->step, y / 2, cw * p->step, ch);
    if (!p->u) return false;
    p->v = p->u + p->bytes;
    return true;
}

static bool copy_image(const ImageRect *in, const ImageRect *out, unsigned w, unsigned h) {
    if (in->bytes != out->bytes) return false;
    if (in->rgb) {
        mojito_convert_rgb(in->y, in->pitch, in->rgb, w, h, out->y, out->pitch, out->rgb, w, h);
        return true;
    }
    for (unsigned y = 0; y < h; ++y)
        memcpy(out->y + (size_t)y * out->pitch, in->y + (size_t)y * in->pitch, w * in->bytes);
    unsigned cw = (w + 1) / 2, ch = (h + 1) / 2;
    for (unsigned y = 0; y < ch; ++y) {
        size_t si = (size_t)y * in->uv_pitch, di = (size_t)y * out->uv_pitch;
        if (in->step == out->step) {
            memcpy(out->u + di, in->u + si, cw * in->step);
            if (in->step == 1) memcpy(out->v + di, in->v + si, cw);
        } else {
            for (unsigned x = 0; x < cw; ++x) {
                out->u[di + x * out->step] = in->u[si + x * in->step];
                out->v[di + x * out->step] = in->v[si + x * in->step];
            }
        }
    }
    return true;
}

static VAStatus transfer_image(MojitoDriver *drv, VASurfaceID sid, VAImageID iid, bool upload,
                               int sx, int sy, int ix, int iy, unsigned w, unsigned h) {
    MojitoSurface *s = drv_find_surface(drv, sid);
    MojitoImage *im = drv_find_image(drv, iid);
    if (!s || !im) return !s ? VA_STATUS_ERROR_INVALID_SURFACE : VA_STATUS_ERROR_INVALID_IMAGE;
    if (im->derived && im->derived_surface == sid) return VA_STATUS_ERROR_SURFACE_BUSY;
    if (sx < 0 || sy < 0 || ix < 0 || iy < 0 || !w || !h ||
        (uint64_t)sx + w > s->width || (uint64_t)sy + h > s->height ||
        (uint64_t)ix + w > im->image.width || (uint64_t)iy + h > im->image.height)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    VAStatus st = sync_surface_locked(drv, s);
    if (st) return st;
    MojitoBuffer *b = drv_find_buffer(drv, im->image.buf);
    if (!b || b->image_id != iid || (upload ? !surface_ensure_dmabuf(drv, s) : s->dmabuf_fd < 0))
        return VA_STATUS_ERROR_OPERATION_FAILED;
    uint8_t *data = b->data;
    if (im->derived) {
        MojitoSurface *parent = drv_find_surface(drv, im->derived_surface);
        if (!parent) return VA_STATUS_ERROR_INVALID_SURFACE;
        /* A second ID may be a PRIME import of this very allocation. */
        if (parent->dmabuf_ino && parent->dmabuf_ino == s->dmabuf_ino)
            return VA_STATUS_ERROR_SURFACE_BUSY;
        st = map_derived_locked(drv, b, upload ? VA_MAPBUFFER_FLAG_READ : VA_MAPBUFFER_FLAG_WRITE);
        if (st) return st;
        data = b->mapped_ptr;
    } else if (!data || b->alloc_size < im->image.data_size) {
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    uint8_t *map = mmap(NULL, s->dmabuf_size, PROT_READ | (upload ? PROT_WRITE : 0),
                        MAP_SHARED, s->dmabuf_fd, 0);
    if (map == MAP_FAILED) {
        if (im->derived) unmap_derived_locked(drv, b, false);
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    VAImage layout = surface_image(s);
    ImageRect surf, img;
    bool ok = image_rect(&layout, map, sx, sy, w, h, &surf) &&
              image_rect(&im->image, data, ix, iy, w, h, &img);
    if (ok) {
        unsigned op = upload ? DMA_BUF_SYNC_WRITE : DMA_BUF_SYNC_READ;
        mojito_dmabuf_sync(s->dmabuf_fd, DMA_BUF_SYNC_START | op);
        ok = upload ? copy_image(&img, &surf, w, h) : copy_image(&surf, &img, w, h);
        mojito_dmabuf_sync(s->dmabuf_fd, DMA_BUF_SYNC_END | op);
    }
    munmap(map, s->dmabuf_size);
    if (im->derived) unmap_derived_locked(drv, b, false);
    return ok ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_INVALID_PARAMETER;
}

static VAStatus mojito_GetImage(VADriverContextP ctx, VASurfaceID surface, int x, int y,
                               unsigned int width, unsigned int height, VAImageID image_id) {
    MojitoDriver *drv = ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    VAStatus st = transfer_image(drv, surface, image_id, false, x, y, 0, 0, width, height);
    pthread_mutex_unlock(&drv->lock);
    return st;
}

static VAStatus mojito_PutImage(VADriverContextP ctx, VASurfaceID surface, VAImageID image_id,
                               int src_x, int src_y, unsigned int src_w, unsigned int src_h,
                               int dst_x, int dst_y, unsigned int dst_w, unsigned int dst_h) {
    if (src_w != dst_w || src_h != dst_h) return VA_STATUS_ERROR_INVALID_PARAMETER;
    MojitoDriver *drv = ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    VAStatus st = transfer_image(drv, surface, image_id, true, dst_x, dst_y, src_x, src_y, src_w, src_h);
    pthread_mutex_unlock(&drv->lock);
    return st;
}

static VAStatus mojito_SetImagePalette(VADriverContextP ctx, VAImageID image, unsigned char *palette) {
    (void)ctx; (void)image; (void)palette; return VA_STATUS_ERROR_UNIMPLEMENTED;
}
static VAStatus mojito_QueryDisplayAttributes(VADriverContextP ctx, VADisplayAttribute *a, int *n) {
    (void)ctx; (void)a; *n = 0; return VA_STATUS_SUCCESS;
}
static VAStatus mojito_GetDisplayAttributes(VADriverContextP ctx, VADisplayAttribute *a, int n) {
    (void)ctx; (void)a; (void)n; return VA_STATUS_SUCCESS;
}
static VAStatus mojito_SetDisplayAttributes(VADriverContextP ctx, VADisplayAttribute *a, int n) {
    (void)ctx; (void)a; (void)n; return VA_STATUS_SUCCESS;
}

static VAStatus mojito_QueryVideoProcFilters(VADriverContextP ctx, VAContextID context,
                                            VAProcFilterType *filters, unsigned int *num_filters) {
    (void)ctx; (void)context; (void)filters;
    if (num_filters) *num_filters = 0;
    return VA_STATUS_SUCCESS;
}

static VAStatus mojito_QueryVideoProcFilterCaps(VADriverContextP ctx, VAContextID context,
                                               VAProcFilterType type, void *filter_caps,
                                               unsigned int *num_filter_caps) {
    (void)ctx; (void)context; (void)type; (void)filter_caps;
    if (num_filter_caps) *num_filter_caps = 0;
    return VA_STATUS_SUCCESS;
}

static VAStatus mojito_QueryVideoProcPipelineCaps(VADriverContextP ctx, VAContextID context,
                                                 VABufferID *filters, unsigned int num_filters,
                                                 VAProcPipelineCaps *caps) {
    (void)ctx; (void)context; (void)filters;
    if (!caps) return VA_STATUS_ERROR_INVALID_PARAMETER;
    if (num_filters) return VA_STATUS_ERROR_UNSUPPORTED_FILTER;

    /* VAProcPipelineCaps is output-only. In particular, FFmpeg passes an
     * uninitialized stack value. Keep the backing arrays alive like Mesa. */
    memset(caps, 0, sizeof(*caps));
    static VAProcColorStandardType kColorStds[] = {
        VAProcColorStandardBT601,
        VAProcColorStandardBT709,
        VAProcColorStandardBT2020,
        VAProcColorStandardExplicit,
        VAProcColorStandardNone,
    };
    /* Both planar formats are inputs for conversion to NV12. */
    static uint32_t kPixFmts[] = {
        VA_FOURCC_I420, VA_FOURCC_YV12, VA_FOURCC_NV12, VA_FOURCC_P010,
        VA_FOURCC_BGRX, VA_FOURCC_BGRA, VA_FOURCC_RGBX, VA_FOURCC_RGBA,
        VA_FOURCC_XRGB, VA_FOURCC_ARGB, VA_FOURCC_XBGR, VA_FOURCC_ABGR,
    };
    uint32_t n_cstd = (uint32_t)(sizeof(kColorStds) / sizeof(kColorStds[0]));
    uint32_t n_fmt = (uint32_t)(sizeof(kPixFmts) / sizeof(kPixFmts[0]));

    caps->pipeline_flags = 0;
    caps->filter_flags = VA_FILTER_SCALING_DEFAULT | VA_FILTER_SCALING_FAST | VA_FRAME_PICTURE;
    caps->num_forward_references = 0;
    caps->num_backward_references = 0;
    caps->rotation_flags = (1u << VA_ROTATION_NONE) | (1u << VA_ROTATION_90) |
                           (1u << VA_ROTATION_180) | (1u << VA_ROTATION_270);
    caps->blend_flags = 0;
    caps->mirror_flags = VA_MIRROR_HORIZONTAL | VA_MIRROR_VERTICAL;
    caps->num_additional_outputs = 0;
    caps->min_input_width = 16;
    caps->min_input_height = 16;
    caps->max_input_width = 8192;
    caps->max_input_height = 8192;
    caps->min_output_width = 16;
    caps->min_output_height = 16;
    caps->max_output_width = 8192;
    caps->max_output_height = 8192;

    caps->input_color_standards = kColorStds;
    caps->num_input_color_standards = n_cstd;
    caps->output_color_standards = kColorStds;
    caps->num_output_color_standards = n_cstd;
    caps->input_pixel_format = kPixFmts;
    caps->num_input_pixel_formats = n_fmt;
    caps->output_pixel_format = kPixFmts + 2;
    caps->num_output_pixel_formats = n_fmt - 2;

    return VA_STATUS_SUCCESS;
}

static VAStatus mojito_Terminate(VADriverContextP ctx) {
    MojitoDriver *drv = (MojitoDriver *)ctx->pDriverData;
    if (!drv) return VA_STATUS_SUCCESS;
    pthread_mutex_lock(&drv->lock);
    /* End CPU access before closing the owning surface descriptor. */
    for (int i = 1; i < MAX_BUFFERS; ++i) {
        MojitoBuffer *b = &drv->buffers[i];
        if (!b->in_use || !b->is_derived_image) continue;
        unmap_derived_locked(drv, b, true);
        if (b->handle_fd >= 0) close(b->handle_fd);
    }
    for (int i = 1; i < MAX_CONTEXTS; i++) {
        if (drv->contexts[i].in_use) {
            MojitoContext *c = &drv->contexts[i];
            if (c->enc) enc_abort(c);
            if (c->dec) {
                iris3_dec_destroy(c->dec);
                c->dec = NULL;
            }
            av1_synth_cleanup(&c->av1);
            bb_free(&c->bs_buf);
            c->in_use = false;
        }
    }
    for (int i = 1; i < MAX_SURFACES; i++) {
        if (drv->surfaces[i].in_use) {
            surface_release_dmabuf(drv, &drv->surfaces[i]);
            drv->surfaces[i].in_use = false;
        }
    }
    if (drv->vk_blit) {
        mojito_vk_blit_destroy(drv->vk_blit);
        drv->vk_blit = NULL;
    }
    for (int i = 1; i < MAX_BUFFERS; i++) {
        if (drv->buffers[i].in_use) {
            free(drv->buffers[i].data);
            free(drv->buffers[i].coded_data);
            drv->buffers[i].in_use = false;
        }
    }
    if (drv->heap_fd >= 0) { close(drv->heap_fd); drv->heap_fd = -1; }
    pthread_mutex_unlock(&drv->lock);
    pthread_mutex_destroy(&drv->lock);
    free(drv);
    ctx->pDriverData = NULL;
    return VA_STATUS_SUCCESS;
}

static pthread_mutex_t g_drm_sandbox_lock = PTHREAD_MUTEX_INITIALIZER;
static struct vidc_pool g_drm_pool = { .lock = PTHREAD_MUTEX_INITIALIZER };
static int g_drm_heap_fd = -1;
static pid_t g_drm_heap_owner = 0;

static bool vidc_is_decoder_fd(int fd) {
    struct stat st;
    struct v4l2_capability cap = {0};
    if (fstat(fd, &st) != 0 || !S_ISCHR(st.st_mode))
        return false;
    if (ioctl(fd, VIDIOC_QUERYCAP, &cap) != 0)
        return false;
    return !strncmp((char *)cap.driver, "msm_vidc_driver", sizeof cap.driver) &&
           !strncmp((char *)cap.card, "msm_vidc_decoder", sizeof cap.card) &&
           (cap.device_caps & V4L2_CAP_VIDEO_M2M_MPLANE) != 0;
}

/* Standard DRM render-node VA-API clients (e.g. unmodified Chromium / Firefox)
 * initialize VA-API once on /dev/dri/renderD129 before entering seccomp, and
 * later call vaInitialize() again inside the sandbox when playback starts.
 * Retain a bounded per-process pool of verified decoder fds and one dma_heap
 * fd when initialized on a DRM render node so stock libva-drm.so.2 works
 * zero-config inside seccomp without LD_LIBRARY_PATH or MOJITO_VA_* env vars. */
static void drm_sandbox_cache_populate(void) {
    if (getenv("MOJITO_VA_NO_SANDBOX_POOL"))
        return;
    pid_t me = getpid();
    pthread_mutex_lock(&g_drm_sandbox_lock);
    if (g_drm_heap_fd >= 0 && g_drm_heap_owner != me) {
        close(g_drm_heap_fd);
        g_drm_heap_fd = -1;
        g_drm_heap_owner = 0;
    }
    if (g_drm_heap_fd < 0) {
        int hfd = open("/dev/dma_heap/system", O_RDONLY | O_CLOEXEC);
        if (hfd >= 0) {
            g_drm_heap_fd = hfd;
            g_drm_heap_owner = me;
        }
    }
    pthread_mutex_lock(&g_drm_pool.lock);
    if (g_drm_pool.owner != me) {
        while (g_drm_pool.count)
            close(g_drm_pool.sessions[--g_drm_pool.count].fd);
        memset(g_drm_pool.sessions, 0, sizeof(g_drm_pool.sessions));
        g_drm_pool.owner = 0;
        g_drm_pool.dev = 0;
    }
    if (!g_drm_pool.count) {
        dev_t first_dev = 0;
        while (g_drm_pool.count < MOJITO_VIDC_SESSIONS) {
            int fd = open("/dev/video32", O_RDWR | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
            if (fd < 0)
                break;
            struct stat st;
            if (fstat(fd, &st) != 0 || !vidc_is_decoder_fd(fd) ||
                (first_dev && st.st_rdev != first_dev)) {
                close(fd);
                break;
            }
            if (!first_dev)
                first_dev = st.st_rdev;
            g_drm_pool.sessions[g_drm_pool.count++].fd = fd;
        }
        if (g_drm_pool.count) {
            g_drm_pool.owner = me;
            g_drm_pool.dev = first_dev;
        }
    }
    pthread_mutex_unlock(&g_drm_pool.lock);
    pthread_mutex_unlock(&g_drm_sandbox_lock);
}

struct vidc_pool *mojito_drm_sandbox_pool(void) {
    pid_t me = getpid();
    pthread_mutex_lock(&g_drm_pool.lock);
    bool usable = g_drm_pool.count > 0 && g_drm_pool.owner == me;
    pthread_mutex_unlock(&g_drm_pool.lock);
    return usable ? &g_drm_pool : NULL;
}

static int drm_sandbox_dup_heap(void) {
    pid_t me = getpid();
    int dup_fd = -1;
    pthread_mutex_lock(&g_drm_sandbox_lock);
    if (g_drm_heap_fd >= 0 && g_drm_heap_owner == me)
        dup_fd = fcntl(g_drm_heap_fd, F_DUPFD_CLOEXEC, 3);
    pthread_mutex_unlock(&g_drm_sandbox_lock);
    return dup_fd;
}

__attribute__((destructor)) static void drm_sandbox_cache_fini(void) {
    pid_t me = getpid();
    if (g_drm_heap_fd >= 0 && g_drm_heap_owner == me) {
        close(g_drm_heap_fd);
        g_drm_heap_fd = -1;
        g_drm_heap_owner = 0;
    }
    if (g_drm_pool.owner == me) {
        while (g_drm_pool.count)
            close(g_drm_pool.sessions[--g_drm_pool.count].fd);
        g_drm_pool.owner = 0;
    }
}

__attribute__((visibility("default")))
VAStatus __vaDriverInit_1_22(VADriverContextP ctx) {
    if (!ctx || !ctx->vtable) return VA_STATUS_ERROR_INVALID_CONTEXT;

    /* An explicit V4L2 display may already own a usable session. Check the
     * device itself, without requiring a second path lookup in that case. */
    int video_fd = -1;
    const bool is_drm_display = (ctx->display_type & VA_DISPLAY_MAJOR_MASK) == VA_DISPLAY_DRM;
    struct vidc_pool *pool = ctx->display_type == MOJITO_VIDC_POOL_DISPLAY ? ctx->native_dpy : NULL;
    if (pool && (pool->owner != getpid() || !pool->count ||
                 pool->count > MOJITO_VIDC_SESSIONS))
        return VA_STATUS_ERROR_OPERATION_FAILED;
    if ((ctx->display_type == 0x60 || pool) && ctx->native_dpy) {
        int fd = pool ? pool->sessions[0].fd : (int)((uintptr_t)ctx->native_dpy - 1);
        struct v4l2_capability cap = {0};
        if (!ioctl(fd, VIDIOC_QUERYCAP, &cap) &&
            !strncmp((char *)cap.driver, "msm_vidc_driver", sizeof cap.driver) &&
            !strncmp((char *)cap.card, "msm_vidc_decoder", sizeof cap.card) &&
            (cap.device_caps & V4L2_CAP_VIDEO_M2M_MPLANE))
            video_fd = fd;
    }
    if (video_fd < 0) {
        if (access("/dev/video32", R_OK | W_OK) == 0) {
            if (is_drm_display)
                drm_sandbox_cache_populate();
        } else {
            int saved_errno = errno;
            if (is_drm_display && (saved_errno == EACCES || saved_errno == EPERM)) {
                pool = mojito_drm_sandbox_pool();
                if (pool)
                    video_fd = pool->sessions[0].fd;
            }
            if (video_fd < 0) {
                mojito_va_log("video32 access: %s", strerror(saved_errno));
                return VA_STATUS_ERROR_OPERATION_FAILED;
            }
        }
    }
    int heap_fd = open("/dev/dma_heap/system", O_RDONLY | O_CLOEXEC);
    if (heap_fd < 0 && (errno == EACCES || errno == EPERM))
        heap_fd = drm_sandbox_dup_heap();
    if (heap_fd < 0 && !(video_fd >= 0 && (errno == EACCES || errno == EPERM))) {
        mojito_va_log("dma_heap access: %s", strerror(errno));
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }

    MojitoDriver *drv = (MojitoDriver *)calloc(1, sizeof(*drv));
    if (!drv) {
        if (heap_fd >= 0) close(heap_fd);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    pthread_mutex_init(&drv->lock, NULL);
    drv->heap_fd = heap_fd;
    drv->video_fd = video_fd;
    drv->pool = video_fd >= 0 ? pool : NULL;

    ctx->pDriverData = drv;
    ctx->version_major = VA_MAJOR_VERSION;
    ctx->version_minor = VA_MINOR_VERSION;
    ctx->max_profiles = 20;
    ctx->max_entrypoints = 8;
    ctx->max_attributes = MAX_CONFIG_ATTRIBS;
    ctx->max_image_formats = 4 + RGB_FORMATS;
    ctx->max_subpic_formats = 1;
    ctx->max_display_attributes = 1;
    ctx->str_vendor = "Mojito VA-API driver for Qualcomm Iris3 (msm_vidc)";

    if (ctx->vtable_vpp) {
        ctx->vtable_vpp->version = VA_DRIVER_VTABLE_VPP_VERSION;
        ctx->vtable_vpp->vaQueryVideoProcFilters = mojito_QueryVideoProcFilters;
        ctx->vtable_vpp->vaQueryVideoProcFilterCaps = mojito_QueryVideoProcFilterCaps;
        ctx->vtable_vpp->vaQueryVideoProcPipelineCaps = mojito_QueryVideoProcPipelineCaps;
    }

    struct VADriverVTable *v = ctx->vtable;
    v->vaTerminate = mojito_Terminate;
    v->vaQueryConfigProfiles = mojito_QueryConfigProfiles;
    v->vaQueryConfigEntrypoints = mojito_QueryConfigEntrypoints;
    v->vaGetConfigAttributes = mojito_GetConfigAttributes;
    v->vaCreateConfig = mojito_CreateConfig;
    v->vaDestroyConfig = mojito_DestroyConfig;
    v->vaQueryConfigAttributes = mojito_QueryConfigAttributes;
    v->vaCreateSurfaces = mojito_CreateSurfaces;
    v->vaCreateSurfaces2 = mojito_CreateSurfaces2;
    v->vaDestroySurfaces = mojito_DestroySurfaces;
    v->vaCreateContext = mojito_CreateContext;
    v->vaDestroyContext = mojito_DestroyContext;
    v->vaCreateBuffer = mojito_CreateBuffer;
    v->vaBufferSetNumElements = mojito_BufferSetNumElements;
    v->vaMapBuffer = mojito_MapBuffer;
    v->vaMapBuffer2 = mojito_MapBuffer2;
    v->vaAcquireBufferHandle = mojito_AcquireBufferHandle;
    v->vaReleaseBufferHandle = mojito_ReleaseBufferHandle;
    v->vaUnmapBuffer = mojito_UnmapBuffer;
    v->vaDestroyBuffer = mojito_DestroyBuffer;
    v->vaBufferInfo = mojito_BufferInfo;
    v->vaBeginPicture = mojito_BeginPicture;
    v->vaRenderPicture = mojito_RenderPicture;
    v->vaEndPicture = mojito_EndPicture;
    v->vaSyncSurface = mojito_SyncSurface;
    v->vaSyncSurface2 = mojito_SyncSurface2;
    v->vaSyncBuffer = mojito_SyncBuffer;
    v->vaQuerySurfaceStatus = mojito_QuerySurfaceStatus;
    v->vaQueryImageFormats = mojito_QueryImageFormats;
    v->vaCreateImage = mojito_CreateImage;
    v->vaDeriveImage = mojito_DeriveImage;
    v->vaDestroyImage = mojito_DestroyImage;
    v->vaSetImagePalette = mojito_SetImagePalette;
    v->vaGetImage = mojito_GetImage;
    v->vaPutImage = mojito_PutImage;
    mojito_subpicture_init(ctx);
    if (ctx->display_type == MOJITO_VIDC_X11_DISPLAY && ctx->native_dpy)
        ((struct vidc_output *)ctx->native_dpy)->render = render_x11;
    v->vaQueryDisplayAttributes = mojito_QueryDisplayAttributes;
    v->vaGetDisplayAttributes = mojito_GetDisplayAttributes;
    v->vaSetDisplayAttributes = mojito_SetDisplayAttributes;
    v->vaQuerySurfaceAttributes = mojito_QuerySurfaceAttributes;
    v->vaExportSurfaceHandle = mojito_ExportSurfaceHandle;
    if (ctx->display_type == MOJITO_VIDC_WAYLAND_DISPLAY && ctx->native_dpy)
        ((struct vidc_wayland_output *)ctx->native_dpy)->export_prime = wayland_export_prime;

    mojito_va_log("__vaDriverInit_1_22 initialized (heap_fd=%d video_fd=%d)", drv->heap_fd, drv->video_fd);
    return VA_STATUS_SUCCESS;
}
