/* SPDX-License-Identifier: MIT
 * Export the original Iris3 storage as Wayland buffers. No RGB conversion,
 * staging copy or DRM device is needed. */
#pragma once

#include <pthread.h>
#include <wayland-client.h>
#include "linux-dmabuf-v1-client-protocol.h"
#include "vidc_output.h"

struct vidc_wayland {
    struct vidc_wayland_output driver;
    struct wl_display *display;
    struct wl_event_queue *queue;
    struct zwp_linux_dmabuf_v1 *dmabuf;
    pthread_mutex_t lock;
    uint32_t formats[128];
    unsigned nformats;
};

static void
vidc_wl_destroy(VADisplayContextP display)
{
    struct vidc_wayland *w = display->opaque;
    if (w->dmabuf)
        zwp_linux_dmabuf_v1_destroy(w->dmabuf);
    if (w->queue)
        wl_event_queue_destroy(w->queue);
    pthread_mutex_destroy(&w->lock);
    free(w);
    vidc_destroy(display);
}

static VADisplay
vidc_wl_create(VADisplayContextP display, struct wl_display *native)
{
    struct vidc_wayland *w = calloc(1, sizeof(*w));
    if (!w || pthread_mutex_init(&w->lock, NULL)) {
        free(w);
        vidc_destroy(display);
        return NULL;
    }
    w->display = native;
    display->opaque = w;
    display->pDriverContext->display_type = MOJITO_VIDC_WAYLAND_DISPLAY;
    display->pDriverContext->native_dpy = &w->driver;
    display->vaDestroy = vidc_wl_destroy;
    return display;
}

static int
vidc_wl_supported(struct vidc_wayland *w, uint32_t format)
{
    for (unsigned i = 0; i < w->nformats; ++i)
        if (w->formats[i] == format)
            return 1;
    return 0;
}

/* Bind v3 so we receive the exact format/modifier pairs directly.
 * A format event alone gives no guarantee about linear buffers. */
static void
vidc_wl_format(void *data, struct zwp_linux_dmabuf_v1 *dmabuf, uint32_t format)
{
}

static void
vidc_wl_modifier(void *data, struct zwp_linux_dmabuf_v1 *dmabuf, uint32_t format,
                 uint32_t hi, uint32_t lo)
{
    struct vidc_wayland *w = data;
    if (!hi && !lo && w->nformats < sizeof(w->formats) / sizeof(*w->formats)
        && !vidc_wl_supported(w, format))
        w->formats[w->nformats++] = format;
}

static const struct zwp_linux_dmabuf_v1_listener vidc_wl_formats = {
    vidc_wl_format, vidc_wl_modifier
};

static void
vidc_wl_global(void *data, struct wl_registry *registry, uint32_t name,
               const char *interface, uint32_t version)
{
    struct vidc_wayland *w = data;
    if (!w->dmabuf && version >= 3 && !strcmp(interface, zwp_linux_dmabuf_v1_interface.name)) {
        w->dmabuf = wl_registry_bind(registry, name, &zwp_linux_dmabuf_v1_interface, 3);
        if (w->dmabuf)
            zwp_linux_dmabuf_v1_add_listener(w->dmabuf, &vidc_wl_formats, w);
    }
}

static void
vidc_wl_removed(void *data, struct wl_registry *registry, uint32_t name)
{
}

static const struct wl_registry_listener vidc_wl_globals = {
    vidc_wl_global, vidc_wl_removed
};

static VAStatus
vidc_wl_bind(struct vidc_wayland *w)
{
    /* Most callers only want VA decoding. Don't issue Wayland requests
     * until a wl_buffer is explicitly requested. Never dispatch the
     * application's event queue or change the queue of its wl_display. */
    if (!w->queue) {
        struct wl_event_queue *queue = wl_display_create_queue(w->display);
        if (!queue)
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
        struct wl_display *wrapper = wl_proxy_create_wrapper(w->display);
        if (!wrapper) {
            wl_event_queue_destroy(queue);
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
        }
        wl_proxy_set_queue((struct wl_proxy *)wrapper, queue);
        struct wl_registry *registry = wl_display_get_registry(wrapper);
        wl_proxy_wrapper_destroy(wrapper);
        if (!registry) {
            wl_event_queue_destroy(queue);
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
        }
        w->queue = queue;
        int error = wl_registry_add_listener(registry, &vidc_wl_globals, w) < 0 ||
                    wl_display_roundtrip_queue(w->display, queue) < 0 ||
                    (w->dmabuf && wl_display_roundtrip_queue(w->display, queue) < 0);
        wl_registry_destroy(registry);
        if (error)
            return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    if (wl_display_get_error(w->display))
        return VA_STATUS_ERROR_OPERATION_FAILED;
    return w->dmabuf ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_UNIMPLEMENTED;
}

static void
vidc_wl_created(void *data, struct zwp_linux_buffer_params_v1 *params, struct wl_buffer *buffer)
{
    /* The caller owns this proxy and installs its own release listener. */
    wl_proxy_set_queue((struct wl_proxy *)buffer, NULL);
    *(struct wl_buffer **)data = buffer;
}

static void
vidc_wl_failed(void *data, struct zwp_linux_buffer_params_v1 *params)
{
    /* create failed. Leave the output NULL so the caller can fall back. */
}

static const struct zwp_linux_buffer_params_v1_listener vidc_wl_result = {
    vidc_wl_created, vidc_wl_failed
};

static VAStatus
vidc_wl_import(struct vidc_wayland *w, const VADRMPRIMESurfaceDescriptor *d,
               struct wl_buffer **out)
{
    if (d->num_objects != 1 || d->num_layers != 1 ||
        !d->layers[0].num_planes || d->layers[0].num_planes > 4 ||
        !d->width || !d->height || d->objects[0].drm_format_modifier ||
        !vidc_wl_supported(w, d->layers[0].drm_format))
        return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;

    struct zwp_linux_buffer_params_v1 *params = zwp_linux_dmabuf_v1_create_params(w->dmabuf);
    if (!params)
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    struct wl_buffer *buffer = NULL;
    if (zwp_linux_buffer_params_v1_add_listener(params, &vidc_wl_result, &buffer)) {
        zwp_linux_buffer_params_v1_destroy(params);
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    for (unsigned p = 0; p < d->layers[0].num_planes; ++p)
        zwp_linux_buffer_params_v1_add(params, d->objects[0].fd, p,
                                       d->layers[0].offset[p], d->layers[0].pitch[p], 0, 0);
    /* create_immed would turn an unsupported layout into a fatal protocol
     * error. The asynchronous request allows the compositor to decline. */
    zwp_linux_buffer_params_v1_create(params, d->width, d->height, d->layers[0].drm_format, 0);
    int rc = wl_display_roundtrip_queue(w->display, w->queue);
    zwp_linux_buffer_params_v1_destroy(params);
    if (rc < 0 || !buffer) {
        if (buffer)
            wl_buffer_destroy(buffer);
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    *out = buffer;
    return VA_STATUS_SUCCESS;
}

static VAStatus
vidc_wl_buffer(VADriverContextP ctx, uint32_t id, int is_image,
               unsigned int flags, struct wl_buffer **out)
{
    if (!out)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    *out = NULL;
    if (flags != VA_FRAME_PICTURE)
        return VA_STATUS_ERROR_FLAG_NOT_SUPPORTED;
    struct vidc_wayland *w = ctx->native_dpy;
    if (!w || !ctx->pDriverData || !w->driver.export_prime)
        return VA_STATUS_ERROR_UNIMPLEMENTED;

    pthread_mutex_lock(&w->lock);
    VAStatus status = vidc_wl_bind(w);
    VADRMPRIMESurfaceDescriptor desc;
    if (!status)
        status = w->driver.export_prime(ctx, id, is_image, &desc);
    if (!status) {
        status = vidc_wl_import(w, &desc, out);
        close(desc.objects[0].fd);
    }
    pthread_mutex_unlock(&w->lock);
    return status;
}
