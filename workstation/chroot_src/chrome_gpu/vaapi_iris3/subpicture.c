// SPDX-License-Identifier: Apache-2.0
// VA-API video-relative, premultiplied BGRA subpictures for X11 presentation.
#include "vaapi_driver.h"
#include "rgb_layout.h"
#include "vidc_output.h"
#include <string.h>

static VAStatus query(VADriverContextP ctx, VAImageFormat *formats, unsigned *flags,
                      unsigned *count) {
    if (!count) return VA_STATUS_ERROR_INVALID_PARAMETER;
    *count = 0;
    if (ctx->display_type != MOJITO_VIDC_X11_DISPLAY)
        return VA_STATUS_SUCCESS;
    if (!formats || !flags) return VA_STATUS_ERROR_INVALID_PARAMETER;
    *formats = rgb_image_format(rgb_layout(VA_FOURCC_BGRA));
    *flags = VA_SUBPICTURE_GLOBAL_ALPHA;
    *count = 1;
    return VA_STATUS_SUCCESS;
}

static MojitoSubpicture *lookup(MojitoDriver *drv, VASubpictureID id) {
    if (!id || id > MAX_SUBPICTURES) return NULL;
    MojitoSubpicture *sp = &drv->subpictures[id - 1];
    return sp->image ? sp : NULL;
}

static bool fits(const VAImage *image, VARectangle rect) {
    return rect.x >= 0 && rect.y >= 0 && rect.width && rect.height &&
           rect.x + rect.width <= image->width && rect.y + rect.height <= image->height;
}

static VAStatus set_image(MojitoDriver *drv, unsigned slot, VAImageID id) {
    MojitoImage *im = drv_find_image(drv, id);
    if (!im || im->derived) return VA_STATUS_ERROR_INVALID_IMAGE;
    if (im->image.format.fourcc != VA_FOURCC_BGRA)
        return VA_STATUS_ERROR_INVALID_IMAGE_FORMAT;
    if (drv->subpictures[slot].image) {
        for (unsigned i = 1; i < MAX_SURFACES; ++i) {
            MojitoSurface *s = &drv->surfaces[i];
            VARectangle rect = s->overlays[slot].src;
            if (s->in_use && rect.width && !fits(&im->image, rect))
                return VA_STATUS_ERROR_INVALID_PARAMETER;
        }
    }
    drv->subpictures[slot].image = id;
    return VA_STATUS_SUCCESS;
}

static VAStatus create(VADriverContextP ctx, VAImageID id, VASubpictureID *result) {
    if (ctx->display_type != MOJITO_VIDC_X11_DISPLAY)
        return VA_STATUS_ERROR_UNIMPLEMENTED;
    if (!result) return VA_STATUS_ERROR_INVALID_PARAMETER;
    MojitoDriver *drv = ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    VAStatus status = VA_STATUS_ERROR_ALLOCATION_FAILED;
    for (unsigned i = 0; i < MAX_SUBPICTURES; ++i) {
        if (drv->subpictures[i].image) continue;
        status = set_image(drv, i, id);
        if (!status) {
            drv->subpictures[i].alpha = 255;
            *result = i + 1;
        }
        break;
    }
    pthread_mutex_unlock(&drv->lock);
    return status;
}

static void release(MojitoDriver *drv, unsigned slot) {
    drv->subpictures[slot].image = 0;
    for (unsigned i = 1; i < MAX_SURFACES; ++i)
        drv->surfaces[i].overlays[slot] = (MojitoAssociation){0};
}

void mojito_forget_image(MojitoDriver *drv, VAImageID image) {
    // Even premature image destruction must not leave a reference to a reused ID.
    for (unsigned i = 0; i < MAX_SUBPICTURES; ++i)
        if (drv->subpictures[i].image == image)
            release(drv, i);
}

static VAStatus destroy(VADriverContextP ctx, VASubpictureID id) {
    MojitoDriver *drv = ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    bool ok = lookup(drv, id) != NULL;
    if (ok) release(drv, id - 1);
    pthread_mutex_unlock(&drv->lock);
    return ok ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_INVALID_SUBPICTURE;
}

static VAStatus bind_image(VADriverContextP ctx, VASubpictureID id, VAImageID image) {
    MojitoDriver *drv = ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    VAStatus status = lookup(drv, id) ? set_image(drv, id - 1, image)
                                     : VA_STATUS_ERROR_INVALID_SUBPICTURE;
    pthread_mutex_unlock(&drv->lock);
    return status;
}

static VAStatus chromakey(VADriverContextP ctx, VASubpictureID id, unsigned a,
                          unsigned b, unsigned mask) {
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus alpha(VADriverContextP ctx, VASubpictureID id, float value) {
    if (!(0 <= value && value <= 1)) return VA_STATUS_ERROR_INVALID_PARAMETER;
    MojitoDriver *drv = ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    MojitoSubpicture *sp = lookup(drv, id);
    if (sp) sp->alpha = (unsigned)(value * 255 + 0.5f);
    pthread_mutex_unlock(&drv->lock);
    return sp ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_INVALID_SUBPICTURE;
}

static VAStatus link_targets(VADriverContextP ctx, VASubpictureID id, VASurfaceID *targets,
                             int n, const MojitoAssociation *association) {
    if (!targets || n <= 0 || n >= MAX_SURFACES)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    MojitoDriver *drv = ctx->pDriverData;
    pthread_mutex_lock(&drv->lock);
    MojitoSubpicture *sp = lookup(drv, id);
    VAStatus status = VA_STATUS_ERROR_INVALID_SUBPICTURE;
    if (!sp) goto done;
    if (association) {
        MojitoImage *im = drv_find_image(drv, sp->image);
        status = VA_STATUS_ERROR_INVALID_PARAMETER;
        if (!im || !fits(&im->image, association->src)) goto done;
    }
    // Validate the whole batch before changing any association.
    status = VA_STATUS_ERROR_INVALID_SURFACE;
    for (int i = 0; i < n; ++i)
        if (!drv_find_surface(drv, targets[i])) goto done;
    for (int i = 0; i < n; ++i)
        drv->surfaces[targets[i]].overlays[id - 1] =
            association ? *association : (MojitoAssociation){0};
    status = VA_STATUS_SUCCESS;
done:
    pthread_mutex_unlock(&drv->lock);
    return status;
}

static VAStatus associate(VADriverContextP ctx, VASubpictureID id, VASurfaceID *targets,
                          int count, short sx, short sy, unsigned short sw, unsigned short sh,
                          short dx, short dy, unsigned short dw, unsigned short dh, unsigned flags) {
    if (flags & ~VA_SUBPICTURE_GLOBAL_ALPHA)
        return VA_STATUS_ERROR_FLAG_NOT_SUPPORTED;
    if (sw != dw || sh != dh) return VA_STATUS_ERROR_INVALID_PARAMETER;
    MojitoAssociation assoc = { { sx, sy, sw, sh }, { dx, dy, dw, dh }, flags != 0 };
    return link_targets(ctx, id, targets, count, &assoc);
}

static VAStatus detach(VADriverContextP ctx, VASubpictureID id, VASurfaceID *targets, int count) {
    return link_targets(ctx, id, targets, count, NULL);
}

void mojito_subpicture_init(VADriverContextP ctx) {
    struct VADriverVTable *v = ctx->vtable;
    v->vaQuerySubpictureFormats = query;
    v->vaCreateSubpicture = create;
    v->vaDestroySubpicture = destroy;
    v->vaSetSubpictureImage = bind_image;
    v->vaSetSubpictureChromakey = chromakey;
    v->vaSetSubpictureGlobalAlpha = alpha;
    v->vaAssociateSubpicture = associate;
    v->vaDeassociateSubpicture = detach;
}

// Inverse of nearest-neighbour scaling. A video pixel at i covers output
// coordinates [ceil(i * out / in), ceil((i + 1) * out / in)).
static unsigned scaled(unsigned i, unsigned out, unsigned in) {
    return ((uint64_t)i * out + in - 1) / in;
}

static void blend(uint8_t *dst, uint32_t stride, uint32_t width, uint32_t height,
                  VARectangle crop, MojitoAssociation a, const uint8_t *pixels,
                  uint32_t pitch, unsigned global) {
    if (!global) return;
    int dx = a.dst.x - crop.x;
    int dy = a.dst.y - crop.y;
    int x0 = dx < 0 ? -dx : 0, x1 = a.src.width;
    int y0 = dy < 0 ? -dy : 0, y1 = a.src.height;
    if (x1 > crop.width - dx) x1 = crop.width - dx;
    if (y1 > crop.height - dy) y1 = crop.height - dy;
    if (x0 >= x1 || y0 >= y1) return;
    for (int y = y0; y < y1; ++y) {
        const uint8_t *row = pixels + (size_t)(a.src.y + y) * pitch + a.src.x * 4;
        unsigned top = scaled(y + dy, height, crop.height);
        unsigned bottom = scaled(y + dy + 1, height, crop.height);
        if (top == bottom) continue;
        for (int x = x0; x < x1; ++x) {
            const uint8_t *p = row + 4 * x;
            if (!p[3]) continue;
            unsigned left = scaled(x + dx, width, crop.width);
            unsigned right = scaled(x + dx + 1, width, crop.width);
            unsigned inverse = 255 - (p[3] * global + 127) / 255;
            for (unsigned j = top; j < bottom; ++j) {
                uint8_t *out = dst + (size_t)j * stride + left * 4;
                for (unsigned i = left; i < right; ++i, out += 4) {
                    for (int c = 0; c < 3; ++c) {
                        unsigned v = (p[c] * global + out[c] * inverse + 127) / 255;
                        out[c] = v > 255 ? 255 : v;
                    }
                }
            }
        }
    }
}

// Called with the driver lock and the target DMA-BUF write access held.
// Never paint subtitles onto the decoder's reference frames.
bool mojito_composite(MojitoDriver *drv, const MojitoSurface *src, VARectangle crop,
                      uint8_t *dst, uint32_t stride, uint32_t width, uint32_t height) {
    for (unsigned i = 0; i < MAX_SUBPICTURES; ++i) {
        MojitoAssociation a = src->overlays[i];
        if (!a.src.width) continue;
        const MojitoSubpicture *sp = &drv->subpictures[i];
        const MojitoImage *im = drv_find_image(drv, sp->image);
        if (!im || im->derived || !fits(&im->image, a.src)) return false;
        const MojitoBuffer *buf = drv_find_buffer(drv, im->image.buf);
        unsigned pitch = im->image.pitches[0];
        if (!buf || !buf->data || buf->type != VAImageBufferType ||
            (uint64_t)pitch * im->image.height > buf->alloc_size ||
            (unsigned)im->image.width * 4 > pitch) return false;
        blend(dst, stride, width, height, crop, a, buf->data, pitch,
              a.global_alpha ? sp->alpha : 255);
    }
    return true;
}
