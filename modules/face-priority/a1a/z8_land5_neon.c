/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Nikon Z8 Z8Land5-INT8 Pure-Integer ARMv8.0-A Cortex-A53 NEON Kernels
 *
 * STRICT GUARANTEES (verified by audit_el1_elf.py):
 *   1. ZERO floating-point instructions (fp_insns == 0)
 *   2. ZERO ARMv8.2+ instructions (NO sdot/udot/fmla.h — ARMv8.0-A only!)
 *   3. ZERO Q-register stack spills (q_spill_insns == 0)
 *   4. SCTLR_EL1.A == 1 strict-alignment safe via element-size-1 ld1/st1
 *   5. BIT-EXACT 0-diff match with z8_land5_int8.c scalar reference!
 *   6. ZERO writable .data/.bss sections
 */

#include "z8_land5_int8.h"

#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#define Z8_L5_NEON 1
#else
#define Z8_L5_NEON 0
#endif

#if Z8_L5_NEON
static inline int8x16_t l5_ld1q_s8(const int8_t *p) {
    int8x16_t v;
    __asm__ volatile("ld1 {%0.16b}, [%1]" : "=w"(v) : "r"(p) : "memory");
    return v;
}

static inline int8x8_t l5_ld1_s8(const int8_t *p) {
    int8x8_t v;
    __asm__ volatile("ld1 {%0.8b}, [%1]" : "=w"(v) : "r"(p) : "memory");
    return v;
}

static inline void l5_st1_s8(int8_t *p, int8x8_t v) {
    __asm__ volatile("st1 {%0.8b}, [%1]" :: "w"(v), "r"(p) : "memory");
}

static inline int32x4x2_t l5_ld2q_s32(const z8_qparam_ch_t *qp) {
    return vld2q_s32((const int32_t *)__builtin_assume_aligned(qp, 4));
}
#endif

static inline int32_t l5_sqrdmulh_s32(int32_t a, int32_t b) {
    return (int32_t)(((int64_t)a * (int64_t)b + (1LL << 30)) >> 31);
}

static inline int32_t l5_rshl_s32(int32_t x, int8_t shift) {
    if (shift < 0) {
        uint8_t r = (uint8_t)(-shift);
        return (int32_t)(((int64_t)x + (1LL << (r - 1u))) >> r);
    }
    if (shift > 0) {
        return (int32_t)((int64_t)x << (uint8_t)shift);
    }
    return x;
}

static inline int32_t l5_scale_s32(int32_t acc, int32_t bias, int32_t mult_q31, int8_t shift) {
    int32_t a = acc + bias;
    if (shift > 0) {
        a = (int32_t)((uint32_t)a << (uint8_t)shift);
        return l5_sqrdmulh_s32(a, mult_q31);
    }
    return l5_rshl_s32(l5_sqrdmulh_s32(a, mult_q31), shift);
}

static inline int8_t l5_requant_i8(
    int32_t acc, int32_t bias, int32_t mult_q31, int8_t shift,
    int32_t lo, int32_t hi
) {
    int32_t v = l5_scale_s32(acc, bias, mult_q31, shift);
    if (v < lo) v = lo;
    if (v > hi) v = hi;
    return (int8_t)v;
}

#if Z8_L5_NEON
static inline int32x4_t l5_scale_vec_s32(int32x4_t acc, int32x4_t bias, int32x4_t mult, int32x4_t vsh) {
    int32x4_t z = vdupq_n_s32(0);
    int32x4_t lsh = vmaxq_s32(vsh, z);
    int32x4_t rsh = vminq_s32(vsh, z);
    int32x4_t a = vshlq_s32(vaddq_s32(acc, bias), lsh);
    return vrshlq_s32(vqrdmulhq_s32(a, mult), rsh);
}
#endif

/* ============================================================================
 * Kernel 1: Stem Conv3x3 s=2 (Cin=4 padded RGB0 -> Cout=8, pad=1, ReLU)
 * ============================================================================ */

void z8_land5_k_stem_neon(
    const int8_t *in, int32_t in_h, int32_t in_w,
    const int8_t *w, const z8_qparam_ch_t *qp, const int8_t *sh,
    int8_t *out
) {
    int32_t out_h = in_h >> 1;
    int32_t out_w = in_w >> 1;
    size_t row_stride = (size_t)in_w * 4u;

    for (int32_t oy = 0; oy < out_h; ++oy) {
        int32_t iyb = (oy << 1) - 1;
        for (int32_t ox = 0; ox < out_w; ++ox) {
            int32_t ixb = (ox << 1) - 1;
            int8_t *out_px = out + ((size_t)oy * (size_t)out_w + (size_t)ox) * 8u;

#if Z8_L5_NEON
            if (iyb >= 0 && (iyb + 2) < in_h && ixb >= 0 && (ixb + 2) < in_w) {
                const int8_t *r0 = in + (size_t)(iyb + 0) * row_stride + (size_t)ixb * 4u;
                const int8_t *r1 = r0 + row_stride;
                const int8_t *r2 = r1 + row_stride;

                int8x8_t p0_lo = l5_ld1_s8(r0);
                int8x8_t p1_lo = l5_ld1_s8(r1);
                int8x8_t p2_lo = l5_ld1_s8(r2);

                for (int32_t oc = 0; oc < 8; ++oc) {
                    const int8_t *wf = w + (size_t)oc * 36u;
                    int32x4_t acc = vdupq_n_s32(0);
                    acc = vpadalq_s16(acc, vmull_s8(p0_lo, l5_ld1_s8(wf + 0)));
                    acc = vpadalq_s16(acc, vmull_s8(p1_lo, l5_ld1_s8(wf + 12)));
                    acc = vpadalq_s16(acc, vmull_s8(p2_lo, l5_ld1_s8(wf + 24)));

                    int32_t sum = vaddvq_s32(acc);
                    sum += (int32_t)r0[8]  * (int32_t)wf[8]  + (int32_t)r0[9]  * (int32_t)wf[9]
                         + (int32_t)r0[10] * (int32_t)wf[10] + (int32_t)r0[11] * (int32_t)wf[11];
                    sum += (int32_t)r1[8]  * (int32_t)wf[20] + (int32_t)r1[9]  * (int32_t)wf[21]
                         + (int32_t)r1[10] * (int32_t)wf[22] + (int32_t)r1[11] * (int32_t)wf[23];
                    sum += (int32_t)r2[8]  * (int32_t)wf[32] + (int32_t)r2[9]  * (int32_t)wf[33]
                         + (int32_t)r2[10] * (int32_t)wf[34] + (int32_t)r2[11] * (int32_t)wf[35];

                    out_px[oc] = l5_requant_i8(sum, qp[oc].bias, qp[oc].mult_q31, sh[oc], 0, 127);
                }
                continue;
            }
#endif
            for (int32_t oc = 0; oc < 8; ++oc) {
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
                out_px[oc] = l5_requant_i8(sum, qp[oc].bias, qp[oc].mult_q31, sh[oc], 0, 127);
            }
        }
    }
}

/* ============================================================================
 * Kernel 2: Depthwise Conv3x3 (stride 1 or 2, ch multiple of 8, per-ch shift)
 * ============================================================================ */

void z8_land5_k_dwconv3x3_neon(
    const int8_t *in, int32_t in_h, int32_t in_w, int32_t ch, int32_t stride,
    const int8_t *w, const z8_qparam_ch_t *qp, const int8_t *sh,
    int8_t *out
) {
    int32_t out_h = (stride == 2) ? (in_h >> 1) : in_h;
    int32_t out_w = (stride == 2) ? (in_w >> 1) : in_w;

    for (int32_t oy = 0; oy < out_h; ++oy) {
        int32_t iy_base = oy * stride - 1;
        for (int32_t ox = 0; ox < out_w; ++ox) {
            int32_t ix_base = ox * stride - 1;
            int8_t *out_px = out + ((size_t)oy * (size_t)out_w + (size_t)ox) * (size_t)ch;

#if Z8_L5_NEON
            int32x4_t vzero = vdupq_n_s32(0);
            int32x4_t vmax  = vdupq_n_s32(127);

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
                        int16x8_t prod = vmull_s8(l5_ld1_s8(pin), l5_ld1_s8(pw));
                        acc_lo = vaddw_s16(acc_lo, vget_low_s16(prod));
                        acc_hi = vaddw_s16(acc_hi, vget_high_s16(prod));
                    }
                }

                int16x8_t sh16 = vmovl_s8(l5_ld1_s8(&sh[c]));
                int32x4_t vsh_lo = vmovl_s16(vget_low_s16(sh16));
                int32x4_t vsh_hi = vmovl_s16(vget_high_s16(sh16));

                int32x4x2_t bm0 = l5_ld2q_s32(&qp[c]);
                acc_lo = vminq_s32(vmaxq_s32(
                    l5_scale_vec_s32(acc_lo, bm0.val[0], bm0.val[1], vsh_lo),
                    vzero), vmax);

                int32x4x2_t bm1 = l5_ld2q_s32(&qp[c + 4]);
                acc_hi = vminq_s32(vmaxq_s32(
                    l5_scale_vec_s32(acc_hi, bm1.val[0], bm1.val[1], vsh_hi),
                    vzero), vmax);

                int16x8_t s16 = vcombine_s16(vqmovn_s32(acc_lo), vqmovn_s32(acc_hi));
                l5_st1_s8(out_px + c, vqmovn_s16(s16));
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
                out_px[c] = l5_requant_i8(acc, qp[c].bias, qp[c].mult_q31, sh[c], 0, 127);
            }
#endif
        }
    }
}

/* ============================================================================
 * Kernel 3: Pointwise Conv1x1 (cin multiple of 8, cout multiple of 2)
 * ============================================================================ */

void z8_land5_k_pwconv1x1_neon(
    const int8_t *in, int32_t pixels, int32_t cin, int32_t cout,
    const int8_t *w, const z8_qparam_ch_t *qp, const int8_t *sh,
    int32_t relu_act, const int8_t *residual_in,
    int8_t *out
) {
    int32_t min_val = relu_act ? 0 : -127;

    for (int32_t p = 0; p < pixels; ++p) {
        const int8_t *in_px  = in  + (size_t)p * (size_t)cin;
        int8_t       *out_px = out + (size_t)p * (size_t)cout;
        const int8_t *res_px = residual_in ? (residual_in + (size_t)p * (size_t)cout) : NULL;

        for (int32_t oc = 0; oc < cout; oc += 2) {
            const int8_t *w0 = w + (size_t)oc * (size_t)cin;
            const int8_t *w1 = w0 + (size_t)cin;
            int32_t sum0 = 0;
            int32_t sum1 = 0;

#if Z8_L5_NEON
            int32x4_t acc0 = vdupq_n_s32(0);
            int32x4_t acc1 = vdupq_n_s32(0);
            int32_t ic = 0;
            for (; ic + 16 <= cin; ic += 16) {
                int8x16_t va  = l5_ld1q_s8(in_px + ic);
                int8x16_t vw0 = l5_ld1q_s8(w0 + ic);
                acc0 = vpadalq_s16(acc0, vmull_s8(vget_low_s8(va),  vget_low_s8(vw0)));
                acc0 = vpadalq_s16(acc0, vmull_s8(vget_high_s8(va), vget_high_s8(vw0)));

                int8x16_t vw1 = l5_ld1q_s8(w1 + ic);
                acc1 = vpadalq_s16(acc1, vmull_s8(vget_low_s8(va),  vget_low_s8(vw1)));
                acc1 = vpadalq_s16(acc1, vmull_s8(vget_high_s8(va), vget_high_s8(vw1)));
            }
            for (; ic + 8 <= cin; ic += 8) {
                int8x8_t va  = l5_ld1_s8(in_px + ic);
                int8x8_t vw0 = l5_ld1_s8(w0 + ic);
                int8x8_t vw1 = l5_ld1_s8(w1 + ic);
                acc0 = vpadalq_s16(acc0, vmull_s8(va, vw0));
                acc1 = vpadalq_s16(acc1, vmull_s8(va, vw1));
            }
            sum0 = vaddvq_s32(acc0);
            sum1 = vaddvq_s32(acc1);
#else
            for (int32_t ic = 0; ic < cin; ++ic) {
                int32_t a = (int32_t)in_px[ic];
                sum0 += a * (int32_t)w0[ic];
                sum1 += a * (int32_t)w1[ic];
            }
#endif
            int32_t y0 = (int32_t)l5_requant_i8(
                sum0, qp[oc].bias, qp[oc].mult_q31, sh[oc], res_px ? -127 : min_val, 127
            );
            int32_t y1 = (int32_t)l5_requant_i8(
                sum1, qp[oc + 1].bias, qp[oc + 1].mult_q31, sh[oc + 1], res_px ? -127 : min_val, 127
            );
            if (res_px) {
                y0 += (int32_t)res_px[oc];
                y1 += (int32_t)res_px[oc + 1];
                if (y0 < min_val) y0 = min_val;
                if (y0 > 127)     y0 = 127;
                if (y1 < min_val) y1 = min_val;
                if (y1 > 127)     y1 = 127;
            }
            out_px[oc]     = (int8_t)y0;
            out_px[oc + 1] = (int8_t)y1;
        }
    }
}

/* ============================================================================
 * Kernel 4: FC1 (cin=576 -> cout=24, ReLU [0..127])
 * ============================================================================ */

void z8_land5_k_fc_relu_neon(
    const int8_t *in, int32_t cin, int32_t cout,
    const int8_t *w, const z8_qparam_ch_t *qp, const int8_t *sh,
    int8_t *out
) {
    for (int32_t oc = 0; oc < cout; ++oc) {
        const int8_t *wr = w + (size_t)oc * (size_t)cin;
        int32_t sum = 0;
#if Z8_L5_NEON
        int32x4_t acc = vdupq_n_s32(0);
        int32_t ic = 0;
        for (; ic + 16 <= cin; ic += 16) {
            int8x16_t va = l5_ld1q_s8(in + ic);
            int8x16_t vw = l5_ld1q_s8(wr + ic);
            acc = vpadalq_s16(acc, vmull_s8(vget_low_s8(va),  vget_low_s8(vw)));
            acc = vpadalq_s16(acc, vmull_s8(vget_high_s8(va), vget_high_s8(vw)));
        }
        for (; ic + 8 <= cin; ic += 8) {
            acc = vpadalq_s16(acc, vmull_s8(l5_ld1_s8(in + ic), l5_ld1_s8(wr + ic)));
        }
        sum = vaddvq_s32(acc);
#else
        for (int32_t ic = 0; ic < cin; ++ic) {
            sum += (int32_t)in[ic] * (int32_t)wr[ic];
        }
#endif
        out[oc] = l5_requant_i8(sum, qp[oc].bias, qp[oc].mult_q31, sh[oc], 0, 127);
    }
}

/* ============================================================================
 * Kernel 5: FC2 (cin=24 -> cout=10, Linear Q12 [-4096..8192])
 * ============================================================================ */

void z8_land5_k_fc_q12_neon(
    const int8_t *in, int32_t cin, int32_t cout,
    const int8_t *w, const z8_qparam_ch_t *qp, const int8_t *sh,
    int32_t *out_q12
) {
    for (int32_t oc = 0; oc < cout; ++oc) {
        const int8_t *wr = w + (size_t)oc * (size_t)cin;
        int32_t sum = 0;
#if Z8_L5_NEON
        int32x4_t acc = vdupq_n_s32(0);
        int32_t ic = 0;
        for (; ic + 16 <= cin; ic += 16) {
            int8x16_t va = l5_ld1q_s8(in + ic);
            int8x16_t vw = l5_ld1q_s8(wr + ic);
            acc = vpadalq_s16(acc, vmull_s8(vget_low_s8(va),  vget_low_s8(vw)));
            acc = vpadalq_s16(acc, vmull_s8(vget_high_s8(va), vget_high_s8(vw)));
        }
        for (; ic + 8 <= cin; ic += 8) {
            acc = vpadalq_s16(acc, vmull_s8(l5_ld1_s8(in + ic), l5_ld1_s8(wr + ic)));
        }
        sum = vaddvq_s32(acc);
#else
        for (int32_t ic = 0; ic < cin; ++ic) {
            sum += (int32_t)in[ic] * (int32_t)wr[ic];
        }
#endif
        int32_t v = l5_scale_s32(sum, qp[oc].bias, qp[oc].mult_q31, sh[oc]);
        if (v < -4096) v = -4096;
        if (v >  8192) v =  8192;
        out_q12[oc] = v;
    }
}
