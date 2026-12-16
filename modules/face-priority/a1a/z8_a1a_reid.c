/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Nikon Z8 Z8FaceNet-A1a-INT8 Pure-Scalar Orchestrator, Reference & Validator
 *
 * Compiles strictly with `-mgeneral-regs-only -mstrict-align`:
 *   - 0 FP instructions, 0 SIMD/vector instructions, 0 Q-spills, 0 RW sections!
 *   - Explicit caller/heap-backed scratchpad bounds checking (Red-Team P1-1 fix!).
 *   - Bit-exact 0-diff match with Python reference & z8_a1a_neon.c!
 */

#include "z8_a1a_reid.h"

static uint32_t a1a_crc32_ieee(const uint8_t *data, size_t len) {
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
static inline int32_t a1a_sqrdmulh_s32(int32_t a, int32_t b) {
    return (int32_t)(((int64_t)a * (int64_t)b + (1LL << 30)) >> 31);
}

static inline int32_t a1a_rshl_s32(int32_t x, int8_t shift) {
    if (shift < 0) {
        uint8_t r = (uint8_t)(-shift);
        return (int32_t)(((int64_t)x + (1LL << (r - 1u))) >> r);
    }
    if (shift > 0) {
        return (int32_t)((int64_t)x << (uint8_t)shift);
    }
    return x;
}

static inline int32_t a1a_scale_s32(int32_t acc, int32_t bias, int32_t mult_q31, int8_t shift) {
    int32_t a = acc + bias;
    if (shift > 0) {
        a = (int32_t)((uint32_t)a << (uint8_t)shift);
        return a1a_sqrdmulh_s32(a, mult_q31);
    }
    return a1a_rshl_s32(a1a_sqrdmulh_s32(a, mult_q31), shift);
}

static inline int8_t a1a_requant_i8(
    int32_t acc, int32_t bias, int32_t mult_q31, int8_t shift,
    int32_t lo, int32_t hi
) {
    int32_t v = a1a_scale_s32(acc, bias, mult_q31, shift);
    if (v < lo) v = lo;
    if (v > hi) v = hi;
    return (int8_t)v;
}

static uint64_t a1a_isqrt64(uint64_t n) {
    if (n == 0ULL) return 0ULL;
    uint64_t x = 1ULL << ((64u - (uint32_t)__builtin_clzll((unsigned long long)n) + 1u) >> 1);
    uint64_t y = (x + n / x) >> 1;
    while (y < x) {
        x = y;
        y = (x + n / x) >> 1;
    }
    return x;
}
#endif /* !Z8_BAREMETAL_NEON_ONLY */

static void a1a_copy_bytes(int8_t *dst, const int8_t *src, size_t n) {
    for (size_t i = 0; i < n; ++i) dst[i] = src[i];
}

int z8_a1a_validate_model(const z8_a1a_model_t *m, size_t blob_bytes) {
    if (!m || blob_bytes != sizeof(z8_a1a_model_t)) return -1;
    if (m->magic != Z8_A1A_MODEL_MAGIC || m->version != Z8_A1A_MODEL_VERSION ||
        m->total_bytes != sizeof(z8_a1a_model_t)) {
        return -2;
    }
    uint32_t crc = a1a_crc32_ieee(((const uint8_t *)m) + 32u, sizeof(z8_a1a_model_t) - 32u);
    if (crc != m->model_fingerprint) return -3;

    const z8_qparam_ch_t *all_q = m->q_stem;
    const int8_t *all_sh = m->sh_stem;
    for (uint32_t i = 0u; i < Z8_A1A_TOTAL_CHANNELS; ++i) {
        if (all_q[i].mult_q31 < 0x40000000 || all_q[i].mult_q31 > 0x7FFFFFFF) return -4;
        if (all_sh[i] < -31 || all_sh[i] > 15) return -5;
    }
    return 0;
}

#ifndef Z8_BAREMETAL_NEON_ONLY
/* ============================================================================
 * Pure-Scalar Reference Kernels (Verified 0-diff vs ARMv8.0-A NEON)
 * ============================================================================ */

static void ref_a1a_stem(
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
            int8_t *out_px = out + ((size_t)oy * (size_t)out_w + (size_t)ox) * 16u;
            for (int32_t oc = 0; oc < 16; ++oc) {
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
                        acc += (int32_t)p[0] * (int32_t)wk[0] + (int32_t)p[1] * (int32_t)wk[1]
                             + (int32_t)p[2] * (int32_t)wk[2] + (int32_t)p[3] * (int32_t)wk[3];
                    }
                }
                out_px[oc] = a1a_requant_i8(acc, qp[oc].bias, qp[oc].mult_q31, sh[oc], 0, 127);
            }
        }
    }
}

static void ref_a1a_dwconv3x3(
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
                out_px[c] = a1a_requant_i8(acc, qp[c].bias, qp[c].mult_q31, sh[c], 0, 127);
            }
        }
    }
}

static void ref_a1a_pwconv1x1(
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
            int32_t y = (int32_t)a1a_requant_i8(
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

static void ref_a1a_gdc4x4(
    const int8_t *in, int32_t ch,
    const int8_t *w, const z8_qparam_ch_t *qp, const int8_t *sh,
    int8_t *out
) {
    for (int32_t c = 0; c < ch; ++c) {
        int32_t acc = 0;
        for (int32_t k = 0; k < 16; ++k) {
            acc += (int32_t)in[(size_t)k * (size_t)ch + (size_t)c] *
                   (int32_t)w[(size_t)k * (size_t)ch + (size_t)c];
        }
        out[c] = a1a_requant_i8(acc, qp[c].bias, qp[c].mult_q31, sh[c], -127, 127);
    }
}

static void ref_a1a_fc128_to_64_l2norm(
    const int8_t *in128,
    const int8_t *w_64x128, const z8_qparam_ch_t *qp64, const int8_t *sh64,
    int32_t *raw,
    int8_t out_q7[64]
) {
    uint64_t norm_sq = 0u;
    for (int32_t oc = 0; oc < 64; ++oc) {
        const int8_t *wr = w_64x128 + (size_t)oc * 128u;
        int32_t acc = 0;
        for (int32_t ic = 0; ic < 128; ++ic) {
            acc += (int32_t)in128[ic] * (int32_t)wr[ic];
        }
        int32_t v = a1a_scale_s32(acc, qp64[oc].bias, qp64[oc].mult_q31, sh64[oc]);
        if (v < -32767) v = -32767;
        if (v >  32767) v =  32767;
        raw[oc] = v;
        norm_sq += (uint64_t)((int64_t)v * (int64_t)v);
    }
    uint64_t norm = a1a_isqrt64(norm_sq);
    if (norm == 0u) {
        for (int32_t oc = 0; oc < 64; ++oc) out_q7[oc] = 0;
        return;
    }
    int64_t denom = (int64_t)norm;
    int64_t half  = denom >> 1;
    for (int32_t oc = 0; oc < 64; ++oc) {
        int64_t num = (int64_t)raw[oc] * 127LL;
        int64_t q   = (num >= 0) ? ((num + half) / denom) : ((num - half) / denom);
        if (q < -127) q = -127;
        if (q >  127) q =  127;
        out_q7[oc] = (int8_t)q;
    }
}

int32_t z8_a1a_cosine_q7_to_q15_scalar(const int8_t a[64], const int8_t b[64]) {
    int64_t  dot = 0;
    uint64_t na  = 0ULL;
    uint64_t nb  = 0ULL;
    for (int32_t i = 0; i < 64; ++i) {
        int32_t ai = (int32_t)a[i];
        int32_t bi = (int32_t)b[i];
        dot += (int64_t)ai * (int64_t)bi;
        na  += (uint64_t)(int64_t)(ai * ai);
        nb  += (uint64_t)(int64_t)(bi * bi);
    }
    if (na == 0ULL || nb == 0ULL) {
        return 0;
    }
    uint64_t denom = a1a_isqrt64(na * nb);
    if (denom == 0ULL) {
        return 0;
    }
    int64_t num  = dot * 32767LL;
    int64_t half = (int64_t)(denom >> 1);
    int64_t sim  = (num >= 0) ? ((num + half) / (int64_t)denom)
                              : ((num - half) / (int64_t)denom);
    if (sim >  32767LL) sim =  32767LL;
    if (sim < -32768LL) sim = -32768LL;
    return (int32_t)sim;
}

/* ============================================================================
 * Full 19-Layer Z8FaceNet-A1a-INT8 Inference (Heap-Backed 40 KiB Scratchpad!)
 *   buf_a = scratch[0     .. 16383] (16,384 B)
 *   buf_b = scratch[16384 .. 32767] (16,384 B)
 *   res   = scratch[32768 .. 40959] ( 8,192 B; holds up to 16x16x32 = 8,192 B!)
 * ============================================================================ */

int z8_a1a_infer_scalar(
    const z8_a1a_model_t *m,
    const int8_t         *in_64x64x4,
    int8_t               *scratch,
    size_t                scratch_bytes,
    int8_t                out_embed[64]
) {
    if (!m || !in_64x64x4 || !scratch || !out_embed) return -1;
    if (scratch_bytes < Z8_A1A_SCRATCH_BYTES) return -2;
    if (m->magic != Z8_A1A_MODEL_MAGIC || m->version != Z8_A1A_MODEL_VERSION) return -3;

    int8_t *buf_a = scratch;
    int8_t *buf_b = scratch + 16384u;
    int8_t *res   = scratch + 32768u;

    /* Stage 0: 64x64x4 -> 32x32x16 (16,384 B in buf_a) */
    ref_a1a_stem(in_64x64x4, 64, 64, m->w_stem, m->q_stem, m->sh_stem, buf_a);

    /* Stage 1a: 32x32x16 -> 16x16x16 (buf_b) -> 16x16x32 (8,192 B in buf_a) */
    ref_a1a_dwconv3x3(buf_a, 32, 32, 16, 2, m->w_s1_dw1, m->q_s1_dw1, m->sh_s1_dw1, buf_b);
    ref_a1a_pwconv1x1(buf_b, 256, 16, 32, m->w_s1_pw1, m->q_s1_pw1, m->sh_s1_pw1, 1, NULL, buf_a);

    /* Stage 1b Residual: 16x16x32 (8,192 B saved in res) -> DW s=1 -> PW + res -> buf_a */
    a1a_copy_bytes(res, buf_a, 8192u);
    ref_a1a_dwconv3x3(buf_a, 16, 16, 32, 1, m->w_s1_dw2, m->q_s1_dw2, m->sh_s1_dw2, buf_b);
    ref_a1a_pwconv1x1(buf_b, 256, 32, 32, m->w_s1_pw2, m->q_s1_pw2, m->sh_s1_pw2, 1, res, buf_a);

    /* Stage 2: 16x16x32 -> 8x8x32 (buf_b) -> 8x8x64 (4,096 B in buf_a) */
    ref_a1a_dwconv3x3(buf_a, 16, 16, 32, 2, m->w_s2_dw1, m->q_s2_dw1, m->sh_s2_dw1, buf_b);
    ref_a1a_pwconv1x1(buf_b, 64, 32, 64, m->w_s2_pw1, m->q_s2_pw1, m->sh_s2_pw1, 1, NULL, buf_a);

    /* Stage 2a MBConv Residual: 8x8x64 -> 8x8x96 (6,144 B) -> DW s=1 -> 8x8x64 + res */
    a1a_copy_bytes(res, buf_a, 4096u);
    ref_a1a_pwconv1x1(buf_a, 64, 64, 96, m->w_s2a_exp, m->q_s2a_exp, m->sh_s2a_exp, 1, NULL, buf_b);
    ref_a1a_dwconv3x3(buf_b, 8, 8, 96, 1, m->w_s2a_dw, m->q_s2a_dw, m->sh_s2a_dw, buf_a);
    ref_a1a_pwconv1x1(buf_a, 64, 96, 64, m->w_s2a_prj, m->q_s2a_prj, m->sh_s2a_prj, 1, res, buf_b);
    a1a_copy_bytes(buf_a, buf_b, 4096u);

    /* Stage 3: 8x8x64 -> 4x4x64 (buf_b) -> 4x4x128 (2,048 B in buf_a) */
    ref_a1a_dwconv3x3(buf_a, 8, 8, 64, 2, m->w_s3_dw1, m->q_s3_dw1, m->sh_s3_dw1, buf_b);
    ref_a1a_pwconv1x1(buf_b, 16, 64, 128, m->w_s3_pw1, m->q_s3_pw1, m->sh_s3_pw1, 1, NULL, buf_a);

    /* Stage 3a MBConv Residual: 4x4x128 -> 4x4x144 (2,304 B) -> DW s=1 -> 4x4x128 + res */
    a1a_copy_bytes(res, buf_a, 2048u);
    ref_a1a_pwconv1x1(buf_a, 16, 128, 144, m->w_s3a_exp, m->q_s3a_exp, m->sh_s3a_exp, 1, NULL, buf_b);
    ref_a1a_dwconv3x3(buf_b, 4, 4, 144, 1, m->w_s3a_dw, m->q_s3a_dw, m->sh_s3a_dw, buf_a);
    ref_a1a_pwconv1x1(buf_a, 16, 144, 128, m->w_s3a_prj, m->q_s3a_prj, m->sh_s3a_prj, 1, res, buf_b);
    a1a_copy_bytes(buf_a, buf_b, 2048u);

    /* Stage 3b Residual: 4x4x128 -> DW s=1 -> PW + res -> 4x4x128 */
    a1a_copy_bytes(res, buf_a, 2048u);
    ref_a1a_dwconv3x3(buf_a, 4, 4, 128, 1, m->w_s3b_dw, m->q_s3b_dw, m->sh_s3b_dw, buf_b);
    ref_a1a_pwconv1x1(buf_b, 16, 128, 128, m->w_s3b_pw, m->q_s3b_pw, m->sh_s3b_pw, 1, res, buf_a);

    /* Head: GDC 4x4 (128 -> 128 in buf_b) + FC (128 -> 64) + L2 Norm -> Q7 */
    ref_a1a_gdc4x4(buf_a, 128, m->w_gdc, m->q_gdc, m->sh_gdc, buf_b);
    ref_a1a_fc128_to_64_l2norm(buf_b, m->w_fc, m->q_fc, m->sh_fc, (int32_t *)buf_a, out_embed);
    return 0;
}
#else
int z8_a1a_infer_scalar(
    const z8_a1a_model_t *m,
    const int8_t         *in_64x64x4,
    int8_t               *scratch,
    size_t                scratch_bytes,
    int8_t                out_embed[64]
) {
    return z8_a1a_infer_neon(m, in_64x64x4, scratch, scratch_bytes, out_embed);
}
#endif /* !Z8_BAREMETAL_NEON_ONLY */

int z8_a1a_infer_neon(
    const z8_a1a_model_t *m,
    const int8_t         *in_64x64x4,
    int8_t               *scratch,
    size_t                scratch_bytes,
    int8_t                out_embed[64]
) {
    if (!m || !in_64x64x4 || !scratch || !out_embed) return -1;
    if (scratch_bytes < Z8_A1A_SCRATCH_BYTES) return -2;
    if (m->magic != Z8_A1A_MODEL_MAGIC || m->version != Z8_A1A_MODEL_VERSION) return -3;

    int8_t *buf_a = scratch;
    int8_t *buf_b = scratch + 16384u;
    int8_t *res   = scratch + 32768u;

    z8_a1a_k_stem_neon(in_64x64x4, 64, 64, m->w_stem, m->q_stem, m->sh_stem, buf_a);

    z8_a1a_k_dwconv3x3_neon(buf_a, 32, 32, 16, 2, m->w_s1_dw1, m->q_s1_dw1, m->sh_s1_dw1, buf_b);
    z8_a1a_k_pwconv1x1_neon(buf_b, 256, 16, 32, m->w_s1_pw1, m->q_s1_pw1, m->sh_s1_pw1, 1, NULL, buf_a);

    a1a_copy_bytes(res, buf_a, 8192u);
    z8_a1a_k_dwconv3x3_neon(buf_a, 16, 16, 32, 1, m->w_s1_dw2, m->q_s1_dw2, m->sh_s1_dw2, buf_b);
    z8_a1a_k_pwconv1x1_neon(buf_b, 256, 32, 32, m->w_s1_pw2, m->q_s1_pw2, m->sh_s1_pw2, 1, res, buf_a);

    z8_a1a_k_dwconv3x3_neon(buf_a, 16, 16, 32, 2, m->w_s2_dw1, m->q_s2_dw1, m->sh_s2_dw1, buf_b);
    z8_a1a_k_pwconv1x1_neon(buf_b, 64, 32, 64, m->w_s2_pw1, m->q_s2_pw1, m->sh_s2_pw1, 1, NULL, buf_a);

    a1a_copy_bytes(res, buf_a, 4096u);
    z8_a1a_k_pwconv1x1_neon(buf_a, 64, 64, 96, m->w_s2a_exp, m->q_s2a_exp, m->sh_s2a_exp, 1, NULL, buf_b);
    z8_a1a_k_dwconv3x3_neon(buf_b, 8, 8, 96, 1, m->w_s2a_dw, m->q_s2a_dw, m->sh_s2a_dw, buf_a);
    z8_a1a_k_pwconv1x1_neon(buf_a, 64, 96, 64, m->w_s2a_prj, m->q_s2a_prj, m->sh_s2a_prj, 1, res, buf_b);
    a1a_copy_bytes(buf_a, buf_b, 4096u);

    z8_a1a_k_dwconv3x3_neon(buf_a, 8, 8, 64, 2, m->w_s3_dw1, m->q_s3_dw1, m->sh_s3_dw1, buf_b);
    z8_a1a_k_pwconv1x1_neon(buf_b, 16, 64, 128, m->w_s3_pw1, m->q_s3_pw1, m->sh_s3_pw1, 1, NULL, buf_a);

    a1a_copy_bytes(res, buf_a, 2048u);
    z8_a1a_k_pwconv1x1_neon(buf_a, 16, 128, 144, m->w_s3a_exp, m->q_s3a_exp, m->sh_s3a_exp, 1, NULL, buf_b);
    z8_a1a_k_dwconv3x3_neon(buf_b, 4, 4, 144, 1, m->w_s3a_dw, m->q_s3a_dw, m->sh_s3a_dw, buf_a);
    z8_a1a_k_pwconv1x1_neon(buf_a, 16, 144, 128, m->w_s3a_prj, m->q_s3a_prj, m->sh_s3a_prj, 1, res, buf_b);
    a1a_copy_bytes(buf_a, buf_b, 2048u);

    a1a_copy_bytes(res, buf_a, 2048u);
    z8_a1a_k_dwconv3x3_neon(buf_a, 4, 4, 128, 1, m->w_s3b_dw, m->q_s3b_dw, m->sh_s3b_dw, buf_b);
    z8_a1a_k_pwconv1x1_neon(buf_b, 16, 128, 128, m->w_s3b_pw, m->q_s3b_pw, m->sh_s3b_pw, 1, res, buf_a);

    z8_a1a_k_gdc4x4_neon(buf_a, 128, m->w_gdc, m->q_gdc, m->sh_gdc, buf_b);
    z8_a1a_k_fc128_to_64_l2norm_neon(buf_b, m->w_fc, m->q_fc, m->sh_fc, (int32_t *)buf_a, out_embed);
    return 0;
}

int z8_a1a_align_and_infer_nv12(
    const z8_land5_model_t *land5_model,
    const z8_a1a_model_t   *a1a_model,
    const z8_nv12_frame_t  *frame,
    int32_t                 box_x0,
    int32_t                 box_y0,
    int32_t                 box_x1,
    int32_t                 box_y1,
    int32_t                 use_neon,
    int8_t                 *workspace,
    size_t                  workspace_bytes,
    int8_t                  out_embed[64],
    int32_t                 out_lm_q8_opt[10]
) {
    if (!land5_model || !a1a_model || !frame || !workspace || !out_embed) return -1;
    if (workspace_bytes < Z8_A1A_PIPELINE_WS_BYTES) return -2;

    int8_t *roi_buf  = workspace;                                   /*  9,216 B */
    int8_t *crop_buf = workspace + Z8_LAND5_INPUT_BYTES;            /* 16,384 B */
    int8_t *scratch  = crop_buf + 16384u;                           /* 40,960 B (reused for Land5 12K + A1a 40K!) */

    int rc = z8_land5_align_face_64x64_rgb0(
        land5_model, frame, box_x0, box_y0, box_x1, box_y1,
        307, /* 1.20x expand */
        use_neon, roi_buf, scratch, Z8_A1A_SCRATCH_BYTES, crop_buf, out_lm_q8_opt
    );
    if (rc != 0) return rc;

    return use_neon
        ? z8_a1a_infer_neon(a1a_model, crop_buf, scratch, Z8_A1A_SCRATCH_BYTES, out_embed)
        : z8_a1a_infer_scalar(a1a_model, crop_buf, scratch, Z8_A1A_SCRATCH_BYTES, out_embed);
}
