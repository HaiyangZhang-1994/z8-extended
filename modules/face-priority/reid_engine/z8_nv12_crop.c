/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Nikon Z8 LiveView Layer 0 NV12 -> 64x64x4 INT8 (RGB0) Pure-Integer Cropper
 *
 * Designed for Nikon Z8 EXPEED 7 EL1 RTOS (CPU1 prio-30 worker):
 *   - Compiles cleanly with -mgeneral-regs-only -mstrict-align (0 FP, 0 SIMD!)
 *   - Strict byte-level loads from y_plane / uv_plane: safe directly on uncached
 *     DMA NV12 surfaces (y_raw / uv_raw = y_raw + 0x12C000) under SCTLR_EL1.A == 1.
 *   - Expands detected FaceInd box by +20% into a square crop, optionally performs
 *     pure-integer Q12 2-eye horizontal roll alignment (no sinf/cosf/atan2f!),
 *     bilinearly interpolates Y + interleaved CbCr, and converts BT.601 YUV -> RGB
 *     in centered INT8 [-128..127] with 4th channel zero-padded for NEON alignment.
 */

#include "z8_reid_types.h"

static inline int32_t clamp_i32(int32_t v, int32_t lo, int32_t hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static uint32_t isqrt32(uint32_t n) {
    if (n == 0u) return 0u;
    uint32_t x = n;
    uint32_t y = (x + 1u) >> 1;
    while (y < x) {
        x = y;
        y = (x + n / x) >> 1;
    }
    return x;
}

/* Sample NV12 luma Y with bilinear interpolation at fixed-point Q8 (sx_q8, sy_q8) */
static inline int32_t sample_y_bilinear_q8(
    const uint8_t *y_plane,
    int32_t max_x,
    int32_t max_y,
    int32_t y_stride,
    int32_t sx_q8,
    int32_t sy_q8
) {
    int32_t ix = sx_q8 >> 8;
    int32_t iy = sy_q8 >> 8;
    int32_t fx = sx_q8 & 255;
    int32_t fy = sy_q8 & 255;

    int32_t x0 = clamp_i32(ix, 0, max_x);
    int32_t y0 = clamp_i32(iy, 0, max_y);
    int32_t x1 = clamp_i32(ix + 1, 0, max_x);
    int32_t y1 = clamp_i32(iy + 1, 0, max_y);

    const uint8_t *row0 = y_plane + (size_t)y0 * (size_t)y_stride;
    const uint8_t *row1 = y_plane + (size_t)y1 * (size_t)y_stride;

    int32_t p00 = (int32_t)row0[x0];
    int32_t p10 = (int32_t)row0[x1];
    int32_t p01 = (int32_t)row1[x0];
    int32_t p11 = (int32_t)row1[x1];

    int32_t top = p00 * (256 - fx) + p10 * fx;
    int32_t bot = p01 * (256 - fx) + p11 * fx;
    return (top * (256 - fy) + bot * fy + 32768) >> 16;
}

/* Sample interleaved NV12 (Cb, Cr) at full-res Q8 coords -> half-res bilinear */
static inline void sample_uv_bilinear_q8(
    const uint8_t *uv_plane,
    int32_t max_uv_x,
    int32_t max_uv_y,
    int32_t uv_stride,
    int32_t sx_q8,
    int32_t sy_q8,
    int32_t *out_cb,
    int32_t *out_cr
) {
    /* Map full-res pixel center to 4:2:0 chroma grid (divide by 2) */
    int32_t ux_q8 = (sx_q8 - 128) >> 1;
    int32_t uy_q8 = (sy_q8 - 128) >> 1;

    int32_t ix = ux_q8 >> 8;
    int32_t iy = uy_q8 >> 8;
    int32_t fx = ux_q8 & 255;
    int32_t fy = uy_q8 & 255;

    int32_t x0 = clamp_i32(ix, 0, max_uv_x);
    int32_t y0 = clamp_i32(iy, 0, max_uv_y);
    int32_t x1 = clamp_i32(ix + 1, 0, max_uv_x);
    int32_t y1 = clamp_i32(iy + 1, 0, max_uv_y);

    const uint8_t *r0 = uv_plane + (size_t)y0 * (size_t)uv_stride;
    const uint8_t *r1 = uv_plane + (size_t)y1 * (size_t)uv_stride;

    int32_t cb00 = (int32_t)r0[x0 * 2];
    int32_t cr00 = (int32_t)r0[x0 * 2 + 1];
    int32_t cb10 = (int32_t)r0[x1 * 2];
    int32_t cr10 = (int32_t)r0[x1 * 2 + 1];
    int32_t cb01 = (int32_t)r1[x0 * 2];
    int32_t cr01 = (int32_t)r1[x0 * 2 + 1];
    int32_t cb11 = (int32_t)r1[x1 * 2];
    int32_t cr11 = (int32_t)r1[x1 * 2 + 1];

    int32_t cb_top = cb00 * (256 - fx) + cb10 * fx;
    int32_t cb_bot = cb01 * (256 - fx) + cb11 * fx;
    int32_t cr_top = cr00 * (256 - fx) + cr10 * fx;
    int32_t cr_bot = cr01 * (256 - fx) + cr11 * fx;

    *out_cb = (cb_top * (256 - fy) + cb_bot * fy + 32768) >> 16;
    *out_cr = (cr_top * (256 - fy) + cr_bot * fy + 32768) >> 16;
}

int z8_nv12_crop_face_64x64_rgb0(
    const z8_nv12_frame_t    *frame,
    const z8_face_crop_req_t *req,
    int8_t                   *out_nhwc4
) {
    if (!frame || !req || !out_nhwc4 || !frame->y_plane || !frame->uv_plane) {
        return -1;
    }
    if (frame->width < 4u || frame->height < 4u ||
        frame->y_stride < frame->width || frame->uv_stride < frame->width) {
        return -2;
    }

    int32_t bw = req->x1 - req->x0;
    int32_t bh = req->y1 - req->y0;
    if (bw < 4 || bh < 4) {
        return -3;
    }

    /* Expand face bbox by +20% into a square crop centered at (cx, cy) */
    int32_t side = (bw > bh) ? bw : bh;
    side = (side * 6 + 2) / 5; /* 1.20x */
    if (side < 8) {
        side = 8;
    }
    int32_t cx_q8 = ((req->x0 + req->x1) << 7); /* (x0+x1)/2 in Q8 */
    int32_t cy_q8 = ((req->y0 + req->y1) << 7);

    /* Optional 2-eye horizontal roll alignment in pure Q12 fixed-point */
    int32_t cos_q12 = 4096;
    int32_t sin_q12 = 0;
    if (req->has_eyes) {
        /* Canonical left-to-right eye vector in image coordinates */
        int32_t ex0 = req->leye_x, ey0 = req->leye_y;
        int32_t ex1 = req->reye_x, ey1 = req->reye_y;
        if (ex1 < ex0) {
            int32_t tx = ex0; ex0 = ex1; ex1 = tx;
            int32_t ty = ey0; ey0 = ey1; ey1 = ty;
        }
        int32_t dx = ex1 - ex0;
        int32_t dy = ey1 - ey0;
        int32_t abs_dy = (dy < 0) ? -dy : dy;
        /* Only align plausible roll <= 45 deg and eye span >= 6 px */
        if (dx >= 6 && abs_dy <= dx) {
            uint32_t dist = isqrt32((uint32_t)(dx * dx + dy * dy));
            if (dist >= 6u) {
                cos_q12 = (int32_t)(((int64_t)dx * 4096LL) / (int64_t)dist);
                sin_q12 = (int32_t)(((int64_t)dy * 4096LL) / (int64_t)dist);
            }
        }
    }

    /* Step per output pixel in Q8 = (side << 8) / 64 = side << 2 */
    int32_t step_q8 = side << 2;
    int32_t step_cos_q8 = (int32_t)(((int64_t)step_q8 * (int64_t)cos_q12 + 2048) >> 12);
    int32_t step_sin_q8 = (int32_t)(((int64_t)step_q8 * (int64_t)sin_q12 + 2048) >> 12);

    int32_t max_x    = (int32_t)frame->width  - 1;
    int32_t max_y    = (int32_t)frame->height - 1;
    int32_t max_uv_x = (int32_t)(frame->width  >> 1) - 1;
    int32_t max_uv_y = (int32_t)(frame->height >> 1) - 1;
    int32_t y_stride  = (int32_t)frame->y_stride;
    int32_t uv_stride = (int32_t)frame->uv_stride;

    int8_t *dst = out_nhwc4;
    for (int32_t oy = 0; oy < (int32_t)Z8_REID_INPUT_H; ++oy) {
        /* Centered coordinate (oy - 31.5) * 2 = 2*oy - 63 */
        int32_t dy_half = (2 * oy) - 63;
        /* Base offset for row oy at ox = 0 (2*ox - 63 = -63) */
        int32_t row_x_q8 = cx_q8 - ((dy_half * step_sin_q8) >> 1) - ((63 * step_cos_q8) >> 1);
        int32_t row_y_q8 = cy_q8 + ((dy_half * step_cos_q8) >> 1) - ((63 * step_sin_q8) >> 1);

        int32_t sx_q8 = row_x_q8;
        int32_t sy_q8 = row_y_q8;

        for (int32_t ox = 0; ox < (int32_t)Z8_REID_INPUT_W; ++ox) {
            int32_t yv = sample_y_bilinear_q8(frame->y_plane, max_x, max_y, y_stride, sx_q8, sy_q8);
            int32_t cb = 128;
            int32_t cr = 128;
            sample_uv_bilinear_q8(frame->uv_plane, max_uv_x, max_uv_y, uv_stride, sx_q8, sy_q8, &cb, &cr);

            int32_t d = cb - 128;
            int32_t e = cr - 128;
            int32_t r = clamp_i32(yv + ((359 * e + 128) >> 8), 0, 255);
            int32_t g = clamp_i32(yv - ((88 * d + 183 * e + 128) >> 8), 0, 255);
            int32_t b = clamp_i32(yv + ((454 * d + 128) >> 8), 0, 255);

            dst[0] = (int8_t)(r - 128);
            dst[1] = (int8_t)(g - 128);
            dst[2] = (int8_t)(b - 128);
            dst[3] = 0;
            dst += 4;

            sx_q8 += step_cos_q8;
            sy_q8 += step_sin_q8;
        }
    }

    return 0;
}
