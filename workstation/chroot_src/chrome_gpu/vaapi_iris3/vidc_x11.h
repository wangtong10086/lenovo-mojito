/* SPDX-License-Identifier: MIT
 * X11 output for the private libva transport. Keep X11 and XCB out of
 * the codec driver and the headless and Wayland loaders. Use the existing
 * VA processor to write into one shared, linear XRGB target per display.
 */
#pragma once

#include <errno.h>
#include <X11/Xlib-xcb.h>
#include <xcb/shm.h>
#include <linux/dma-buf.h>
#include <pthread.h>
#include <va/va_drmcommon.h>
#include "vidc_output.h"

struct vidc_x11 {
    struct vidc_output processor;
    Display *display;
    pthread_mutex_t lock;
    xcb_connection_t *connection;
    xcb_shm_seg_t segment;
    int fd;
    uint16_t width, height, stride;
    VASurfaceID target;
};

static int
vidc_x11_check(xcb_connection_t *c, xcb_void_cookie_t request)
{
    xcb_generic_error_t *error = xcb_request_check(c, request);
    int success = !error && !xcb_connection_has_error(c);
    free(error);
    return success;
}

static void
vidc_x11_drop(struct vidc_x11 *x, VADisplay dpy)
{
    if (x->segment) {
        xcb_shm_detach(x->connection, x->segment);
        xcb_flush(x->connection);
    }
    if (x->fd >= 0)
        close(x->fd);
    /* vaTerminate calls vaDestroy after unloading the driver. In this
     * case the driver has already freed all VA objects, including ours. */
    if (dpy) {
        if (x->target != VA_INVALID_SURFACE)
            vaDestroySurfaces(dpy, &x->target, 1);
    }
    x->segment = XCB_NONE;
    x->fd = -1;
    x->target = VA_INVALID_SURFACE;
}

static void
vidc_x11_destroy(VADisplayContextP display)
{
    struct vidc_x11 *x = display->opaque;
    vidc_x11_drop(x, NULL);
    pthread_mutex_destroy(&x->lock);
    free(x);
    vidc_destroy(display);
}

static VADisplay
vidc_x11_create(VADisplayContextP display, Display *native)
{
    struct vidc_x11 *x = calloc(1, sizeof(*x));
    if (!x || pthread_mutex_init(&x->lock, NULL)) {
        free(x);
        vidc_destroy(display);
        return NULL;
    }
    x->display = native;
    x->connection = XGetXCBConnection(native);
    x->fd = -1;
    x->target = VA_INVALID_SURFACE;
    display->opaque = x;
    display->pDriverContext->display_type = MOJITO_VIDC_X11_DISPLAY;
    display->pDriverContext->native_dpy = &x->processor;
    display->vaDestroy = vidc_x11_destroy;
    return display;
}

static VAStatus
vidc_x11_target(struct vidc_x11 *x, VADisplay dpy, uint16_t w, uint16_t h)
{
    if (x->segment && x->width == w && x->height == h)
        return VA_STATUS_SUCCESS;

    vidc_x11_drop(x, dpy);
    xcb_connection_t *c = x->connection;
    xcb_shm_query_version_reply_t *ver =
        xcb_shm_query_version_reply(c, xcb_shm_query_version(c), NULL);
    int supported = ver && (ver->major_version > 1 ||
                            (ver->major_version == 1 && ver->minor_version >= 2));
    free(ver);
    if (!supported)
        return VA_STATUS_ERROR_UNIMPLEMENTED;

    VASurfaceAttrib layout = {
        .type = VASurfaceAttribPixelFormat,
        .flags = VA_SURFACE_ATTRIB_SETTABLE,
        .value = { .type = VAGenericValueTypeInteger, .value.i = VA_FOURCC_BGRX },
    };
    VAStatus status = vaCreateSurfaces(dpy, VA_RT_FORMAT_RGB32, w, h, &x->target, 1, &layout, 1);
    if (status)
        goto fail;
    VADRMPRIMESurfaceDescriptor desc = {0};
    status = vaExportSurfaceHandle(dpy, x->target, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                   VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_COMPOSED_LAYERS,
                                   &desc);
    if (status)
        goto fail;
    uint32_t pitch = desc.layers[0].pitch[0];
    if (desc.num_objects != 1 || desc.num_layers != 1 || desc.fourcc != VA_FOURCC_BGRX ||
        desc.layers[0].num_planes != 1 || desc.layers[0].object_index[0] ||
        desc.layers[0].offset[0] || desc.objects[0].drm_format_modifier ||
        pitch < (unsigned)w * 4 || pitch % 4 || pitch / 4 > UINT16_MAX ||
        (uint64_t)pitch * h > desc.objects[0].size) {
        for (uint32_t i = 0; i < desc.num_objects; i++)
            close(desc.objects[i].fd);
        status = VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
        goto fail;
    }
    x->fd = desc.objects[0].fd;
    xcb_shm_seg_t seg = xcb_generate_id(c);
    int fd = fcntl(x->fd, F_DUPFD_CLOEXEC, 3);
    if (fd < 0) {
        status = VA_STATUS_ERROR_ALLOCATION_FAILED;
        goto fail;
    }
    /* XCB consumes this descriptor. Keep the original fd for CPU sync. */
    if (!vidc_x11_check(c, xcb_shm_attach_fd_checked(c, seg, fd, 1))) {
        status = VA_STATUS_ERROR_OPERATION_FAILED;
        goto fail;
    }
    x->width = w;
    x->height = h;
    x->stride = pitch / 4;
    x->segment = seg;
    return VA_STATUS_SUCCESS;

fail:
    vidc_x11_drop(x, dpy);
    return status;
}

static int
vidc_x11_access(int fd, uint64_t flags)
{
    struct dma_buf_sync access = { .flags = flags | DMA_BUF_SYNC_READ };
    int rc;
    do {
        rc = ioctl(fd, DMA_BUF_IOCTL_SYNC, &access);
    } while (rc < 0 && (errno == EINTR || errno == EAGAIN));
    return rc == 0;
}

static VAStatus
vidc_x11_put(VADisplayContextP display, VASurfaceID surface, Drawable draw,
             VARectangle src, VARectangle dst, const VARectangle *clips,
             unsigned count, unsigned flags)
{
    struct vidc_x11 *x = display->opaque;
    xcb_connection_t *c = x->connection;
    unsigned color = flags & VA_SRC_COLOR_MASK;
    if (!c || !display->pDriverContext->handle)
        return VA_STATUS_ERROR_INVALID_DISPLAY;
    if (!draw || draw > UINT32_MAX || !dst.width || !dst.height || dst.width > 8192 ||
        dst.height > 8192 || (uint32_t)dst.width * dst.height > 16777216 ||
        src.x < 0 || src.y < 0 || !src.width || !src.height ||
        count > 4096 || (count && !clips))
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    if ((color && color != VA_SRC_BT601 && color != VA_SRC_BT709) ||
        flags & ~(VA_SRC_COLOR_MASK | VA_CLEAR_DRAWABLE | VA_FILTER_SCALING_FAST |
                  VA_FILTER_INTERPOLATION_NEAREST_NEIGHBOR))
        return VA_STATUS_ERROR_FLAG_NOT_SUPPORTED;

    if (!x->processor.render)
        return VA_STATUS_ERROR_UNIMPLEMENTED;
    pthread_mutex_lock(&x->lock);
    VAStatus status;
    XFlush(x->display);
    xcb_get_geometry_reply_t *geometry =
        xcb_get_geometry_reply(c, xcb_get_geometry(c, draw), NULL);
    if (!geometry) {
        status = VA_STATUS_ERROR_INVALID_PARAMETER;
        goto done;
    }
    uint8_t depth = geometry->depth;
    xcb_rectangle_t background = { 0, 0, geometry->width, geometry->height };
    free(geometry);
    if (depth != 24 && depth != 32) {
        status = VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
        goto done;
    }
    status = vidc_x11_target(x, display, dst.width, dst.height);
    if (status)
        goto done;
    status = x->processor.render(display->pDriverContext, surface, src, x->target, color);
    if (status)
        goto done;

    status = VA_STATUS_ERROR_OPERATION_FAILED;
    xcb_gcontext_t gc = xcb_generate_id(c);
    if (!vidc_x11_check(c, xcb_create_gc_checked(c, gc, draw, 0, NULL)))
        goto done;
    if (count) {
        xcb_rectangle_t *r = calloc(count, sizeof(*r));
        if (!r) {
            status = VA_STATUS_ERROR_ALLOCATION_FAILED;
            goto release;
        }
        for (unsigned i = 0; i < count; ++i)
            r[i] = (xcb_rectangle_t){ clips[i].x, clips[i].y, clips[i].width, clips[i].height };
        int ok = vidc_x11_check(c, xcb_set_clip_rectangles_checked(
            c, XCB_CLIP_ORDERING_UNSORTED, gc, 0, 0, count, r));
        free(r);
        if (!ok)
            goto release;
    }
    if ((flags & VA_CLEAR_DRAWABLE) &&
        !vidc_x11_check(c, xcb_poly_fill_rectangle_checked(c, draw, gc, 1, &background)))
        goto release;
    if (!vidc_x11_access(x->fd, DMA_BUF_SYNC_START))
        goto release;
    /* A checked request is a completion barrier. Never overwrite the target
     * until Xwayland has consumed the visible region, excluding row padding. */
    int copied = vidc_x11_check(c, xcb_shm_put_image_checked(
        c, draw, gc, x->stride, dst.height, 0, 0, dst.width, dst.height, dst.x, dst.y,
        depth, XCB_IMAGE_FORMAT_Z_PIXMAP, 0, x->segment, 0));
    if (vidc_x11_access(x->fd, DMA_BUF_SYNC_END) && copied)
        status = VA_STATUS_SUCCESS;
release:
    xcb_free_gc(c, gc);
done:
    pthread_mutex_unlock(&x->lock);
    return status;
}
