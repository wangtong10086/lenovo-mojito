/* SPDX-License-Identifier: Apache-2.0 */
#ifndef MOJITO_RGB_LAYOUT_H
#define MOJITO_RGB_LAYOUT_H

#include <drm/drm_fourcc.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <va/va.h>

/* VA names bytes in memory. DRM names the components of a word from
 * most to least significant. These are little-endian ARM64 layouts. */
typedef struct {
    uint32_t va, drm;
    uint8_t r, g, b, a;
    bool alpha;
} RGBLayout;

static const RGBLayout rgb_formats[] = {
    { VA_FOURCC_BGRX, DRM_FORMAT_XRGB8888, 2, 1, 0, 3, false },
    { VA_FOURCC_BGRA, DRM_FORMAT_ARGB8888, 2, 1, 0, 3, true  },
    { VA_FOURCC_RGBX, DRM_FORMAT_XBGR8888, 0, 1, 2, 3, false },
    { VA_FOURCC_RGBA, DRM_FORMAT_ABGR8888, 0, 1, 2, 3, true  },
    { VA_FOURCC_XRGB, DRM_FORMAT_BGRX8888, 1, 2, 3, 0, false },
    { VA_FOURCC_ARGB, DRM_FORMAT_BGRA8888, 1, 2, 3, 0, true  },
    { VA_FOURCC_XBGR, DRM_FORMAT_RGBX8888, 3, 2, 1, 0, false },
    { VA_FOURCC_ABGR, DRM_FORMAT_RGBA8888, 3, 2, 1, 0, true  },
};

enum { RGB_FORMATS = sizeof(rgb_formats) / sizeof(*rgb_formats) };

static inline const RGBLayout *rgb_layout(uint32_t fourcc) {
    for (int i = 0; i < RGB_FORMATS; ++i)
        if (rgb_formats[i].va == fourcc) return &rgb_formats[i];
    return NULL;
}

static inline VAImageFormat rgb_image_format(const RGBLayout *f) {
    return (VAImageFormat){
        .fourcc = f->va, .byte_order = VA_LSB_FIRST,
        .bits_per_pixel = 32, .depth = f->alpha ? 32 : 24,
        .red_mask   = 255u << (8 * f->r),
        .green_mask = 255u << (8 * f->g),
        .blue_mask  = 255u << (8 * f->b),
        .alpha_mask = f->alpha ? 255u << (8 * f->a) : 0,
    };
}

void mojito_convert_rgb(const uint8_t *src, uint32_t src_stride, const RGBLayout *from,
                        uint32_t sw, uint32_t sh, uint8_t *dst, uint32_t dst_stride,
                        const RGBLayout *to, uint32_t dw, uint32_t dh);

#endif
