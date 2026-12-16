/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Nikon Z8 Z8Land5-INT8 Pure-Scalar Graph Orchestrator, Reference & Validator
 *
 * Compiles strictly with `-mgeneral-regs-only -mstrict-align`:
 *   - 0 FP instructions, 0 SIMD/vector instructions, 0 Q-spills, 0 RW sections!
 *   - Bit-exact 0-diff match with Python reference and z8_land5_neon.c!
 */

#include "z8_land5_int8.h"

/* ============================================================================
 * Pure-Integer Exact Requantization & Validation Helpers
 * ============================================================================ */

static uint32_t land5_crc32_ieee(const uint8_t *data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= (uint32_t)data[i];
        for (int b = 0; b < 8; ++b) {
            uint32_t mask = -(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

#ifndef Z8_BAREMETAL_NEON_ONLY
static inline int32_t land5_sqrdmulh_s32(int32_t a, int32_t b) {
    return (int32_t)(((int64_t)a * (int64_t)b + (1LL << 30)) >> 31);
}

/* Matches ARMv8 `vrshlq_s32(x, shift)` bit-for-bit for shift in [-31..+15] */
static inline int32_t land5_rshl_s32(int32_t x, int8_t shift) {
    if (shift < 0) {
        uint8_t r = (uint8_t)(-shift);
        return (int32_t)(((int64_t)x + (1LL << (r - 1u))) >> r);
    }
    if (shift > 0) {
        return (int32_t)((int64_t)x << (uint8_t)shift);
    }
    return x;
}

static inline int32_t land5_scale_s32(int32_t acc, int32_t bias, int32_t mult_q31, int8_t shift) {
    int32_t a = acc + bias;
    if (shift > 0) {
        a = (int32_t)((uint32_t)a << (uint8_t)shift);
        return land5_sqrdmulh_s32(a, mult_q31);
    }
    return land5_rshl_s32(land5_sqrdmulh_s32(a, mult_q31), shift);
}

static inline int8_t land5_requant_i8(
    int32_t acc, int32_t bias, int32_t mult_q31, int8_t shift,
    int32_t lo, int32_t hi
) {
    int32_t v = land5_scale_s32(acc, bias, mult_q31, shift);
    if (v < lo) v = lo;
    if (v > hi) v = hi;
    return (int8_t)v;
}
#endif /* !Z8_BAREMETAL_NEON_ONLY */

static void land5_copy_bytes(int8_t *dst, const int8_t *src, size_t n) {
    for (size_t i = 0; i < n; ++i) dst[i] = src[i];
}

int z8_land5_validate_model(const z8_land5_model_t *m, size_t blob_bytes) {
    if (!m || blob_bytes != sizeof(z8_land5_model_t)) {
        return -1;
    }
    if (m->magic != Z8_LAND5_MAGIC || m->version != Z8_LAND5_VERSION ||
        m->total_bytes != sizeof(z8_land5_model_t)) {
        return -2;
    }
    uint32_t crc = land5_crc32_ieee(((const uint8_t *)m) + 32u, sizeof(z8_land5_model_t) - 32u);
    if (crc != m->model_fingerprint) {
        return -3;
    }
    const z8_qparam_ch_t *all_q = m->q_stem;
    const int8_t *all_sh = m->sh_stem;
    for (uint32_t i = 0u; i < Z8_LAND5_TOTAL_CHANNELS; ++i) {
        if (all_q[i].mult_q31 < 0x40000000 || all_q[i].mult_q31 > 0x7FFFFFFF) {
            return -4;
        }
        if (all_sh[i] < -31 || all_sh[i] > 15) {
            return -5;
        }
    }
    return 0;
}

#ifndef Z8_BAREMETAL_NEON_ONLY
/* ============================================================================
 * Pure-Scalar Reference Kernels (Verified 0-diff vs ARMv8.0-A NEON)
 * ============================================================================ */

static void ref_l5_stem(
    const int8_t *in, int32_t in_h, int32_t in_w,
    const int8_t *w, const z8_qparam_ch_t *qp, const int8_t *sh,
    int8_t *out
) {
    int32_t out_h = in_h >> 1;
    int32_t out_w = in_w >> 1;
    for (int32_t oy = 0; oy < out_h; ++oy) {
        int32_t iyb = (oy << 1) - 1;
        for (int32_t ox = 0; ox < out_w; ++ox) {
            int32_t ixb = (ox << 1) - 1;
            int8_t *out_px = out + ((size_t)oy * (size_t)out_w + (size_t)ox) * 8u;
            for (int32_t oc = 0; oc < 8; ++oc) {
                const int8_t *wf = w + (size_t)oc * 36u;
                int32_t acc = 0;
                for (int32_t ky = 0; ky < 3; ++ky) {
                    int32_t iy = iyb + ky;
                    if (iy < 0 || iy >= in_h) continue;
                    const int8_t *row = in + (size_t)iy * (size_t)in_w * 4u;
                    for (int32_t kx = 0; kx < 3; ++kx) {
                        int32_t ix = ixb + kx;
                        if (ix < 0 || ix >= in_w) continue;
                        const int8_t *p = row + (size_t)ix * 4u;
                        const int8_t *wk = wf + (size_t)(ky * 3 + kx) * 4u;
                        acc += (int32_t)p[0] * (int32_t)wk[0]
                             + (int32_t)p[1] * (int32_t)wk[1]
                             + (int32_t)p[2] * (int32_t)wk[2]
                             + (int32_t)p[3] * (int32_t)wk[3];
                    }
                }
                out_px[oc] = land5_requant_i8(acc, qp[oc].bias, qp[oc].mult_q31, sh[oc], 0, 127);
            }
        }
    }
}

static void ref_l5_dwconv3x3(
    const int8_t *in, int32_t in_h, int32_t in_w, int32_t ch, int32_t stride,
    const int8_t *w, const z8_qparam_ch_t *qp, const int8_t *sh,
    int8_t *out
) {
    int32_t out_h = (stride == 2) ? (in_h >> 1) : in_h;
    int32_t out_w = (stride == 2) ? (in_w >> 1) : in_w;
    for (int32_t oy = 0; oy < out_h; ++oy) {
        int32_t iyb = oy * stride - 1;
        for (int32_t ox = 0; ox < out_w; ++ox) {
            int32_t ixb = ox * stride - 1;
            int8_t *out_px = out + ((size_t)oy * (size_t)out_w + (size_t)ox) * (size_t)ch;
            for (int32_t c = 0; c < ch; ++c) {
                int32_t acc = 0;
                for (int32_t ky = 0; ky < 3; ++ky) {
                    int32_t iy = iyb + ky;
                    if (iy < 0 || iy >= in_h) continue;
                    const int8_t *row = in + (size_t)iy * (size_t)in_w * (size_t)ch;
                    for (int32_t kx = 0; kx < 3; ++kx) {
                        int32_t ix = ixb + kx;
                        if (ix < 0 || ix >= in_w) continue;
                        acc += (int32_t)row[(size_t)ix * (size_t)ch + (size_t)c] *
                               (int32_t)w[(size_t)(ky * 3 + kx) * (size_t)ch + (size_t)c];
                    }
                }
                out_px[c] = land5_requant_i8(acc, qp[c].bias, qp[c].mult_q31, sh[c], 0, 127);
            }
        }
    }
}

static void ref_l5_pwconv1x1(
    const int8_t *in, int32_t pixels, int32_t cin, int32_t cout,
    const int8_t *w, const z8_qparam_ch_t *qp, const int8_t *sh,
    int32_t relu_act, const int8_t *residual_in,
    int8_t *out
) {
    int32_t lo = relu_act ? 0 : -127;
    for (int32_t p = 0; p < pixels; ++p) {
        const int8_t *in_px  = in  + (size_t)p * (size_t)cin;
        int8_t       *out_px = out + (size_t)p * (size_t)cout;
        const int8_t *res_px = residual_in ? (residual_in + (size_t)p * (size_t)cout) : NULL;
        for (int32_t oc = 0; oc < cout; ++oc) {
            const int8_t *wr = w + (size_t)oc * (size_t)cin;
            int32_t acc = 0;
            for (int32_t ic = 0; ic < cin; ++ic) {
                acc += (int32_t)in_px[ic] * (int32_t)wr[ic];
            }
            int32_t y = (int32_t)land5_requant_i8(
                acc, qp[oc].bias, qp[oc].mult_q31, sh[oc], res_px ? -127 : lo, 127
            );
            if (res_px) {
                y += (int32_t)res_px[oc];
                if (y < lo)  y = lo;
                if (y > 127) y = 127;
            }
            out_px[oc] = (int8_t)y;
        }
    }
}

static void ref_l5_fc_relu(
    const int8_t *in, int32_t cin, int32_t cout,
    const int8_t *w, const z8_qparam_ch_t *qp, const int8_t *sh,
    int8_t *out
) {
    for (int32_t oc = 0; oc < cout; ++oc) {
        const int8_t *wr = w + (size_t)oc * (size_t)cin;
        int32_t acc = 0;
        for (int32_t ic = 0; ic < cin; ++ic) {
            acc += (int32_t)in[ic] * (int32_t)wr[ic];
        }
        out[oc] = land5_requant_i8(acc, qp[oc].bias, qp[oc].mult_q31, sh[oc], 0, 127);
    }
}

static void ref_l5_fc_q12(
    const int8_t *in, int32_t cin, int32_t cout,
    const int8_t *w, const z8_qparam_ch_t *qp, const int8_t *sh,
    int32_t *out_q12
) {
    for (int32_t oc = 0; oc < cout; ++oc) {
        const int8_t *wr = w + (size_t)oc * (size_t)cin;
        int32_t acc = 0;
        for (int32_t ic = 0; ic < cin; ++ic) {
            acc += (int32_t)in[ic] * (int32_t)wr[ic];
        }
        int32_t v = land5_scale_s32(acc, qp[oc].bias, qp[oc].mult_q31, sh[oc]);
        if (v < -4096) v = -4096;
        if (v >  8192) v =  8192;
        out_q12[oc] = v;
    }
}

/* ============================================================================
 * Full 13-Layer Z8Land5-INT8 Inference (Caller/Heap-Backed 12 KiB Scratch)
 *   buf_a = scratch[0     ..  5119] (5,120 B; max tensor 24x24x8 = 4,608 B)
 *   buf_b = scratch[5120  .. 10239] (5,120 B)
 *   res   = scratch[10240 .. 12287] (2,048 B; max residual 6x6x32 = 1,152 B)
 * ============================================================================ */

int z8_land5_infer_scalar(
    const z8_land5_model_t *m,
    const int8_t           *in_48x48x4,
    int8_t                 *scratch,
    size_t                  scratch_bytes,
    int32_t                 out_xy_q12[10]
) {
    if (!m || !in_48x48x4 || !scratch || !out_xy_q12) return -1;
    if (scratch_bytes < Z8_LAND5_SCRATCH_BYTES) return -2;
    if (m->magic != Z8_LAND5_MAGIC || m->version != Z8_LAND5_VERSION) return -3;

    int8_t *buf_a = scratch;
    int8_t *buf_b = scratch + 5120u;
    int8_t *res   = scratch + 10240u;

    /* Stem: 48x48x4 -> 24x24x8 (4,608 B in buf_a) */
    ref_l5_stem(in_48x48x4, 48, 48, m->w_stem, m->q_stem, m->sh_stem, buf_a);

    /* Stage 1: 24x24x8 -> DW s=2 12x12x8 (1,152 B) -> PW 12x12x16 (2,304 B) */
    ref_l5_dwconv3x3(buf_a, 24, 24, 8, 2, m->w_s1_dw, m->q_s1_dw, m->sh_s1_dw, buf_b);
    ref_l5_pwconv1x1(buf_b, 144, 8, 16, m->w_s1_pw, m->q_s1_pw, m->sh_s1_pw, 1, NULL, buf_a);

    /* Stage 2a: 12x12x16 -> DW s=2 6x6x16 (576 B) -> PW 6x6x32 (1,152 B) */
    ref_l5_dwconv3x3(buf_a, 12, 12, 16, 2, m->w_s2_dw1, m->q_s2_dw1, m->sh_s2_dw1, buf_b);
    ref_l5_pwconv1x1(buf_b, 36, 16, 32, m->w_s2_pw1, m->q_s2_pw1, m->sh_s2_pw1, 1, NULL, buf_a);

    /* Stage 2b Residual: 6x6x32 -> DW s=1 -> PW + res -> 6x6x32 */
    land5_copy_bytes(res, buf_a, 1152u);
    ref_l5_dwconv3x3(buf_a, 6, 6, 32, 1, m->w_s2_dw2, m->q_s2_dw2, m->sh_s2_dw2, buf_b);
    ref_l5_pwconv1x1(buf_b, 36, 32, 32, m->w_s2_pw2, m->q_s2_pw2, m->sh_s2_pw2, 1, res, buf_a);

    /* Stage 3a: 6x6x32 -> DW s=2 3x3x32 (288 B) -> PW 3x3x64 (576 B) */
    ref_l5_dwconv3x3(buf_a, 6, 6, 32, 2, m->w_s3_dw1, m->q_s3_dw1, m->sh_s3_dw1, buf_b);
    ref_l5_pwconv1x1(buf_b, 9, 32, 64, m->w_s3_pw1, m->q_s3_pw1, m->sh_s3_pw1, 1, NULL, buf_a);

    /* Stage 3b Residual: 3x3x64 -> DW s=1 -> PW + res -> 3x3x64 (576 B) */
    land5_copy_bytes(res, buf_a, 576u);
    ref_l5_dwconv3x3(buf_a, 3, 3, 64, 1, m->w_s3_dw2, m->q_s3_dw2, m->sh_s3_dw2, buf_b);
    ref_l5_pwconv1x1(buf_b, 9, 64, 64, m->w_s3_pw2, m->q_s3_pw2, m->sh_s3_pw2, 1, res, buf_a);

    /* Spatial Head: PW1x1 (64->32) -> Flatten NHWC 3x3x32 (288) -> FC1 (48, ReLU) -> FC2 (10, Q12) */
    ref_l5_pwconv1x1(buf_a, 9, 64, 32, m->w_s3_red, m->q_s3_red, m->sh_s3_red, 1, NULL, buf_b);
    ref_l5_fc_relu(buf_b, 288, 48, m->w_fc1, m->q_fc1, m->sh_fc1, buf_a);
    ref_l5_fc_q12(buf_a, 48, 10, m->w_fc2, m->q_fc2, m->sh_fc2, out_xy_q12);
    return 0;
}
#else
int z8_land5_infer_scalar(
    const z8_land5_model_t *m,
    const int8_t           *in_48x48x4,
    int8_t                 *scratch,
    size_t                  scratch_bytes,
    int32_t                 out_xy_q12[10]
) {
    return z8_land5_infer_neon(m, in_48x48x4, scratch, scratch_bytes, out_xy_q12);
}
#endif /* !Z8_BAREMETAL_NEON_ONLY */

int z8_land5_infer_neon(
    const z8_land5_model_t *m,
    const int8_t           *in_48x48x4,
    int8_t                 *scratch,
    size_t                  scratch_bytes,
    int32_t                 out_xy_q12[10]
) {
    if (!m || !in_48x48x4 || !scratch || !out_xy_q12) return -1;
    if (scratch_bytes < Z8_LAND5_SCRATCH_BYTES) return -2;
    if (m->magic != Z8_LAND5_MAGIC || m->version != Z8_LAND5_VERSION) return -3;

    int8_t *buf_a = scratch;
    int8_t *buf_b = scratch + 5120u;
    int8_t *res   = scratch + 10240u;

    z8_land5_k_stem_neon(in_48x48x4, 48, 48, m->w_stem, m->q_stem, m->sh_stem, buf_a);

    z8_land5_k_dwconv3x3_neon(buf_a, 24, 24, 8, 2, m->w_s1_dw, m->q_s1_dw, m->sh_s1_dw, buf_b);
    z8_land5_k_pwconv1x1_neon(buf_b, 144, 8, 16, m->w_s1_pw, m->q_s1_pw, m->sh_s1_pw, 1, NULL, buf_a);

    z8_land5_k_dwconv3x3_neon(buf_a, 12, 12, 16, 2, m->w_s2_dw1, m->q_s2_dw1, m->sh_s2_dw1, buf_b);
    z8_land5_k_pwconv1x1_neon(buf_b, 36, 16, 32, m->w_s2_pw1, m->q_s2_pw1, m->sh_s2_pw1, 1, NULL, buf_a);

    land5_copy_bytes(res, buf_a, 1152u);
    z8_land5_k_dwconv3x3_neon(buf_a, 6, 6, 32, 1, m->w_s2_dw2, m->q_s2_dw2, m->sh_s2_dw2, buf_b);
    z8_land5_k_pwconv1x1_neon(buf_b, 36, 32, 32, m->w_s2_pw2, m->q_s2_pw2, m->sh_s2_pw2, 1, res, buf_a);

    z8_land5_k_dwconv3x3_neon(buf_a, 6, 6, 32, 2, m->w_s3_dw1, m->q_s3_dw1, m->sh_s3_dw1, buf_b);
    z8_land5_k_pwconv1x1_neon(buf_b, 9, 32, 64, m->w_s3_pw1, m->q_s3_pw1, m->sh_s3_pw1, 1, NULL, buf_a);

    land5_copy_bytes(res, buf_a, 576u);
    z8_land5_k_dwconv3x3_neon(buf_a, 3, 3, 64, 1, m->w_s3_dw2, m->q_s3_dw2, m->sh_s3_dw2, buf_b);
    z8_land5_k_pwconv1x1_neon(buf_b, 9, 64, 64, m->w_s3_pw2, m->q_s3_pw2, m->sh_s3_pw2, 1, res, buf_a);

    z8_land5_k_pwconv1x1_neon(buf_a, 9, 64, 32, m->w_s3_red, m->q_s3_red, m->sh_s3_red, 1, NULL, buf_b);
    z8_land5_k_fc_relu_neon(buf_b, 288, 48, m->w_fc1, m->q_fc1, m->sh_fc1, buf_a);
    z8_land5_k_fc_q12_neon(buf_a, 48, 10, m->w_fc2, m->q_fc2, m->sh_fc2, out_xy_q12);
    return 0;
}
