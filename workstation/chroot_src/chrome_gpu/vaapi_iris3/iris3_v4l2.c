#define _GNU_SOURCE
#include "iris3_v4l2.h"
#include "vaapi_driver.h"
#include "encode_headers.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static int xioctl(int fd, unsigned long req, void *arg) {
    int r;
    do {
        r = ioctl(fd, req, arg);
    } while (r < 0 && errno == EINTR);
    return r;
}

static int v4l2_set_ctrl(int fd, uint32_t id, int32_t val) {
    struct v4l2_control c;
    memset(&c, 0, sizeof(c));
    c.id = id;
    c.value = val;
    return xioctl(fd, VIDIOC_S_CTRL, &c);
}

int iris3_set_priority(int fd, unsigned priority) {
    if (priority > IRIS3_MAX_PRIORITY) return -1;
    /* Never request the driver's realtime class (0) or critical priority. */
    int level = 4 - (int)priority;
    if (v4l2_set_ctrl(fd, MSM_VIDC_CID_PRIORITY, level) < 0) {
        mojito_va_log("video priority %u failed: %s", priority, strerror(errno));
        return -1;
    }
    mojito_va_log("video priority VA=%u VIDC=%d", priority, level);
    return 0;
}

static int v4l2_get_ctrl(int fd, uint32_t id, int32_t *val) {
    struct v4l2_control c;
    memset(&c, 0, sizeof(c));
    c.id = id;
    if (xioctl(fd, VIDIOC_G_CTRL, &c) < 0) return -1;
    *val = c.value;
    return 0;
}

int mojito_dmabuf_alloc(MojitoDriver *drv, size_t size) {
    if (size == 0 || size > SIZE_MAX - 4095u) return -1;
    size_t aligned = (size + 4095u) & ~(size_t)4095u;
    if (drv->heap_fd < 0) {
        if (!drv->vk_blit_tried) {
            drv->vk_blit_tried = true;
            drv->vk_blit = mojito_vk_blit_create();
        }
        return mojito_vk_export_buffer(drv->vk_blit, aligned);
    }
    struct dma_heap_allocation_data data;
    memset(&data, 0, sizeof(data));
    data.len = aligned;
    data.fd_flags = O_RDWR | O_CLOEXEC;
    if (xioctl(drv->heap_fd, DMA_HEAP_IOCTL_ALLOC, &data) < 0) {
        mojito_va_log("DMA_HEAP_IOCTL_ALLOC(%zu) failed: %s", aligned, strerror(errno));
        return -1;
    }
    return (int)data.fd;
}

void mojito_dmabuf_sync(int fd, uint64_t flags) {
    if (fd < 0) return;
    struct dma_buf_sync s;
    s.flags = flags;
    xioctl(fd, DMA_BUF_IOCTL_SYNC, &s);
}

/* ==================== DECODER (/dev/video32) ==================== */

static bool dec_direct_enabled(void) {
    const char *e = getenv("MOJITO_VA_DIRECT_CAPTURE");
    return !(e && e[0] == '0');
}

static void dec_teardown_capture(Iris3Dec *d) {
    if (d->cap_started) {
        enum v4l2_buf_type bt = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        xioctl(d->fd, VIDIOC_STREAMOFF, &bt);
        d->cap_started = false;
    }
    /* Reclaim any pinned slots and evict cached GPU imports before closing fds */
    if (d->evict_cb) {
        d->evict_cb(d->cb_user, d);
    }
    /* Direct mode reports whether a free scratch slot exists. After
     * STREAMOFF this can stay true forever. evict_cb already drained all
     * scratch blits. Only legacy surfaces need promotion to private FDs. */
    if (!d->direct_mode && d->reclaim_cb) {
        for (uint32_t n = 0; n < d->cap_count; ++n)
            if (!d->reclaim_cb(d->cb_user, d)) break;
    }
    for (uint32_t i = 0; i < IRIS3_MAX_CAP_BUFS; i++) {
        if (d->cap_fds[i] >= 0) {
            close(d->cap_fds[i]);
            d->cap_fds[i] = -1;
        }
        d->cap_inos[i] = 0;
        d->cap_in_v4l2[i] = false;
        d->cap_pinned[i] = false;
        d->direct_slot_ino[i] = 0;
        d->direct_slot_lru[i] = 0;
        d->cap_slot_is_direct[i] = false;
        d->cap_slot_direct_fd[i] = -1;
        d->cap_slot_direct_ino[i] = 0;
        d->cap_slot_direct_sid[i] = 0;
    }
    struct v4l2_requestbuffers req;
    memset(&req, 0, sizeof(req));
    req.count = 0;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    req.memory = V4L2_MEMORY_DMABUF;
    xioctl(d->fd, VIDIOC_REQBUFS, &req);
    d->cap_count = 0;
    d->cap_queued_cnt = 0;
    d->direct_max_slots = 0;
    d->scratch_first = 0;
    d->queued_cap_slot = -1;
    d->queued_cap_fd = -1;
    d->queued_cap_ino = 0;
    d->queued_cap_is_direct = false;
    d->inflight_visible = 0;
    d->reorder_stalls = 0;
}

static int dec_queue_cap_slot(Iris3Dec *d, uint32_t idx) {
    if (!d->cap_started || idx >= d->cap_count || d->cap_fds[idx] < 0) return -1;
    if (d->cap_in_v4l2[idx]) return 0;

    struct v4l2_plane pl;
    struct v4l2_buffer b;
    memset(&pl, 0, sizeof(pl));
    memset(&b, 0, sizeof(b));
    pl.m.fd = d->cap_fds[idx];
    pl.length = (uint32_t)d->cap_buf_size;
    b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    b.memory = V4L2_MEMORY_DMABUF;
    b.index = idx;
    b.length = 1;
    b.m.planes = &pl;
    if (xioctl(d->fd, VIDIOC_QBUF, &b) < 0) {
        mojito_va_log("dec QBUF CAP[%u] failed: %s", idx, strerror(errno));
        return -1;
    }
    d->cap_in_v4l2[idx] = true;
    d->cap_pinned[idx] = false;
    d->cap_slot_is_direct[idx] = false;
    d->cap_slot_direct_fd[idx] = -1;
    d->cap_slot_direct_ino[idx] = 0;
    d->cap_slot_direct_sid[idx] = 0;
    d->cap_queued_cnt++;
    return 0;
}

static int dec_queue_scratch_slot(Iris3Dec *d, bool allow_multi) {
    if (!d->cap_started || d->cap_count == 0) return -1;
    if (!allow_multi && d->cap_queued_cnt > 0) return 0;

    uint32_t first = d->scratch_first < d->cap_count ? d->scratch_first : 0;
    int chosen = -1;
    for (int attempt = 0; attempt < 2 && chosen < 0; attempt++) {
        for (uint32_t i = first; i < d->cap_count; i++) {
            if (!d->cap_in_v4l2[i] && !d->cap_pinned[i]) {
                chosen = (int)i;
                break;
            }
        }
        if (chosen < 0 && attempt == 0 && d->reclaim_cb) {
            d->reclaim_cb(d->cb_user, d);
        }
    }
    if (chosen < 0) {
        mojito_va_log("dec no free scratch slot (first=%u count=%u)", first, d->cap_count);
        return -1;
    }

    if (d->cap_fds[chosen] < 0) {
        d->cap_fds[chosen] = mojito_dmabuf_alloc(d->drv, d->cap_buf_size);
        if (d->cap_fds[chosen] < 0) return -1;
        struct stat st;
        d->cap_inos[chosen] = (fstat(d->cap_fds[chosen], &st) == 0) ? (uint64_t)st.st_ino : 0;
    }

    if (dec_queue_cap_slot(d, (uint32_t)chosen) < 0) return -1;
    if (d->queued_cap_slot < 0) {
        d->queued_cap_slot = chosen;
        d->queued_cap_fd = d->cap_fds[chosen];
        d->queued_cap_ino = d->cap_inos[chosen];
        d->queued_cap_is_direct = false;
    }
    return 0;
}

static int dec_queue_direct_slot(Iris3Dec *d, uint32_t target_sid,
                                 int target_fd, uint64_t target_ino) {
    if (!d->cap_started || d->direct_max_slots == 0 ||
        target_sid == 0 || target_fd < 0 || target_ino == 0) {
        return dec_queue_scratch_slot(d, false);
    }
    if (d->cap_queued_cnt > 0) return 0;

    int chosen = -1;
    /* 1. Reuse stable V4L2 buffer index for this surface inode (keeps msm_vidc IOMMU mapping hot) */
    for (uint32_t i = 0; i < d->direct_max_slots; i++) {
        if (d->direct_slot_ino[i] == target_ino && !d->cap_in_v4l2[i]) {
            chosen = (int)i;
            break;
        }
    }
    /* 2. Claim an unused direct slot */
    if (chosen < 0) {
        for (uint32_t i = 0; i < d->direct_max_slots; i++) {
            if (d->direct_slot_ino[i] == 0 && !d->cap_in_v4l2[i]) {
                chosen = (int)i;
                break;
            }
        }
    }
    /* 3. Evict LRU direct slot */
    if (chosen < 0) {
        uint64_t oldest = UINT64_MAX;
        for (uint32_t i = 0; i < d->direct_max_slots; i++) {
            if (!d->cap_in_v4l2[i] && d->direct_slot_lru[i] < oldest) {
                oldest = d->direct_slot_lru[i];
                chosen = (int)i;
            }
        }
    }
    if (chosen < 0) {
        return dec_queue_scratch_slot(d, false);
    }

    struct v4l2_plane pl;
    struct v4l2_buffer b;
    memset(&pl, 0, sizeof(pl));
    memset(&b, 0, sizeof(b));
    pl.m.fd = target_fd;
    pl.length = (uint32_t)d->cap_buf_size;
    b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    b.memory = V4L2_MEMORY_DMABUF;
    b.index = (uint32_t)chosen;
    b.length = 1;
    b.m.planes = &pl;
    if (xioctl(d->fd, VIDIOC_QBUF, &b) < 0) {
        mojito_va_log("dec direct QBUF CAP[%d] fd=%d failed (%s), fallback to scratch",
                     chosen, target_fd, strerror(errno));
        return dec_queue_scratch_slot(d, false);
    }

    d->direct_slot_ino[chosen] = target_ino;
    d->direct_slot_lru[chosen] = ++d->direct_lru_clk;
    d->cap_in_v4l2[chosen] = true;
    d->cap_pinned[chosen] = false;
    d->cap_slot_is_direct[chosen] = true;
    d->cap_slot_direct_fd[chosen] = target_fd;
    d->cap_slot_direct_ino[chosen] = target_ino;
    d->cap_slot_direct_sid[chosen] = target_sid;
    d->cap_queued_cnt++;
    d->queued_cap_slot = chosen;
    d->queued_cap_fd = target_fd;
    d->queued_cap_ino = target_ino;
    d->queued_cap_is_direct = true;
    return 0;
}

static int dec_prepare_capture_for_frame(Iris3Dec *d, bool is_visible,
                                         uint32_t target_sid,
                                         int target_fd, uint64_t target_ino,
                                         uint32_t target_size, uint32_t target_stride,
                                         uint32_t target_ah, uint32_t target_fourcc) {
    if (!d->direct_mode || !d->cap_started) return 0;
    if (d->reorder_stalls >= 2) {
        /* Stream required hardware reordering: keep a shallow pool of scratch buffers queued */
        while (d->cap_queued_cnt < 4) {
            if (dec_queue_scratch_slot(d, true) < 0) break;
        }
        return 0;
    }
    if (d->cap_queued_cnt > 0) return 0;

    bool can_direct = is_visible && d->direct_max_slots > 0 &&
                      target_sid != 0 && target_fd >= 0 && target_ino != 0 &&
                      target_fourcc == d->cap_fourcc &&
                      target_stride == d->cap_stride &&
                      target_ah == d->cap_aligned_h &&
                      target_size >= (uint32_t)d->cap_buf_size;
    if (can_direct) {
        return dec_queue_direct_slot(d, target_sid, target_fd, target_ino);
    }
    return dec_queue_scratch_slot(d, false);
}

static int dec_setup_capture(Iris3Dec *d) {
    dec_teardown_capture(d);

    struct v4l2_format cfmt;
    memset(&cfmt, 0, sizeof(cfmt));
    cfmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    if (xioctl(d->fd, VIDIOC_G_FMT, &cfmt) < 0) {
        mojito_va_log("dec G_FMT CAP failed: %s", strerror(errno));
        return -1;
    }

    /* Request linear pixel format matching stream bit-depth (P010 for 10-bit, NV12 for 8-bit).
     * Note: before S_FMT on first SOURCE_CHANGE, msm_vidc G_FMT still reports the pre-stream
     * default (NV12/Q08C) even for 10-bit streams, so only auto-upgrade when hw_fmt indicates
     * 10-bit and otherwise honor d->pix_fourcc (kept up to date from target surface format). */
    uint32_t hw_fmt = cfmt.fmt.pix_mp.pixelformat;
    uint32_t want_fmt = d->pix_fourcc ? d->pix_fourcc : V4L2_PIX_FMT_NV12;
    if (hw_fmt == V4L2_PIX_FMT_P010 || hw_fmt == v4l2_fourcc('Q', '1', '0', 'C') ||
        hw_fmt == v4l2_fourcc('T', 'P', '1', '0')) {
        want_fmt = V4L2_PIX_FMT_P010;
    }
    if (cfmt.fmt.pix_mp.pixelformat != want_fmt) {
        cfmt.fmt.pix_mp.pixelformat = want_fmt;
        if (xioctl(d->fd, VIDIOC_S_FMT, &cfmt) < 0) {
            /* Fall back to NV12 if P010 rejected */
            cfmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
            xioctl(d->fd, VIDIOC_S_FMT, &cfmt);
        }
        xioctl(d->fd, VIDIOC_G_FMT, &cfmt);
    }

    d->cap_fourcc = cfmt.fmt.pix_mp.pixelformat;
    d->cap_stride = cfmt.fmt.pix_mp.plane_fmt[0].bytesperline;
    d->cap_aligned_h = cfmt.fmt.pix_mp.height;
    d->cap_buf_size = cfmt.fmt.pix_mp.plane_fmt[0].sizeimage;
    if (d->cap_stride == 0) d->cap_stride = cfmt.fmt.pix_mp.width;
    if (d->cap_buf_size == 0) d->cap_buf_size = (size_t)d->cap_stride * d->cap_aligned_h * 3 / 2;

    struct v4l2_selection sel;
    memset(&sel, 0, sizeof(sel));
    sel.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    sel.target = V4L2_SEL_TGT_COMPOSE;
    if (xioctl(d->fd, VIDIOC_G_SELECTION, &sel) == 0 && sel.r.width > 0 && sel.r.height > 0) {
        d->cap_crop_w = sel.r.width;
        d->cap_crop_h = sel.r.height;
    } else {
        d->cap_crop_w = d->init_w ? d->init_w : cfmt.fmt.pix_mp.width;
        d->cap_crop_h = d->init_h ? d->init_h : cfmt.fmt.pix_mp.height;
    }

    int32_t min_bufs = 6;
    if (v4l2_get_ctrl(d->fd, V4L2_CID_MIN_BUFFERS_FOR_CAPTURE, &min_bufs) == 0 && min_bufs > 0) {
        d->cap_min_bufs = (uint32_t)min_bufs;
    } else {
        d->cap_min_bufs = 6;
    }

    uint32_t want_cnt;
    if (d->direct_mode) {
        want_cnt = IRIS3_MAX_CAP_BUFS;
    } else {
        want_cnt = d->cap_min_bufs + 12;
        if (want_cnt < 18) want_cnt = 18;
        if (want_cnt > IRIS3_MAX_CAP_BUFS) want_cnt = IRIS3_MAX_CAP_BUFS;
    }

    struct v4l2_requestbuffers req;
    memset(&req, 0, sizeof(req));
    req.count = want_cnt;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    req.memory = V4L2_MEMORY_DMABUF;
    if (xioctl(d->fd, VIDIOC_REQBUFS, &req) < 0 || req.count == 0) {
        mojito_va_log("dec REQBUFS CAP(%u) failed: %s", want_cnt, strerror(errno));
        return -1;
    }
    d->cap_count = req.count > IRIS3_MAX_CAP_BUFS ? IRIS3_MAX_CAP_BUFS : req.count;

    if (d->direct_mode) {
        if (d->cap_count > IRIS3_SCRATCH_SLOTS) {
            d->scratch_first = d->cap_count - IRIS3_SCRATCH_SLOTS;
            d->direct_max_slots = d->scratch_first;
        } else {
            d->scratch_first = 0;
            d->direct_max_slots = 0;
        }
        enum v4l2_buf_type bt = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        if (xioctl(d->fd, VIDIOC_STREAMON, &bt) < 0) {
            mojito_va_log("dec STREAMON CAP(direct) failed: %s", strerror(errno));
            dec_teardown_capture(d);
            return -1;
        }
        d->cap_started = true;
        mojito_va_log("dec CAP ready (direct): %.4s %ux%u (crop %ux%u) stride=%u size=%zu count=%u direct=%u scratch=%u min=%u",
                     (char *)&d->cap_fourcc, cfmt.fmt.pix_mp.width, d->cap_aligned_h,
                     d->cap_crop_w, d->cap_crop_h, d->cap_stride, d->cap_buf_size,
                     d->cap_count, d->direct_max_slots, d->cap_count - d->scratch_first,
                     d->cap_min_bufs);
        return 0;
    }

    for (uint32_t i = 0; i < d->cap_count; i++) {
        d->cap_fds[i] = mojito_dmabuf_alloc(d->drv, d->cap_buf_size);
        if (d->cap_fds[i] < 0) {
            dec_teardown_capture(d);
            return -1;
        }
        struct stat st;
        d->cap_inos[i] = (fstat(d->cap_fds[i], &st) == 0) ? (uint64_t)st.st_ino : 0;
    }

    enum v4l2_buf_type bt = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    if (xioctl(d->fd, VIDIOC_STREAMON, &bt) < 0) {
        mojito_va_log("dec STREAMON CAP failed: %s", strerror(errno));
        dec_teardown_capture(d);
        return -1;
    }
    d->cap_started = true;

    for (uint32_t i = 0; i < d->cap_count; i++) {
        if (dec_queue_cap_slot(d, i) < 0) {
            dec_teardown_capture(d);
            return -1;
        }
    }

    mojito_va_log("dec CAP ready: %.4s %ux%u (crop %ux%u) stride=%u size=%zu count=%u min=%u",
                 (char *)&d->cap_fourcc, cfmt.fmt.pix_mp.width, d->cap_aligned_h,
                 d->cap_crop_w, d->cap_crop_h, d->cap_stride, d->cap_buf_size,
                 d->cap_count, d->cap_min_bufs);
    return 0;
}

static struct vidc_session *dec_lease(struct vidc_pool *pool, uint32_t codec) {
    if (pool->owner != getpid()) return NULL;
    pthread_mutex_lock(&pool->lock);
    struct vidc_session *lease = NULL;
    unsigned formats = 0, used = 0;
    bool present = false;
    for (unsigned i = 0; i < pool->count; i++) {
        struct vidc_session *slot = &pool->sessions[i];
        if (slot->codec == codec) {
            present = true;
            if (!slot->busy) {
                lease = slot;
                break;
            }
        }
        if (!slot->codec) {
            if (!lease) lease = slot;
            continue;
        }
        used++;
        bool duplicate = false;
        for (unsigned j = 0; j < i; j++)
            if (pool->sessions[j].codec == slot->codec) duplicate = true;
        if (!duplicate) formats++;
    }
    /* Don't let parallel copies of one format consume the last session
     * reserved for each other format. No reassignment across codecs. */
    if (lease && !lease->codec && present && pool->count - used <= MOJITO_VIDC_FORMATS - formats)
        lease = NULL;
    if (lease) {
        lease->busy = true;
        lease->codec = codec;
    }
    pthread_mutex_unlock(&pool->lock);
    return lease;
}

static void dec_release(Iris3Dec *d) {
    if (d->lease) {
        pthread_mutex_lock(&d->drv->pool->lock);
        d->lease->busy = false;
        pthread_mutex_unlock(&d->drv->pool->lock);
        d->lease = NULL;
    } else if (d->borrowed) {
        d->drv->video_busy = false;
    }
}

Iris3Dec *iris3_dec_create(MojitoDriver *drv, uint32_t codec_fourcc, uint32_t pix_fourcc,
                           uint32_t width, uint32_t height, unsigned priority,
                           iris3_frame_cb_t frame_cb, iris3_reclaim_cb_t reclaim_cb,
                           iris3_cap_evict_cb_t evict_cb, void *cb_user) {
    Iris3Dec *d = (Iris3Dec *)calloc(1, sizeof(*d));
    if (!d) return NULL;
    d->fd = -1;
    d->drv = drv;
    d->codec_fourcc = codec_fourcc;
    d->pix_fourcc = pix_fourcc ? pix_fourcc : V4L2_PIX_FMT_NV12;
    d->init_w = width < 96 ? 96 : width;
    d->init_h = height < 96 ? 96 : height;
    d->frame_cb = frame_cb;
    d->reclaim_cb = reclaim_cb;
    d->evict_cb = evict_cb;
    d->cb_user = cb_user;
    d->direct_mode = dec_direct_enabled();
    d->queued_cap_slot = -1;
    d->queued_cap_fd = -1;
    d->pend_direct_fd = -1;
    for (int i = 0; i < IRIS3_MAX_OUT_BUFS; i++) {
        d->out_fds[i] = -1;
        d->out_ptrs[i] = NULL;
        d->out_mmap_len[i] = 0;
    }
    for (int i = 0; i < IRIS3_MAX_CAP_BUFS; i++) {
        d->cap_fds[i] = -1;
        d->cap_slot_direct_fd[i] = -1;
    }

    if (!drv->pool) {
        d->fd = open("/dev/video32", O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (d->fd < 0 && (errno == EACCES || errno == EPERM) && drv->video_fd < 0)
            drv->pool = mojito_drm_sandbox_pool();
    }
    if (drv->pool || (d->fd < 0 && (errno == EACCES || errno == EPERM) &&
                      drv->video_fd >= 0 && !drv->video_busy)) {
        if (drv->pool && !(d->lease = dec_lease(drv->pool, codec_fourcc))) {
            mojito_va_log("no idle %.4s decoder in %u sessions", (char *)&codec_fourcc, drv->pool->count);
            free(d);
            return NULL;
        }
        int fd = d->lease ? d->lease->fd : drv->video_fd;
        d->fd = fcntl(fd, F_DUPFD_CLOEXEC, 3);
        if (d->fd >= 0) {
            d->saved_flags = fcntl(d->fd, F_GETFL);
            if (d->saved_flags < 0 ||
                (d->saved_flags & (O_DIRECT | O_ASYNC | O_APPEND | O_NOATIME)) ||
                fcntl(d->fd, F_SETFL, O_NONBLOCK) < 0) {
                close(d->fd);
                d->fd = -1;
            } else {
                d->borrowed = true;
                if (!d->lease) drv->video_busy = true;
                mojito_va_log("using V4L2 decoder fd=%d pool=%u", fd, drv->pool ? drv->pool->count : 0);
            }
        }
    }
    if (d->fd < 0) {
        mojito_va_log("open /dev/video32 failed: %s", strerror(errno));
        dec_release(d);
        free(d);
        return NULL;
    }

    struct v4l2_event_subscription sub;
    memset(&sub, 0, sizeof(sub));
    sub.type = V4L2_EVENT_SOURCE_CHANGE;
    xioctl(d->fd, VIDIOC_SUBSCRIBE_EVENT, &sub);
    sub.type = V4L2_EVENT_EOS;
    xioctl(d->fd, VIDIOC_SUBSCRIBE_EVENT, &sub);

    /* Request 0-delay decode-order frame emission where supported */
    v4l2_set_ctrl(d->fd, MSM_VIDC_CID_DISPLAY_DELAY_ENABLE, 1);
    v4l2_set_ctrl(d->fd, MSM_VIDC_CID_DISPLAY_DELAY, 0);
    v4l2_set_ctrl(d->fd, MSM_VIDC_CID_LOWLATENCY_MODE, 1);

    struct v4l2_format ofmt;
    memset(&ofmt, 0, sizeof(ofmt));
    ofmt.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    ofmt.fmt.pix_mp.width = d->init_w;
    ofmt.fmt.pix_mp.height = d->init_h;
    ofmt.fmt.pix_mp.pixelformat = codec_fourcc;
    ofmt.fmt.pix_mp.num_planes = 1;
    ofmt.fmt.pix_mp.plane_fmt[0].sizeimage = 4 * 1024 * 1024;
    if (xioctl(d->fd, VIDIOC_S_FMT, &ofmt) < 0) {
        mojito_va_log("dec S_FMT OUT(%.4s %ux%u) failed: %s",
                     (char *)&codec_fourcc, d->init_w, d->init_h, strerror(errno));
        iris3_dec_destroy(d);
        return NULL;
    }

    struct v4l2_format cfmt;
    memset(&cfmt, 0, sizeof(cfmt));
    cfmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    cfmt.fmt.pix_mp.width = d->init_w;
    cfmt.fmt.pix_mp.height = d->init_h;
    cfmt.fmt.pix_mp.pixelformat = d->pix_fourcc;
    cfmt.fmt.pix_mp.num_planes = 1;
    if (xioctl(d->fd, VIDIOC_S_FMT, &cfmt) < 0) {
        cfmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
        xioctl(d->fd, VIDIOC_S_FMT, &cfmt);
    }

    /* Re-apply low-latency / 0-delay controls after S_FMT */
    v4l2_set_ctrl(d->fd, MSM_VIDC_CID_DISPLAY_DELAY_ENABLE, 1);
    v4l2_set_ctrl(d->fd, MSM_VIDC_CID_DISPLAY_DELAY, 0);
    v4l2_set_ctrl(d->fd, MSM_VIDC_CID_LOWLATENCY_MODE, 1);

    if (priority && (d->borrowed || iris3_set_priority(d->fd, priority) < 0)) {
        iris3_dec_destroy(d);
        return NULL;
    }

    d->out_buf_size = ofmt.fmt.pix_mp.plane_fmt[0].sizeimage;
    if (d->out_buf_size < 2 * 1024 * 1024) d->out_buf_size = 2 * 1024 * 1024;

    /*
     * Allocate OUTPUT bitstream DMA-BUFs once with persistent mmap so iris3_dec_submit
     * avoids per-frame mmap/munmap overhead (msm_vidc rejects V4L2_MEMORY_MMAP mmap).
     */
    struct v4l2_requestbuffers oreq;
    memset(&oreq, 0, sizeof(oreq));
    oreq.count = d->direct_mode ? 4 : 6;
    oreq.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    oreq.memory = V4L2_MEMORY_DMABUF;
    if (xioctl(d->fd, VIDIOC_REQBUFS, &oreq) < 0 || oreq.count == 0) {
        mojito_va_log("dec REQBUFS OUT failed: %s", strerror(errno));
        iris3_dec_destroy(d);
        return NULL;
    }
    d->out_use_mmap = false;
    d->out_count = oreq.count > IRIS3_MAX_OUT_BUFS ? IRIS3_MAX_OUT_BUFS : oreq.count;
    for (uint32_t i = 0; i < d->out_count; i++) {
        d->out_fds[i] = mojito_dmabuf_alloc(d->drv, d->out_buf_size);
        if (d->out_fds[i] < 0) {
            iris3_dec_destroy(d);
            return NULL;
        }
        void *p = mmap(NULL, d->out_buf_size, PROT_READ | PROT_WRITE, MAP_SHARED, d->out_fds[i], 0);
        if (p != MAP_FAILED) {
            d->out_ptrs[i] = p;
            d->out_mmap_len[i] = d->out_buf_size;
        }
    }

    enum v4l2_buf_type bt_out = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    if (xioctl(d->fd, VIDIOC_STREAMON, &bt_out) < 0) {
        mojito_va_log("dec STREAMON OUT failed: %s", strerror(errno));
        iris3_dec_destroy(d);
        return NULL;
    }

    /* A reopened logical context on an existing session may not generate
     * another SOURCE_CHANGE. Restart both queues for a borrowed decoder. */
    if (d->borrowed && (!d->lease || d->lease->started)) {
        if (dec_setup_capture(d) != 0) {
            iris3_dec_destroy(d);
            return NULL;
        }
    }
    mojito_va_log("iris3_dec_create ok: %.4s %ux%u direct=%d out_cnt=%u out_sz=%zu",
                 (char *)&codec_fourcc, d->init_w, d->init_h,
                 d->direct_mode ? 1 : 0, d->out_count, d->out_buf_size);
    return d;
}

void iris3_dec_destroy(Iris3Dec *d) {
    if (!d) return;
    if (d->direct_mode && (d->stat_direct_hits > 0 || d->stat_fallback_copies > 0)) {
        mojito_va_log("iris3_dec_destroy %.4s stats: direct_hits=%llu fallback_copies=%llu reorder_stalls=%u",
                     (char *)&d->codec_fourcc,
                     (unsigned long long)d->stat_direct_hits,
                     (unsigned long long)d->stat_fallback_copies,
                     d->reorder_stalls);
    }
    if (d->fd >= 0) {
        if (d->lease && d->cap_started) d->lease->started = true;
        enum v4l2_buf_type bt_out = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        xioctl(d->fd, VIDIOC_STREAMOFF, &bt_out);
        dec_teardown_capture(d);
        for (int i = 0; i < IRIS3_MAX_OUT_BUFS; i++) {
            if (d->out_ptrs[i]) {
                munmap(d->out_ptrs[i], d->out_mmap_len[i]);
                d->out_ptrs[i] = NULL;
                d->out_mmap_len[i] = 0;
            }
        }
        struct v4l2_requestbuffers oreq;
        memset(&oreq, 0, sizeof(oreq));
        oreq.count = 0;
        oreq.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        oreq.memory = d->out_use_mmap ? V4L2_MEMORY_MMAP : V4L2_MEMORY_DMABUF;
        xioctl(d->fd, VIDIOC_REQBUFS, &oreq);
        if (d->borrowed) {
            struct v4l2_event_subscription sub = { .type = V4L2_EVENT_ALL };
            xioctl(d->fd, VIDIOC_UNSUBSCRIBE_EVENT, &sub);
            fcntl(d->fd, F_SETFL, d->saved_flags & O_NONBLOCK);
            dec_release(d);
        }
        close(d->fd);
        d->fd = -1;
    }
    for (int i = 0; i < IRIS3_MAX_OUT_BUFS; i++) {
        if (d->out_ptrs[i]) {
            munmap(d->out_ptrs[i], d->out_mmap_len[i]);
            d->out_ptrs[i] = NULL;
        }
        if (d->out_fds[i] >= 0) {
            close(d->out_fds[i]);
            d->out_fds[i] = -1;
        }
    }
    free(d);
}

static void dec_drain_output_bufs(Iris3Dec *d) {
    for (;;) {
        struct v4l2_plane pl;
        struct v4l2_buffer b;
        memset(&pl, 0, sizeof(pl));
        memset(&b, 0, sizeof(b));
        b.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        b.memory = d->out_use_mmap ? V4L2_MEMORY_MMAP : V4L2_MEMORY_DMABUF;
        b.length = 1;
        b.m.planes = &pl;
        if (xioctl(d->fd, VIDIOC_DQBUF, &b) < 0) break;
        if (b.index < d->out_count) d->out_queued[b.index] = false;
    }
}

void iris3_dec_release_slot(Iris3Dec *d, int slot) {
    if (!d || slot < 0 || (uint32_t)slot >= d->cap_count) return;
    d->cap_pinned[slot] = false;
    if (!d->direct_mode && d->cap_started && !d->cap_in_v4l2[slot]) {
        dec_queue_cap_slot(d, (uint32_t)slot);
    }
}

void iris3_dec_forget_ino(Iris3Dec *d, uint64_t ino) {
    if (!d || ino == 0) return;
    for (uint32_t i = 0; i < IRIS3_MAX_CAP_BUFS; i++) {
        if (d->direct_slot_ino[i] == ino) {
            d->direct_slot_ino[i] = 0;
            d->direct_slot_lru[i] = 0;
        }
    }
    if (d->pend_valid && d->pend_direct_ino == ino) {
        d->pend_direct_fd = -1;
        d->pend_direct_ino = 0;
    }
}

static int dec_handle_cap_dqbuf(Iris3Dec *d, const struct v4l2_buffer *b,
                                const struct v4l2_plane *pl, bool in_drc_drain) {
    uint32_t idx = b->index;
    if (idx >= d->cap_count) return 0;

    bool was_direct = d->cap_slot_is_direct[idx];
    int slot_fd = was_direct ? d->cap_slot_direct_fd[idx] : d->cap_fds[idx];
    uint64_t slot_ino = was_direct ? d->cap_slot_direct_ino[idx] : d->cap_inos[idx];
    uint32_t slot_sid = was_direct ? d->cap_slot_direct_sid[idx] : 0;

    d->cap_in_v4l2[idx] = false;
    d->cap_slot_is_direct[idx] = false;
    d->cap_slot_direct_fd[idx] = -1;
    d->cap_slot_direct_ino[idx] = 0;
    d->cap_slot_direct_sid[idx] = 0;
    if (d->cap_queued_cnt > 0) d->cap_queued_cnt--;
    if (d->queued_cap_slot == (int)idx) {
        d->queued_cap_slot = -1;
        d->queued_cap_fd = -1;
        d->queued_cap_ino = 0;
        d->queued_cap_is_direct = false;
    }

    uint32_t sid = (uint32_t)b->timestamp.tv_sec;
    uint32_t seq = (uint32_t)b->timestamp.tv_usec;

    if (pl->bytesused == 0) {
        if (!d->direct_mode && !in_drc_drain) {
            dec_queue_cap_slot(d, idx);
        } else if (d->direct_mode && !in_drc_drain &&
                   !(b->flags & V4L2_BUF_FLAG_LAST) &&
                   d->inflight_visible > 0 && was_direct &&
                   slot_fd >= 0 && slot_ino != 0 && sid == 0) {
            dec_queue_direct_slot(d, slot_sid, slot_fd, slot_ino);
        }
        if (d->frame_cb && sid != 0 && !(b->flags & V4L2_BUF_FLAG_LAST)) {
            if (d->inflight_visible > 0 && (!was_direct || sid == slot_sid)) d->inflight_visible--;
            d->frame_cb(d->cb_user, sid, seq, -1, -1, 0, 0, 0, 0, 0, d->cap_fourcc, 0);
        }
        if (b->flags & V4L2_BUF_FLAG_LAST) d->eos_flushing = false;
        return 0;
    }

    if (d->inflight_visible > 0) d->inflight_visible--;
    if (d->inflight_visible == 0) d->reorder_stalls = 0;
    if (d->pend_valid && seq == d->pend_direct_seq) d->pend_valid = false;

    if (was_direct) {
        if (sid == slot_sid && slot_fd >= 0) {
            d->stat_direct_hits++;
            if (d->frame_cb) {
                d->frame_cb(d->cb_user, sid, seq, IRIS3_CAP_SLOT_DIRECT_HIT, slot_fd,
                            (uint32_t)d->cap_buf_size, d->cap_stride, d->cap_aligned_h,
                            d->cap_crop_w, d->cap_crop_h, d->cap_fourcc, pl->bytesused);
            }
        } else {
            d->stat_fallback_copies++;
            if (d->frame_cb) {
                d->frame_cb(d->cb_user, sid, seq, IRIS3_CAP_SLOT_DIRECT_MISS, slot_fd,
                            (uint32_t)d->cap_buf_size, d->cap_stride, d->cap_aligned_h,
                            d->cap_crop_w, d->cap_crop_h, d->cap_fourcc, pl->bytesused);
            }
        }
    } else {
        d->cap_pinned[idx] = true;
        if (d->direct_mode) d->stat_fallback_copies++;
        if (d->frame_cb) {
            d->frame_cb(d->cb_user, sid, seq, (int)idx, d->cap_fds[idx],
                        (uint32_t)d->cap_buf_size, d->cap_stride, d->cap_aligned_h,
                        d->cap_crop_w, d->cap_crop_h, d->cap_fourcc, pl->bytesused);
        } else {
            d->cap_pinned[idx] = false;
            if (!d->direct_mode && !in_drc_drain) dec_queue_cap_slot(d, idx);
        }
    }
    if (b->flags & V4L2_BUF_FLAG_LAST) d->eos_flushing = false;
    return 1;
}

int iris3_dec_poll_drain(Iris3Dec *d, int timeout_ms) {
    if (!d || d->fd < 0) return -1;
    int got = 0;

    dec_drain_output_bufs(d);

    struct pollfd pfd;
    pfd.fd = d->fd;
    pfd.events = POLLIN | POLLPRI | POLLOUT;
    pfd.revents = 0;

    int pr = poll(&pfd, 1, timeout_ms);
    if (pr < 0) return (errno == EINTR) ? 0 : -1;
    if (pr == 0) return 0;

    if (pfd.revents & POLLOUT) {
        dec_drain_output_bufs(d);
    }

    if (pfd.revents & POLLPRI) {
        for (;;) {
            struct v4l2_event ev;
            memset(&ev, 0, sizeof(ev));
            if (xioctl(d->fd, VIDIOC_DQEVENT, &ev) < 0) break;
            if (ev.type == V4L2_EVENT_SOURCE_CHANGE) {
                mojito_va_log("dec SOURCE_CHANGE changes=0x%x", ev.u.src_change.changes);
                /*
                 * V4L2 stateful decoder spec: on mid-stream SOURCE_CHANGE while already
                 * streaming, poll and drain ALL pre-DRC capture frames until V4L2_BUF_FLAG_LAST
                 * or EPIPE before STREAMOFF + reallocating capture buffers.
                 */
                if (d->cap_started) {
                    bool saw_last = false;
                    for (int tries = 0; tries < 60 && !saw_last; tries++) {
                        if (d->direct_mode && d->cap_queued_cnt == 0) {
                            dec_queue_scratch_slot(d, false);
                        }
                        bool drained_any = false;
                        for (;;) {
                            struct v4l2_plane pl;
                            struct v4l2_buffer b;
                            memset(&pl, 0, sizeof(pl));
                            memset(&b, 0, sizeof(b));
                            b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
                            b.memory = V4L2_MEMORY_DMABUF;
                            b.length = 1;
                            b.m.planes = &pl;
                            if (xioctl(d->fd, VIDIOC_DQBUF, &b) < 0) {
                                if (errno == EPIPE) saw_last = true;
                                break;
                            }
                            drained_any = true;
                            got += dec_handle_cap_dqbuf(d, &b, &pl, true);
                            if (b.flags & V4L2_BUF_FLAG_LAST) {
                                saw_last = true;
                                break;
                            }
                            if (d->direct_mode && d->cap_queued_cnt == 0) {
                                dec_queue_scratch_slot(d, false);
                            }
                        }
                        if (saw_last) break;
                        struct pollfd dpfd = { .fd = d->fd, .events = POLLIN };
                        int dpr = poll(&dpfd, 1, drained_any ? 5 : 10);
                        if (dpr <= 0 && !drained_any && tries >= 5) break;
                    }
                }
                if (dec_setup_capture(d) == 0) {
                    got++;
                    if (d->direct_mode && d->pend_valid) {
                        dec_prepare_capture_for_frame(d, d->pend_is_visible,
                                                      d->pend_direct_sid,
                                                      d->pend_direct_fd,
                                                      d->pend_direct_ino,
                                                      d->pend_direct_size,
                                                      d->pend_direct_stride,
                                                      d->pend_direct_ah,
                                                      d->pend_direct_fourcc);
                        if (d->pend_is_visible && d->pend_direct_sid != 0) {
                            d->inflight_visible = 1;
                        }
                        d->pend_valid = false;
                    }
                }
            } else if (ev.type == V4L2_EVENT_EOS) {
                d->eos_flushing = false;
            }
        }
    }

    if ((pfd.revents & POLLIN) && d->cap_started) {
        for (;;) {
            struct v4l2_plane pl;
            struct v4l2_buffer b;
            memset(&pl, 0, sizeof(pl));
            memset(&b, 0, sizeof(b));
            b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
            b.memory = V4L2_MEMORY_DMABUF;
            b.length = 1;
            b.m.planes = &pl;
            if (xioctl(d->fd, VIDIOC_DQBUF, &b) < 0) break;
            got += dec_handle_cap_dqbuf(d, &b, &pl, false);
        }
    }

    /* Legacy mode: keep VPU capture pool topped up */
    if (!d->direct_mode && d->cap_started && d->reclaim_cb) {
        uint32_t floor_slots = d->cap_min_bufs + 2;
        if (floor_slots > d->cap_count - 1) floor_slots = d->cap_count > 1 ? d->cap_count - 1 : 1;
        while (d->cap_queued_cnt < floor_slots) {
            if (!d->reclaim_cb(d->cb_user, d)) break;
        }
    }

    return got;
}

int iris3_dec_submit_direct(Iris3Dec *d, const uint8_t *bs, size_t bs_len,
                            uint32_t surface_id, bool is_hidden,
                            int target_fd, uint64_t target_ino,
                            uint32_t target_size, uint32_t target_stride,
                            uint32_t target_ah, uint32_t target_v4l2_fourcc,
                            uint32_t *out_seq) {
    if (!d || d->fd < 0 || !bs || bs_len == 0) return -1;
    if (bs_len > d->out_buf_size) {
        mojito_va_log("dec bitstream %zu exceeds out_buf_size %zu", bs_len, d->out_buf_size);
        return -1;
    }

    if (d->direct_mode) {
        if (d->cap_started) {
            /* Keep pipeline depth=1 so Iris3 writes directly into target_fd with 100% hit rate */
            if (d->inflight_visible > 0 && d->reorder_stalls < 2) {
                for (int tries = 0; tries < 30 && d->inflight_visible > 0; tries++) {
                    iris3_dec_poll_drain(d, tries == 0 ? 0 : 5);
                }
                if (d->inflight_visible > 0) {
                    d->reorder_stalls++;
                    mojito_va_log("dec direct reorder stall #%u (inflight=%u) -> queueing scratch",
                                 d->reorder_stalls, d->inflight_visible);
                    dec_queue_scratch_slot(d, true);
                }
            } else if (!is_hidden && d->cap_queued_cnt > 0 && d->inflight_visible == 0) {
                /* Previous submit left a scratch slot queued; briefly drain if empty buf arrived */
                iris3_dec_poll_drain(d, 2);
            }
            /* Hidden DPB-only frames (show_frame=0) write only to internal UBWC DPB on Iris3;
             * do not arm a scratch CAPTURE slot once streaming so the next visible frame stays 100% direct. */
            if (!is_hidden && surface_id != 0) {
                dec_prepare_capture_for_frame(d, true,
                                              surface_id, target_fd, target_ino,
                                              target_size, target_stride, target_ah,
                                              target_v4l2_fourcc);
            }
        }
    } else if (d->cap_started && d->reclaim_cb) {
        /* Legacy mode: reclaim capture slots if pool is getting low before feeding VPU */
        uint32_t floor_slots = d->cap_min_bufs + 2;
        if (floor_slots > d->cap_count - 1) floor_slots = d->cap_count > 1 ? d->cap_count - 1 : 1;
        while (d->cap_queued_cnt < floor_slots) {
            if (!d->reclaim_cb(d->cb_user, d)) break;
        }
    }

    /* Find a free output slot, polling if all are currently queued */
    int slot = -1;
    for (int tries = 0; tries < 40; tries++) {
        dec_drain_output_bufs(d);
        for (uint32_t i = 0; i < d->out_count; i++) {
            if (!d->out_queued[i]) {
                slot = (int)i;
                break;
            }
        }
        if (slot >= 0) break;
        iris3_dec_poll_drain(d, 10);
    }
    if (slot < 0) {
        mojito_va_log("dec no free OUTPUT buffer slot");
        return -1;
    }

    if (d->out_use_mmap) {
        if (!d->out_ptrs[slot]) return -1;
        memcpy(d->out_ptrs[slot], bs, bs_len);
    } else if (d->out_ptrs[slot]) {
        mojito_dmabuf_sync(d->out_fds[slot], DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);
        memcpy(d->out_ptrs[slot], bs, bs_len);
        mojito_dmabuf_sync(d->out_fds[slot], DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
    } else {
        void *ptr = mmap(NULL, d->out_buf_size, PROT_READ | PROT_WRITE, MAP_SHARED, d->out_fds[slot], 0);
        if (ptr == MAP_FAILED) {
            mojito_va_log("dec mmap out_fd failed: %s", strerror(errno));
            return -1;
        }
        mojito_dmabuf_sync(d->out_fds[slot], DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);
        memcpy(ptr, bs, bs_len);
        mojito_dmabuf_sync(d->out_fds[slot], DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
        munmap(ptr, d->out_buf_size);
    }

    uint32_t seq = ++d->submit_seq;
    if (out_seq) *out_seq = seq;

    if (d->direct_mode) {
        d->pend_valid = true;
        d->pend_is_visible = (!is_hidden && surface_id != 0);
        d->pend_direct_sid = surface_id;
        d->pend_direct_seq = seq;
        d->pend_direct_fd = target_fd;
        d->pend_direct_ino = target_ino;
        d->pend_direct_size = target_size;
        d->pend_direct_stride = target_stride;
        d->pend_direct_ah = target_ah;
        d->pend_direct_fourcc = target_v4l2_fourcc;
    }

    struct v4l2_plane pl;
    struct v4l2_buffer b;
    memset(&pl, 0, sizeof(pl));
    memset(&b, 0, sizeof(b));
    if (!d->out_use_mmap) {
        pl.m.fd = d->out_fds[slot];
        pl.length = (uint32_t)d->out_buf_size;
    } else {
        pl.length = (uint32_t)d->out_mmap_len[slot];
    }
    pl.bytesused = (uint32_t)bs_len;
    b.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    b.memory = d->out_use_mmap ? V4L2_MEMORY_MMAP : V4L2_MEMORY_DMABUF;
    b.index = (uint32_t)slot;
    b.length = 1;
    b.m.planes = &pl;
    b.timestamp.tv_sec = (time_t)surface_id;
    b.timestamp.tv_usec = (suseconds_t)seq;

    if (xioctl(d->fd, VIDIOC_QBUF, &b) < 0) {
        mojito_va_log("dec QBUF OUT[%d] len=%zu failed: %s", slot, bs_len, strerror(errno));
        return -1;
    }
    d->out_queued[slot] = true;
    if (d->direct_mode && !is_hidden && surface_id != 0) {
        d->inflight_visible++;
    }

    /* On first frames before DRC finishes, poll briefly so DRC completes promptly */
    if (!d->cap_started) {
        for (int t = 0; t < 20 && !d->cap_started; t++) {
            iris3_dec_poll_drain(d, 10);
        }
    }
    /* Non-blocking drain of any already-decoded frames */
    iris3_dec_poll_drain(d, 0);
    return 0;
}

int iris3_dec_submit(Iris3Dec *d, const uint8_t *bs, size_t bs_len,
                     uint32_t surface_id, uint32_t *out_seq) {
    return iris3_dec_submit_direct(d, bs, bs_len, surface_id, surface_id == 0,
                                   -1, 0, 0, 0, 0, 0, out_seq);
}

int iris3_dec_flush(Iris3Dec *d) {
    if (!d || d->fd < 0 || !d->cap_started) return 0;
    if (d->direct_mode && d->cap_queued_cnt == 0) {
        dec_queue_scratch_slot(d, false);
    }
    struct v4l2_decoder_cmd cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.cmd = V4L2_DEC_CMD_STOP;
    if (xioctl(d->fd, VIDIOC_DECODER_CMD, &cmd) == 0) {
        d->eos_flushing = true;
        for (int i = 0; i < 60 && d->eos_flushing; i++) {
            if (d->direct_mode && d->cap_queued_cnt == 0) {
                dec_queue_scratch_slot(d, false);
            }
            iris3_dec_poll_drain(d, 15);
        }
        /* Only issue V4L2_DEC_CMD_START once drain/EOS finished; calling START while
         * still in msm_vidc DRAIN sub-state fails with EBUSY/EINVAL. */
        if (!d->eos_flushing) {
            memset(&cmd, 0, sizeof(cmd));
            cmd.cmd = V4L2_DEC_CMD_START;
            xioctl(d->fd, VIDIOC_DECODER_CMD, &cmd);
        } else {
            mojito_va_log("iris3_dec_flush drain still pending after 900ms, skipping CMD_START");
        }
    }
    return 0;
}

/* ==================== ENCODER (/dev/video33) ==================== */

/* The SM8750 msm_vidc driver forms Q16 as (den / num << 16) |
 * (den % num). A time base of 65536 preserves fractional frame rates.
 * OUTPUT configures operating rate. CAPTURE configures the actual stream. */
static int enc_set_fps(Iris3Enc *e, uint32_t num, uint32_t den) {
    if (!num || !den) return -1;
    uint64_t fps = (((uint64_t)num << 16) + den / 2) / den;
    if (!fps || fps > INT32_MAX) return -1;
    struct v4l2_streamparm parm = { .type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE };
    parm.parm.output.timeperframe = (struct v4l2_fract){ 65536, fps };
    if (xioctl(e->fd, VIDIOC_S_PARM, &parm) < 0) return -1;
    parm = (struct v4l2_streamparm){ .type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE };
    parm.parm.capture.timeperframe = (struct v4l2_fract){ 65536, fps };
    if (xioctl(e->fd, VIDIOC_S_PARM, &parm) < 0) return -1;
    e->fps_num = num;
    e->fps_den = den;
    e->pts_remainder = 0;
    return 0;
}

static int enc_set_rate(Iris3Enc *e, const struct Iris3Rate *rate) {
    bool initial = !e->started;
    if (rate->mode == VA_RC_CQP) {
        bool hevc = e->codec_fourcc == V4L2_PIX_FMT_HEVC;
        uint32_t i_qp = hevc ? V4L2_CID_MPEG_VIDEO_HEVC_I_FRAME_QP : V4L2_CID_MPEG_VIDEO_H264_I_FRAME_QP;
        uint32_t p_qp = hevc ? V4L2_CID_MPEG_VIDEO_HEVC_P_FRAME_QP : V4L2_CID_MPEG_VIDEO_H264_P_FRAME_QP;
        if ((initial && v4l2_set_ctrl(e->fd, V4L2_CID_MPEG_VIDEO_FRAME_RC_ENABLE, 0) < 0) ||
            ((initial || rate->qp_i != e->rate.qp_i) && v4l2_set_ctrl(e->fd, i_qp, rate->qp_i) < 0) ||
            ((initial || rate->qp_p != e->rate.qp_p) && v4l2_set_ctrl(e->fd, p_qp, rate->qp_p) < 0))
            return -1;
    } else {
        int mode = rate->mode == VA_RC_CBR ? V4L2_MPEG_VIDEO_BITRATE_MODE_CBR
                                           : V4L2_MPEG_VIDEO_BITRATE_MODE_VBR;
        if (!rate->target || rate->peak > INT32_MAX || rate->target > rate->peak) return -1;
        if (initial && v4l2_set_ctrl(e->fd, V4L2_CID_MPEG_VIDEO_BITRATE_MODE, mode) < 0)
            return -1;
        if ((initial || rate->target != e->rate.target) &&
            v4l2_set_ctrl(e->fd, V4L2_CID_MPEG_VIDEO_BITRATE, rate->target) < 0)
            return -1;
        /* Peak handling is optional on msm_vidc (some versions only
         * implement it for CBR). Never substitute peak for average. */
        if ((initial || rate->peak != e->rate.peak) &&
            v4l2_set_ctrl(e->fd, V4L2_CID_MPEG_VIDEO_BITRATE_PEAK, rate->peak) < 0)
            mojito_va_trace("enc peak control unavailable: %s", strerror(errno));
    }
    e->rate = *rate;
    return 0;
}

Iris3Enc *iris3_enc_create(MojitoDriver *drv, uint32_t codec_fourcc,
                           uint32_t width, uint32_t height, unsigned priority,
                           const struct Iris3Rate *rate, uint32_t fps_num, uint32_t fps_den,
                           uint32_t gop_size, int profile) {
    Iris3Enc *e = (Iris3Enc *)calloc(1, sizeof(*e));
    if (!e) return NULL;
    e->fd = -1;
    e->drv = drv;
    e->codec_fourcc = codec_fourcc;
    e->width = width < 128 ? 128 : width;
    e->height = height < 128 ? 128 : height;
    e->fps_num = fps_num ? fps_num : 30;
    e->fps_den = fps_den ? fps_den : 1;
    e->gop_size = gop_size ? gop_size : 60;
    e->h264_profile = profile;
    for (int i = 0; i < IRIS3_MAX_OUT_BUFS; i++) {
        e->out_fds[i] = -1;
        e->cap_fds[i] = -1;
    }

    e->fd = open("/dev/video33", O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (e->fd < 0) {
        mojito_va_log("open /dev/video33 failed: %s", strerror(errno));
        free(e);
        return NULL;
    }

    struct v4l2_format cfmt, ofmt;
    memset(&ofmt, 0, sizeof(ofmt));
    ofmt.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    ofmt.fmt.pix_mp.width = e->width;
    ofmt.fmt.pix_mp.height = e->height;
    ofmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
    ofmt.fmt.pix_mp.num_planes = 1;
    if (xioctl(e->fd, VIDIOC_S_FMT, &ofmt) < 0) {
        mojito_va_log("enc S_FMT OUT(NV12 %ux%u) failed: %s", e->width, e->height, strerror(errno));
        iris3_enc_destroy(e);
        return NULL;
    }

    memset(&cfmt, 0, sizeof(cfmt));
    cfmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    cfmt.fmt.pix_mp.width = e->width;
    cfmt.fmt.pix_mp.height = e->height;
    cfmt.fmt.pix_mp.pixelformat = codec_fourcc;
    cfmt.fmt.pix_mp.num_planes = 1;
    if (xioctl(e->fd, VIDIOC_S_FMT, &cfmt) < 0) {
        mojito_va_log("enc S_FMT CAP(%.4s %ux%u) failed: %s",
                     (char *)&codec_fourcc, e->width, e->height, strerror(errno));
        iris3_enc_destroy(e);
        return NULL;
    }

    if (priority && iris3_set_priority(e->fd, priority) < 0) {
        iris3_enc_destroy(e);
        return NULL;
    }

    /* Configure rate control, headers, GOP, profile, framerate BEFORE G_FMT/REQBUFS */
    v4l2_set_ctrl(e->fd, V4L2_CID_MPEG_VIDEO_HEADER_MODE,
                  V4L2_MPEG_VIDEO_HEADER_MODE_JOINED_WITH_1ST_FRAME);
    v4l2_set_ctrl(e->fd, V4L2_CID_MPEG_VIDEO_PREPEND_SPSPPS_TO_IDR, 1);
    if (enc_set_rate(e, rate) < 0) {
        mojito_va_log("enc rate configuration failed: %s", strerror(errno));
        iris3_enc_destroy(e);
        return NULL;
    }
    v4l2_set_ctrl(e->fd, V4L2_CID_MPEG_VIDEO_GOP_SIZE, (int32_t)e->gop_size);
    v4l2_set_ctrl(e->fd, V4L2_CID_MPEG_VIDEO_B_FRAMES, 0);

    if (codec_fourcc == V4L2_PIX_FMT_H264) {
        int v4l_prof = V4L2_MPEG_VIDEO_H264_PROFILE_MAIN;
        if (profile == 0) v4l_prof = V4L2_MPEG_VIDEO_H264_PROFILE_CONSTRAINED_BASELINE;
        else if (profile == 2) v4l_prof = V4L2_MPEG_VIDEO_H264_PROFILE_HIGH;
        v4l2_set_ctrl(e->fd, V4L2_CID_MPEG_VIDEO_H264_PROFILE, v4l_prof);
        v4l2_set_ctrl(e->fd, V4L2_CID_MPEG_VIDEO_H264_ENTROPY_MODE,
                      (profile == 0) ? V4L2_MPEG_VIDEO_H264_ENTROPY_MODE_CAVLC
                                     : V4L2_MPEG_VIDEO_H264_ENTROPY_MODE_CABAC);
    } else if (codec_fourcc == V4L2_PIX_FMT_HEVC) {
        v4l2_set_ctrl(e->fd, V4L2_CID_MPEG_VIDEO_HEVC_PROFILE,
                      V4L2_MPEG_VIDEO_HEVC_PROFILE_MAIN);
    }

    /* VA gives us frame cadence, not input PTS. The automatic mode
     * estimates integer fps even for e.g. 60000/1001 at later IDRs. */
    if (v4l2_set_ctrl(e->fd, MSM_VIDC_CID_TIME_DELTA_BASED_RC, 0) < 0 ||
        enc_set_fps(e, e->fps_num, e->fps_den) < 0 ||
        v4l2_set_ctrl(e->fd, MSM_VIDC_CID_VUI_TIMING_INFO, 1) < 0) {
        mojito_va_log("enc frame rate %u/%u failed: %s", e->fps_num, e->fps_den, strerror(errno));
        iris3_enc_destroy(e);
        return NULL;
    }

    /* Query final negotiated formats after S_FMT + S_CTRL so buffer sizes match msm_vidc */
    memset(&ofmt, 0, sizeof(ofmt));
    ofmt.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    xioctl(e->fd, VIDIOC_G_FMT, &ofmt);
    memset(&cfmt, 0, sizeof(cfmt));
    cfmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    xioctl(e->fd, VIDIOC_G_FMT, &cfmt);

    e->stride = ofmt.fmt.pix_mp.plane_fmt[0].bytesperline;
    e->out_buf_size = ofmt.fmt.pix_mp.plane_fmt[0].sizeimage;
    e->cap_buf_size = cfmt.fmt.pix_mp.plane_fmt[0].sizeimage;
    if (e->stride == 0) e->stride = (e->width + 127u) & ~127u;
    /* msm_vidc linear NV12 uses aligned_h = align_up(height, 32) for UV plane offset */
    e->aligned_h = (e->height + 31u) & ~31u;
    if (e->out_buf_size < (size_t)e->stride * e->aligned_h * 3 / 2) {
        /* If driver reports tightly packed height without 32-row pad, match it */
        if (e->out_buf_size >= (size_t)e->stride * e->height * 3 / 2) {
            e->aligned_h = (uint32_t)((e->out_buf_size * 2) / (3 * (size_t)e->stride));
        } else {
            e->out_buf_size = (size_t)e->stride * e->aligned_h * 3 / 2;
        }
    }
    if (e->cap_buf_size < 512 * 1024) e->cap_buf_size = 512 * 1024;

    struct v4l2_requestbuffers oreq, creq;
    memset(&oreq, 0, sizeof(oreq));
    oreq.count = 4;
    oreq.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    oreq.memory = V4L2_MEMORY_DMABUF;
    if (xioctl(e->fd, VIDIOC_REQBUFS, &oreq) < 0 || oreq.count == 0) {
        mojito_va_log("enc REQBUFS OUT failed: %s", strerror(errno));
        iris3_enc_destroy(e);
        return NULL;
    }
    e->out_count = oreq.count > IRIS3_MAX_OUT_BUFS ? IRIS3_MAX_OUT_BUFS : oreq.count;

    memset(&creq, 0, sizeof(creq));
    creq.count = 4;
    creq.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    creq.memory = V4L2_MEMORY_DMABUF;
    if (xioctl(e->fd, VIDIOC_REQBUFS, &creq) < 0 || creq.count == 0) {
        mojito_va_log("enc REQBUFS CAP failed: %s", strerror(errno));
        iris3_enc_destroy(e);
        return NULL;
    }
    e->cap_count = creq.count > IRIS3_MAX_OUT_BUFS ? IRIS3_MAX_OUT_BUFS : creq.count;

    /* msm_vidc adjusts queue sizes for RC-off during REQBUFS. G_FMT
     * alone can still report the smaller VBR minimum on this firmware. */
    struct v4l2_plane cp = {0};
    struct v4l2_buffer query = {
        .type = creq.type, .memory = creq.memory, .length = 1, .m.planes = &cp,
    };
    if (xioctl(e->fd, VIDIOC_QUERYBUF, &query) == 0 && cp.length > e->cap_buf_size) {
        mojito_va_log("enc queue raised capture size %zu -> %u", e->cap_buf_size, cp.length);
        e->cap_buf_size = cp.length;
    }
    /* Allocate raw staging memory only if we actually need to repack an
     * incompatible stride. Aligned NV12 inputs can go straight to the VPU. */
    for (uint32_t i = 0; i < e->cap_count; i++) {
        e->cap_fds[i] = mojito_dmabuf_alloc(e->drv, e->cap_buf_size);
        if (e->cap_fds[i] < 0) { iris3_enc_destroy(e); return NULL; }
        void *map = mmap(NULL, e->cap_buf_size, PROT_READ, MAP_SHARED, e->cap_fds[i], 0);
        if (map == MAP_FAILED) { iris3_enc_destroy(e); return NULL; }
        e->cap_ptrs[i] = map;
    }

    enum v4l2_buf_type bt_cap = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    enum v4l2_buf_type bt_out = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    if (xioctl(e->fd, VIDIOC_STREAMON, &bt_cap) < 0 ||
        xioctl(e->fd, VIDIOC_STREAMON, &bt_out) < 0) {
        mojito_va_log("enc STREAMON failed: %s", strerror(errno));
        iris3_enc_destroy(e);
        return NULL;
    }
    e->started = true;

    for (uint32_t i = 0; i < e->cap_count; i++) {
        struct v4l2_plane pl;
        struct v4l2_buffer b;
        memset(&pl, 0, sizeof(pl));
        memset(&b, 0, sizeof(b));
        pl.m.fd = e->cap_fds[i];
        pl.length = (uint32_t)e->cap_buf_size;
        b.type = bt_cap;
        b.memory = V4L2_MEMORY_DMABUF;
        b.index = i;
        b.length = 1;
        b.m.planes = &pl;
        if (xioctl(e->fd, VIDIOC_QBUF, &b) == 0) {
            e->cap_queued[i] = true;
        } else {
            mojito_va_log("enc QBUF CAP[%u] sz=%zu failed: %s", i, e->cap_buf_size, strerror(errno));
            iris3_enc_destroy(e);
            return NULL;
        }
    }

    mojito_va_log("iris3_enc_create ok: %.4s %ux%u stride=%u aligned_h=%u out_sz=%zu cap_sz=%zu br=%u peak=%u mode=%u qp=%d/%d",
                 (char *)&codec_fourcc, e->width, e->height, e->stride, e->aligned_h,
                 e->out_buf_size, e->cap_buf_size, rate->target, rate->peak, rate->mode,
                 rate->qp_i, rate->qp_p);
    return e;
}

void iris3_enc_destroy(Iris3Enc *e) {
    if (!e) return;
    if (e->fd >= 0) {
        if (e->started) {
            mojito_va_log("iris3_enc_destroy %.4s frames=%u repacked=%u",
                          (char *)&e->codec_fourcc, e->frame_idx, e->copied_inputs);
            enum v4l2_buf_type bt_out = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
            enum v4l2_buf_type bt_cap = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
            xioctl(e->fd, VIDIOC_STREAMOFF, &bt_out);
            xioctl(e->fd, VIDIOC_STREAMOFF, &bt_cap);
        }
        close(e->fd);
        e->fd = -1;
    }
    for (int i = 0; i < IRIS3_MAX_OUT_BUFS; i++) {
        if (e->out_fds[i] >= 0) close(e->out_fds[i]);
        if (e->cap_ptrs[i]) munmap(e->cap_ptrs[i], e->cap_buf_size);
        if (e->cap_fds[i] >= 0) close(e->cap_fds[i]);
    }
    free(e);
}

int iris3_enc_update_params(Iris3Enc *e, const struct Iris3Rate *rate,
                            uint32_t fps_num, uint32_t fps_den) {
    if (!e || e->fd < 0 || enc_set_rate(e, rate) < 0) return -1;
    if (fps_num != e->fps_num || fps_den != e->fps_den)
        return enc_set_fps(e, fps_num, fps_den);
    return 0;
}

static int enc_drain_inputs(Iris3Enc *e) {
    for (;;) {
        struct v4l2_plane pl = {0};
        struct v4l2_buffer b = {
            .type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE,
            .memory = V4L2_MEMORY_DMABUF,
            .length = 1, .m.planes = &pl,
        };
        if (xioctl(e->fd, VIDIOC_DQBUF, &b) < 0)
            return errno == EAGAIN ? 0 : -1;
        if (b.index >= e->out_count || !e->input[b.index] ||
            (b.flags & V4L2_BUF_FLAG_ERROR)) return -1;
        e->input[b.index]->input_done = true;
        e->input[b.index] = NULL;
    }
}

int iris3_enc_submit(Iris3Enc *e, struct Iris3Packet *ticket,
                     int src_dmabuf_fd, size_t src_size, uint32_t src_stride,
                     uint32_t src_uv_offset, bool force_idr) {
    if (!e || e->fd < 0 || src_dmabuf_fd < 0 || !ticket) return -1;
    *ticket = (struct Iris3Packet){ .pts_us = e->pts_us, .display = e->display };

    /* Both paths consume exactly the visible NV12 rectangle. Reject
     * truncated imports instead of leaving part of a reused slot stale. */
    size_t chroma_rows = ((size_t)e->height + 1) / 2;
    size_t width = ((size_t)e->width + 1) & ~(size_t)1;
    size_t dst_uv = (size_t)e->stride * e->aligned_h;
    if (width > src_stride || width > e->stride ||
        (size_t)src_stride * (e->height - 1) + e->width > src_uv_offset ||
        src_uv_offset + (chroma_rows - 1) * src_stride + width > src_size ||
        dst_uv + (chroma_rows - 1) * e->stride + width > e->out_buf_size)
        return -1;

    int slot = -1;
    for (uint32_t i = 0; i < e->out_count; i++) {
        if (!e->input[i]) { slot = (int)i; break; }
    }
    if (slot < 0) return -1;

    int q_fd = e->out_fds[slot];
    bool zero_copy = (src_stride == e->stride &&
                      src_uv_offset == dst_uv &&
                      src_size >= e->out_buf_size);
    if (zero_copy) {
        q_fd = src_dmabuf_fd;
    } else {
        if (e->out_fds[slot] < 0) {
            e->out_fds[slot] = mojito_dmabuf_alloc(e->drv, e->out_buf_size);
            if (e->out_fds[slot] < 0) return -1;
        }
        q_fd = e->out_fds[slot];
        e->copied_inputs++;
        /* Copy NV12 planes with stride conversion into Iris3-aligned DMA-BUF */
        uint8_t *src_map = (uint8_t *)mmap(NULL, src_size, PROT_READ, MAP_SHARED, src_dmabuf_fd, 0);
        uint8_t *dst_map = (uint8_t *)mmap(NULL, e->out_buf_size, PROT_READ | PROT_WRITE, MAP_SHARED, e->out_fds[slot], 0);
        if (src_map == MAP_FAILED || dst_map == MAP_FAILED) {
            if (src_map != MAP_FAILED) munmap(src_map, src_size);
            if (dst_map != MAP_FAILED) munmap(dst_map, e->out_buf_size);
            return -1;
        }
        mojito_dmabuf_sync(src_dmabuf_fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
        mojito_dmabuf_sync(e->out_fds[slot], DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);
        for (uint32_t y = 0; y < e->height; y++) {
            size_t soff = (size_t)y * src_stride;
            size_t doff = (size_t)y * e->stride;
            memcpy(dst_map + doff, src_map + soff, e->width);
        }
        for (size_t y = 0; y < chroma_rows; y++) {
            size_t soff = src_uv_offset + y * src_stride;
            size_t doff = dst_uv + y * e->stride;
            memcpy(dst_map + doff, src_map + soff, width);
        }
        mojito_dmabuf_sync(e->out_fds[slot], DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
        mojito_dmabuf_sync(src_dmabuf_fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
        munmap(src_map, src_size);
        munmap(dst_map, e->out_buf_size);
    }

    if (force_idr || e->frame_idx == 0) {
        v4l2_set_ctrl(e->fd, V4L2_CID_MPEG_VIDEO_FORCE_KEY_FRAME, 1);
    }

    struct v4l2_plane opl;
    struct v4l2_buffer ob;
    memset(&opl, 0, sizeof(opl));
    memset(&ob, 0, sizeof(ob));
    opl.m.fd = q_fd;
    opl.length = (uint32_t)e->out_buf_size;
    opl.bytesused = (uint32_t)e->out_buf_size;
    ob.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    ob.memory = V4L2_MEMORY_DMABUF;
    ob.index = (uint32_t)slot;
    ob.length = 1;
    ob.m.planes = &opl;
    /* The firmware estimates cadence from input timestamps. Generate
     * media time, not one microsecond per frame or wall clock speed. */
    ob.timestamp.tv_sec = (time_t)(e->pts_us / 1000000);
    ob.timestamp.tv_usec = (suseconds_t)(e->pts_us % 1000000);
    e->pts_remainder += (uint64_t)e->fps_den * 1000000;
    e->pts_us += e->pts_remainder / e->fps_num;
    e->pts_remainder %= e->fps_num;
    ++e->frame_idx;

    if (xioctl(e->fd, VIDIOC_QBUF, &ob) < 0) {
        mojito_va_log("enc QBUF OUT failed (zc=%d): %s", zero_copy, strerror(errno));
        return -1;
    }
    e->input[slot] = ticket;
    return 0;
}

static int enc_capture(Iris3Enc *e, struct Iris3Packet *ticket, uint8_t *dst, size_t cap) {
    struct v4l2_plane plane = {0};
    struct v4l2_buffer cb = {
        .type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE,
        .memory = V4L2_MEMORY_DMABUF,
        .length = 1, .m.planes = &plane,
    };
    if (xioctl(e->fd, VIDIOC_DQBUF, &cb) < 0)
        return errno == EAGAIN ? 0 : -1;
    unsigned i = cb.index;
    /* Limit empty/parameter-only completions even on the nonblocking path. */
    if (i >= e->cap_count || !e->cap_queued[i] || (cb.flags & V4L2_BUF_FLAG_ERROR) ||
        ++ticket->completions > e->cap_count + 2) return -1;
    e->cap_queued[i] = false;
    if (plane.bytesused) {
        if (plane.bytesused > e->cap_buf_size || plane.data_offset >= plane.bytesused)
            return -1;
        size_t size = plane.bytesused - plane.data_offset;
        if (ticket->used > cap || size > cap - ticket->used) {
            mojito_va_log("encoded packet exceeds VA coded buffer");
            return -1;
        }
        mojito_dmabuf_sync(e->cap_fds[i], DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
        const uint8_t *src = e->cap_ptrs[i] + plane.data_offset;
        bool hevc = e->codec_fourcc == V4L2_PIX_FMT_HEVC;
        bool has_slice = enc_has_slice(hevc, src, size);
        if (e->separate_ids)
            size = enc_copy_packet(dst + ticket->used, cap - ticket->used,
                                   hevc, src, size, &ticket->display);
        else
            memcpy(dst + ticket->used, src, size);
        mojito_dmabuf_sync(e->cap_fds[i], DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
        if (!size) return -1;
        ticket->used += size;
        ticket->key |= (cb.flags & V4L2_BUF_FLAG_KEYFRAME) != 0;
        /* Iris may return an extra header buffer without a frame timestamp. */
        if (has_slice) {
            uint64_t timestamp = (uint64_t)cb.timestamp.tv_sec * 1000000 + cb.timestamp.tv_usec;
            if (timestamp != ticket->pts_us) {
                mojito_va_log("encoder PTS mismatch %llu vs %llu", (unsigned long long)timestamp,
                              (unsigned long long)ticket->pts_us);
                return -1;
            }
            ticket->captured = true;
        }
    }
    plane = (struct v4l2_plane){ .m.fd = e->cap_fds[i], .length = e->cap_buf_size };
    cb = (struct v4l2_buffer){
        .type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, .index = i,
        .memory = V4L2_MEMORY_DMABUF, .length = 1, .m.planes = &plane,
    };
    if (xioctl(e->fd, VIDIOC_QBUF, &cb) < 0) return -1;
    e->cap_queued[i] = true;
    return 1;
}

int iris3_enc_receive(Iris3Enc *e, struct Iris3Packet *ticket,
                      uint8_t *dst_bs, size_t dst_cap, bool wait) {
    if (!e || e->fd < 0 || !ticket || !dst_bs) return -1;
    for (int tries = 0; tries <= 32; tries++) {
        while (!ticket->captured) {
            int rc = enc_capture(e, ticket, dst_bs, dst_cap);
            if (rc < 0) return -1;
            if (!rc) break;
        }
        if (!ticket->input_done && enc_drain_inputs(e) < 0) return -1;
        if (ticket->input_done && ticket->captured) return 1;
        if (!wait) return 0;
        if (tries == 32) break;
        struct pollfd pfd = { .fd = e->fd, .events = ticket->captured ? POLLOUT : POLLIN };
        int ready = poll(&pfd, 1, 50);
        if (ready < 0 && errno != EINTR) return -1;
        if (ready > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) &&
            !(pfd.revents & pfd.events)) return -1;
    }
    mojito_va_log("encoder timeout input_done=%d captured=%d", ticket->input_done, ticket->captured);
    return -1;
}
