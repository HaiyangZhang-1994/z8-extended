/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 BODYNP V1 Pure-Integer ARMv8.0-A Cortex-A53 NEON Kernels
 *
 * STRICT EL1 HARDWARE GUARANTEES (verified by audit_aarch64_el1.py):
 *   1. ZERO floating-point instructions (fp_insns == 0, including ZERO fmov!)
 *   2. ZERO ARMv8.2+ instructions (NO sdot/udot/fmla.h — strictly ARMv8.0-A!)
 *   3. ZERO Q/D-register stack spills (q_spill_insns == 0)
 *   4. SCTLR_EL1.A == 1 strict-alignment safe via element-size-1 ld1/st1
 *   5. BIT-EXACT 0-LSB match with z8_bodynp_runtime.c scalar & eval_bodynp_v1_release.py!
 *   6. ZERO writable .data/.bss globals, ZERO external libc calls
 */

#include "z8_bodynp_runtime.h"

#if (defined(__ARM_NEON) || defined(__aarch64__)) && !defined(Z8_BODYNP_FORCE_SCALAR)
#include <arm_neon.h>
#define Z8_BODYNP_NEON 1
#else
#define Z8_BODYNP_NEON 0
#endif

#if defined(__aarch64__) && defined(__ELF__) && !defined(Z8_BODYNP_HOST_TEST)
#define Z8_BODYNP_NEON_SEC(nm) __attribute__((section(".bodynp_v1.text." #nm)))
#else
#define Z8_BODYNP_NEON_SEC(nm)
#endif

#define BNP_ALWAYS_INLINE static __attribute__((always_inline)) inline

#if Z8_BODYNP_NEON
BNP_ALWAYS_INLINE int8x16_t bnp_ld1q_s8(const int8_t *p) {
    int8x16_t v;
    __asm__ volatile("ld1 {%0.16b}, [%1]" : "=w"(v) : "r"(p) : "memory");
    return v;
}

BNP_ALWAYS_INLINE int8x8_t bnp_ld1_s8(const int8_t *p) {
    int8x8_t v;
    __asm__ volatile("ld1 {%0.8b}, [%1]" : "=w"(v) : "r"(p) : "memory");
    return v;
}

BNP_ALWAYS_INLINE void bnp_st1_s8(int8_t *p, int8x8_t v) {
    __asm__ volatile("st1 {%0.8b}, [%1]" :: "w"(v), "r"(p) : "memory");
}

BNP_ALWAYS_INLINE int32x4x2_t bnp_ld2q_s32(const z8_bodynp_qparam_t *qp) {
    return vld2q_s32((const int32_t *)__builtin_assume_aligned(qp, 4));
}

/* Pure-integer horizontal 4x int32 sum via ADDP + UMOV (ZERO fmov!) */
BNP_ALWAYS_INLINE int32_t bnp_hsum_s32(int32x4_t acc) {
    int32x4_t t;
    int32_t res;
    __asm__(
        "addp %0.4s, %2.4s, %2.4s\n\t"
        "addp %0.4s, %0.4s, %0.4s\n\t"
        "umov %w1, %0.s[0]"
        : "=&w"(t), "=r"(res)
        : "w"(acc)
    );
    return res;
}

BNP_ALWAYS_INLINE int32x4_t bnp_scale_vec_s32(int32x4_t acc, int32x4_t bias, int32x4_t mult, int32x4_t vsh) {
    int32x4_t z   = vdupq_n_s32(0);
    int32x4_t lsh = vmaxq_s32(vsh, z);
    int32x4_t rsh = vminq_s32(vsh, z);
    int32x4_t a   = vshlq_s32(vaddq_s32(acc, bias), lsh);
    return vrshlq_s32(vqrdmulhq_s32(a, mult), rsh);
}
#endif

BNP_ALWAYS_INLINE int32_t bnp_k_sqrdmulh_s32(int32_t a, int32_t b) {
    return (int32_t)(((int64_t)a * (int64_t)b + (1LL << 30)) >> 31);
}

BNP_ALWAYS_INLINE int32_t bnp_k_rshl_s32(int32_t x, int8_t shift) {
    if (shift < 0) {
        uint8_t r = (uint8_t)(-shift);
        return (int32_t)(((int64_t)x + (1LL << (r - 1u))) >> r);
    }
    if (shift > 0) {
        return (int32_t)((uint32_t)x << (uint8_t)shift);
    }
    return x;
}

BNP_ALWAYS_INLINE int32_t bnp_k_scale_s32(int32_t acc, int32_t bias, int32_t mult_q31, int8_t shift) {
    int32_t a = (int32_t)((uint32_t)acc + (uint32_t)bias);
    if (shift > 0) {
        a = (int32_t)((uint32_t)a << (uint8_t)shift);
        return bnp_k_sqrdmulh_s32(a, mult_q31);
    }
    return bnp_k_rshl_s32(bnp_k_sqrdmulh_s32(a, mult_q31), shift);
}

BNP_ALWAYS_INLINE int8_t bnp_k_clamp_relu_i8(int32_t v) {
    if (v < 0)   v = 0;
    if (v > 127) v = 127;
    return (int8_t)v;
}

BNP_ALWAYS_INLINE uint64_t bnp_k_isqrt64(uint64_t n) {
    if (n == 0ULL) return 0ULL;
    uint64_t x = 1ULL << ((64u - (uint32_t)__builtin_clzll((unsigned long long)n) + 1u) >> 1);
    uint64_t y = (x + n / x) >> 1;
    while (y < x) {
        x = y;
        y = (x + n / x) >> 1;
    }
    return x;
}

/* ============================================================================
 * Kernel 1: Stem Conv3x3 s=2 (Cin=4 RGB0 -> Cout=16, pad=1, ReLU)
 *   Strictly uses caller-saved v0..v7, ZERO calls inside loop, ZERO Q-spills!
 * ============================================================================ */

#if Z8_BODYNP_NEON
static Z8_BODYNP_NEON_SEC(bnp_stem_interior_px) __attribute__((noinline)) void bnp_stem_interior_px(
    const int8_t *r0, const int8_t *r1, const int8_t *r2,
    const int8_t *w, const z8_bodynp_qparam_t *qp, const int8_t *sh,
    int8_t *out_px
) {
    int8x8_t p0_lo = bnp_ld1_s8(r0);
    int8x8_t p1_lo = bnp_ld1_s8(r1);
    int8x8_t p2_lo = bnp_ld1_s8(r2);

    for (int32_t oc = 0; oc < 16; ++oc) {
        const int8_t *wf = w + (size_t)oc * 36u;
        int32x4_t acc = vdupq_n_s32(0);
        acc = vpadalq_s16(acc, vmull_s8(p0_lo, bnp_ld1_s8(wf + 0)));
        acc = vpadalq_s16(acc, vmull_s8(p1_lo, bnp_ld1_s8(wf + 12)));
        acc = vpadalq_s16(acc, vmull_s8(p2_lo, bnp_ld1_s8(wf + 24)));

        int32_t sum = bnp_hsum_s32(acc);
        sum += (int32_t)r0[8]  * (int32_t)wf[8]  + (int32_t)r0[9]  * (int32_t)wf[9]
             + (int32_t)r0[10] * (int32_t)wf[10] + (int32_t)r0[11] * (int32_t)wf[11];
        sum += (int32_t)r1[8]  * (int32_t)wf[20] + (int32_t)r1[9]  * (int32_t)wf[21]
             + (int32_t)r1[10] * (int32_t)wf[22] + (int32_t)r1[11] * (int32_t)wf[23];
        sum += (int32_t)r2[8]  * (int32_t)wf[32] + (int32_t)r2[9]  * (int32_t)wf[33]
             + (int32_t)r2[10] * (int32_t)wf[34] + (int32_t)r2[11] * (int32_t)wf[35];

        out_px[oc] = bnp_k_clamp_relu_i8(
            bnp_k_scale_s32(sum, qp[oc].bias, qp[oc].mult_q31, sh[oc])
        );
    }
}
#endif

Z8_BODYNP_NEON_SEC(z8_bodynp_k_stem_neon) void z8_bodynp_k_stem_neon(
    const int8_t *in, int32_t in_h, int32_t in_w,
    const int8_t *w, const z8_bodynp_qparam_t *qp, const int8_t *sh,
    int8_t *out
) {
    int32_t out_h = in_h >> 1;
    int32_t out_w = in_w >> 1;
    size_t row_stride = (size_t)in_w * 4u;

    for (int32_t oy = 0; oy < out_h; ++oy) {
        int32_t iyb = (oy << 1) - 1;
        for (int32_t ox = 0; ox < out_w; ++ox) {
            int32_t ixb = (ox << 1) - 1;
            int8_t *out_px = out + ((size_t)oy * (size_t)out_w + (size_t)ox) * 16u;

#if Z8_BODYNP_NEON
            if (iyb >= 0 && (iyb + 2) < in_h && ixb >= 0 && (ixb + 2) < in_w) {
                const int8_t *r0 = in + (size_t)(iyb + 0) * row_stride + (size_t)ixb * 4u;
                bnp_stem_interior_px(r0, r0 + row_stride, r0 + 2u * row_stride, w, qp, sh, out_px);
                continue;
            }
#endif
            for (int32_t oc = 0; oc < 16; ++oc) {
                const int8_t *wf = w + (size_t)oc * 36u;
                int32_t sum = 0;
                for (int32_t ky = 0; ky < 3; ++ky) {
                    int32_t iy = iyb + ky;
                    if (iy < 0 || iy >= in_h) continue;
                    const int8_t *row = in + (size_t)iy * row_stride;
                    for (int32_t kx = 0; kx < 3; ++kx) {
                        int32_t ix = ixb + kx;
                        if (ix < 0 || ix >= in_w) continue;
                        const int8_t *p  = row + (size_t)ix * 4u;
                        const int8_t *wk = wf  + (size_t)(ky * 3 + kx) * 4u;
                        sum += (int32_t)p[0] * (int32_t)wk[0] + (int32_t)p[1] * (int32_t)wk[1]
                             + (int32_t)p[2] * (int32_t)wk[2] + (int32_t)p[3] * (int32_t)wk[3];
                    }
                }
                out_px[oc] = bnp_k_clamp_relu_i8(
                    bnp_k_scale_s32(sum, qp[oc].bias, qp[oc].mult_q31, sh[oc])
                );
            }
        }
    }
}

/* ============================================================================
 * Kernel 2: Depthwise Conv3x3 (ch multiple of 16, per-ch signed shift, ReLU)
 * ============================================================================ */

Z8_BODYNP_NEON_SEC(z8_bodynp_k_dwconv3x3_neon) void z8_bodynp_k_dwconv3x3_neon(
    const int8_t *in, int32_t in_h, int32_t in_w, int32_t ch, int32_t stride,
    const int8_t *w, const z8_bodynp_qparam_t *qp, const int8_t *sh,
    int8_t *out
) {
    int32_t out_h = (stride == 2) ? (in_h >> 1) : in_h;
    int32_t out_w = (stride == 2) ? (in_w >> 1) : in_w;

    for (int32_t oy = 0; oy < out_h; ++oy) {
        int32_t iy_base = oy * stride - 1;
        for (int32_t ox = 0; ox < out_w; ++ox) {
            int32_t ix_base = ox * stride - 1;
            int8_t *out_px = out + ((size_t)oy * (size_t)out_w + (size_t)ox) * (size_t)ch;

#if Z8_BODYNP_NEON
            for (int32_t c = 0; c < ch; c += 8) {
                int32x4_t acc_lo = vdupq_n_s32(0);
                int32x4_t acc_hi = vdupq_n_s32(0);

                for (int32_t ky = 0; ky < 3; ++ky) {
                    int32_t iy = iy_base + ky;
                    if (iy < 0 || iy >= in_h) continue;
                    const int8_t *in_row = in + (size_t)iy * (size_t)in_w * (size_t)ch;
                    for (int32_t kx = 0; kx < 3; ++kx) {
                        int32_t ix = ix_base + kx;
                        if (ix < 0 || ix >= in_w) continue;
                        const int8_t *pin = in_row + (size_t)ix * (size_t)ch + (size_t)c;
                        const int8_t *pw  = w + (size_t)(ky * 3 + kx) * (size_t)ch + (size_t)c;
                        int16x8_t prod = vmull_s8(bnp_ld1_s8(pin), bnp_ld1_s8(pw));
                        acc_lo = vaddw_s16(acc_lo, vget_low_s16(prod));
                        acc_hi = vaddw_s16(acc_hi, vget_high_s16(prod));
                    }
                }

                int16x8_t sh16   = vmovl_s8(bnp_ld1_s8(&sh[c]));
                int32x4_t vzero  = vdupq_n_s32(0);
                int32x4_t vmax   = vdupq_n_s32(127);

                int32x4x2_t bm0 = bnp_ld2q_s32(&qp[c]);
                acc_lo = vminq_s32(vmaxq_s32(
                    bnp_scale_vec_s32(acc_lo, bm0.val[0], bm0.val[1], vmovl_s16(vget_low_s16(sh16))),
                    vzero), vmax);

                int32x4x2_t bm1 = bnp_ld2q_s32(&qp[c + 4]);
                acc_hi = vminq_s32(vmaxq_s32(
                    bnp_scale_vec_s32(acc_hi, bm1.val[0], bm1.val[1], vmovl_s16(vget_high_s16(sh16))),
                    vzero), vmax);

                int16x8_t s16 = vcombine_s16(vqmovn_s32(acc_lo), vqmovn_s32(acc_hi));
                bnp_st1_s8(out_px + c, vqmovn_s16(s16));
            }
#else
            for (int32_t c = 0; c < ch; ++c) {
                int32_t acc = 0;
                for (int32_t ky = 0; ky < 3; ++ky) {
                    int32_t iy = iy_base + ky;
                    if (iy < 0 || iy >= in_h) continue;
                    const int8_t *in_row = in + (size_t)iy * (size_t)in_w * (size_t)ch;
                    for (int32_t kx = 0; kx < 3; ++kx) {
                        int32_t ix = ix_base + kx;
                        if (ix < 0 || ix >= in_w) continue;
                        acc += (int32_t)in_row[(size_t)ix * (size_t)ch + (size_t)c] *
                               (int32_t)w[(size_t)(ky * 3 + kx) * (size_t)ch + (size_t)c];
                    }
                }
                out_px[c] = bnp_k_clamp_relu_i8(
                    bnp_k_scale_s32(acc, qp[c].bias, qp[c].mult_q31, sh[c])
                );
            }
#endif
        }
    }
}

/* ============================================================================
 * Kernel 3: Pointwise Conv1x1 (cin multiple of 16, cout multiple of 2)
 * ============================================================================ */

Z8_BODYNP_NEON_SEC(z8_bodynp_k_pwconv1x1_neon) void z8_bodynp_k_pwconv1x1_neon(
    const int8_t *in, int32_t pixels, int32_t cin, int32_t cout,
    const int8_t *w, const z8_bodynp_qparam_t *qp, const int8_t *sh,
    const int8_t *residual_in,
    int8_t *out
) {
    for (int32_t p = 0; p < pixels; ++p) {
        const int8_t *in_px  = in  + (size_t)p * (size_t)cin;
        int8_t       *out_px = out + (size_t)p * (size_t)cout;
        const int8_t *res_px = residual_in ? (residual_in + (size_t)p * (size_t)cout) : (const int8_t *)0;

        for (int32_t oc = 0; oc < cout; oc += 2) {
            const int8_t *w0 = w + (size_t)oc * (size_t)cin;
            const int8_t *w1 = w0 + (size_t)cin;
            int32_t sum0 = 0;
            int32_t sum1 = 0;

#if Z8_BODYNP_NEON
            int32x4_t acc0 = vdupq_n_s32(0);
            int32x4_t acc1 = vdupq_n_s32(0);
            for (int32_t ic = 0; ic < cin; ic += 16) {
                int8x16_t va  = bnp_ld1q_s8(in_px + ic);
                int8x16_t vw0 = bnp_ld1q_s8(w0 + ic);
                acc0 = vpadalq_s16(acc0, vmull_s8(vget_low_s8(va),  vget_low_s8(vw0)));
                acc0 = vpadalq_s16(acc0, vmull_s8(vget_high_s8(va), vget_high_s8(vw0)));

                int8x16_t vw1 = bnp_ld1q_s8(w1 + ic);
                acc1 = vpadalq_s16(acc1, vmull_s8(vget_low_s8(va),  vget_low_s8(vw1)));
                acc1 = vpadalq_s16(acc1, vmull_s8(vget_high_s8(va), vget_high_s8(vw1)));
            }
            sum0 = bnp_hsum_s32(acc0);
            sum1 = bnp_hsum_s32(acc1);
#else
            for (int32_t ic = 0; ic < cin; ++ic) {
                int32_t a = (int32_t)in_px[ic];
                sum0 += a * (int32_t)w0[ic];
                sum1 += a * (int32_t)w1[ic];
            }
#endif
            int32_t y0 = bnp_k_scale_s32(sum0, qp[oc].bias,     qp[oc].mult_q31,     sh[oc]);
            int32_t y1 = bnp_k_scale_s32(sum1, qp[oc + 1].bias, qp[oc + 1].mult_q31, sh[oc + 1]);
            if (res_px) {
                y0 += (int32_t)res_px[oc];
                y1 += (int32_t)res_px[oc + 1];
            }
            out_px[oc]     = bnp_k_clamp_relu_i8(y0);
            out_px[oc + 1] = bnp_k_clamp_relu_i8(y1);
        }
    }
}

/* ============================================================================
 * Kernel 4: 2-Stripe Horizontal Mean Pool (HxWx128 -> 256) + FC (256->64)
 *           + isqrt64 L2-Norm -> Q7 [-127..127] (0-LSB match with Python!)
 * ============================================================================ */

Z8_BODYNP_NEON_SEC(z8_bodynp_k_hpool2_fc256_to_64_l2norm_neon) void z8_bodynp_k_hpool2_fc256_to_64_l2norm_neon(
    const int8_t *in_h_w_128, int32_t h, int32_t w,
    const int8_t *w_64x256, const z8_bodynp_qparam_t *qp64, const int8_t *sh64,
    int8_t *feat256, int32_t *raw64,
    int8_t out_q7[64]
) {
    int32_t hh       = h >> 1;
    int32_t area_top = hh * w;
    int32_t area_bot = (h - hh) * w;
    int32_t half_top = area_top >> 1;
    int32_t half_bot = area_bot >> 1;

    for (int32_t c = 0; c < 128; ++c) {
        int32_t st = 0;
        for (int32_t y = 0; y < hh; ++y) {
            const int8_t *row = in_h_w_128 + (size_t)y * (size_t)w * 128u + (size_t)c;
            for (int32_t x = 0; x < w; ++x) st += (int32_t)row[(size_t)x * 128u];
        }
        int32_t sb = 0;
        for (int32_t y = hh; y < h; ++y) {
            const int8_t *row = in_h_w_128 + (size_t)y * (size_t)w * 128u + (size_t)c;
            for (int32_t x = 0; x < w; ++x) sb += (int32_t)row[(size_t)x * 128u];
        }
        feat256[c]       = (int8_t)((st + half_top) / area_top);
        feat256[128 + c] = (int8_t)((sb + half_bot) / area_bot);
    }

    uint64_t norm_sq = 0ULL;
    for (int32_t oc = 0; oc < 64; ++oc) {
        const int8_t *wrow = w_64x256 + (size_t)oc * 256u;
        int32_t sum = 0;
#if Z8_BODYNP_NEON
        int32x4_t acc = vdupq_n_s32(0);
        for (int32_t ic = 0; ic < 256; ic += 16) {
            int8x16_t va = bnp_ld1q_s8(feat256 + ic);
            int8x16_t vw = bnp_ld1q_s8(wrow + ic);
            acc = vpadalq_s16(acc, vmull_s8(vget_low_s8(va),  vget_low_s8(vw)));
            acc = vpadalq_s16(acc, vmull_s8(vget_high_s8(va), vget_high_s8(vw)));
        }
        sum = bnp_hsum_s32(acc);
#else
        for (int32_t ic = 0; ic < 256; ++ic) sum += (int32_t)feat256[ic] * (int32_t)wrow[ic];
#endif
        int32_t v = bnp_k_scale_s32(sum, qp64[oc].bias, qp64[oc].mult_q31, sh64[oc]);
        raw64[oc] = v;
        norm_sq += (uint64_t)((int64_t)v * (int64_t)v);
    }

    uint64_t norm = bnp_k_isqrt64(norm_sq);
    if (norm == 0ULL) norm = 1ULL;
    int64_t denom = (int64_t)norm;

#if defined(__clang__)
#pragma clang loop vectorize(disable) unroll(disable)
#endif
    for (int32_t oc = 0; oc < 64; ++oc) {
        int64_t num = (int64_t)raw64[oc] * 127LL;
        int64_t q = (num >= 0) ? (num / denom) : -((-num + denom - 1LL) / denom);
        if (q < -127) q = -127;
        if (q >  127) q =  127;
        out_q7[oc] = (int8_t)q;
    }
}

/* ============================================================================
 * Kernel 5: 64-D Q7 Cosine Similarity -> Q15 [-32768..32767] (Zero FP)
 * ============================================================================ */

Z8_BODYNP_NEON_SEC(z8_bodynp_cosine_q7_to_q15_neon) int32_t z8_bodynp_cosine_q7_to_q15_neon(
    const int8_t a[64], const int8_t b[64]
) {
    int64_t  dot = 0;
    uint64_t na  = 0ULL;
    uint64_t nb  = 0ULL;
#if Z8_BODYNP_NEON
    int32x4_t acc_dot = vdupq_n_s32(0);
    int32x4_t acc_na  = vdupq_n_s32(0);
    int32x4_t acc_nb  = vdupq_n_s32(0);
#if defined(__clang__)
#pragma clang loop unroll(disable)
#endif
    for (int32_t i = 0; i < 64; i += 16) {
        int8x16_t va = bnp_ld1q_s8(a + i);
        int8x16_t vb = bnp_ld1q_s8(b + i);
        int8x8_t  al = vget_low_s8(va);
        int8x8_t  ah = vget_high_s8(va);
        int8x8_t  bl = vget_low_s8(vb);
        int8x8_t  bh = vget_high_s8(vb);
        acc_dot = vpadalq_s16(acc_dot, vmull_s8(al, bl));
        acc_dot = vpadalq_s16(acc_dot, vmull_s8(ah, bh));
        acc_na  = vpadalq_s16(acc_na,  vmull_s8(al, al));
        acc_na  = vpadalq_s16(acc_na,  vmull_s8(ah, ah));
        acc_nb  = vpadalq_s16(acc_nb,  vmull_s8(bl, bl));
        acc_nb  = vpadalq_s16(acc_nb,  vmull_s8(bh, bh));
    }
    dot = (int64_t)bnp_hsum_s32(acc_dot);
    na  = (uint64_t)(uint32_t)bnp_hsum_s32(acc_na);
    nb  = (uint64_t)(uint32_t)bnp_hsum_s32(acc_nb);
#else
    for (int32_t i = 0; i < 64; ++i) {
        int32_t ai = (int32_t)a[i];
        int32_t bi = (int32_t)b[i];
        dot += (int64_t)ai * (int64_t)bi;
        na  += (uint64_t)(int64_t)(ai * ai);
        nb  += (uint64_t)(int64_t)(bi * bi);
    }
#endif
    if (na == 0ULL || nb == 0ULL) return 0;
    uint64_t denom = bnp_k_isqrt64(na * nb);
    if (denom == 0ULL) return 0;
    int64_t num  = dot * 32767LL;
    int64_t half = (int64_t)(denom >> 1);
    int64_t sim  = (num >= 0) ? ((num + half) / (int64_t)denom)
                              : ((num - half) / (int64_t)denom);
    if (sim >  32767LL) sim =  32767LL;
    if (sim < -32768LL) sim = -32768LL;
    return (int32_t)sim;
}
