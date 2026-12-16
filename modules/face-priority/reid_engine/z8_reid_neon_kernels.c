/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Nikon Z8 Pure-Integer ARMv8.0-A Cortex-A53 NEON Kernels for Z8FaceNet-INT8-64
 *
 * Target ISA & Static Audit Contract (matches v71r7-nofenestra Stage 1 NEON kernels):
 *   clang --target=aarch64-none-elf -mcpu=cortex-a53 -O2 -std=c11 \
 *     -ffreestanding -fno-builtin -fno-pic -fno-stack-protector \
 *     -fno-unwind-tables -fno-asynchronous-unwind-tables \
 *     -mstrict-align -mno-outline -mno-outline-atomics -Wall -Wextra -Werror
 *
 * STRICT GUARANTEES:
 *   1. ZERO floating-point instructions (fp_insns == 0)
 *   2. ZERO ARMv8.2+ instructions (NO sdot/udot/fmla.h — strictly ARMv8.0-A Cortex-A53!)
 *   3. ZERO Q-register stack spills (q_spill_instructions == 0)
 *   4. SCTLR_EL1.A == 1 strict-alignment safe via element-size-1 `ld1 {v.16b}` / `ld1 {v.8b}`
 *   5. BIT-EXACT equivalence with scalar reference (`0`-diff on every output byte!)
 *   6. ZERO writable .data/.bss sections
 */

#include "z8_reid_types.h"

#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#define Z8_USE_NEON 1
#else
#define Z8_USE_NEON 0
#endif

/* ============================================================================
 * Strict-Alignment-Safe ARMv8.0-A Element-Size-1 Vector Loads/Stores
 *   On AArch64 with SCTLR_EL1.A == 1, `ld1 {v.16b}` / `ld1 {v.8b}` / `st1 {v.8b}`
 *   require only 1-byte alignment in hardware, avoiding Clang `-mstrict-align`
 *   scalarization and stack-temporary Q-spills!
 * ============================================================================ */

#if Z8_USE_NEON
static inline int8x16_t z8_ld1q_s8(const int8_t *p) {
    int8x16_t v;
    __asm__ volatile("ld1 {%0.16b}, [%1]" : "=w"(v) : "r"(p) : "memory");
    return v;
}

static inline int8x8_t z8_ld1_s8(const int8_t *p) {
    int8x8_t v;
    __asm__ volatile("ld1 {%0.8b}, [%1]" : "=w"(v) : "r"(p) : "memory");
    return v;
}

static inline void z8_st1_s8(int8_t *p, int8x8_t v) {
    __asm__ volatile("st1 {%0.8b}, [%1]" :: "w"(v), "r"(p) : "memory");
}

/* 4-byte aligned int32x4x2_t deinterleaved load for (bias, mult_q31) */
static inline int32x4x2_t z8_ld2q_s32(const z8_qparam_ch_t *qp) {
    return vld2q_s32((const int32_t *)__builtin_assume_aligned(qp, 4));
}
#endif

/* ============================================================================
 * Bit-Exact Fixed-Point Requantization Primitives (Matches ARMv8 SQRDMULH+SRSHL)
 * ============================================================================ */

static inline int32_t z8_sqrdmulh_s32_exact(int32_t a, int32_t b) {
    int64_t prod = (int64_t)a * (int64_t)b;
    return (int32_t)((prod + (1LL << 30)) >> 31);
}

static inline int32_t z8_srshr_s32_exact(int32_t x, uint8_t rshift) {
    if (rshift == 0u) return x;
    return (int32_t)(((int64_t)x + (1LL << (rshift - 1u))) >> rshift);
}

static inline int8_t z8_requant_s32_to_i8(
    int32_t acc, int32_t bias, int32_t mult_q31, uint8_t rshift,
    int32_t min_val, int32_t max_val
) {
    int32_t shifted = z8_srshr_s32_exact(z8_sqrdmulh_s32_exact(acc + bias, mult_q31), rshift);
    if (shifted < min_val) shifted = min_val;
    if (shifted > max_val) shifted = max_val;
    return (int8_t)shifted;
}

static uint64_t z8_isqrt64(uint64_t n) {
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
 * Kernel 1: Stem Conv3x3 s=2 (Cin=4 padded RGB0 -> Cout=16, pad=1, ReLU [0..127])
 *   Direct row-pointer reads with zero stack Q-buffers -> 0 Q-spills!
 * ============================================================================ */

void z8_k_conv3x3_s2_c4_to_c16_neon(
    const int8_t *in, int32_t in_h, int32_t in_w,
    const int8_t *w, const z8_qparam_ch_t *qp, uint8_t rshift,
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

            /* Fast interior path (93.8% of pixels): 3 contiguous 12-byte rows -> NEON! */
#if Z8_USE_NEON
            if (iyb >= 0 && (iyb + 2) < in_h && ixb >= 0 && (ixb + 2) < in_w) {
                const int8_t *r0 = in + (size_t)(iyb + 0) * row_stride + (size_t)ixb * 4u;
                const int8_t *r1 = r0 + row_stride;
                const int8_t *r2 = r1 + row_stride;

                /* Each row of 3 pixels x 4B = 12 bytes = 8B + 4B (safe: ox < out_w -> r0+8 in bounds) */
                int8x8_t p0_lo = z8_ld1_s8(r0);
                int8x8_t p1_lo = z8_ld1_s8(r1);
                int8x8_t p2_lo = z8_ld1_s8(r2);

                for (int32_t oc = 0; oc < 16; ++oc) {
                    const int8_t *wf = w + (size_t)oc * 36u;
                    int32x4_t acc = vdupq_n_s32(0);
                    acc = vpadalq_s16(acc, vmull_s8(p0_lo, z8_ld1_s8(wf + 0)));
                    acc = vpadalq_s16(acc, vmull_s8(p1_lo, z8_ld1_s8(wf + 12)));
                    acc = vpadalq_s16(acc, vmull_s8(p2_lo, z8_ld1_s8(wf + 24)));

                    int32_t sum = vaddvq_s32(acc);
                    /* Remaining 3rd pixel (4 bytes) on each of the 3 rows */
                    sum += (int32_t)r0[8]  * (int32_t)wf[8]  + (int32_t)r0[9]  * (int32_t)wf[9]
                         + (int32_t)r0[10] * (int32_t)wf[10] + (int32_t)r0[11] * (int32_t)wf[11];
                    sum += (int32_t)r1[8]  * (int32_t)wf[20] + (int32_t)r1[9]  * (int32_t)wf[21]
                         + (int32_t)r1[10] * (int32_t)wf[22] + (int32_t)r1[11] * (int32_t)wf[23];
                    sum += (int32_t)r2[8]  * (int32_t)wf[32] + (int32_t)r2[9]  * (int32_t)wf[33]
                         + (int32_t)r2[10] * (int32_t)wf[34] + (int32_t)r2[11] * (int32_t)wf[35];

                    out_px[oc] = z8_requant_s32_to_i8(sum, qp[oc].bias, qp[oc].mult_q31, rshift, 0, 127);
                }
                continue;
            }
#endif
            /* Border pixels (or non-NEON fallback) */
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
                out_px[oc] = z8_requant_s32_to_i8(sum, qp[oc].bias, qp[oc].mult_q31, rshift, 0, 127);
            }
        }
    }
}

/* ============================================================================
 * Kernel 2: Depthwise Conv3x3 (stride 1 or 2, pad=1, ch multiple of 16, ReLU)
 * ============================================================================ */

void z8_k_dwconv3x3_neon(
    const int8_t *in, int32_t in_h, int32_t in_w, int32_t ch, int32_t stride,
    const int8_t *w, const z8_qparam_ch_t *qp, uint8_t rshift,
    int8_t *out
) {
    int32_t out_h = (stride == 2) ? (in_h >> 1) : in_h;
    int32_t out_w = (stride == 2) ? (in_w >> 1) : in_w;

    for (int32_t oy = 0; oy < out_h; ++oy) {
        int32_t iy_base = oy * stride - 1;
        for (int32_t ox = 0; ox < out_w; ++ox) {
            int32_t ix_base = ox * stride - 1;
            int8_t *out_px = out + ((size_t)oy * (size_t)out_w + (size_t)ox) * (size_t)ch;

#if Z8_USE_NEON
            int32x4_t vshift = vdupq_n_s32(-(int32_t)rshift);
            int32x4_t vzero  = vdupq_n_s32(0);
            int32x4_t vmax   = vdupq_n_s32(127);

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
                        int16x8_t prod = vmull_s8(z8_ld1_s8(pin), z8_ld1_s8(pw));
                        acc_lo = vaddw_s16(acc_lo, vget_low_s16(prod));
                        acc_hi = vaddw_s16(acc_hi, vget_high_s16(prod));
                    }
                }

                int32x4x2_t bm0 = z8_ld2q_s32(&qp[c]);
                acc_lo = vminq_s32(vmaxq_s32(vrshlq_s32(vqrdmulhq_s32(vaddq_s32(acc_lo, bm0.val[0]), bm0.val[1]), vshift), vzero), vmax);

                int32x4x2_t bm1 = z8_ld2q_s32(&qp[c + 4]);
                acc_hi = vminq_s32(vmaxq_s32(vrshlq_s32(vqrdmulhq_s32(vaddq_s32(acc_hi, bm1.val[0]), bm1.val[1]), vshift), vzero), vmax);

                int16x8_t s16 = vcombine_s16(vqmovn_s32(acc_lo), vqmovn_s32(acc_hi));
                z8_st1_s8(out_px + c, vqmovn_s16(s16));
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
                out_px[c] = z8_requant_s32_to_i8(acc, qp[c].bias, qp[c].mult_q31, rshift, 0, 127);
            }
#endif
        }
    }
}

/* ============================================================================
 * Kernel 3: Pointwise Conv1x1 (cin multiple of 16, cout multiple of 2)
 *   2-channel unroll using element-size-1 `ld1 {v.16b}` + `vmull_s8` + `vpadalq_s16`
 * ============================================================================ */

void z8_k_pwconv1x1_neon(
    const int8_t *in, int32_t pixels, int32_t cin, int32_t cout,
    const int8_t *w, const z8_qparam_ch_t *qp, uint8_t rshift,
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

#if Z8_USE_NEON
            int32x4_t acc0 = vdupq_n_s32(0);
            int32x4_t acc1 = vdupq_n_s32(0);

            for (int32_t ic = 0; ic < cin; ic += 16) {
                int8x16_t va  = z8_ld1q_s8(in_px + ic);
                int8x16_t vw0 = z8_ld1q_s8(w0 + ic);
                acc0 = vpadalq_s16(acc0, vmull_s8(vget_low_s8(va),  vget_low_s8(vw0)));
                acc0 = vpadalq_s16(acc0, vmull_s8(vget_high_s8(va), vget_high_s8(vw0)));

                int8x16_t vw1 = z8_ld1q_s8(w1 + ic);
                acc1 = vpadalq_s16(acc1, vmull_s8(vget_low_s8(va),  vget_low_s8(vw1)));
                acc1 = vpadalq_s16(acc1, vmull_s8(vget_high_s8(va), vget_high_s8(vw1)));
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
            int32_t y0 = (int32_t)z8_requant_s32_to_i8(sum0, qp[oc].bias, qp[oc].mult_q31, rshift,
                                                       res_px ? -127 : min_val, 127);
            int32_t y1 = (int32_t)z8_requant_s32_to_i8(sum1, qp[oc + 1].bias, qp[oc + 1].mult_q31, rshift,
                                                       res_px ? -127 : min_val, 127);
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
 * Kernel 4: Global Depthwise Conv 4x4 (in: 4x4xch -> out: ch, Linear [-127..127])
 * ============================================================================ */

void z8_k_gdc4x4_neon(
    const int8_t *in, int32_t ch,
    const int8_t *w, const z8_qparam_ch_t *qp, uint8_t rshift,
    int8_t *out
) {
#if Z8_USE_NEON
    int32x4_t vshift = vdupq_n_s32(-(int32_t)rshift);
    int32x4_t vmin   = vdupq_n_s32(-127);
    int32x4_t vmax   = vdupq_n_s32(127);

    for (int32_t c = 0; c < ch; c += 8) {
        int32x4_t acc_lo = vdupq_n_s32(0);
        int32x4_t acc_hi = vdupq_n_s32(0);

        for (int32_t k = 0; k < 16; ++k) {
            const int8_t *pin = in + (size_t)k * (size_t)ch + (size_t)c;
            const int8_t *pw  = w  + (size_t)k * (size_t)ch + (size_t)c;
            int16x8_t prod = vmull_s8(z8_ld1_s8(pin), z8_ld1_s8(pw));
            acc_lo = vaddw_s16(acc_lo, vget_low_s16(prod));
            acc_hi = vaddw_s16(acc_hi, vget_high_s16(prod));
        }

        int32x4x2_t bm0 = z8_ld2q_s32(&qp[c]);
        acc_lo = vminq_s32(vmaxq_s32(vrshlq_s32(vqrdmulhq_s32(vaddq_s32(acc_lo, bm0.val[0]), bm0.val[1]), vshift), vmin), vmax);

        int32x4x2_t bm1 = z8_ld2q_s32(&qp[c + 4]);
        acc_hi = vminq_s32(vmaxq_s32(vrshlq_s32(vqrdmulhq_s32(vaddq_s32(acc_hi, bm1.val[0]), bm1.val[1]), vshift), vmin), vmax);

        int16x8_t s16 = vcombine_s16(vqmovn_s32(acc_lo), vqmovn_s32(acc_hi));
        z8_st1_s8(out + c, vqmovn_s16(s16));
    }
#else
    for (int32_t c = 0; c < ch; ++c) {
        int32_t acc = 0;
        for (int32_t k = 0; k < 16; ++k) {
            acc += (int32_t)in[(size_t)k * (size_t)ch + (size_t)c] *
                   (int32_t)w[(size_t)k * (size_t)ch + (size_t)c];
        }
        out[c] = z8_requant_s32_to_i8(acc, qp[c].bias, qp[c].mult_q31, rshift, -127, 127);
    }
#endif
}

/* ============================================================================
 * Kernel 5: Linear FC (96 -> 64) + Pure-Integer L2 Norm -> Q7 INT8 [-127..127]
 * ============================================================================ */

void z8_k_fc96_to_64_l2norm_neon(
    const int8_t *in96,
    const int8_t *w_64x96, const z8_qparam_ch_t *qp64, uint8_t rshift,
    int32_t *raw,
    int8_t out_q7[64]
) {
    uint64_t norm_sq = 0u;

    for (int32_t oc = 0; oc < 64; ++oc) {
        const int8_t *wrow = w_64x96 + (size_t)oc * 96u;
        int32_t sum = 0;
#if Z8_USE_NEON
        int32x4_t acc = vdupq_n_s32(0);
        for (int32_t ic = 0; ic < 96; ic += 16) {
            int8x16_t va = z8_ld1q_s8(in96 + ic);
            int8x16_t vw = z8_ld1q_s8(wrow + ic);
            acc = vpadalq_s16(acc, vmull_s8(vget_low_s8(va),  vget_low_s8(vw)));
            acc = vpadalq_s16(acc, vmull_s8(vget_high_s8(va), vget_high_s8(vw)));
        }
        sum = vaddvq_s32(acc);
#else
        for (int32_t ic = 0; ic < 96; ++ic) {
            sum += (int32_t)in96[ic] * (int32_t)wrow[ic];
        }
#endif
        int32_t v = z8_srshr_s32_exact(z8_sqrdmulh_s32_exact(sum + qp64[oc].bias, qp64[oc].mult_q31), rshift);
        if (v < -32767) v = -32767;
        if (v >  32767) v =  32767;
        raw[oc] = v;
        norm_sq += (uint64_t)((int64_t)v * (int64_t)v);
    }

    uint64_t norm = z8_isqrt64(norm_sq);
    if (norm == 0u) {
#if defined(__clang__)
#pragma clang loop vectorize(disable) unroll(disable)
#endif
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

/* ============================================================================
 * Kernel 6: 64-D Q7 Cosine Similarity -> Q15 [-32768..32767]
 * ============================================================================ */

int32_t z8_k_cosine_q7_to_q15_neon(const int8_t a[64], const int8_t b[64]) {
    int64_t  dot = 0;
    uint64_t na  = 0ULL;
    uint64_t nb  = 0ULL;
#if Z8_USE_NEON
    int32x4_t acc_dot = vdupq_n_s32(0);
    int32x4_t acc_na  = vdupq_n_s32(0);
    int32x4_t acc_nb  = vdupq_n_s32(0);
#if defined(__clang__)
#pragma clang loop unroll(disable)
#endif
    for (int32_t i = 0; i < 64; i += 16) {
        int8x16_t va = z8_ld1q_s8(a + i);
        int8x16_t vb = z8_ld1q_s8(b + i);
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
    dot = (int64_t)vaddvq_s32(acc_dot);
    na  = (uint64_t)(uint32_t)vaddvq_s32(acc_na);
    nb  = (uint64_t)(uint32_t)vaddvq_s32(acc_nb);
#else
    for (int32_t i = 0; i < 64; ++i) {
        int32_t ai = (int32_t)a[i];
        int32_t bi = (int32_t)b[i];
        dot += (int64_t)ai * (int64_t)bi;
        na  += (uint64_t)(int64_t)(ai * ai);
        nb  += (uint64_t)(int64_t)(bi * bi);
    }
#endif
    if (na == 0ULL || nb == 0ULL) {
        return 0;
    }
    uint64_t denom = z8_isqrt64(na * nb);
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
