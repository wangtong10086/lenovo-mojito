#define _GNU_SOURCE
#include "vaapi_driver.h"
#include "rgb_layout.h"

#include <arm_neon.h>
#include <dlfcn.h>
#include <pthread.h>
#include <linux/dma-buf.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

static inline uint8_t clamp_u8(int v) {
    if (v < 0) return 0;
    if (v > 255) return 255;
    return (uint8_t)v;
}

/* Color matrix coefficients (scaled by 256, limited-range Y 16..235, UV 16..240) */
typedef struct {
    int16_t y_off;
    int16_t cy;
    int16_t crv;
    int16_t cgu;
    int16_t cgv;
    int16_t cbu;
} YuvMatrix;

static YuvMatrix get_yuv_matrix(VAProcColorStandardType std, bool full_range) {
    if (full_range) {
        if (std == VAProcColorStandardBT601) {
            return (YuvMatrix){ 0, 256, 359, -88, -183, 454 };
        }
        if (std == VAProcColorStandardBT2020)
            return (YuvMatrix){ 0, 256, 377, -42, -146, 482 };
        /* BT.709 full range */
        return (YuvMatrix){ 0, 256, 403, -48, -120, 475 };
    }
    if (std == VAProcColorStandardBT601) {
        return (YuvMatrix){ 16, 298, 409, -100, -208, 516 };
    }
    if (std == VAProcColorStandardBT2020) {
        return (YuvMatrix){ 16, 298, 430, -48, -167, 548 };
    }
    /* Default: BT.709 limited range (standard for HD/FHD/4K web video) */
    return (YuvMatrix){ 16, 298, 459, -55, -136, 541 };
}

static VAProcColorStandardType color_matrix(VAProcColorStandardType standard,
                                            const VAProcColorProperties *properties) {
    if (standard != VAProcColorStandardExplicit) return standard;
    /* The matrix can differ from the primaries. Only use primaries as
     * a hint if the client didn't specify a YUV matrix. */
    unsigned matrix = properties->matrix_coefficients;
    if (!matrix || matrix == 2) matrix = properties->colour_primaries;
    if (matrix == 5 || matrix == 6) return VAProcColorStandardBT601;
    if (matrix == 9) return VAProcColorStandardBT2020;
    return VAProcColorStandardBT709;
}

static inline void store8_rgb32(uint8_t *dst, const RGBLayout *fmt,
                                uint8x8_t r, uint8x8_t g, uint8x8_t b) {
    uint8x8_t a = vdup_n_u8(255);
    uint8x8_t first = fmt->r < fmt->b ? r : b;
    uint8x8_t last = fmt->r < fmt->b ? b : r;
    uint8x8x4_t channels = fmt->a ? (uint8x8x4_t){{first, g, last, a}}
                                  : (uint8x8x4_t){{a, first, g, last}};
    vst4_u8(dst, channels);
}

static inline void store1_rgb32(uint8_t *dst, const RGBLayout *fmt,
                                uint8_t r, uint8_t g, uint8_t b) {
    dst[fmt->r] = r;
    dst[fmt->g] = g;
    dst[fmt->b] = b;
    dst[fmt->a] = 255;
}

/* Fast ARM64 NEON 1:1 NV12 -> RGB32 (BGRA/BGRX/RGBA/RGBX) */
static void nv12_to_rgb32_1to1_neon(const uint8_t *src_y, uint32_t src_stride,
                                    const uint8_t *src_uv,
                                    uint8_t *dst, uint32_t dst_stride, const RGBLayout *dst_layout,
                                    uint32_t w, uint32_t h, YuvMatrix m) {
    int16x8_t vy_off = vdupq_n_s16(m.y_off);
    int16x8_t vuv_off = vdupq_n_s16(128);
    int16x8_t vcy = vdupq_n_s16(m.cy);
    int16x8_t vcrv = vdupq_n_s16(m.crv);
    int16x8_t vcgu = vdupq_n_s16(m.cgu);
    int16x8_t vcgv = vdupq_n_s16(m.cgv);
    int16x8_t vcbu = vdupq_n_s16(m.cbu);
    int32x4_t vhalf = vdupq_n_s32(128);

    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *py = src_y + (size_t)y * src_stride;
        const uint8_t *puv = src_uv + (size_t)(y >> 1) * src_stride;
        uint8_t *pd = dst + (size_t)y * dst_stride;

        uint32_t x = 0;
        for (; x + 8 <= w; x += 8) {
            uint8x8_t y8 = vld1_u8(py + x);
            /* Load 4 UV pairs (= 8 bytes) and duplicate each for 8 pixels */
            uint8x8_t uv_raw = vld1_u8(puv + x);
            uint8x8x2_t uv_uzp = vuzp_u8(uv_raw, uv_raw);
            /* uv_uzp.val[0] = [u0,u1,u2,u3, u0,u1,u2,u3] -> zip low half for [u0,u0,u1,u1,u2,u2,u3,u3] */
            uint8x8_t u8 = vzip_u8(uv_uzp.val[0], uv_uzp.val[0]).val[0];
            uint8x8_t v8 = vzip_u8(uv_uzp.val[1], uv_uzp.val[1]).val[0];

            int16x8_t y16 = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(y8)), vy_off);
            int16x8_t u16 = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(u8)), vuv_off);
            int16x8_t v16 = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(v8)), vuv_off);

            /* Low 4 pixels */
            int32x4_t y_lo = vmlal_s16(vhalf, vget_low_s16(y16), vget_low_s16(vcy));
            int32x4_t r_lo = vmlal_s16(y_lo, vget_low_s16(v16), vget_low_s16(vcrv));
            int32x4_t g_lo = vmlal_s16(vmlal_s16(y_lo, vget_low_s16(u16), vget_low_s16(vcgu)),
                                       vget_low_s16(v16), vget_low_s16(vcgv));
            int32x4_t b_lo = vmlal_s16(y_lo, vget_low_s16(u16), vget_low_s16(vcbu));

            /* High 4 pixels */
            int32x4_t y_hi = vmlal_s16(vhalf, vget_high_s16(y16), vget_high_s16(vcy));
            int32x4_t r_hi = vmlal_s16(y_hi, vget_high_s16(v16), vget_high_s16(vcrv));
            int32x4_t g_hi = vmlal_s16(vmlal_s16(y_hi, vget_high_s16(u16), vget_high_s16(vcgu)),
                                       vget_high_s16(v16), vget_high_s16(vcgv));
            int32x4_t b_hi = vmlal_s16(y_hi, vget_high_s16(u16), vget_high_s16(vcbu));

            int16x8_t r16 = vcombine_s16(vshrn_n_s32(r_lo, 8), vshrn_n_s32(r_hi, 8));
            int16x8_t g16 = vcombine_s16(vshrn_n_s32(g_lo, 8), vshrn_n_s32(g_hi, 8));
            int16x8_t b16 = vcombine_s16(vshrn_n_s32(b_lo, 8), vshrn_n_s32(b_hi, 8));

            store8_rgb32(pd + (size_t)x * 4, dst_layout,
                         vqmovun_s16(r16), vqmovun_s16(g16), vqmovun_s16(b16));
        }
        for (; x < w; x++) {
            int yv = (int)py[x] - m.y_off;
            int uv_idx = (int)(x & ~1u);
            int u = (int)puv[uv_idx] - 128;
            int v = (int)puv[uv_idx + 1] - 128;
            int base = yv * m.cy + 128;
            uint8_t r = clamp_u8((base + v * m.crv) >> 8);
            uint8_t g = clamp_u8((base + u * m.cgu + v * m.cgv) >> 8);
            uint8_t b = clamp_u8((base + u * m.cbu) >> 8);
            store1_rgb32(pd + (size_t)x * 4, dst_layout, r, g, b);
        }
    }
}

/* Fast ARM64 NEON 1:1 P010 -> RGB32 (drops bottom 8 bits cleanly to 8-bit YUV then converts) */
static void p010_to_rgb32_1to1_neon(const uint8_t *src_y, uint32_t src_stride,
                                    const uint8_t *src_uv,
                                    uint8_t *dst, uint32_t dst_stride, const RGBLayout *dst_layout,
                                    uint32_t w, uint32_t h, YuvMatrix m) {
    int16x8_t vy_off = vdupq_n_s16(m.y_off);
    int16x8_t vuv_off = vdupq_n_s16(128);
    int16x8_t vcy = vdupq_n_s16(m.cy);
    int16x8_t vcrv = vdupq_n_s16(m.crv);
    int16x8_t vcgu = vdupq_n_s16(m.cgu);
    int16x8_t vcgv = vdupq_n_s16(m.cgv);
    int16x8_t vcbu = vdupq_n_s16(m.cbu);
    int32x4_t vhalf = vdupq_n_s32(128);

    for (uint32_t y = 0; y < h; y++) {
        const uint16_t *py = (const uint16_t *)(src_y + (size_t)y * src_stride);
        const uint16_t *puv = (const uint16_t *)(src_uv + (size_t)(y >> 1) * src_stride);
        uint8_t *pd = dst + (size_t)y * dst_stride;

        uint32_t x = 0;
        for (; x + 8 <= w; x += 8) {
            uint8x8_t y8 = vshrn_n_u16(vld1q_u16(py + x), 8);
            uint8x8_t uv_raw = vshrn_n_u16(vld1q_u16(puv + x), 8);
            uint8x8x2_t uv_uzp = vuzp_u8(uv_raw, uv_raw);
            uint8x8_t u8 = vzip_u8(uv_uzp.val[0], uv_uzp.val[0]).val[0];
            uint8x8_t v8 = vzip_u8(uv_uzp.val[1], uv_uzp.val[1]).val[0];

            int16x8_t y16 = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(y8)), vy_off);
            int16x8_t u16 = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(u8)), vuv_off);
            int16x8_t v16 = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(v8)), vuv_off);

            int32x4_t y_lo = vmlal_s16(vhalf, vget_low_s16(y16), vget_low_s16(vcy));
            int32x4_t r_lo = vmlal_s16(y_lo, vget_low_s16(v16), vget_low_s16(vcrv));
            int32x4_t g_lo = vmlal_s16(vmlal_s16(y_lo, vget_low_s16(u16), vget_low_s16(vcgu)),
                                       vget_low_s16(v16), vget_low_s16(vcgv));
            int32x4_t b_lo = vmlal_s16(y_lo, vget_low_s16(u16), vget_low_s16(vcbu));

            int32x4_t y_hi = vmlal_s16(vhalf, vget_high_s16(y16), vget_high_s16(vcy));
            int32x4_t r_hi = vmlal_s16(y_hi, vget_high_s16(v16), vget_high_s16(vcrv));
            int32x4_t g_hi = vmlal_s16(vmlal_s16(y_hi, vget_high_s16(u16), vget_high_s16(vcgu)),
                                       vget_high_s16(v16), vget_high_s16(vcgv));
            int32x4_t b_hi = vmlal_s16(y_hi, vget_high_s16(u16), vget_high_s16(vcbu));

            int16x8_t r16 = vcombine_s16(vshrn_n_s32(r_lo, 8), vshrn_n_s32(r_hi, 8));
            int16x8_t g16 = vcombine_s16(vshrn_n_s32(g_lo, 8), vshrn_n_s32(g_hi, 8));
            int16x8_t b16 = vcombine_s16(vshrn_n_s32(b_lo, 8), vshrn_n_s32(b_hi, 8));

            store8_rgb32(pd + (size_t)x * 4, dst_layout,
                         vqmovun_s16(r16), vqmovun_s16(g16), vqmovun_s16(b16));
        }
        for (; x < w; x++) {
            int yv = (int)(py[x] >> 8) - m.y_off;
            int uv_idx = (int)(x & ~1u);
            int u = (int)(puv[uv_idx] >> 8) - 128;
            int v = (int)(puv[uv_idx + 1] >> 8) - 128;
            int base = yv * m.cy + 128;
            store1_rgb32(pd + (size_t)x * 4, dst_layout,
                         clamp_u8((base + v * m.crv) >> 8),
                         clamp_u8((base + u * m.cgu + v * m.cgv) >> 8),
                         clamp_u8((base + u * m.cbu) >> 8));
        }
    }
}

/* Convert each pixel once when a video is enlarged to an integer multiple
 * of its original size. Keep the intermediate in a small stack tile and
 * duplicate packed pixels with interleaved NEON stores. */
static void repeat_rgb32(const uint8_t *src_y, const uint8_t *src_uv, uint32_t src_stride,
                         bool p010, uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh,
                         uint8_t *dst, uint32_t dst_stride, const RGBLayout *layout,
                         unsigned scale, YuvMatrix matrix) {
    enum { TILE = 256 };
    uint32_t tile[TILE];
    for (uint32_t y = 0; y < sh; ++y) {
        const uint8_t *py = src_y + (size_t)(sy + y) * src_stride;
        const uint8_t *puv = src_uv + (size_t)((sy + y) / 2) * src_stride;
        for (uint32_t start = 0; start < sw; start += TILE) {
            uint32_t n = sw - start < TILE ? sw - start : TILE;
            unsigned off = (sx + start) * (p010 ? 2 : 1);
            if (p010)
                p010_to_rgb32_1to1_neon(py + off, src_stride, puv + off,
                                        (uint8_t *)tile, sizeof(tile), layout, n, 1, matrix);
            else
                nv12_to_rgb32_1to1_neon(py + off, src_stride, puv + off,
                                       (uint8_t *)tile, sizeof(tile), layout, n, 1, matrix);
            for (unsigned j = 0; j < scale; ++j) {
                uint32_t *out = (uint32_t *)(dst + (size_t)(y * scale + j) * dst_stride)
                                + start * scale;
                uint32_t x = 0;
                for (; x + 4 <= n; x += 4) {
                    uint32x4_t q = vld1q_u32(tile + x);
                    if (scale == 2) vst2q_u32(out + x * 2, ((uint32x4x2_t){{q, q}}));
                    else if (scale == 3) vst3q_u32(out + x * 3, ((uint32x4x3_t){{q, q, q}}));
                    else vst4q_u32(out + x * 4, ((uint32x4x4_t){{q, q, q, q}}));
                }
                for (; x < n; ++x)
                    for (unsigned k = 0; k < scale; ++k) out[x * scale + k] = tile[x];
            }
        }
    }
}

/* Use ceil instead of dropping fractions at exact pixel boundaries. For
 * extents <=8192, the accumulated error is below 8192/2^32, less than
 * the smallest possible nonzero distance to a boundary (1/8192).
 * Thus (x * step) >> 32 is exactly floor(x * input / output). */
static uint64_t nearest_step(uint32_t input, uint32_t output) {
    return output ? (((uint64_t)input << 32) + output - 1) / output : 0;
}

/* Generic scaled/cropped NV12 or P010 -> RGB32 */
static void yuv_to_rgb32_scaled(const uint8_t *src_y, uint32_t src_stride,
                                const uint8_t *src_uv, bool src_p010,
                                uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh,
                                uint8_t *dst, uint32_t dst_stride, const RGBLayout *dst_layout,
                                uint32_t dx, uint32_t dy, uint32_t dw, uint32_t dh,
                                YuvMatrix m) {
    if (dw == 0 || dh == 0 || sw == 0 || sh == 0) return;
    uint64_t step_x = nearest_step(sw, dw);
    uint64_t step_y = nearest_step(sh, dh);
    for (uint32_t y = 0; y < dh; y++) {
        uint32_t ry = sy + (uint32_t)(((uint64_t)y * step_y) >> 32);
        uint8_t *pd = dst + (size_t)(dy + y) * dst_stride + (size_t)dx * 4;
        uint64_t acc_x = 0;
        if (!src_p010) {
            const uint8_t *py = src_y + (size_t)ry * src_stride;
            const uint8_t *puv = src_uv + (size_t)(ry >> 1) * src_stride;
            for (uint32_t x = 0; x < dw; x++, acc_x += step_x) {
                uint32_t rx = sx + (acc_x >> 32);
                int yv = (int)py[rx] - m.y_off;
                uint32_t uvi = rx & ~1u;
                int u = (int)puv[uvi] - 128;
                int v = (int)puv[uvi + 1] - 128;
                int base = yv * m.cy + 128;
                store1_rgb32(pd + (size_t)x * 4, dst_layout,
                             clamp_u8((base + v * m.crv) >> 8),
                             clamp_u8((base + u * m.cgu + v * m.cgv) >> 8),
                             clamp_u8((base + u * m.cbu) >> 8));
            }
        } else {
            const uint16_t *py = (const uint16_t *)(src_y + (size_t)ry * src_stride);
            const uint16_t *puv = (const uint16_t *)(src_uv + (size_t)(ry >> 1) * src_stride);
            for (uint32_t x = 0; x < dw; x++, acc_x += step_x) {
                uint32_t rx = sx + (acc_x >> 32);
                int yv = (int)(py[rx] >> 8) - m.y_off;
                uint32_t uvi = rx & ~1u;
                int u = (int)(puv[uvi] >> 8) - 128;
                int v = (int)(puv[uvi + 1] >> 8) - 128;
                int base = yv * m.cy + 128;
                store1_rgb32(pd + (size_t)x * 4, dst_layout,
                             clamp_u8((base + v * m.crv) >> 8),
                             clamp_u8((base + u * m.cgu + v * m.cgv) >> 8),
                             clamp_u8((base + u * m.cbu) >> 8));
            }
        }
    }
}

/* Load libyuv only for CPU scaling and byte-plane rotation. */
typedef int (*ScaleNV12)(const uint8_t *, int, const uint8_t *, int, int, int,
                        uint8_t *, int, uint8_t *, int, int, int, int);
static pthread_once_t yuv_once = PTHREAD_ONCE_INIT;
static void *yuv_lib;
static ScaleNV12 scale_nv12;
typedef int (*Rotate8)(const uint8_t *, int, uint8_t *, int, int, int, int);
static Rotate8 rotate_plane;

static void load_yuv(void) {
    yuv_lib = dlopen("libyuv.so.0", RTLD_LOCAL | RTLD_NOW);
    if (yuv_lib) {
        scale_nv12 = (ScaleNV12)dlsym(yuv_lib, "NV12Scale");
        rotate_plane = (Rotate8)dlsym(yuv_lib, "RotatePlane");
    }
}

__attribute__((destructor)) static void release_yuv(void) {
    if (yuv_lib) dlclose(yuv_lib);
}

/* Preserve the high ten bits of P010, or widen limited-range NV12 without
 * stretching the signal. X in the second plane is a *pair* of samples. */
static void to_p010(const uint8_t *src, const MojitoSurface *in, uint32_t sx, uint32_t sy,
                    uint32_t sw, uint32_t sh, uint8_t *dst, const MojitoSurface *out,
                    uint32_t dx, uint32_t dy, uint32_t dw, uint32_t dh) {
    const uint32_t bpp = in->fourcc == VA_FOURCC_P010 ? 2 : 1;
    for (unsigned plane = 0; plane < 2; ++plane) {
        const unsigned channels = 1 + plane;
        uint32_t iw = (sw + plane) / channels, ih = (sh + plane) / channels;
        uint32_t ow = (dw + plane) / channels, oh = (dh + plane) / channels;
        uint64_t step = nearest_step(iw, ow);
        const uint8_t *s = src + (plane ? in->uv_offset : 0) +
            (sy / channels) * in->stride + (sx / channels) * channels * bpp;
        uint8_t *d = dst + (plane ? out->uv_offset : 0) +
            (dy / channels) * out->stride + (dx / channels) * channels * 2;
        for (uint32_t y = 0; y < oh; ++y) {
            const uint8_t *row = s + (y * ih / oh) * in->stride;
            uint16_t *target = (uint16_t *)(d + y * out->stride);
            if (iw == ow && bpp == 2) {
                memcpy(target, row, ow * channels * 2);
            } else {
                uint64_t ax = 0;
                for (uint32_t x = 0; x < ow; ++x, ax += step) {
                    for (unsigned c = 0; c < channels; ++c) {
                        unsigned i = (ax >> 32) * channels + c;
                        target[x * channels + c] = bpp == 2 ?
                            ((const uint16_t *)row)[i] : (uint16_t)row[i] << 8;
                    }
                }
            }
        }
    }
}

/* NV12 -> NV12 blit/crop/pad/scale (edge-clamped padding when dst_h > dh, e.g. 640x360 -> 640x368) */
static void nv12_to_nv12(const uint8_t *src_y, uint32_t src_stride, const uint8_t *src_uv,
                         uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh,
                         uint8_t *dst_y, uint32_t dst_stride, uint8_t *dst_uv,
                         uint32_t dst_w, uint32_t dst_h,
                         uint32_t dx, uint32_t dy, uint32_t dw, uint32_t dh) {
    if (sw == 0 || sh == 0 || dw == 0 || dh == 0) return;

    if (sw == dw && sh == dh && (sx & 1u) == 0 && (sy & 1u) == 0 && (dx & 1u) == 0 && (dy & 1u) == 0) {
        for (uint32_t y = 0; y < dh; y++) {
            memcpy(dst_y + (size_t)(dy + y) * dst_stride + dx,
                   src_y + (size_t)(sy + y) * src_stride + sx, dw);
        }
        uint32_t uvh = (dh + 1) / 2;
        for (uint32_t y = 0; y < uvh; y++) {
            memcpy(dst_uv + (size_t)(dy / 2 + y) * dst_stride + dx,
                   src_uv + (size_t)(sy / 2 + y) * src_stride + sx, (dw + 1u) & ~1u);
        }
    } else {
        uint64_t step_x = nearest_step(sw, dw);
        uint64_t step_y = nearest_step(sh, dh);
        for (uint32_t y = 0; y < dh; y++) {
            uint32_t ry = sy + (uint32_t)(((uint64_t)y * step_y) >> 32);
            const uint8_t *py = src_y + (size_t)ry * src_stride;
            uint8_t *pdy = dst_y + (size_t)(dy + y) * dst_stride + dx;
            uint64_t ax = 0;
            for (uint32_t x = 0; x < dw; x++, ax += step_x) {
                pdy[x] = py[sx + (ax >> 32)];
            }
        }
        uint32_t uvh = (dh + 1) / 2;
        uint32_t uvw = (dw + 1) / 2;
        for (uint32_t y = 0; y < uvh; y++) {
            uint32_t ry = (sy + (uint32_t)(((uint64_t)(y * 2) * step_y) >> 32)) >> 1;
            const uint8_t *puv = src_uv + (size_t)ry * src_stride;
            uint8_t *pduv = dst_uv + (size_t)(dy / 2 + y) * dst_stride + (dx & ~1u);
            uint64_t ax = 0;
            for (uint32_t x = 0; x < uvw; x++, ax += step_x * 2) {
                uint32_t rx = (sx + (ax >> 32)) & ~1u;
                pduv[x * 2] = puv[rx];
                pduv[x * 2 + 1] = puv[rx + 1];
            }
        }
    }

    /* Replicate bottom edge rows if padded (e.g., 360 -> 368 macroblock alignment) */
    if (dy + dh < dst_h && dh > 0) {
        const uint8_t *last_y = dst_y + (size_t)(dy + dh - 1) * dst_stride;
        for (uint32_t y = dy + dh; y < dst_h; y++) {
            memcpy(dst_y + (size_t)y * dst_stride, last_y, dst_w);
        }
        uint32_t last_uv_row = (dy + dh + 1) / 2 - 1;
        const uint8_t *last_uv = dst_uv + (size_t)last_uv_row * dst_stride;
        for (uint32_t y = last_uv_row + 1; y < (dst_h + 1) / 2; y++) {
            memcpy(dst_uv + (size_t)y * dst_stride, last_uv, dst_w);
        }
    }
}

/* P010 -> NV12 (8-bit tone/bit-depth drop) */
static void p010_to_nv12(const uint8_t *src_y, uint32_t src_stride, const uint8_t *src_uv,
                         uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh,
                         uint8_t *dst_y, uint32_t dst_stride, uint8_t *dst_uv,
                         uint32_t dx, uint32_t dy, uint32_t dw, uint32_t dh) {
    uint64_t step_x = nearest_step(sw, dw);
    uint64_t step_y = nearest_step(sh, dh);
    for (uint32_t y = 0; y < dh; y++) {
        uint32_t ry = sy + (uint32_t)(((uint64_t)y * step_y) >> 32);
        const uint16_t *py = (const uint16_t *)(src_y + (size_t)ry * src_stride);
        uint8_t *pdy = dst_y + (size_t)(dy + y) * dst_stride + dx;
        if (sw == dw && sx == 0) {
            uint32_t x = 0;
            for (; x + 8 <= dw; x += 8) {
                vst1_u8(pdy + x, vshrn_n_u16(vld1q_u16(py + x), 8));
            }
            for (; x < dw; x++) pdy[x] = (uint8_t)(py[x] >> 8);
        } else {
            uint64_t ax = 0;
            for (uint32_t x = 0; x < dw; x++, ax += step_x) {
                pdy[x] = (uint8_t)(py[sx + (ax >> 32)] >> 8);
            }
        }
    }
    uint32_t uvh = (dh + 1) / 2;
    uint32_t uvw = (dw + 1) / 2;
    for (uint32_t y = 0; y < uvh; y++) {
        uint32_t ry = (sy + (uint32_t)(((uint64_t)(y * 2) * step_y) >> 32)) >> 1;
        const uint16_t *puv = (const uint16_t *)(src_uv + (size_t)ry * src_stride);
        uint8_t *pduv = dst_uv + (size_t)(dy / 2 + y) * dst_stride + (dx & ~1u);
        uint64_t ax = 0;
        for (uint32_t x = 0; x < uvw; x++, ax += step_x * 2) {
            uint32_t rx = (sx + (ax >> 32)) & ~1u;
            pduv[x * 2] = (uint8_t)(puv[rx] >> 8);
            pduv[x * 2 + 1] = (uint8_t)(puv[rx + 1] >> 8);
        }
    }
}

/* RGB to Y'CbCr, Q14. The Y coefficients sum to the selected range
 * and the chroma rows sum to zero, including on neutral grey. */
typedef struct {
    int16_t y[3], u[3], v[3];
    int offset;
} RgbMatrix;

static RgbMatrix rgb_matrix(VAProcColorStandardType std, bool full) {
    if (std == VAProcColorStandardBT601) {
        if (full) return (RgbMatrix){{4899,9617,1868}, {-2765,-5427,8192}, {8192,-6860,-1332}, 0};
        return (RgbMatrix){{4207,8260,1604}, {-2428,-4768,7196}, {7196,-6026,-1170}, 16};
    }
    if (std == VAProcColorStandardBT2020) {
        if (full) return (RgbMatrix){{4304,11108,972}, {-2288,-5904,8192}, {8192,-7533,-659}, 0};
        return (RgbMatrix){{3696,9541,834}, {-2010,-5186,7196}, {7196,-6617,-579}, 16};
    }
    if (full) return (RgbMatrix){{3483,11718,1183}, {-1877,-6315,8192}, {8192,-7441,-751}, 0};
    return (RgbMatrix){{2991,10064,1016}, {-1649,-5547,7196}, {7196,-6536,-660}, 16};
}

static inline int32x4_t dot4(const int16_t c[3], int offset,
                             int16x4_t r, int16x4_t g, int16x4_t b) {
    int32x4_t x = vmlal_n_s16(vdupq_n_s32(offset), r, c[0]);
    x = vmlal_n_s16(x, g, c[1]);
    return vmlal_n_s16(x, b, c[2]);
}

static inline int16x8_t expand8(uint8x8_t x) {
    return vreinterpretq_s16_u16(vmovl_u8(x));
}

static inline uint8x8_t luma8(const RgbMatrix *m, const uint8x8x4_t *pixels, const RGBLayout *f) {
    int16x8_t r = expand8(pixels->val[f->r]);
    int16x8_t g = expand8(pixels->val[f->g]);
    int16x8_t b = expand8(pixels->val[f->b]);
    int32x4_t lo = dot4(m->y, m->offset << 14, vget_low_s16(r), vget_low_s16(g), vget_low_s16(b));
    int32x4_t hi = dot4(m->y, m->offset << 14, vget_high_s16(r), vget_high_s16(g), vget_high_s16(b));
    return vqmovn_u16(vcombine_u16(vqrshrun_n_s32(lo, 14), vqrshrun_n_s32(hi, 14)));
}

static inline int16x4_t sum_2x2(uint8x8_t a, uint8x8_t b) {
    return vreinterpret_s16_u16(vpadal_u8(vpaddl_u8(a), b));
}

static inline int dot(const int16_t c[3], int r, int g, int b) {
    return c[0] * r + c[1] * g + c[2] * b;
}

/* Compute U and V from the whole 2x2 footprint before rounding, with
 * edge replication for the last column or row of an odd rectangle. */
static void rgb32_to_nv12(const uint8_t *src, uint32_t src_stride, const RGBLayout *f,
                          uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh,
                          uint8_t *dst_y, uint32_t dst_stride, uint8_t *dst_uv,
                          uint32_t dx, uint32_t dy, uint32_t dw, uint32_t dh,
                          RgbMatrix m) {
    uint64_t step_x = nearest_step(sw, dw), step_y = nearest_step(sh, dh);
    for (uint32_t y = 0; y < dh; y += 2) {
        uint32_t y1 = y + 1 < dh ? y + 1 : y;
        const uint8_t *a = src + (size_t)(sy + (y * step_y >> 32)) * src_stride + 4 * sx;
        const uint8_t *b = src + (size_t)(sy + (y1 * step_y >> 32)) * src_stride + 4 * sx;
        uint8_t *ya = dst_y + (size_t)(dy + y) * dst_stride + dx;
        uint8_t *yb = dst_y + (size_t)(dy + y1) * dst_stride + dx;
        uint8_t *uv = dst_uv + (size_t)((dy + y) / 2) * dst_stride + dx;
        uint32_t x = 0;
        if (sw == dw) {
            for (; x + 8 <= dw; x += 8) {
                uint8x8x4_t pa = vld4_u8(a + x * 4);
                uint8x8x4_t pb = vld4_u8(b + x * 4);
                vst1_u8(ya + x, luma8(&m, &pa, f));
                vst1_u8(yb + x, luma8(&m, &pb, f));
                int16x4_t r = sum_2x2(pa.val[f->r], pb.val[f->r]);
                int16x4_t g = sum_2x2(pa.val[f->g], pb.val[f->g]);
                int16x4_t bl = sum_2x2(pa.val[f->b], pb.val[f->b]);
                int32x4_t u = dot4(m.u, 128 << 16, r, g, bl);
                int32x4_t v = dot4(m.v, 128 << 16, r, g, bl);
                uint16x4x2_t z = vzip_u16(vqrshrun_n_s32(u, 16), vqrshrun_n_s32(v, 16));
                vst1_u8(uv + x, vqmovn_u16(vcombine_u16(z.val[0], z.val[1])));
            }
        }
        for (; x < dw; x += 2) {
            int r = 0, g = 0, bl = 0;
            for (unsigned j = 0; j < 2; ++j) {
                unsigned col = x + j < dw ? x + j : x;
                unsigned off = 4 * (col * step_x >> 32);
                const uint8_t *p = a + off, *q = b + off;
                ya[col] = clamp_u8(m.offset + ((dot(m.y, p[f->r], p[f->g], p[f->b]) + 8192) >> 14));
                yb[col] = clamp_u8(m.offset + ((dot(m.y, q[f->r], q[f->g], q[f->b]) + 8192) >> 14));
                r += p[f->r] + q[f->r];
                g += p[f->g] + q[f->g];
                bl += p[f->b] + q[f->b];
            }
            uv[x] = clamp_u8(128 + ((dot(m.u, r, g, bl) + 32768) >> 16));
            uv[x + 1] = clamp_u8(128 + ((dot(m.v, r, g, bl) + 32768) >> 16));
        }
    }
}

void mojito_convert_rgb(const uint8_t *src, uint32_t src_stride, const RGBLayout *from,
                        uint32_t sw, uint32_t sh, uint8_t *dst, uint32_t dst_stride,
                        const RGBLayout *to, uint32_t dw, uint32_t dh) {
    uint64_t step_x = nearest_step(sw, dw), step_y = nearest_step(sh, dh);
    bool opaque = !from->alpha || !to->alpha;
    for (uint32_t y = 0; y < dh; ++y) {
        const uint8_t *s = src + (size_t)(y * step_y >> 32) * src_stride;
        uint8_t *d = dst + (size_t)y * dst_stride;
        if (sw == dw && from == to) {
            memcpy(d, s, dw * 4);
            continue;
        }
        for (uint32_t x = 0; x < dw; ++x) {
            const uint8_t *p = s + (x * step_x >> 32) * 4;
            d[4*x + to->r] = p[from->r];
            d[4*x + to->g] = p[from->g];
            d[4*x + to->b] = p[from->b];
            d[4*x + to->a] = opaque ? 255 : p[from->a];
        }
    }
}

/* I420 / YV12 -> NV12 */
static void i420_to_nv12(const uint8_t *src, uint32_t src_stride, uint32_t u_off, uint32_t v_off,
                         uint32_t uv_stride, bool is_yv12,
                         uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh,
                         uint8_t *dst_y, uint32_t dst_stride, uint8_t *dst_uv,
                         uint32_t dx, uint32_t dy, uint32_t dw, uint32_t dh) {
    const uint8_t *su = src + (is_yv12 ? v_off : u_off);
    const uint8_t *sv = src + (is_yv12 ? u_off : v_off);
    for (uint32_t y = 0; y < dh; ++y) {
        const uint8_t *in = src + (size_t)(sy + y * sh / dh) * src_stride + sx;
        uint8_t *out = dst_y + (size_t)(dy + y) * dst_stride + dx;
        if (sw == dw) memcpy(out, in, dw);
        else {
            uint64_t step = nearest_step(sw, dw);
            for (uint32_t x = 0; x < dw; ++x) out[x] = in[x * step >> 32];
        }
    }
    uint32_t ih = (sh + 1) / 2, iw = (sw + 1) / 2;
    uint32_t oh = (dh + 1) / 2, ow = (dw + 1) / 2;
    uint64_t step = nearest_step(iw, ow);
    for (uint32_t y = 0; y < oh; ++y) {
        size_t offset = (size_t)(sy / 2 + y * ih / oh) * uv_stride + sx / 2;
        const uint8_t *pu = su + offset, *pv = sv + offset;
        uint8_t *pd = dst_uv + (size_t)(dy / 2 + y) * dst_stride + dx;
        uint32_t x = 0;
        if (iw == ow) {
            for (; x + 8 <= ow; x += 8) {
                uint8x8x2_t uv = {{ vld1_u8(pu + x), vld1_u8(pv + x) }};
                vst2_u8(pd + x * 2, uv);
            }
        }
        for (; x < ow; ++x) {
            pd[x * 2] = pu[x * step >> 32];
            pd[x * 2 + 1] = pv[x * step >> 32];
        }
    }
}

/* Fast ARM64 NEON 1:1 P010 -> NV12 (high 8 bits of each 16-bit sample) */
void mojito_p010_to_nv12_planes(const uint8_t *src_y, uint32_t src_stride, const uint8_t *src_uv,
                               uint8_t *dst_y, uint32_t dst_stride, uint8_t *dst_uv,
                               uint32_t w, uint32_t h) {
    for (uint32_t y = 0; y < h; y++) {
        const uint16_t *py = (const uint16_t *)(src_y + (size_t)y * src_stride);
        uint8_t *pd = dst_y + (size_t)y * dst_stride;
        uint32_t x = 0;
        for (; x + 16 <= w; x += 16) {
            uint8x8_t lo = vshrn_n_u16(vld1q_u16(py + x), 8);
            uint8x8_t hi = vshrn_n_u16(vld1q_u16(py + x + 8), 8);
            vst1q_u8(pd + x, vcombine_u8(lo, hi));
        }
        for (; x + 8 <= w; x += 8) {
            vst1_u8(pd + x, vshrn_n_u16(vld1q_u16(py + x), 8));
        }
        for (; x < w; x++) pd[x] = (uint8_t)(py[x] >> 8);
    }
    uint32_t uvh = (h + 1) / 2;
    uint32_t uvw_bytes = (w + 1) & ~1u;
    for (uint32_t y = 0; y < uvh; y++) {
        const uint16_t *puv = (const uint16_t *)(src_uv + (size_t)y * src_stride);
        uint8_t *pd = dst_uv + (size_t)y * dst_stride;
        uint32_t x = 0;
        for (; x + 16 <= uvw_bytes; x += 16) {
            uint8x8_t lo = vshrn_n_u16(vld1q_u16(puv + x), 8);
            uint8x8_t hi = vshrn_n_u16(vld1q_u16(puv + x + 8), 8);
            vst1q_u8(pd + x, vcombine_u8(lo, hi));
        }
        for (; x + 8 <= uvw_bytes; x += 8) {
            vst1_u8(pd + x, vshrn_n_u16(vld1q_u16(puv + x), 8));
        }
        for (; x < uvw_bytes; x++) pd[x] = (uint8_t)(puv[x] >> 8);
    }
}

/* Treat a UV pair as one unit. Transpose 16 bytes per row in registers,
 * writing groups of four tiles to cover a full output cache line. */
static inline void transpose_4x4(const uint8_t *s, ptrdiff_t ds, uint8_t *d, ptrdiff_t dd) {
    uint32x4x2_t a = vtrnq_u32(vreinterpretq_u32_u8(vld1q_u8(s)),
                              vreinterpretq_u32_u8(vld1q_u8(s + ds)));
    uint32x4x2_t b = vtrnq_u32(vreinterpretq_u32_u8(vld1q_u8(s + ds * 2)),
                              vreinterpretq_u32_u8(vld1q_u8(s + ds * 3)));
#pragma GCC unroll 2
    for (int i = 0; i < 2; ++i) {
        uint64x2_t x = vreinterpretq_u64_u32(a.val[i]);
        uint64x2_t y = vreinterpretq_u64_u32(b.val[i]);
        vst1q_u8(d + dd * i, vreinterpretq_u8_u64(vtrn1q_u64(x, y)));
        vst1q_u8(d + dd * (i + 2), vreinterpretq_u8_u64(vtrn2q_u64(x, y)));
    }
}

static inline void transpose_8x8(const uint8_t *s, ptrdiff_t ds, uint8_t *d, ptrdiff_t dd) {
    uint16x8x2_t rows[4];
#pragma GCC unroll 4
    for (int i = 0; i < 4; ++i)
        rows[i] = vtrnq_u16(vreinterpretq_u16_u8(vld1q_u8(s + ds * (2 * i))),
                           vreinterpretq_u16_u8(vld1q_u8(s + ds * (2 * i + 1))));
#pragma GCC unroll 2
    for (int i = 0; i < 2; ++i) {
        uint32x4x2_t a = vtrnq_u32(vreinterpretq_u32_u16(rows[0].val[i]),
                                   vreinterpretq_u32_u16(rows[1].val[i]));
        uint32x4x2_t b = vtrnq_u32(vreinterpretq_u32_u16(rows[2].val[i]),
                                   vreinterpretq_u32_u16(rows[3].val[i]));
#pragma GCC unroll 2
        for (int j = 0; j < 2; ++j) {
            uint64x2_t x = vreinterpretq_u64_u32(a.val[j]);
            uint64x2_t y = vreinterpretq_u64_u32(b.val[j]);
            int k = 2 * j + i;
            vst1q_u8(d + dd * k, vreinterpretq_u8_u64(vtrn1q_u64(x, y)));
            vst1q_u8(d + dd * (k + 4), vreinterpretq_u8_u64(vtrn2q_u64(x, y)));
        }
    }
}

static inline __attribute__((always_inline))
void transpose_plane(const uint8_t *s, ptrdiff_t ds, uint8_t *d, ptrdiff_t dd,
                     unsigned w, unsigned h, unsigned bytes) {
    const unsigned tile = 16 / bytes;
    const unsigned full_w = w - w % tile;
    const unsigned full_h = h - h % tile;
    for (unsigned ty = 0; ty < full_h; ty += 4 * tile) {
        unsigned stop = ty + 4 * tile < full_h ? ty + 4 * tile : full_h;
        for (unsigned x = 0; x < full_w; x += tile) {
            for (unsigned y = ty; y < stop; y += tile) {
                const uint8_t *a = s + ds * y + x * bytes;
                uint8_t *b = d + dd * x + y * bytes;
                if (bytes == 2) transpose_8x8(a, ds, b, dd);
                else transpose_4x4(a, ds, b, dd);
            }
        }
    }
    for (unsigned x = full_w; x < w; ++x)
        for (unsigned y = 0; y < full_h; ++y)
            memcpy(d + dd * x + y * bytes, s + ds * y + x * bytes, bytes);
    for (unsigned y = full_h; y < h; ++y)
        for (unsigned x = 0; x < w; ++x)
            memcpy(d + dd * x + y * bytes, s + ds * y + x * bytes, bytes);
}

/* Reverse the order of complete pixels, never the two channels in a
 * chroma sample or the bytes of a P010 word. */
static void reverse_plane(const uint8_t *s, ptrdiff_t ds, uint8_t *d, ptrdiff_t dd,
                          unsigned w, unsigned h, unsigned bytes) {
    static const uint8_t order[3][16] = {
        {15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0},
        {14, 15, 12, 13, 10, 11, 8, 9, 6, 7, 4, 5, 2, 3, 0, 1},
        {12, 13, 14, 15, 8, 9, 10, 11, 4, 5, 6, 7, 0, 1, 2, 3},
    };
    uint8x16_t index = vld1q_u8(order[bytes >> 1]);
    unsigned size = w * bytes;
    for (unsigned y = 0; y < h; ++y) {
        const uint8_t *src = s + ds * y;
        uint8_t *dst = d + dd * (h - 1 - y);
        unsigned i = 0;
        for (; i + 16 <= size; i += 16)
            vst1q_u8(dst + size - i - 16, vqtbl1q_u8(vld1q_u8(src + i), index));
        for (; i < size; i += bytes)
            memcpy(dst + size - i - bytes, src + i, bytes);
    }
}

/* VA rotates clockwise and then mirrors the result. Express horizontal
 * mirroring as a half turn followed by a negative destination stride.
 * A UV pair is one pixel, preserving component order and P010 precision. */
static void transform_plane(const uint8_t *in, uint32_t pitch, uint8_t *out, int step,
                            uint32_t w, uint32_t h, unsigned bytes, unsigned rotation,
                            unsigned mirror) {
    if (mirror == VA_MIRROR_HORIZONTAL) rotation ^= VA_ROTATION_180;
    if (mirror != VA_MIRROR_NONE) {
        out += (size_t)((rotation & 1 ? w : h) - 1) * step;
        step = -step;
    }
    if (rotation == VA_ROTATION_NONE) {
        for (unsigned y = 0; y < h; ++y)
            memcpy(out + (ptrdiff_t)y * step, in + (size_t)y * pitch, w * bytes);
        return;
    }
    if (rotation == VA_ROTATION_180) {
        reverse_plane(in, pitch, out, step, w, h, bytes);
        return;
    }
    if (bytes == 1 && rotate_plane && !rotate_plane(in, pitch, out, step, w, h, rotation * 90))
        return;
    ptrdiff_t ds = pitch;
    if (rotation == VA_ROTATION_90) {
        in += (h - 1) * ds;
        ds = -ds;
    } else {
        out += (ptrdiff_t)(w - 1) * step;
        step = -step;
    }
    if (bytes == 2) transpose_plane(in, ds, out, step, w, h, 2);
    else if (bytes == 4) transpose_plane(in, ds, out, step, w, h, 4);
    else {
        /* Byte-plane fallback when libyuv is unavailable. */
        for (uint32_t y = 0; y < h; ++y)
            for (uint32_t x = 0; x < w; ++x)
                out[(ptrdiff_t)x * step + y] = in[ds * y + x];
    }
}

static bool fits_plane(size_t start, uint32_t pitch, uint32_t width, uint32_t height,
                       uint32_t bytes, size_t limit) {
    return pitch && pitch <= INT32_MAX && width && height &&
           (uint64_t)width * bytes <= pitch &&
           start + (uint64_t)(height - 1) * pitch + (uint64_t)width * bytes <= limit;
}

static bool transform(const MojitoSurface *src, const uint8_t *in, uint32_t sx, uint32_t sy,
                      uint32_t w, uint32_t h, const MojitoSurface *dst, uint8_t *out,
                      uint32_t dx, uint32_t dy, unsigned rotation, unsigned mirror) {
    const bool rgb = rgb_layout(src->fourcc) != NULL;
    const bool planar = src->fourcc == VA_FOURCC_I420 || src->fourcc == VA_FOURCC_YV12;
    const unsigned planes = rgb ? 1 : planar ? 3 : 2;
    const unsigned sample = rgb ? 4 : src->fourcc == VA_FOURCC_P010 ? 2 : 1;
    if (!rgb && !planar && src->fourcc != VA_FOURCC_NV12 && src->fourcc != VA_FOURCC_P010)
        return false;

    pthread_once(&yuv_once, load_yuv);
    for (unsigned i = 0; i < planes; ++i) {
        unsigned shift = i != 0;
        unsigned bytes = i && !planar ? sample * 2 : sample;
        uint32_t pw = (w + shift) >> shift, ph = (h + shift) >> shift;
        uint32_t ip = src->stride >> (planar && i), op = dst->stride >> (planar && i);
        size_t a = (i ? src->uv_offset : 0) + (size_t)(sy >> shift) * ip + (sx >> shift) * bytes;
        size_t b = (i ? dst->uv_offset : 0) + (size_t)(dy >> shift) * op + (dx >> shift) * bytes;
        if (i == 2) {
            a += (size_t)(((src->aligned_h ? src->aligned_h : src->height) + 1) / 2) * ip;
            b += (size_t)(((dst->aligned_h ? dst->aligned_h : dst->height) + 1) / 2) * op;
        }
        uint32_t ow = rotation & 1 ? ph : pw, oh = rotation & 1 ? pw : ph;
        if (!fits_plane(a, ip, pw, ph, bytes, src->dmabuf_size) ||
            !fits_plane(b, op, ow, oh, bytes, dst->dmabuf_size))
            return false;
        transform_plane(in + a, ip, out + b, op, pw, ph, bytes, rotation, mirror);
    }
    return true;
}

static bool convert(const MojitoSurface *src, const uint8_t *src_map, uint32_t sx, uint32_t sy,
                    uint32_t sw, uint32_t sh, MojitoSurface *dst, uint8_t *dst_map, uint32_t dx,
                    uint32_t dy, uint32_t dw, uint32_t dh, const VAProcPipelineParameterBuffer *param) {
    uint32_t dst_w = dst->width, dst_h = dst->height;
    VAProcColorStandardType input = param ?
        color_matrix(param->surface_color_standard, &param->input_color_properties) : VAProcColorStandardBT709;
    YuvMatrix mat = get_yuv_matrix(input, param && param->input_color_properties.color_range == VA_SOURCE_RANGE_FULL);
    const RGBLayout *from = rgb_layout(src->fourcc), *to = rgb_layout(dst->fourcc);

    bool ok = true;
    uint32_t sf = src->fourcc;
    uint32_t df = dst->fourcc;

    if ((sf == VA_FOURCC_NV12 || sf == VA_FOURCC_P010) && to) {
        const uint8_t *sy_ptr = src_map;
        const uint8_t *suv_ptr = src_map + src->uv_offset;
        uint8_t *out = dst_map + (size_t)dy * dst->stride + dx * 4;
        unsigned scale = dw / sw;
        if (!((sx | sy) & 1) && sw == dw && sh == dh) {
            unsigned off = sx * (sf == VA_FOURCC_P010 ? 2 : 1);
            sy_ptr += (size_t)sy * src->stride + off;
            suv_ptr += (size_t)(sy / 2) * src->stride + off;
            if (sf == VA_FOURCC_NV12) {
                nv12_to_rgb32_1to1_neon(sy_ptr, src->stride, suv_ptr,
                                        out, dst->stride, to, dw, dh, mat);
            } else {
                p010_to_rgb32_1to1_neon(sy_ptr, src->stride, suv_ptr,
                                        out, dst->stride, to, dw, dh, mat);
            }
        } else if (!(sx & 1) && !(dst->stride & 3) && scale >= 2 && scale <= 4 &&
                   sw * scale == dw && sh * scale == dh) {
            repeat_rgb32(sy_ptr, suv_ptr, src->stride, sf == VA_FOURCC_P010, sx, sy, sw, sh,
                         out, dst->stride, to, scale, mat);
        } else {
            yuv_to_rgb32_scaled(sy_ptr, src->stride, suv_ptr, sf == VA_FOURCC_P010,
                                sx, sy, sw, sh, dst_map, dst->stride, to, dx, dy, dw, dh, mat);
        }
    } else if (sf == VA_FOURCC_NV12 && df == VA_FOURCC_NV12) {
        bool scaled = false;
        if ((sw != dw || sh != dh) && !(sx | sy | dx | dy) && dw == dst_w && dh == dst_h &&
            (!param || (param->filter_flags & VA_FILTER_SCALING_MASK) != VA_FILTER_SCALING_FAST)) {
            pthread_once(&yuv_once, load_yuv);
            scaled = scale_nv12 && scale_nv12(src_map, src->stride, src_map + src->uv_offset,
                                              src->stride, sw, sh, dst_map, dst->stride,
                                              dst_map + dst->uv_offset, dst->stride, dw, dh,
                                              2 /* kFilterBilinear */) == 0;
            if (scaled) mojito_va_trace("VPP libyuv scale %ux%u -> %ux%u", sw, sh, dw, dh);
        }
        if (!scaled)
            nv12_to_nv12(src_map, src->stride, src_map + src->uv_offset, sx, sy, sw, sh,
                         dst_map, dst->stride, dst_map + dst->uv_offset, dst_w, dst_h, dx, dy, dw, dh);
    } else if ((sf == VA_FOURCC_P010 || sf == VA_FOURCC_NV12) && df == VA_FOURCC_P010) {
        to_p010(src_map, src, sx, sy, sw, sh, dst_map, dst, dx, dy, dw, dh);
    } else if (sf == VA_FOURCC_P010 && df == VA_FOURCC_NV12) {
        if (sw == dw && sh == dh && !((sx | sy) & 1)) {
            mojito_p010_to_nv12_planes(src_map + (size_t)sy * src->stride + sx * 2, src->stride,
                                       src_map + src->uv_offset + (size_t)(sy / 2) * src->stride + sx * 2,
                                       dst_map + (size_t)dy * dst->stride + dx, dst->stride,
                                       dst_map + dst->uv_offset + (size_t)(dy / 2) * dst->stride + dx, dw, dh);
        } else {
            p010_to_nv12(src_map, src->stride, src_map + src->uv_offset, sx, sy, sw, sh,
                         dst_map, dst->stride, dst_map + dst->uv_offset, dx, dy, dw, dh);
        }
    } else if (from && df == VA_FOURCC_NV12) {
        VAProcColorStandardType output = param ?
            color_matrix(param->output_color_standard, &param->output_color_properties) : VAProcColorStandardBT709;
        bool full = param && param->output_color_properties.color_range == VA_SOURCE_RANGE_FULL;
        rgb32_to_nv12(src_map, src->stride, from, sx, sy, sw, sh,
                      dst_map, dst->stride, dst_map + dst->uv_offset, dx, dy, dw, dh,
                      rgb_matrix(output, full));
    } else if ((sf == VA_FOURCC_I420 || sf == VA_FOURCC_YV12) && df == VA_FOURCC_NV12) {
        uint32_t uvs = src->stride / 2;
        uint32_t u_off = src->uv_offset;
        uint32_t v_off = u_off + uvs * (((src->aligned_h ? src->aligned_h : src->height) + 1) / 2);
        i420_to_nv12(src_map, src->stride, u_off, v_off, uvs, sf == VA_FOURCC_YV12,
                     sx, sy, sw, sh, dst_map, dst->stride, dst_map + dst->uv_offset, dx, dy, dw, dh);
    } else if (from && to) {
        mojito_convert_rgb(src_map + (size_t)sy * src->stride + sx * 4, src->stride, from, sw, sh,
                    dst_map + (size_t)dy * dst->stride + dx * 4, dst->stride, to, dw, dh);
    } else {
        mojito_va_log("VPP unsupported conversion %.4s -> %.4s", (char *)&sf, (char *)&df);
        ok = false;
    }
    return ok;
}

bool mojito_vpp_process(MojitoSurface *src, MojitoSurface *dst,
                       const VAProcPipelineParameterBuffer *param, MojitoDriver *presentation) {
    if (!src || !dst || src->dmabuf_fd < 0 || dst->dmabuf_fd < 0) return false;
    if (!src->dmabuf_size || !dst->dmabuf_size || src->dmabuf_fd == dst->dmabuf_fd ||
        (src->dmabuf_ino && src->dmabuf_ino == dst->dmabuf_ino)) return false;

    uint32_t src_w = src->crop_w ? src->crop_w : src->width;
    uint32_t src_h = src->crop_h ? src->crop_h : src->height;
    uint32_t dst_w = dst->width;
    uint32_t dst_h = dst->height;

    uint32_t sx = 0, sy = 0, sw = src_w, sh = src_h;
    if (param && param->surface_region) {
        sx = param->surface_region->x >= 0 ? (uint32_t)param->surface_region->x : 0;
        sy = param->surface_region->y >= 0 ? (uint32_t)param->surface_region->y : 0;
        if (param->surface_region->width > 0) sw = param->surface_region->width;
        if (param->surface_region->height > 0) sh = param->surface_region->height;
    }
    if (sx >= src->width) sx = 0;
    if (sy >= src->height) sy = 0;
    if (sx + sw > src->width) sw = src->width - sx;
    if (sy + sh > src->height) sh = src->height - sy;

    uint32_t dx = 0, dy = 0, dw = dst_w, dh = dst_h;
    if (param && param->output_region) {
        dx = param->output_region->x >= 0 ? (uint32_t)param->output_region->x : 0;
        dy = param->output_region->y >= 0 ? (uint32_t)param->output_region->y : 0;
        if (param->output_region->width > 0) dw = param->output_region->width;
        if (param->output_region->height > 0) dh = param->output_region->height;
    }
    if (dx >= dst_w) dx = 0;
    if (dy >= dst_h) dy = 0;
    if (dx + dw > dst_w) dw = dst_w - dx;
    if (dy + dh > dst_h) dh = dst_h - dy;
    if (!dw || !dh || !sw || !sh) return false;
    if (!rgb_layout(dst->fourcc) && ((dx | dy) & 1)) return false;

    uint8_t *src_map = (uint8_t *)mmap(NULL, src->dmabuf_size, PROT_READ, MAP_SHARED, src->dmabuf_fd, 0);
    if (src_map == MAP_FAILED) return false;
    uint8_t *dst_map = (uint8_t *)mmap(NULL, dst->dmabuf_size, PROT_READ | PROT_WRITE, MAP_SHARED, dst->dmabuf_fd, 0);
    if (dst_map == MAP_FAILED) {
        munmap(src_map, src->dmabuf_size);
        return false;
    }

    mojito_dmabuf_sync(src->dmabuf_fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
    mojito_dmabuf_sync(dst->dmabuf_fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);

    bool ok;
    if (param && (param->rotation_state || param->mirror_state)) {
        const unsigned rot = param->rotation_state, mirror = param->mirror_state;
        const uint32_t tw = rot & 1 ? sh : sw, th = rot & 1 ? sw : sh;
        if (rot > VA_ROTATION_270 || mirror > VA_MIRROR_VERTICAL || presentation) {
            ok = false;
        } else if (tw == dw && th == dh && src->fourcc == dst->fourcc) {
            ok = transform(src, src_map, sx, sy, sw, sh, dst, dst_map, dx, dy, rot, mirror);
        } else {
            /* For a combined operation the input is transformed before
             * scaling or color conversion. Pure transforms need no scratch. */
            const unsigned bytes = rgb_layout(src->fourcc) ? 4 : src->fourcc == VA_FOURCC_P010 ? 2 : 1;
            uint32_t pitch = (tw * bytes + 63) & ~63u;
            uint64_t size = (uint64_t)pitch * (th + (bytes == 4 ? 0 : (th + 1) / 2));
            MojitoSurface tmp = { .fourcc = src->fourcc, .width = tw, .height = th,
                                  .stride = pitch, .uv_offset = pitch * th,
                                  .aligned_h = th, .dmabuf_size = (uint32_t)size };
            uint8_t *buf = size <= UINT32_MAX ? calloc(1, size) : NULL;
            ok = buf && transform(src, src_map, sx, sy, sw, sh, &tmp, buf, 0, 0, rot, mirror) &&
                 convert(&tmp, buf, 0, 0, tw, th, dst, dst_map, dx, dy, dw, dh, param);
            free(buf);
        }
        if (ok) mojito_va_trace("VPP CPU transform rotation=%u mirror=%u %ux%u -> %ux%u",
                                rot, mirror, sw, sh, dw, dh);
    } else {
        ok = convert(src, src_map, sx, sy, sw, sh, dst, dst_map, dx, dy, dw, dh, param);
    }

    if (ok && presentation)
        ok = mojito_composite(presentation, src, *param->surface_region, dst_map, dst->stride, dw, dh);

    mojito_dmabuf_sync(dst->dmabuf_fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
    munmap(dst_map, dst->dmabuf_size);
    mojito_dmabuf_sync(src->dmabuf_fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
    munmap(src_map, src->dmabuf_size);

    if (ok) {
        dst->crop_w = dw;
        dst->crop_h = dh;
    }
    return ok;
}
