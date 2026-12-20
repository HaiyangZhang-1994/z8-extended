/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 (C 4.71r6c15) Track H — FACENP V3 3-Layer 96x96 -> 24x24 ARMv8.0-A NEON Stem
 *
 * Compiled independently from z8_faceprio_worker.c (which stays -mgeneral-regs-only):
 *   clang --target=aarch64-none-elf -mcpu=cortex-a53 -Oz -std=c11 \
 *     -fno-vectorize -fno-slp-vectorize -ffreestanding -fno-builtin -fno-pic \
 *     -fno-stack-protector -fno-unwind-tables -fno-asynchronous-unwind-tables \
 *     -ffunction-sections -fdata-sections -mstrict-align -mno-outline \
 *     -mno-outline-atomics -Wall -Wextra -Werror
 *
 * Exact Stem Architecture (4,829,184 MACs = 4.83 MMAC):
 *   - Layer S0 (0.995 MMAC): Conv3x3 s=2 pad=1 (int8  96x96x3  -> int16 48x48x16 HWC)
 *       * Transposes s0_w[16][27] -> w0_t[27][16] (864 B on stack) once.
 *       * Broadcasts each tap via smlal/smlal2 across all 16 output channels simultaneously:
 *         ZERO horizontal addp, ZERO overflow (27*128*32768 = 113M << 2^31), full int64 bias!
 *   - Layer S1 (2.654 MMAC): Conv3x3 s=2 pad=1 (int16 48x48x16 -> int16 24x24x32 HWC)
 *       * Processes 4 output channels simultaneously per pixel, reusing the 16-ch input vector
 *         across all 4 filters. Uses smull/smull2 + sadalp into int64x2_t accumulators:
 *         ZERO 32-bit overflow even for adversarial INT16_MIN * INT16_MIN!
 *   - Layer S2 (1.180 MMAC): Conv1x1 s=1       (int16 24x24x32 -> int16 64x24x24 CHW)
 *       * Processes 4 contiguous output pixels (p..p+3) simultaneously per output channel,
 *         reusing the 32-ch filter weights across 4 pixels and storing directly to CHW!
 *   - Shared Vectorized Post-Op (4 lanes at once, ZERO branches, ZERO fmov):
 *       * Exact symmetric round-half-away-from-zero right shift (cmlt + eor/sub + urshl + eor/sub)
 *       * Exact LeakyReLU(1/8) = floor(v / 8) for v < 0 (sshr #3 + bsl reusing neg_mask)
 *       * Exact 64-bit saturating clamp to [qmin, qmax] (sqxtn + smax/smin + xtn)
 */

#include "z8_facenp_v3_stem_neon.h"

#if (defined(__ARM_NEON) || defined(__aarch64__)) && !defined(Z8_FACENP_V3_FORCE_SCALAR)
#include <arm_neon.h>
#define FNP3_USE_NEON 1
#else
#define FNP3_USE_NEON 0
#endif

#if defined(__aarch64__) && defined(__ELF__) && !defined(Z8_FACENP_V3_STEM_HOST_TEST)
#define FNP3_NEON_SEC(nm) __attribute__((section(".bodynp_v1.text." #nm)))
#else
#define FNP3_NEON_SEC(nm)
#endif

#define FNP3_ALWAYS_INLINE static __attribute__((always_inline)) inline

/* ============================================================================
 * 1. Exact Scalar Helpers (Used for fallback & Host 0-LSB reference)
 * ============================================================================ */

#if !FNP3_USE_NEON || defined(Z8_FACENP_V3_STEM_HOST_TEST) || !defined(__aarch64__)
FNP3_ALWAYS_INLINE int64_t fnp3_round_rshift_sym64(int64_t x, uint32_t sh) {
    if (sh == 0u) return x;
    if (sh >= 62u) return 0;
    int64_t half = INT64_C(1) << (sh - 1u);
    return (x >= 0) ? ((x + half) >> sh) : -(((-x) + half) >> sh);
}

FNP3_ALWAYS_INLINE int64_t fnp3_asr3(int64_t v) {
    return (v >= 0) ? (v >> 3) : -(((-v) + 7LL) >> 3);
}

FNP3_ALWAYS_INLINE int16_t fnp3_postop_scalar(
    int64_t acc, uint32_t rshift, int32_t qmin, int32_t qmax
) {
    int64_t v = fnp3_round_rshift_sym64(acc, rshift);
    if (v < 0) v = fnp3_asr3(v);
    if (v < (int64_t)qmin) v = (int64_t)qmin;
    if (v > (int64_t)qmax) v = (int64_t)qmax;
    return (int16_t)v;
}
#endif

/* ============================================================================
 * 2. Strict-Align ARMv8.0-A NEON Load/Store & Post-Op Primitives (0 fmov!)
 * ============================================================================ */

#if FNP3_USE_NEON

FNP3_ALWAYS_INLINE int16x8_t fnp3_ld1q_s16(const int16_t *p) {
    int16x8_t v;
    __asm__ volatile("ld1 {%0.16b}, [%1]" : "=w"(v) : "r"(p) : "memory");
    return v;
}

FNP3_ALWAYS_INLINE int32x4_t fnp3_ld1q_s32(const int32_t *p) {
    int32x4_t v;
    __asm__ volatile("ld1 {%0.16b}, [%1]" : "=w"(v) : "r"(p) : "memory");
    return v;
}

FNP3_ALWAYS_INLINE int8x8_t fnp3_ld1_s8(const int8_t *p) {
    int8x8_t v;
    __asm__ volatile("ld1 {%0.8b}, [%1]" : "=w"(v) : "r"(p) : "memory");
    return v;
}

FNP3_ALWAYS_INLINE void fnp3_st1_s16(int16_t *p, int16x4_t v) {
    __asm__ volatile("st1 {%0.8b}, [%1]" :: "w"(v), "r"(p) : "memory");
}

/* Exact 2-lane int64 symmetric round-half-away-from-zero right shift + LeakyReLU(1/8)
 * Caller guarantees 0 <= rshift <= 61 (rshift >= 62 handled cleanly via zero mask).
 * ZERO branches, ZERO fmov, ZERO scalar FP, 0-LSB match with fnp3_round_rshift_sym64 + fnp3_asr3! */
FNP3_ALWAYS_INLINE int64x2_t fnp3_postop_2x64(
    int64x2_t acc, int64x2_t v_neg_sh, uint64x2_t v_valid_mask
) {
    uint64x2_t neg_mask = vcltzq_s64(acc);
    uint64x2_t abs_u64  = vsubq_u64(veorq_u64(vreinterpretq_u64_s64(acc), neg_mask), neg_mask);
    uint64x2_t rnd_u64  = vrshlq_u64(abs_u64, v_neg_sh);
    rnd_u64             = vandq_u64(rnd_u64, v_valid_mask);
    int64x2_t  v        = vreinterpretq_s64_u64(vsubq_u64(veorq_u64(rnd_u64, neg_mask), neg_mask));
    int64x2_t  v_leaky  = vshrq_n_s64(v, 3);
    return vbslq_s64(neg_mask, v_leaky, v);
}

/* Pack 4x int64 accumulators (v01, v23) -> post-op -> clamp [qmin, qmax] -> int16x4_t */
FNP3_ALWAYS_INLINE int16x4_t fnp3_postop_4x64_to_i16(
    int64x2_t a01, int64x2_t a23,
    int64x2_t v_neg_sh, uint64x2_t v_valid_mask,
    int32x4_t v_qmin, int32x4_t v_qmax
) {
    int64x2_t r01 = fnp3_postop_2x64(a01, v_neg_sh, v_valid_mask);
    int64x2_t r23 = fnp3_postop_2x64(a23, v_neg_sh, v_valid_mask);
    int32x4_t v32 = vcombine_s32(vqmovn_s64(r01), vqmovn_s64(r23));
    v32           = vminq_s32(vmaxq_s32(v32, v_qmin), v_qmax);
    return vmovn_s32(v32);
}

/* Process one 4-channel S0 group (16B output = 8B x2? No: 4x int32 -> add bias -> 4x int16) */
FNP3_ALWAYS_INLINE void fnp3_s0_postop_store4(
    int32x4_t acc32, const int32_t *bias4,
    int64x2_t v_neg_sh, uint64x2_t v_valid_mask,
    int32x4_t v_qmin, int32x4_t v_qmax,
    int16_t *dst4
) {
    int32x4_t vb  = fnp3_ld1q_s32(bias4);
    int64x2_t a01 = vaddl_s32(vget_low_s32(acc32),  vget_low_s32(vb));
    int64x2_t a23 = vaddl_s32(vget_high_s32(acc32), vget_high_s32(vb));
    fnp3_st1_s16(dst4, fnp3_postop_4x64_to_i16(a01, a23, v_neg_sh, v_valid_mask, v_qmin, v_qmax));
}

/* Strictly caller-saved S0 inner kernel (v0..v7 ONLY! ZERO Q/D spills!)
 * Computes ALL 16 output channels for ONE output pixel from 27 int16 inputs `patch[27]`
 * and transposed weights `w0_t[27][16]`. */
static FNP3_NEON_SEC(fnp3_s0_pixel_16ch) __attribute__((noinline)) void fnp3_s0_pixel_16ch(
    const int16_t *patch27,
    const int16_t *w0_t_27x16,
    const int32_t *bias16,
    uint32_t       rshift,
    int16_t       *out16
) {
    int32x4_t a0 = vdupq_n_s32(0);
    int32x4_t a1 = vdupq_n_s32(0);
    int32x4_t a2 = vdupq_n_s32(0);
    int32x4_t a3 = vdupq_n_s32(0);

    const int16_t *pw = w0_t_27x16;
    /* 27 taps: 3 full groups of 8 + 3 tail taps */
    for (uint32_t kg = 0u; kg < 24u; kg += 8u) {
        int16x8_t vp = fnp3_ld1q_s16(patch27 + kg);
        int16x8_t wlo, whi;

        wlo = fnp3_ld1q_s16(pw +  0u); whi = fnp3_ld1q_s16(pw +  8u); pw += 16u;
        a0 = vmlal_laneq_s16(a0, vget_low_s16(wlo),  vp, 0);
        a1 = vmlal_laneq_s16(a1, vget_high_s16(wlo), vp, 0);
        a2 = vmlal_laneq_s16(a2, vget_low_s16(whi),  vp, 0);
        a3 = vmlal_laneq_s16(a3, vget_high_s16(whi), vp, 0);

        wlo = fnp3_ld1q_s16(pw +  0u); whi = fnp3_ld1q_s16(pw +  8u); pw += 16u;
        a0 = vmlal_laneq_s16(a0, vget_low_s16(wlo),  vp, 1);
        a1 = vmlal_laneq_s16(a1, vget_high_s16(wlo), vp, 1);
        a2 = vmlal_laneq_s16(a2, vget_low_s16(whi),  vp, 1);
        a3 = vmlal_laneq_s16(a3, vget_high_s16(whi), vp, 1);

        wlo = fnp3_ld1q_s16(pw +  0u); whi = fnp3_ld1q_s16(pw +  8u); pw += 16u;
        a0 = vmlal_laneq_s16(a0, vget_low_s16(wlo),  vp, 2);
        a1 = vmlal_laneq_s16(a1, vget_high_s16(wlo), vp, 2);
        a2 = vmlal_laneq_s16(a2, vget_low_s16(whi),  vp, 2);
        a3 = vmlal_laneq_s16(a3, vget_high_s16(whi), vp, 2);

        wlo = fnp3_ld1q_s16(pw +  0u); whi = fnp3_ld1q_s16(pw +  8u); pw += 16u;
        a0 = vmlal_laneq_s16(a0, vget_low_s16(wlo),  vp, 3);
        a1 = vmlal_laneq_s16(a1, vget_high_s16(wlo), vp, 3);
        a2 = vmlal_laneq_s16(a2, vget_low_s16(whi),  vp, 3);
        a3 = vmlal_laneq_s16(a3, vget_high_s16(whi), vp, 3);

        wlo = fnp3_ld1q_s16(pw +  0u); whi = fnp3_ld1q_s16(pw +  8u); pw += 16u;
        a0 = vmlal_laneq_s16(a0, vget_low_s16(wlo),  vp, 4);
        a1 = vmlal_laneq_s16(a1, vget_high_s16(wlo), vp, 4);
        a2 = vmlal_laneq_s16(a2, vget_low_s16(whi),  vp, 4);
        a3 = vmlal_laneq_s16(a3, vget_high_s16(whi), vp, 4);

        wlo = fnp3_ld1q_s16(pw +  0u); whi = fnp3_ld1q_s16(pw +  8u); pw += 16u;
        a0 = vmlal_laneq_s16(a0, vget_low_s16(wlo),  vp, 5);
        a1 = vmlal_laneq_s16(a1, vget_high_s16(wlo), vp, 5);
        a2 = vmlal_laneq_s16(a2, vget_low_s16(whi),  vp, 5);
        a3 = vmlal_laneq_s16(a3, vget_high_s16(whi), vp, 5);

        wlo = fnp3_ld1q_s16(pw +  0u); whi = fnp3_ld1q_s16(pw +  8u); pw += 16u;
        a0 = vmlal_laneq_s16(a0, vget_low_s16(wlo),  vp, 6);
        a1 = vmlal_laneq_s16(a1, vget_high_s16(wlo), vp, 6);
        a2 = vmlal_laneq_s16(a2, vget_low_s16(whi),  vp, 6);
        a3 = vmlal_laneq_s16(a3, vget_high_s16(whi), vp, 6);

        wlo = fnp3_ld1q_s16(pw +  0u); whi = fnp3_ld1q_s16(pw +  8u); pw += 16u;
        a0 = vmlal_laneq_s16(a0, vget_low_s16(wlo),  vp, 7);
        a1 = vmlal_laneq_s16(a1, vget_high_s16(wlo), vp, 7);
        a2 = vmlal_laneq_s16(a2, vget_low_s16(whi),  vp, 7);
        a3 = vmlal_laneq_s16(a3, vget_high_s16(whi), vp, 7);
    }

    /* Tail 3 taps: k = 24, 25, 26 (patch27 has 32 elements, safe to load 8) */
    {
        int16x8_t vp = fnp3_ld1q_s16(patch27 + 24u);
        int16x8_t wlo, whi;

        wlo = fnp3_ld1q_s16(pw + 0u); whi = fnp3_ld1q_s16(pw + 8u); pw += 16u;
        a0 = vmlal_laneq_s16(a0, vget_low_s16(wlo),  vp, 0);
        a1 = vmlal_laneq_s16(a1, vget_high_s16(wlo), vp, 0);
        a2 = vmlal_laneq_s16(a2, vget_low_s16(whi),  vp, 0);
        a3 = vmlal_laneq_s16(a3, vget_high_s16(whi), vp, 0);

        wlo = fnp3_ld1q_s16(pw + 0u); whi = fnp3_ld1q_s16(pw + 8u); pw += 16u;
        a0 = vmlal_laneq_s16(a0, vget_low_s16(wlo),  vp, 1);
        a1 = vmlal_laneq_s16(a1, vget_high_s16(wlo), vp, 1);
        a2 = vmlal_laneq_s16(a2, vget_low_s16(whi),  vp, 1);
        a3 = vmlal_laneq_s16(a3, vget_high_s16(whi), vp, 1);

        wlo = fnp3_ld1q_s16(pw + 0u); whi = fnp3_ld1q_s16(pw + 8u);
        a0 = vmlal_laneq_s16(a0, vget_low_s16(wlo),  vp, 2);
        a1 = vmlal_laneq_s16(a1, vget_high_s16(wlo), vp, 2);
        a2 = vmlal_laneq_s16(a2, vget_low_s16(whi),  vp, 2);
        a3 = vmlal_laneq_s16(a3, vget_high_s16(whi), vp, 2);
    }

    int64x2_t  v_neg_sh     = vdupq_n_s64((rshift < 62u) ? -(int64_t)rshift : 0);
    uint64x2_t v_valid_mask = vdupq_n_u64((rshift < 62u) ? UINT64_MAX : 0ULL);
    int32x4_t  v_qmin       = vdupq_n_s32(-32767);
    int32x4_t  v_qmax       = vdupq_n_s32(32767);

    fnp3_s0_postop_store4(a0, bias16 +  0u, v_neg_sh, v_valid_mask, v_qmin, v_qmax, out16 +  0u);
    fnp3_s0_postop_store4(a1, bias16 +  4u, v_neg_sh, v_valid_mask, v_qmin, v_qmax, out16 +  4u);
    fnp3_s0_postop_store4(a2, bias16 +  8u, v_neg_sh, v_valid_mask, v_qmin, v_qmax, out16 +  8u);
    fnp3_s0_postop_store4(a3, bias16 + 12u, v_neg_sh, v_valid_mask, v_qmin, v_qmax, out16 + 12u);
}

/* S1 inner kernel: compute 4 output channels (oc..oc+3) for ONE output pixel
 * using pre-resolved pointers `ptrs[0..n_valid-1]` and corresponding tap indices `taps[0..n_valid-1]`.
 * Strict 64-bit accumulation (smull/smull2 + sadalp): ZERO overflow even for INT16_MIN * INT16_MIN! */
static FNP3_NEON_SEC(fnp3_s1_pixel_4ch) __attribute__((noinline)) void fnp3_s1_pixel_4ch(
    const int16_t *const *ptrs,
    const uint32_t       *taps,
    uint32_t              n_valid,
    const int16_t        *w_base_4oc,
    const int32_t        *bias4,
    uint32_t              rshift,
    int16_t              *out4
) {
    const int16_t *w0 = w_base_4oc;
    const int16_t *w1 = w0 + 144u;
    const int16_t *w2 = w1 + 144u;
    const int16_t *w3 = w2 + 144u;

    int64x2_t acc0 = vdupq_n_s64(0);
    int64x2_t acc1 = vdupq_n_s64(0);
    int64x2_t acc2 = vdupq_n_s64(0);
    int64x2_t acc3 = vdupq_n_s64(0);

    for (uint32_t i = 0u; i < n_valid; ++i) {
        const int16_t *pin = ptrs[i];
        uint32_t koff      = taps[i] * 16u;

        int16x8_t va0 = fnp3_ld1q_s16(pin + 0u);
        int16x8_t va1 = fnp3_ld1q_s16(pin + 8u);
        int16x4_t a0l = vget_low_s16(va0);
        int16x4_t a1l = vget_low_s16(va1);

        int16x8_t vw;
        /* oc + 0 */
        vw   = fnp3_ld1q_s16(w0 + koff + 0u);
        acc0 = vpadalq_s32(acc0, vmull_s16(a0l, vget_low_s16(vw)));
        acc0 = vpadalq_s32(acc0, vmull_high_s16(va0, vw));
        vw   = fnp3_ld1q_s16(w0 + koff + 8u);
        acc0 = vpadalq_s32(acc0, vmull_s16(a1l, vget_low_s16(vw)));
        acc0 = vpadalq_s32(acc0, vmull_high_s16(va1, vw));

        /* oc + 1 */
        vw   = fnp3_ld1q_s16(w1 + koff + 0u);
        acc1 = vpadalq_s32(acc1, vmull_s16(a0l, vget_low_s16(vw)));
        acc1 = vpadalq_s32(acc1, vmull_high_s16(va0, vw));
        vw   = fnp3_ld1q_s16(w1 + koff + 8u);
        acc1 = vpadalq_s32(acc1, vmull_s16(a1l, vget_low_s16(vw)));
        acc1 = vpadalq_s32(acc1, vmull_high_s16(va1, vw));

        /* oc + 2 */
        vw   = fnp3_ld1q_s16(w2 + koff + 0u);
        acc2 = vpadalq_s32(acc2, vmull_s16(a0l, vget_low_s16(vw)));
        acc2 = vpadalq_s32(acc2, vmull_high_s16(va0, vw));
        vw   = fnp3_ld1q_s16(w2 + koff + 8u);
        acc2 = vpadalq_s32(acc2, vmull_s16(a1l, vget_low_s16(vw)));
        acc2 = vpadalq_s32(acc2, vmull_high_s16(va1, vw));

        /* oc + 3 */
        vw   = fnp3_ld1q_s16(w3 + koff + 0u);
        acc3 = vpadalq_s32(acc3, vmull_s16(a0l, vget_low_s16(vw)));
        acc3 = vpadalq_s32(acc3, vmull_high_s16(va0, vw));
        vw   = fnp3_ld1q_s16(w3 + koff + 8u);
        acc3 = vpadalq_s32(acc3, vmull_s16(a1l, vget_low_s16(vw)));
        acc3 = vpadalq_s32(acc3, vmull_high_s16(va1, vw));
    }

    int32x4_t vb  = fnp3_ld1q_s32(bias4);
    int64x2_t s01 = vaddq_s64(vpaddq_s64(acc0, acc1), vmovl_s32(vget_low_s32(vb)));
    int64x2_t s23 = vaddq_s64(vpaddq_s64(acc2, acc3), vmovl_s32(vget_high_s32(vb)));

    int64x2_t  v_neg_sh     = vdupq_n_s64((rshift < 62u) ? -(int64_t)rshift : 0);
    uint64x2_t v_valid_mask = vdupq_n_u64((rshift < 62u) ? UINT64_MAX : 0ULL);
    int32x4_t  v_qmin       = vdupq_n_s32(-32767);
    int32x4_t  v_qmax       = vdupq_n_s32(32767);

    fnp3_st1_s16(out4, fnp3_postop_4x64_to_i16(s01, s23, v_neg_sh, v_valid_mask, v_qmin, v_qmax));
}

/* S2 inner kernel: compute 4 contiguous CHW output pixels (p..p+3) for ONE output channel `oc`.
 * Reuses the 32-ch weight vector across 4 pixels with exact 64-bit accumulation! */
static FNP3_NEON_SEC(fnp3_s2_ch_576px) __attribute__((noinline)) void fnp3_s2_ch_576px(
    const int16_t *s1_buf_576x32,
    const int16_t *w32,
    int32_t        bias,
    uint32_t       rshift,
    int32_t        qmin,
    int32_t        qmax,
    int16_t       *dst_576
) {
    int64x2_t  v_bias       = vdupq_n_s64((int64_t)bias);
    int64x2_t  v_neg_sh     = vdupq_n_s64((rshift < 62u) ? -(int64_t)rshift : 0);
    uint64x2_t v_valid_mask = vdupq_n_u64((rshift < 62u) ? UINT64_MAX : 0ULL);
    int32x4_t  v_qmin       = vdupq_n_s32(qmin);
    int32x4_t  v_qmax       = vdupq_n_s32(qmax);

    for (uint32_t p = 0u; p < 576u; p += 4u) {
        const int16_t *px0 = s1_buf_576x32 + (size_t)p * 32u;
        const int16_t *px1 = px0 + 32u;
        const int16_t *px2 = px1 + 32u;
        const int16_t *px3 = px2 + 32u;

        int64x2_t acc0 = vdupq_n_s64(0);
        int64x2_t acc1 = vdupq_n_s64(0);
        int64x2_t acc2 = vdupq_n_s64(0);
        int64x2_t acc3 = vdupq_n_s64(0);

        for (uint32_t ic = 0u; ic < 32u; ic += 8u) {
            int16x8_t vw  = fnp3_ld1q_s16(w32 + ic);
            int16x4_t vwl = vget_low_s16(vw);
            int16x8_t va;

            va   = fnp3_ld1q_s16(px0 + ic);
            acc0 = vpadalq_s32(acc0, vmull_s16(vget_low_s16(va), vwl));
            acc0 = vpadalq_s32(acc0, vmull_high_s16(va, vw));

            va   = fnp3_ld1q_s16(px1 + ic);
            acc1 = vpadalq_s32(acc1, vmull_s16(vget_low_s16(va), vwl));
            acc1 = vpadalq_s32(acc1, vmull_high_s16(va, vw));

            va   = fnp3_ld1q_s16(px2 + ic);
            acc2 = vpadalq_s32(acc2, vmull_s16(vget_low_s16(va), vwl));
            acc2 = vpadalq_s32(acc2, vmull_high_s16(va, vw));

            va   = fnp3_ld1q_s16(px3 + ic);
            acc3 = vpadalq_s32(acc3, vmull_s16(vget_low_s16(va), vwl));
            acc3 = vpadalq_s32(acc3, vmull_high_s16(va, vw));
        }

        int64x2_t s01 = vaddq_s64(vpaddq_s64(acc0, acc1), v_bias);
        int64x2_t s23 = vaddq_s64(vpaddq_s64(acc2, acc3), v_bias);
        fnp3_st1_s16(dst_576 + p, fnp3_postop_4x64_to_i16(s01, s23, v_neg_sh, v_valid_mask, v_qmin, v_qmax));
    }
}

#endif /* FNP3_USE_NEON */

/* ============================================================================
 * 3. Public Per-Layer & Full 3-Layer NEON Entrypoints
 * ============================================================================ */

FNP3_NEON_SEC(z8_facenp_v3_stem_s0_neon) void z8_facenp_v3_stem_s0_neon(
    const Z8FaceNpV3StemBlob *stem,
    const int8_t             *in_96x96x3,
    int16_t                  *out_48x48x16
) {
    uint32_t rshift = (uint32_t)stem->rshift[0];
#if FNP3_USE_NEON
    /* Transpose s0_w[16][27] -> w0_t[27][16] (864 B on stack) once */
    int16_t w0_t[27][16];
    const int16_t *w_flat = &stem->s0_w[0][0][0];
#if defined(__clang__)
#pragma clang loop vectorize(disable) unroll(disable)
#endif
    for (uint32_t oc = 0u; oc < 16u; ++oc) {
        const int16_t *wo = w_flat + (size_t)oc * 27u;
        for (uint32_t k = 0u; k < 27u; ++k) {
            w0_t[k][oc] = wo[k];
        }
    }

    int16_t patch[32];
    for (uint32_t i = 27u; i < 32u; ++i) patch[i] = 0;

    for (int32_t oy = 0; oy < 48; ++oy) {
        int32_t iyb = (oy << 1) - 1;
        for (int32_t ox = 0; ox < 48; ++ox) {
            int32_t ixb = (ox << 1) - 1;
            if (oy > 0 && ox > 0) {
                /* Fast interior path (95.9% of all pixels: 2,209 / 2,304) */
                const int8_t *r0 = in_96x96x3 + ((size_t)(iyb + 0) * 96u + (size_t)ixb) * 3u;
                const int8_t *r1 = r0 + (96u * 3u);
                const int8_t *r2 = r1 + (96u * 3u);

                /* Row 0: 9 contiguous int8 -> int16 */
                int16x8_t v0 = vmovl_s8(fnp3_ld1_s8(r0));
                __asm__ volatile("st1 {%0.16b}, [%1]" :: "w"(v0), "r"(patch + 0) : "memory");
                patch[8] = (int16_t)r0[8];

                /* Row 1: 9 contiguous int8 -> int16 */
                int16x8_t v1 = vmovl_s8(fnp3_ld1_s8(r1));
                __asm__ volatile("st1 {%0.16b}, [%1]" :: "w"(v1), "r"(patch + 9) : "memory");
                patch[17] = (int16_t)r1[8];

                /* Row 2: 9 contiguous int8 -> int16 */
                int16x8_t v2 = vmovl_s8(fnp3_ld1_s8(r2));
                __asm__ volatile("st1 {%0.16b}, [%1]" :: "w"(v2), "r"(patch + 18) : "memory");
                patch[26] = (int16_t)r2[8];
            } else {
                /* Border path (oy == 0 or ox == 0: 95 / 2,304 pixels) */
                for (int32_t ky = 0; ky < 3; ++ky) {
                    int32_t iy = iyb + ky;
                    for (int32_t kx = 0; kx < 3; ++kx) {
                        int32_t ix = ixb + kx;
                        int16_t *pd = patch + (ky * 3 + kx) * 3;
                        if ((uint32_t)iy < 96u && (uint32_t)ix < 96u) {
                            const int8_t *ps = in_96x96x3 + ((size_t)iy * 96u + (size_t)ix) * 3u;
                            pd[0] = (int16_t)ps[0];
                            pd[1] = (int16_t)ps[1];
                            pd[2] = (int16_t)ps[2];
                        } else {
                            pd[0] = 0;
                            pd[1] = 0;
                            pd[2] = 0;
                        }
                    }
                }
            }
            fnp3_s0_pixel_16ch(
                patch, &w0_t[0][0], stem->s0_bias, rshift,
                out_48x48x16 + ((size_t)oy * 48u + (size_t)ox) * 16u
            );
        }
    }
#else
    int16_t *dst = out_48x48x16;
    const int16_t *w_o9i = &stem->s0_w[0][0][0];
    for (int32_t oy = 0; oy < 48; ++oy) {
        for (int32_t ox = 0; ox < 48; ++ox) {
            for (int32_t oc = 0; oc < 16; ++oc) {
                int64_t acc = (int64_t)stem->s0_bias[oc];
                const int16_t *wo = w_o9i + (size_t)oc * 27u;
                for (int32_t k = 0; k < 9; ++k) {
                    int32_t iy = (oy << 1) - 1 + (k / 3);
                    int32_t ix = (ox << 1) - 1 + (k % 3);
                    if ((uint32_t)iy >= 96u || (uint32_t)ix >= 96u) continue;
                    const int8_t  *ps = in_96x96x3 + ((size_t)iy * 96u + (size_t)ix) * 3u;
                    const int16_t *wk = wo + (size_t)k * 3u;
                    acc += (int64_t)ps[0] * (int64_t)wk[0]
                         + (int64_t)ps[1] * (int64_t)wk[1]
                         + (int64_t)ps[2] * (int64_t)wk[2];
                }
                *dst++ = fnp3_postop_scalar(acc, rshift, -32767, 32767);
            }
        }
    }
#endif
}

FNP3_NEON_SEC(z8_facenp_v3_stem_s1_neon) void z8_facenp_v3_stem_s1_neon(
    const Z8FaceNpV3StemBlob *stem,
    const int16_t            *in_48x48x16,
    int16_t                  *out_24x24x32
) {
    uint32_t rshift = (uint32_t)stem->rshift[1];
#if FNP3_USE_NEON
    const int16_t *w_flat = &stem->s1_w[0][0][0];
    const int16_t *ptrs[9];
    uint32_t       taps[9];

    for (int32_t oy = 0; oy < 24; ++oy) {
        int32_t iyb = (oy << 1) - 1;
        for (int32_t ox = 0; ox < 24; ++ox) {
            int32_t ixb = (ox << 1) - 1;
            uint32_t n_valid = 0u;
            for (int32_t ky = 0; ky < 3; ++ky) {
                int32_t iy = iyb + ky;
                if ((uint32_t)iy >= 48u) continue;
                const int16_t *row = in_48x48x16 + (size_t)iy * (48u * 16u);
                for (int32_t kx = 0; kx < 3; ++kx) {
                    int32_t ix = ixb + kx;
                    if ((uint32_t)ix >= 48u) continue;
                    ptrs[n_valid] = row + (size_t)ix * 16u;
                    taps[n_valid] = (uint32_t)(ky * 3 + kx);
                    n_valid++;
                }
            }

            int16_t *out_px = out_24x24x32 + ((size_t)oy * 24u + (size_t)ox) * 32u;
            for (uint32_t oc = 0u; oc < 32u; oc += 4u) {
                fnp3_s1_pixel_4ch(
                    ptrs, taps, n_valid,
                    w_flat + (size_t)oc * 144u,
                    stem->s1_bias + oc,
                    rshift,
                    out_px + oc
                );
            }
        }
    }
#else
    int16_t *dst = out_24x24x32;
    const int16_t *w_o9i = &stem->s1_w[0][0][0];
    for (int32_t oy = 0; oy < 24; ++oy) {
        for (int32_t ox = 0; ox < 24; ++ox) {
            for (int32_t oc = 0; oc < 32; ++oc) {
                int64_t acc = (int64_t)stem->s1_bias[oc];
                const int16_t *wo = w_o9i + (size_t)oc * 144u;
                for (int32_t k = 0; k < 9; ++k) {
                    int32_t iy = (oy << 1) - 1 + (k / 3);
                    int32_t ix = (ox << 1) - 1 + (k % 3);
                    if ((uint32_t)iy >= 48u || (uint32_t)ix >= 48u) continue;
                    const int16_t *ps = in_48x48x16 + ((size_t)iy * 48u + (size_t)ix) * 16u;
                    const int16_t *wk = wo + (size_t)k * 16u;
                    for (int32_t ic = 0; ic < 16; ++ic) {
                        acc += (int64_t)ps[ic] * (int64_t)wk[ic];
                    }
                }
                *dst++ = fnp3_postop_scalar(acc, rshift, -32767, 32767);
            }
        }
    }
#endif
}

FNP3_NEON_SEC(z8_facenp_v3_stem_s2_neon) void z8_facenp_v3_stem_s2_neon(
    const Z8FaceNpV3StemBlob *stem,
    const int16_t            *in_24x24x32,
    int16_t                  *out_64x24x24_chw,
    int16_t                   stem_out_min,
    int16_t                   stem_out_max
) {
    uint32_t rs   = (uint32_t)stem->rshift[2];
    int32_t  qmin = (int32_t)stem_out_min;
    int32_t  qmax = (int32_t)stem_out_max;
#if FNP3_USE_NEON
    for (uint32_t oc = 0u; oc < 64u; ++oc) {
        fnp3_s2_ch_576px(
            in_24x24x32,
            stem->s2_w[oc],
            stem->s2_bias[oc],
            rs,
            qmin,
            qmax,
            out_64x24x24_chw + (size_t)oc * 576u
        );
    }
#else
    for (uint32_t oc = 0u; oc < 64u; ++oc) {
        const int16_t *wr = stem->s2_w[oc];
        int64_t        b  = (int64_t)stem->s2_bias[oc];
        int16_t       *cd = out_64x24x24_chw + (size_t)oc * 576u;
        for (uint32_t p = 0u; p < 576u; ++p) {
            const int16_t *px = in_24x24x32 + (size_t)p * 32u;
            int64_t acc = b;
            for (uint32_t ic = 0u; ic < 32u; ++ic) {
                acc += (int64_t)px[ic] * (int64_t)wr[ic];
            }
            cd[p] = fnp3_postop_scalar(acc, rs, qmin, qmax);
        }
    }
#endif
}

FNP3_NEON_SEC(z8_facenp_v3_stem_neon) void z8_facenp_v3_stem_neon(
    const Z8FaceNpV3StemBlob *stem,
    const int8_t             *in_96x96x3,
    int16_t                  *r1_out_s0_buf,
    int16_t                  *scratch_s1_buf,
    int16_t                  *r1_in_s2_chw,
    int16_t                   stem_out_min,
    int16_t                   stem_out_max
) {
    if (!stem || !in_96x96x3 || !r1_out_s0_buf || !scratch_s1_buf || !r1_in_s2_chw) return;
    z8_facenp_v3_stem_s0_neon(stem, in_96x96x3, r1_out_s0_buf);
    z8_facenp_v3_stem_s1_neon(stem, r1_out_s0_buf, scratch_s1_buf);
    z8_facenp_v3_stem_s2_neon(stem, scratch_s1_buf, r1_in_s2_chw, stem_out_min, stem_out_max);
}

/* Pure-integer ARMv8.0-A NEON NV12 -> BGR planar converter (v0..v7 only, 0 FP, 0 spills).
 * Algebraic decomposition keeps every int16 intermediate strictly within [-20736, +20736]
 * while remaining 100.0% bit-exact (0-LSB) with:
 *   r = clamp_u8(y + ((359*v + 128) >> 8))         == y + v + ((103*v + 128) >> 8)
 *   g = clamp_u8(y - ((88*u + 183*v + 128) >> 8))  == y - (v + ((88*u - 73*v + 128) >> 8))
 *   b = clamp_u8(y + ((454*u + 128) >> 8))         == y + 2*u + ((-58*u + 128) >> 8)
 */
#if defined(__aarch64__) && defined(__ELF__) && !defined(Z8_BODYNP_HOST_TEST) && !defined(Z8_FP_HOST_TEST) && !defined(Z8_M1_ARM64_HOST_TEST) && !defined(V71R7_HOST_TEST)
__attribute__((section(".nv12_bgr_neon"), noinline))
#endif
void z8_nv12_strip_to_bgr_planar_neon(
    const uint8_t *y_strip,
    const uint8_t *uv_strip,
    uint32_t       w,
    uint32_t       h,
    uint8_t       *dst_b,
    uint8_t       *dst_g,
    uint8_t       *dst_r
) {
    if (!y_strip || !uv_strip || !dst_b || !dst_g || !dst_r || w == 0u || h == 0u) return;
#if defined(__aarch64__)
    if ((w & 15u) == 0u && (h & 1u) == 0u) {
        /* Fused 2-row NEON BT.601 kernel (0-LSB bit-exact, v0..v7 ONLY, 0 callee-saved spills):
         * - Loads & converts UV ONCE per 2 Y rows (2x fewer UV loads & chroma multiplies)
         * - 16-byte coalesced ld1/st1 (2x fewer Normal-NC store transactions to dst_b/g/r) */
        for (uint32_t r = 0u; r < h; r += 2u) {
            const uint8_t *py0 = y_strip + (size_t)r * (size_t)w;
            const uint8_t *py1 = py0 + (size_t)w;
            const uint8_t *puv = uv_strip + (size_t)(r >> 1) * (size_t)w;
            uint8_t       *pb0 = dst_b + (size_t)r * (size_t)w;
            uint8_t       *pg0 = dst_g + (size_t)r * (size_t)w;
            uint8_t       *pr0 = dst_r + (size_t)r * (size_t)w;
            uint8_t       *pb1 = pb0 + (size_t)w;
            uint8_t       *pg1 = pg0 + (size_t)w;
            uint8_t       *pr1 = pr0 + (size_t)w;
            uint32_t       cnt = w >> 4u;
            uint32_t       tmp = 0u;
            __asm__ volatile(
                "1:\n\t"
                "ld2     {v1.8b, v2.8b}, [%[puv]], #16\n\t"
                "movi    v7.8b, #0x80\n\t"
                "eor     v1.8b, v1.8b, v7.8b\n\t"
                "eor     v2.8b, v2.8b, v7.8b\n\t"
                "sxtl    v1.8h, v1.8b\n\t"
                "sxtl    v2.8h, v2.8b\n\t"

                "mov     %w[tmp], #103\n\t"
                "dup     v7.8h, %w[tmp]\n\t"
                "mov     %w[tmp], #128\n\t"
                "dup     v6.8h, %w[tmp]\n\t"
                "mla     v6.8h, v2.8h, v7.8h\n\t"
                "sshr    v6.8h, v6.8h, #8\n\t"
                "add     v3.8h, v2.8h, v6.8h\n\t"

                "mov     %w[tmp], #88\n\t"
                "dup     v7.8h, %w[tmp]\n\t"
                "mov     %w[tmp], #128\n\t"
                "dup     v6.8h, %w[tmp]\n\t"
                "mla     v6.8h, v1.8h, v7.8h\n\t"
                "mov     %w[tmp], #73\n\t"
                "dup     v7.8h, %w[tmp]\n\t"
                "mls     v6.8h, v2.8h, v7.8h\n\t"
                "sshr    v6.8h, v6.8h, #8\n\t"
                "add     v4.8h, v2.8h, v6.8h\n\t"

                "mov     %w[tmp], #58\n\t"
                "dup     v7.8h, %w[tmp]\n\t"
                "mov     %w[tmp], #128\n\t"
                "dup     v6.8h, %w[tmp]\n\t"
                "mls     v6.8h, v1.8h, v7.8h\n\t"
                "sshr    v6.8h, v6.8h, #8\n\t"
                "add     v7.8h, v1.8h, v1.8h\n\t"
                "add     v5.8h, v7.8h, v6.8h\n\t"

                /* Row 2k: 16B load + 3x 16B coalesced stores */
                "ld1     {v0.16b}, [%[py0]], #16\n\t"
                "uxtl    v1.8h, v0.8b\n\t"
                "uxtl2   v2.8h, v0.16b\n\t"
                "zip1    v6.8h, v5.8h, v5.8h\n\t"
                "add     v6.8h, v1.8h, v6.8h\n\t"
                "sqxtun  v7.8b, v6.8h\n\t"
                "zip2    v6.8h, v5.8h, v5.8h\n\t"
                "add     v6.8h, v2.8h, v6.8h\n\t"
                "sqxtun2 v7.16b, v6.8h\n\t"
                "st1     {v7.16b}, [%[pb0]], #16\n\t"

                "zip1    v6.8h, v4.8h, v4.8h\n\t"
                "sub     v6.8h, v1.8h, v6.8h\n\t"
                "sqxtun  v7.8b, v6.8h\n\t"
                "zip2    v6.8h, v4.8h, v4.8h\n\t"
                "sub     v6.8h, v2.8h, v6.8h\n\t"
                "sqxtun2 v7.16b, v6.8h\n\t"
                "st1     {v7.16b}, [%[pg0]], #16\n\t"

                "zip1    v6.8h, v3.8h, v3.8h\n\t"
                "add     v6.8h, v1.8h, v6.8h\n\t"
                "sqxtun  v7.8b, v6.8h\n\t"
                "zip2    v6.8h, v3.8h, v3.8h\n\t"
                "add     v6.8h, v2.8h, v6.8h\n\t"
                "sqxtun2 v7.16b, v6.8h\n\t"
                "st1     {v7.16b}, [%[pr0]], #16\n\t"

                /* Row 2k+1: reuse v3/v4/v5 chroma offsets! */
                "ld1     {v0.16b}, [%[py1]], #16\n\t"
                "uxtl    v1.8h, v0.8b\n\t"
                "uxtl2   v2.8h, v0.16b\n\t"
                "zip1    v6.8h, v5.8h, v5.8h\n\t"
                "add     v6.8h, v1.8h, v6.8h\n\t"
                "sqxtun  v7.8b, v6.8h\n\t"
                "zip2    v6.8h, v5.8h, v5.8h\n\t"
                "add     v6.8h, v2.8h, v6.8h\n\t"
                "sqxtun2 v7.16b, v6.8h\n\t"
                "st1     {v7.16b}, [%[pb1]], #16\n\t"

                "zip1    v6.8h, v4.8h, v4.8h\n\t"
                "sub     v6.8h, v1.8h, v6.8h\n\t"
                "sqxtun  v7.8b, v6.8h\n\t"
                "zip2    v6.8h, v4.8h, v4.8h\n\t"
                "sub     v6.8h, v2.8h, v6.8h\n\t"
                "sqxtun2 v7.16b, v6.8h\n\t"
                "st1     {v7.16b}, [%[pg1]], #16\n\t"

                "zip1    v6.8h, v3.8h, v3.8h\n\t"
                "add     v6.8h, v1.8h, v6.8h\n\t"
                "sqxtun  v7.8b, v6.8h\n\t"
                "zip2    v6.8h, v3.8h, v3.8h\n\t"
                "add     v6.8h, v2.8h, v6.8h\n\t"
                "sqxtun2 v7.16b, v6.8h\n\t"
                "st1     {v7.16b}, [%[pr1]], #16\n\t"

                "subs    %w[cnt], %w[cnt], #1\n\t"
                "b.ne    1b\n\t"
                : [py0] "+r"(py0), [py1] "+r"(py1), [puv] "+r"(puv),
                  [pb0] "+r"(pb0), [pg0] "+r"(pg0), [pr0] "+r"(pr0),
                  [pb1] "+r"(pb1), [pg1] "+r"(pg1), [pr1] "+r"(pr1),
                  [cnt] "+r"(cnt), [tmp] "=&r"(tmp)
                :
                : "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "cc", "memory"
            );
        }
        return;
    }
#endif
    for (uint32_t r = 0u; r < h; ++r) {
        const uint8_t *yr  = y_strip + (size_t)r * (size_t)w;
        const uint8_t *uvr = uv_strip + (size_t)(r >> 1) * (size_t)w;
        size_t row_off = (size_t)r * (size_t)w;
        for (uint32_t x = 0u; x < w; ++x) {
            int32_t yv = (int32_t)yr[x];
            int32_t u  = (int32_t)uvr[(x & ~1u)] - 128;
            int32_t v  = (int32_t)uvr[(x & ~1u) + 1u] - 128;
            int32_t r8 = yv + ((359 * v + 128) >> 8);
            int32_t g8 = yv - ((88 * u + 183 * v + 128) >> 8);
            int32_t b8 = yv + ((454 * u + 128) >> 8);
            dst_b[row_off + x] = (b8 < 0) ? 0u : ((b8 > 255) ? 255u : (uint8_t)b8);
            dst_g[row_off + x] = (g8 < 0) ? 0u : ((g8 > 255) ? 255u : (uint8_t)g8);
            dst_r[row_off + x] = (r8 < 0) ? 0u : ((r8 > 255) ? 255u : (uint8_t)r8);
        }
    }
}

/* Single-stream 64-byte NEON burst copy (v0..v3 ONLY, 0 callee-saved spills, 0 FP) for
 * streaming L1/L2-cached BGR planar strips linearly into Normal-NC DSP arena img_arm
 * without thrashing ARM write-combining buffers across 6 disjoint plane pointers! */
#if defined(__aarch64__) && defined(__ELF__) && !defined(Z8_BODYNP_HOST_TEST) && !defined(Z8_FP_HOST_TEST) && !defined(Z8_M1_ARM64_HOST_TEST) && !defined(V71R7_HOST_TEST)
__attribute__((section(".nv12_bgr_neon"), noinline))
#endif
void z8_memcpy64_nc_neon(void *dst, const void *src, uint32_t bytes) {
    if (!dst || !src || bytes == 0u) return;
    uint8_t       *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
#if defined(__aarch64__)
    uint32_t blk = bytes >> 6u;
    if (blk > 0u) {
        __asm__ volatile(
            "1:\n\t"
            "ld1     {v0.16b, v1.16b, v2.16b, v3.16b}, [%[s]], #64\n\t"
            "st1     {v0.16b, v1.16b, v2.16b, v3.16b}, [%[d]], #64\n\t"
            "subs    %w[blk], %w[blk], #1\n\t"
            "b.ne    1b\n\t"
            : [d] "+r"(d), [s] "+r"(s), [blk] "+r"(blk)
            :
            : "v0", "v1", "v2", "v3", "cc", "memory"
        );
    }
    uint32_t rem = bytes & 63u;
#else
    uint32_t rem = bytes;
#endif
    while (rem-- > 0u) {
        *d++ = *s++;
    }
}

/* ============================================================================
 * 4. Verbatim Scalar Reference (Host 0-LSB Verification & Non-AArch64 Fallback)
 * ============================================================================ */

#if defined(Z8_FACENP_V3_STEM_HOST_TEST) || !defined(__aarch64__)
static void fnp3_scalar_conv3x3_s2(
    int                       is_s1,
    const Z8FaceNpV3StemBlob *st,
    const void               *in_ptr,
    int16_t                  *out_hwc
) {
    int32_t in_hw    = is_s1 ? 48 : 96;
    int32_t out_hw   = in_hw >> 1;
    int32_t cin      = is_s1 ? 16 : 3;
    int32_t cout     = is_s1 ? 32 : 16;
    const int16_t *w = is_s1 ? &st->s1_w[0][0][0] : &st->s0_w[0][0][0];
    const int32_t *b = is_s1 ? st->s1_bias        : st->s0_bias;
    uint32_t rshift  = (uint32_t)st->rshift[is_s1 ? 1 : 0];
    int32_t k_stride = 9 * cin;
    for (int32_t oy = 0; oy < out_hw; ++oy) {
        for (int32_t ox = 0; ox < out_hw; ++ox) {
            for (int32_t oc = 0; oc < cout; ++oc) {
                int64_t acc = (int64_t)b[oc];
                const int16_t *wo = w + (size_t)oc * (size_t)k_stride;
                for (int32_t k = 0; k < 9; ++k) {
                    int32_t iy = (oy << 1) - 1 + (k / 3);
                    int32_t ix = (ox << 1) - 1 + (k % 3);
                    if ((uint32_t)iy >= (uint32_t)in_hw || (uint32_t)ix >= (uint32_t)in_hw) continue;
                    size_t pin = ((size_t)iy * (size_t)in_hw + (size_t)ix) * (size_t)cin;
                    const int16_t *wk = wo + (size_t)k * (size_t)cin;
                    for (int32_t ic = 0; ic < cin; ++ic) {
                        int32_t iv = is_s1 ? (int32_t)((const int16_t *)in_ptr)[pin + (size_t)ic]
                                           : (int32_t)((const int8_t  *)in_ptr)[pin + (size_t)ic];
                        acc += (int64_t)iv * (int64_t)wk[ic];
                    }
                }
                *out_hwc++ = fnp3_postop_scalar(acc, rshift, -32767, 32767);
            }
        }
    }
}

void z8_facenp_v3_stem_scalar(
    const Z8FaceNpV3StemBlob *stem,
    const int8_t             *in_96x96x3,
    int16_t                  *r1_out_s0_buf,
    int16_t                  *scratch_s1_buf,
    int16_t                  *r1_in_s2_chw,
    int16_t                   stem_out_min,
    int16_t                   stem_out_max
) {
    if (!stem || !in_96x96x3 || !r1_out_s0_buf || !scratch_s1_buf || !r1_in_s2_chw) return;
    fnp3_scalar_conv3x3_s2(0, stem, in_96x96x3, r1_out_s0_buf);
    fnp3_scalar_conv3x3_s2(1, stem, r1_out_s0_buf, scratch_s1_buf);
    uint32_t rs   = (uint32_t)stem->rshift[2];
    int32_t  qmin = (int32_t)stem_out_min;
    int32_t  qmax = (int32_t)stem_out_max;
    for (uint32_t oc = 0u; oc < 64u; ++oc) {
        const int16_t *wr = stem->s2_w[oc];
        int64_t        b  = (int64_t)stem->s2_bias[oc];
        int16_t       *cd = r1_in_s2_chw + (size_t)oc * 576u;
        for (uint32_t p = 0u; p < 576u; ++p) {
            const int16_t *px = scratch_s1_buf + (size_t)p * 32u;
            int64_t acc = b;
            for (uint32_t ic = 0u; ic < 32u; ++ic) {
                acc += (int64_t)px[ic] * (int64_t)wr[ic];
            }
            cd[p] = fnp3_postop_scalar(acc, rs, qmin, qmax);
        }
    }
}
#endif
