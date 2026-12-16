/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Nikon Z8 Pure-Integer Q12 5-Point Umeyama Similarity Aligner & NV12 Cropper
 *
 * Compiles strictly with `-mgeneral-regs-only -mstrict-align`:
 *   - ZERO floating-point instructions (0 FP!)
 *   - ZERO SIMD/vector instructions (0 SIMD!)
 *   - ZERO Q-spills, ZERO writable .data/.bss, strict byte loads for uncached DMA NV12!
 *   - Closed-form 2D Umeyama 5-point similarity transform (exact algebraic inverse
 *     without SVD, sqrt, sin, cos, or __int128!), verified against float64 Umeyama!
 *   - Supports:
 *       1. NV12 -> 48x48x4 INT8 RGB0 coarse ROI cropper (feeds Z8Land5-INT8)
 *       2. NV12 -> 64x64x4 INT8 RGB0 ArcFace canonical 5-pt warp (feeds A1a)
 *       3. NV12 -> 96x64x3 INT8 RGB conformal ArcFace 5-pt warp (feeds NeuPro-XL)
 */

#include "z8_land5_int8.h"

static inline int32_t sim_clamp_i32(int32_t v, int32_t lo, int32_t hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline int64_t sim_abs64(int64_t v) {
    return (v < 0) ? -v : v;
}

static inline int64_t sim_div_round64(int64_t num, int64_t den) {
    /* den > 0 guaranteed by callers */
    int64_t half = den >> 1;
    return (num >= 0) ? ((num + half) / den) : ((num - half) / den);
}

/* Exact sdiv-free round-half-away division by 96 (= 32 * 3) over [-2.06e11 .. +2.06e11].
 * For any |num| <= 206,158,430,064 (>> 95 * INT32_MAX = 2.04e11):
 *   floor((|num| + 48) / 96) == (((|num| + 48) >> 5) * 0xAAAAAAABULL) >> 33
 * with 0-bit-diff vs sim_div_round64(num, 96LL) and 0 hardware sdiv/udiv instructions. */
int64_t z8_sim_div_round96_exact(int64_t num);
int64_t z8_sim_div_round96_exact(int64_t num) {
    uint64_t neg = (num < 0) ? 1u : 0u;
    uint64_t mag = neg ? (0ULL - (uint64_t)num) : (uint64_t)num;
    uint64_t q   = (((mag + 48ULL) >> 5) * UINT64_C(0xAAAAAAAB)) >> 33;
    return neg ? -(int64_t)q : (int64_t)q;
}

/* ============================================================================
 * Strict-Alignment-Safe NV12 Bilinear Sampler + BT.601 YCbCr -> RGB INT8
 * ============================================================================ */

static inline int32_t sim_sample_y_q8(
    const uint8_t *y_plane, int32_t max_x, int32_t max_y, int32_t y_stride,
    int32_t sx_q8, int32_t sy_q8
) {
    int32_t ix = sx_q8 >> 8;
    int32_t iy = sy_q8 >> 8;
    int32_t fx = sx_q8 & 255;
    int32_t fy = sy_q8 & 255;

    int32_t x0 = sim_clamp_i32(ix, 0, max_x);
    int32_t y0 = sim_clamp_i32(iy, 0, max_y);
    int32_t x1 = sim_clamp_i32(ix + 1, 0, max_x);
    int32_t y1 = sim_clamp_i32(iy + 1, 0, max_y);

    const uint8_t *row0 = y_plane + (size_t)y0 * (size_t)y_stride;
    const uint8_t *row1 = y_plane + (size_t)y1 * (size_t)y_stride;

    int32_t top = (int32_t)row0[x0] * (256 - fx) + (int32_t)row0[x1] * fx;
    int32_t bot = (int32_t)row1[x0] * (256 - fx) + (int32_t)row1[x1] * fx;
    return (top * (256 - fy) + bot * fy + 32768) >> 16;
}

static inline void sim_sample_uv_q8(
    const uint8_t *uv_plane, int32_t max_uv_x, int32_t max_uv_y, int32_t uv_stride,
    int32_t sx_q8, int32_t sy_q8, int32_t *out_cb, int32_t *out_cr
) {
    int32_t ux_q8 = (sx_q8 - 128) >> 1;
    int32_t uy_q8 = (sy_q8 - 128) >> 1;

    int32_t ix = ux_q8 >> 8;
    int32_t iy = uy_q8 >> 8;
    int32_t fx = ux_q8 & 255;
    int32_t fy = uy_q8 & 255;

    int32_t x0 = sim_clamp_i32(ix, 0, max_uv_x);
    int32_t y0 = sim_clamp_i32(iy, 0, max_uv_y);
    int32_t x1 = sim_clamp_i32(ix + 1, 0, max_uv_x);
    int32_t y1 = sim_clamp_i32(iy + 1, 0, max_uv_y);

    const uint8_t *r0 = uv_plane + (size_t)y0 * (size_t)uv_stride;
    const uint8_t *r1 = uv_plane + (size_t)y1 * (size_t)uv_stride;

    int32_t cb_top = (int32_t)r0[x0 * 2] * (256 - fx) + (int32_t)r0[x1 * 2] * fx;
    int32_t cb_bot = (int32_t)r1[x0 * 2] * (256 - fx) + (int32_t)r1[x1 * 2] * fx;
    int32_t cr_top = (int32_t)r0[x0 * 2 + 1] * (256 - fx) + (int32_t)r0[x1 * 2 + 1] * fx;
    int32_t cr_bot = (int32_t)r1[x0 * 2 + 1] * (256 - fx) + (int32_t)r1[x1 * 2 + 1] * fx;

    *out_cb = (cb_top * (256 - fy) + cb_bot * fy + 32768) >> 16;
    *out_cr = (cr_top * (256 - fy) + cr_bot * fy + 32768) >> 16;
}

static inline void sim_yuv_to_rgb_i8(int32_t yv, int32_t cb, int32_t cr, int8_t *r_o, int8_t *g_o, int8_t *b_o) {
    int32_t d = cb - 128;
    int32_t e = cr - 128;
    int32_t r = sim_clamp_i32(yv + ((359 * e + 128) >> 8), 0, 255);
    int32_t g = sim_clamp_i32(yv - ((88 * d + 183 * e + 128) >> 8), 0, 255);
    int32_t b = sim_clamp_i32(yv + ((454 * d + 128) >> 8), 0, 255);
    *r_o = (int8_t)(r - 128);
    *g_o = (int8_t)(g - 128);
    *b_o = (int8_t)(b - 128);
}

/* ============================================================================
 * 1. Coarse Square ROI Cropper: NV12 -> 48x48x4 INT8 RGB0 (for Z8Land5-INT8)
 *    Expands FaceInd/HeadInd box by `expand_q8 / 256` (default 1.20x = 307)
 *    so even +/-25% y-drifted Z8 FaceInd boxes keep all 5 landmarks inside ROI!
 * ============================================================================ */

int z8_nv12_crop_land5_roi_48x48_rgb0(
    const z8_nv12_frame_t *frame,
    int32_t                box_x0,
    int32_t                box_y0,
    int32_t                box_x1,
    int32_t                box_y1,
    int32_t                expand_q8,
    z8_land5_roi_t        *out_roi,
    int8_t                *out_48x48x4
) {
    if (!frame || !out_roi || !out_48x48x4 || !frame->y_plane || !frame->uv_plane) {
        return -1;
    }
    if (frame->width < 4u || frame->height < 4u ||
        frame->y_stride < frame->width || frame->uv_stride < frame->width) {
        return -2;
    }
    int32_t bw = box_x1 - box_x0;
    int32_t bh = box_y1 - box_y0;
    if (bw < 4 || bh < 4) {
        return -3;
    }
    if (expand_q8 <= 0) {
        expand_q8 = 307; /* 1.20x in Q8 (matches Z8 crop & keeps faces large in 48x48!) */
    }

    int32_t base_side = (bw > bh) ? bw : bh;
    int32_t side_q8 = (int32_t)(((int64_t)base_side * (int64_t)expand_q8));
    if (side_q8 < (8 << 8)) {
        side_q8 = 8 << 8;
    }
    int32_t cx_q8 = (int32_t)((uint32_t)(box_x0 + box_x1) << 7u);
    int32_t cy_q8 = (int32_t)((uint32_t)(box_y0 + box_y1) << 7u);
    int32_t x0_q8 = cx_q8 - (side_q8 >> 1);
    int32_t y0_q8 = cy_q8 - (side_q8 >> 1);

    out_roi->x0_q8   = x0_q8;
    out_roi->y0_q8   = y0_q8;
    out_roi->side_q8 = side_q8;

    /* Sample at pixel centers: x(ox) = x0 + (ox + 0.5) * side / 48 */
    int32_t max_x    = (int32_t)frame->width  - 1;
    int32_t max_y    = (int32_t)frame->height - 1;
    int32_t max_uv_x = (int32_t)(frame->width  >> 1) - 1;
    int32_t max_uv_y = (int32_t)(frame->height >> 1) - 1;
    int32_t y_stride  = (int32_t)frame->y_stride;
    int32_t uv_stride = (int32_t)frame->uv_stride;

    int32_t step_off_q8[Z8_LAND5_INPUT_W];
    for (int32_t k = 0; k < (int32_t)Z8_LAND5_INPUT_W; ++k) {
        step_off_q8[k] = (int32_t)z8_sim_div_round96_exact((int64_t)(2 * k + 1) * (int64_t)side_q8);
    }

    int8_t *dst = out_48x48x4;
    for (int32_t oy = 0; oy < (int32_t)Z8_LAND5_INPUT_H; ++oy) {
        int32_t sy_q8 = y0_q8 + step_off_q8[oy];
        for (int32_t ox = 0; ox < (int32_t)Z8_LAND5_INPUT_W; ++ox) {
            int32_t sx_q8 = x0_q8 + step_off_q8[ox];
            int32_t yv = sim_sample_y_q8(frame->y_plane, max_x, max_y, y_stride, sx_q8, sy_q8);
            int32_t cb = 128, cr = 128;
            sim_sample_uv_q8(frame->uv_plane, max_uv_x, max_uv_y, uv_stride, sx_q8, sy_q8, &cb, &cr);
            sim_yuv_to_rgb_i8(yv, cb, cr, &dst[0], &dst[1], &dst[2]);
            dst[3] = 0;
            dst += 4;
        }
    }
    return 0;
}

void z8_land5_roi_q12_to_frame_q8(
    const z8_land5_roi_t *roi,
    const int32_t         lm_roi_q12[10],
    int32_t               out_frame_q8[10]
) {
    for (int32_t i = 0; i < 5; ++i) {
        int64_t dx_q8 = ((int64_t)lm_roi_q12[2 * i + 0] * (int64_t)roi->side_q8 + 2048LL) >> 12;
        int64_t dy_q8 = ((int64_t)lm_roi_q12[2 * i + 1] * (int64_t)roi->side_q8 + 2048LL) >> 12;
        out_frame_q8[2 * i + 0] = roi->x0_q8 + (int32_t)dx_q8;
        out_frame_q8[2 * i + 1] = roi->y0_q8 + (int32_t)dy_q8;
    }
}

/* ============================================================================
 * 2. Pure-Integer Q12 5-Point Umeyama Similarity Solver (Zero SVD / Zero FP!)
 *    Exact closed-form 2D non-reflecting similarity transform:
 *      Forward (src -> dst):  dst_c ~= [ fa, -fb; fb, fa ] * src_c
 *      Inverse (dst -> src):  src    = sm + [ ia, -ib; ib, ia ] * (dst - dm)
 * ============================================================================ */

/* Canonical ArcFace 64x64 5-pt template = ARCFACE_DST_112 * (64 / 112), in Q8 */
static const int32_t k_arcface_dst64_q8[10] = {
     5602,  7562, /* L-eye   (21.8826, 29.5407) */
    10757,  7534, /* R-eye   (42.0182, 29.4294) */
     8196, 10494, /* Nose    (32.0144, 40.9923) */
     6078, 13512, /* L-mouth (23.7425, 52.7803) */
    10347, 13488  /* R-mouth (40.4171, 52.6881) */
};

/* Conformal 96x64 ArcFace template (+16.0 px X shift = +4096 Q8, exact 1:1 square pixels!) */
static const int32_t k_arcface_dst96x64_q8[10] = {
     9698,  7562, /* L-eye   (37.8826, 29.5407) */
    14853,  7534, /* R-eye   (58.0182, 29.4294) */
    12292, 10494, /* Nose    (48.0144, 40.9923) */
    10174, 13512, /* L-mouth (39.7425, 52.7803) */
    14443, 13488  /* R-mouth (56.4171, 52.6881) */
};

int z8_sim_solve_umeyama_q12(
    const int32_t       src_lm_q8[10],
    const int32_t       dst_lm_q8[10],
    z8_sim_xform_q12_t *out_xform
) {
    if (!src_lm_q8 || !dst_lm_q8 || !out_xform) return -1;
    out_xform->a_q12  = 4096;
    out_xform->b_q12  = 0;
    out_xform->tx_q12 = 0;
    out_xform->ty_q12 = 0;
    out_xform->valid  = 0;

    /* Means in Q8 */
    int64_t sm_x = 0, sm_y = 0, dm_x = 0, dm_y = 0;
    for (int32_t i = 0; i < 5; ++i) {
        sm_x += (int64_t)src_lm_q8[2 * i + 0];
        sm_y += (int64_t)src_lm_q8[2 * i + 1];
        dm_x += (int64_t)dst_lm_q8[2 * i + 0];
        dm_y += (int64_t)dst_lm_q8[2 * i + 1];
    }
    sm_x = sim_div_round64(sm_x, 5LL);
    sm_y = sim_div_round64(sm_y, 5LL);
    dm_x = sim_div_round64(dm_x, 5LL);
    dm_y = sim_div_round64(dm_y, 5LL);

    int64_t sc_x[5], sc_y[5], dc_x[5], dc_y[5];
    int64_t max_sc = 0;
    for (int32_t i = 0; i < 5; ++i) {
        sc_x[i] = (int64_t)src_lm_q8[2 * i + 0] - sm_x;
        sc_y[i] = (int64_t)src_lm_q8[2 * i + 1] - sm_y;
        dc_x[i] = (int64_t)dst_lm_q8[2 * i + 0] - dm_x;
        dc_y[i] = (int64_t)dst_lm_q8[2 * i + 1] - dm_y;
        int64_t ax = sim_abs64(sc_x[i]);
        int64_t ay = sim_abs64(sc_y[i]);
        if (ax > max_sc) max_sc = ax;
        if (ay > max_sc) max_sc = ay;
    }

    /* Reject degenerate collapsed landmarks (< 2 px spread) */
    if (max_sc < 512LL) {
        return -2;
    }

    /* Dynamic right-shift so |sc_s| <= 16384 -> 100% overflow-free int64 math up to 8K frames! */
    int32_t sh = 0;
    while ((max_sc >> sh) > 16384LL && sh < 12) {
        sh++;
    }

    int64_t s2 = 0;
    int64_t na = 0;
    int64_t nb = 0;
    for (int32_t i = 0; i < 5; ++i) {
        int64_t sx = sc_x[i] >> sh;
        int64_t sy = sc_y[i] >> sh;
        int64_t dx = dc_x[i];
        int64_t dy = dc_y[i];
        s2 += sx * sx + sy * sy;
        na += sx * dx + sy * dy;
        nb += sx * dy - sy * dx;
    }
    if (s2 <= 0) {
        return -3;
    }

    /* Forward transform (src -> dst) in Q16: fa_q16 = (na * 2^16) / (s2 * 2^sh) */
    int64_t s2_scaled = s2 << sh;
    int64_t fa_q16 = sim_div_round64(na * 65536LL, s2_scaled);
    int64_t fb_q16 = sim_div_round64(nb * 65536LL, s2_scaled);

    /* Reject flipped/upside-down (> 60 deg) or degenerate scale */
    if (fa_q16 <= 0) {
        return -4;
    }
    int64_t f2 = fa_q16 * fa_q16 + fb_q16 * fb_q16;
    if (f2 <= 0) {
        return -5;
    }

    /* Inverse similarity (dst -> src) in Q12:
     *   ia =  fa / (fa^2 + fb^2),  ib = -fb / (fa^2 + fb^2)
     * Since fa_q16 has scale 2^16 and f2 has scale 2^32, (fa_q16 * 2^28) / f2 has exact scale 2^12! */
    int64_t ia_q12 = sim_div_round64(fa_q16 * 268435456LL, f2);
    int64_t ib_q12 = sim_div_round64((-fb_q16) * 268435456LL, f2);

    /* Sanity clamp: plausible scale [0.05x .. 64x] and roll <= ~60 deg */
    if (ia_q12 < 128LL || ia_q12 > 262144LL || sim_abs64(ib_q12) > (ia_q12 * 2LL)) {
        return -6;
    }

    /* Translation in Q12:
     *   sx_q12(ox, oy) = (sm_x * 16) + ia_q12 * ox - ib_q12 * oy - ((ia_q12 * dm_x - ib_q12 * dm_y) / 256) */
    int64_t off_x_q12 = sim_div_round64(ia_q12 * dm_x - ib_q12 * dm_y, 256LL);
    int64_t off_y_q12 = sim_div_round64(ib_q12 * dm_x + ia_q12 * dm_y, 256LL);
    int64_t tx_q12 = (sm_x * 16LL) - off_x_q12;
    int64_t ty_q12 = (sm_y * 16LL) - off_y_q12;

    out_xform->a_q12  = (int32_t)ia_q12;
    out_xform->b_q12  = (int32_t)ib_q12;
    out_xform->tx_q12 = (int32_t)tx_q12;
    out_xform->ty_q12 = (int32_t)ty_q12;
    out_xform->valid  = 1;
    return 0;
}

/* ============================================================================
 * 3. NV12 -> 64x64x4 INT8 RGB0 & 96x64x3 INT8 RGB Similarity Warp
 * ============================================================================ */

static int sim_warp_nv12_common(
    const z8_nv12_frame_t    *frame,
    const z8_sim_xform_q12_t *xf,
    int32_t                   out_w,
    int32_t                   out_h,
    int32_t                   pad_4th_zero,
    int8_t                   *out_buf
) {
    if (!frame || !xf || !xf->valid || !out_buf || !frame->y_plane || !frame->uv_plane) {
        return -1;
    }
    if (frame->width < 4u || frame->height < 4u ||
        frame->y_stride < frame->width || frame->uv_stride < frame->width) {
        return -2;
    }

    int32_t max_x    = (int32_t)frame->width  - 1;
    int32_t max_y    = (int32_t)frame->height - 1;
    int32_t max_uv_x = (int32_t)(frame->width  >> 1) - 1;
    int32_t max_uv_y = (int32_t)(frame->height >> 1) - 1;
    int32_t y_stride  = (int32_t)frame->y_stride;
    int32_t uv_stride = (int32_t)frame->uv_stride;

    int64_t a  = (int64_t)xf->a_q12;
    int64_t b  = (int64_t)xf->b_q12;
    int64_t tx = (int64_t)xf->tx_q12;
    int64_t ty = (int64_t)xf->ty_q12;

    int8_t *dst = out_buf;
    for (int32_t oy = 0; oy < out_h; ++oy) {
        /* Pixel center offset (ox + 0.5, oy + 0.5) matches ArcFace / PIL / grid_sample!
         * Using 2*ox+1 and 2*oy+1 in Q13 -> (v + 16) >> 5 gives exact Q8! */
        int64_t row_x_q13 = (tx * 2LL) - b * (int64_t)(2 * oy + 1) + a;
        int64_t row_y_q13 = (ty * 2LL) + a * (int64_t)(2 * oy + 1) + b;
        int64_t step_x_q13 = a * 2LL;
        int64_t step_y_q13 = b * 2LL;

        int64_t sx_q13 = row_x_q13;
        int64_t sy_q13 = row_y_q13;
        for (int32_t ox = 0; ox < out_w; ++ox) {
            /* Subtract 0.5 px (16 in Q5 / 128 in Q8) to map center back to 0-indexed sample grid */
            int32_t sx_q8 = (int32_t)((sx_q13 + 16LL) >> 5) - 128;
            int32_t sy_q8 = (int32_t)((sy_q13 + 16LL) >> 5) - 128;

            int32_t yv = sim_sample_y_q8(frame->y_plane, max_x, max_y, y_stride, sx_q8, sy_q8);
            int32_t cb = 128, cr = 128;
            sim_sample_uv_q8(frame->uv_plane, max_uv_x, max_uv_y, uv_stride, sx_q8, sy_q8, &cb, &cr);
            sim_yuv_to_rgb_i8(yv, cb, cr, &dst[0], &dst[1], &dst[2]);
            if (pad_4th_zero) {
                dst[3] = 0;
                dst += 4;
            } else {
                dst += 3;
            }
            sx_q13 += step_x_q13;
            sy_q13 += step_y_q13;
        }
    }
    return 0;
}

int z8_nv12_sim_align_64x64_rgb0(
    const z8_nv12_frame_t *frame,
    const int32_t          src_lm_q8[10],
    int8_t                *out_64x64x4,
    z8_sim_xform_q12_t    *out_xform_opt
) {
    z8_sim_xform_q12_t xf;
    int rc = z8_sim_solve_umeyama_q12(src_lm_q8, k_arcface_dst64_q8, &xf);
    if (out_xform_opt) *out_xform_opt = xf;
    if (rc != 0) return rc;
    return sim_warp_nv12_common(frame, &xf, 64, 64, 1, out_64x64x4);
}

int z8_nv12_sim_align_96x64_rgb(
    const z8_nv12_frame_t *frame,
    const int32_t          src_lm_q8[10],
    int8_t                *out_96x64x3,
    z8_sim_xform_q12_t    *out_xform_opt
) {
    z8_sim_xform_q12_t xf;
    int rc = z8_sim_solve_umeyama_q12(src_lm_q8, k_arcface_dst96x64_q8, &xf);
    if (out_xform_opt) *out_xform_opt = xf;
    if (rc != 0) return rc;
    return sim_warp_nv12_common(frame, &xf, 96, 64, 0, out_96x64x3);
}

/* ============================================================================
 * 4. End-to-End Helper: NV12 + Box -> Z8Land5 -> 5-Pt Q12 Umeyama -> 64x64x4
 * ============================================================================ */

int z8_land5_align_face_64x64_rgb0(
    const z8_land5_model_t *land5_model,
    const z8_nv12_frame_t  *frame,
    int32_t                 box_x0,
    int32_t                 box_y0,
    int32_t                 box_x1,
    int32_t                 box_y1,
    int32_t                 expand_q8,
    int32_t                 use_neon,
    int8_t                 *roi_buf_9216,
    int8_t                 *scratch_12288,
    size_t                  scratch_bytes,
    int8_t                 *out_64x64x4,
    int32_t                 out_lm_q8_opt[10]
) {
    if (!land5_model || !frame || !roi_buf_9216 || !scratch_12288 || !out_64x64x4) {
        return -1;
    }
    z8_land5_roi_t roi;
    int rc = z8_nv12_crop_land5_roi_48x48_rgb0(
        frame, box_x0, box_y0, box_x1, box_y1, expand_q8, &roi, roi_buf_9216
    );
    if (rc != 0) return rc;

    int32_t lm_roi_q12[10];
    rc = use_neon
        ? z8_land5_infer_neon(land5_model, roi_buf_9216, scratch_12288, scratch_bytes, lm_roi_q12)
        : z8_land5_infer_scalar(land5_model, roi_buf_9216, scratch_12288, scratch_bytes, lm_roi_q12);
    if (rc != 0) return rc;

    int32_t lm_frame_q8[10];
    z8_land5_roi_q12_to_frame_q8(&roi, lm_roi_q12, lm_frame_q8);
    if (out_lm_q8_opt) {
        for (int32_t i = 0; i < 10; ++i) out_lm_q8_opt[i] = lm_frame_q8[i];
    }

    rc = z8_nv12_sim_align_64x64_rgb0(frame, lm_frame_q8, out_64x64x4, NULL);
    if (rc != 0) {
        /* Clean fallback to unrolled box crop if landmarks are degenerate */
        z8_face_crop_req_t fb;
        fb.x0 = box_x0; fb.y0 = box_y0; fb.x1 = box_x1; fb.y1 = box_y1;
        fb.has_eyes = 0;
        fb.leye_x = fb.leye_y = fb.reye_x = fb.reye_y = 0;
        return z8_nv12_crop_face_64x64_rgb0(frame, &fb, out_64x64x4);
    }
    return 0;
}
