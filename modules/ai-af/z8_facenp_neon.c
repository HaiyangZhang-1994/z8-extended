/* SPDX-License-Identifier: MIT
 * Nikon Z8 (C 4.34 / V71.7 Zero-Fenestra Pure EL1)
 * Z8FaceNet-NeuPro-XL v1/v2 (`FACENP.BIN`) & `BIRDNP.BIN` Pure-Integer NEON Stem Kernels.
 *
 * Bare-metal Cortex-A53 build contract (`v71nf_r10_z8_facenp_neon.c.o` in `.v71r7_lut_core`):
 *   clang --target=aarch64-none-elf -mcpu=cortex-a53 -std=c11 -O2 \
 *     -fno-vectorize -fno-slp-vectorize -ffreestanding -fno-builtin -fno-pic \
 *     -fno-stack-protector -fno-unwind-tables -fno-asynchronous-unwind-tables \
 *     -ffunction-sections -fdata-sections -mstrict-align -mno-outline \
 *     -mno-outline-atomics -Wall -Wextra -Werror
 *
 * Hard Stage 1 EL1 invariants:
 *   1. STRICTLY caller-saved `v0..v7` SIMD registers ONLY (0 `v8..v31` / `d8..d31` / `q8..q31`).
 *   2. ZERO Q/D-register stack spills (0 `[sp` SIMD loads/stores).
 *   3. ZERO floating-point instructions (0 `fmov`, `fadd`, `fmul`, `scvtf`, `fcvtzs`, etc.).
 *   4. ZERO ARMv8.2+ instructions (0 `sdot`, `udot`, LSE atomics) and ZERO LL/SC instructions.
 *   5. SCTLR_EL1.A == 1 strict-alignment safe via element-size-1 `.8b` / `.16b` `ld1`/`st1`/`ld3`/`st4`.
 *   6. ZERO writable `.data` / `.bss` sections and ZERO libc calls (`memset`/`memcpy`).
 *   7. 100.0% bit-exact (`0-bit-diff`) match vs scalar `z8_facenp_run_stem_scalar()` across
 *      positive, zero, and negative activations and arbitrary signed shifts `[-31..+15]`.
 */

#include "z8_facenp_runtime.h"

#if defined(__aarch64__)

static const int8_t k_fnp_zero16[16] = {
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0
};

/* Zero `n16 * 16` bytes using caller-saved `v0` with 1-byte alignment (no memset/q-spill). */
static inline void fnp_neon_zero16_blocks(int8_t *dst, uint32_t n16) {
    __asm__ volatile(
        "movi   v0.16b, #0\n\t"
        "1:\n\t"
        "st1    {v0.16b}, [%[p]], #16\n\t"
        "subs   %w[n], %w[n], #1\n\t"
        "b.ne   1b\n\t"
        : [p] "+r"(dst), [n] "+r"(n16)
        :
        : "v0", "cc", "memory"
    );
}

/* Expand one 96-pixel packed RGB row (288 B) into a 1-px-padded RGB0 row (416 B = 26 * 16 B):
 *   dst[0..3]     = {0, 0, 0, 0}   (ix = -1 left zero-pad)
 *   dst[4..387]   = 96 x {R,G,B,0} (ix = 0..95, channel 3 forced to 0)
 *   dst[388..415] = 0              (ix = 96 right zero-pad + 16B tail guard)
 * Uses ONLY v0..v3 and reads strictly 288 B from src288. */
static inline void fnp_neon_expand_rgb96_row(const int8_t *src288, int8_t *dst416) {
    int8_t *p_head  = dst416;
    int8_t *p_tail0 = dst416 + 384;
    int8_t *p_tail1 = dst416 + 400;
    int8_t *p_out   = dst416 + 4;
    uint32_t cnt    = 6u; /* 6 * 16 = 96 pixels */

    __asm__ volatile(
        "movi   v3.16b, #0\n\t"
        "st1    {v3.16b}, [%[ph]]\n\t"
        "st1    {v3.16b}, [%[pt0]]\n\t"
        "st1    {v3.16b}, [%[pt1]]\n\t"
        "1:\n\t"
        "ld3    {v0.16b, v1.16b, v2.16b}, [%[pin]], #48\n\t"
        "st4    {v0.16b, v1.16b, v2.16b, v3.16b}, [%[pout]], #64\n\t"
        "subs   %w[cnt], %w[cnt], #1\n\t"
        "b.ne   1b\n\t"
        : [pin] "+r"(src288), [pout] "+r"(p_out), [cnt] "+r"(cnt)
        : [ph] "r"(p_head), [pt0] "r"(p_tail0), [pt1] "r"(p_tail1)
        : "v0", "v1", "v2", "v3", "cc", "memory"
    );
}

/* Layer S0 single output pixel (16 output channels, 3x3x4 padded dot product + exact requant):
 *   - Packs 3x3 RGB0 patch (36 B + 4 zero bytes) once into v0.16b, v1.16b, v2.8b.
 *   - Sweeps 4 groups of 4 output channels (oc = 0..15) using smull + sadalp (int32-safe
 *     even for -128 * -128), pairwise addp reduction, exact SQRDMULH + sign-magnitude URSHL
 *     symmetric round-half-away-from-zero, and [0..127] clamp.
 *   - Strictly uses v0..v7 ONLY. */
static void __attribute__((noinline)) fnp_neon_s0_row(
    const int8_t         *r0,
    const int8_t         *r1,
    const int8_t         *r2,
    const Z8FaceNpStemBlob *stem,
    int8_t               *dst_row
) {
    for (uint32_t ox = 0u; ox < 48u; ++ox) {
        const int8_t  *p0  = r0 + (size_t)ox * 8u;
        const int8_t  *p1  = r1 + (size_t)ox * 8u;
        const int8_t  *p2  = r2 + (size_t)ox * 8u;
        const int8_t  *pw  = &stem->s0_w[0][0][0];
        const int32_t *pb  = &stem->s0_bias[0];
        const int32_t *pm  = &stem->s0_mul[0];
        const int8_t  *ps  = &stem->s0_shift[0];
        int8_t        *dst = dst_row + (size_t)ox * 16u;
        uint32_t       grp = 4u;
        uint32_t       tmp = 0u;

        __asm__ volatile(
            "ld1      {v0.16b}, [%[p0]]\n\t"
            "ld1      {v3.16b}, [%[p1]]\n\t"
            "ld1      {v4.16b}, [%[p2]]\n\t"
            "movi     v5.16b, #0\n\t"
            "ext      v0.16b, v0.16b, v0.16b, #12\n\t"
            "ext      v0.16b, v0.16b, v3.16b, #4\n\t"
            "ext      v3.16b, v3.16b, v3.16b, #12\n\t"
            "ext      v1.16b, v3.16b, v4.16b, #8\n\t"
            "ext      v4.16b, v4.16b, v4.16b, #12\n\t"
            "ext      v2.16b, v4.16b, v5.16b, #12\n\t"

            "1:\n\t"
            /* oc + 0 */
            "ld1      {v5.16b, v6.16b}, [%[pw]], #32\n\t"
            "smull    v7.8h, v0.8b, v5.8b\n\t"
            "saddlp   v3.4s, v7.8h\n\t"
            "smull2   v7.8h, v0.16b, v5.16b\n\t"
            "sadalp   v3.4s, v7.8h\n\t"
            "smull    v7.8h, v1.8b, v6.8b\n\t"
            "sadalp   v3.4s, v7.8h\n\t"
            "smull2   v7.8h, v1.16b, v6.16b\n\t"
            "sadalp   v3.4s, v7.8h\n\t"
            "ld1      {v5.8b}, [%[pw]]\n\t"
            "add      %[pw], %[pw], #4\n\t"
            "smull    v7.8h, v2.8b, v5.8b\n\t"
            "sadalp   v3.4s, v7.8h\n\t"

            /* oc + 1 */
            "ld1      {v5.16b, v6.16b}, [%[pw]], #32\n\t"
            "smull    v7.8h, v0.8b, v5.8b\n\t"
            "saddlp   v4.4s, v7.8h\n\t"
            "smull2   v7.8h, v0.16b, v5.16b\n\t"
            "sadalp   v4.4s, v7.8h\n\t"
            "smull    v7.8h, v1.8b, v6.8b\n\t"
            "sadalp   v4.4s, v7.8h\n\t"
            "smull2   v7.8h, v1.16b, v6.16b\n\t"
            "sadalp   v4.4s, v7.8h\n\t"
            "ld1      {v5.8b}, [%[pw]]\n\t"
            "add      %[pw], %[pw], #4\n\t"
            "smull    v7.8h, v2.8b, v5.8b\n\t"
            "sadalp   v4.4s, v7.8h\n\t"
            "addp     v3.4s, v3.4s, v4.4s\n\t"

            /* oc + 2 */
            "ld1      {v5.16b, v6.16b}, [%[pw]], #32\n\t"
            "smull    v7.8h, v0.8b, v5.8b\n\t"
            "saddlp   v4.4s, v7.8h\n\t"
            "smull2   v7.8h, v0.16b, v5.16b\n\t"
            "sadalp   v4.4s, v7.8h\n\t"
            "smull    v7.8h, v1.8b, v6.8b\n\t"
            "sadalp   v4.4s, v7.8h\n\t"
            "smull2   v7.8h, v1.16b, v6.16b\n\t"
            "sadalp   v4.4s, v7.8h\n\t"
            "ld1      {v5.8b}, [%[pw]]\n\t"
            "add      %[pw], %[pw], #4\n\t"
            "smull    v7.8h, v2.8b, v5.8b\n\t"
            "sadalp   v4.4s, v7.8h\n\t"

            /* oc + 3 */
            "ld1      {v6.16b}, [%[pw]], #16\n\t"
            "smull    v7.8h, v0.8b, v6.8b\n\t"
            "saddlp   v5.4s, v7.8h\n\t"
            "smull2   v7.8h, v0.16b, v6.16b\n\t"
            "sadalp   v5.4s, v7.8h\n\t"
            "ld1      {v6.16b}, [%[pw]], #16\n\t"
            "smull    v7.8h, v1.8b, v6.8b\n\t"
            "sadalp   v5.4s, v7.8h\n\t"
            "smull2   v7.8h, v1.16b, v6.16b\n\t"
            "sadalp   v5.4s, v7.8h\n\t"
            "ld1      {v6.8b}, [%[pw]]\n\t"
            "add      %[pw], %[pw], #4\n\t"
            "smull    v7.8h, v2.8b, v6.8b\n\t"
            "sadalp   v5.4s, v7.8h\n\t"
            "addp     v4.4s, v4.4s, v5.4s\n\t"
            "addp     v3.4s, v3.4s, v4.4s\n\t"

            /* Exact 4-lane fnp_stem_requant(..., 0, 127) */
            "ld1      {v4.16b}, [%[pb]], #16\n\t"
            "add      v3.4s, v3.4s, v4.4s\n\t"
            "ld1      {v5.8b}, [%[ps]]\n\t"
            "add      %[ps], %[ps], #4\n\t"
            "sshll    v5.8h, v5.8b, #0\n\t"
            "sshll    v5.4s, v5.4h, #0\n\t"
            "movi     v6.4s, #0\n\t"
            "smax     v7.4s, v5.4s, v6.4s\n\t"
            "smin     v5.4s, v5.4s, v6.4s\n\t"
            "sshl     v3.4s, v3.4s, v7.4s\n\t"
            "ld1      {v4.16b}, [%[pm]], #16\n\t"
            "sqrdmulh v3.4s, v3.4s, v4.4s\n\t"
            "cmlt     v4.4s, v3.4s, #0\n\t"
            "eor      v3.16b, v3.16b, v4.16b\n\t"
            "sub      v3.4s, v3.4s, v4.4s\n\t"
            "urshl    v3.4s, v3.4s, v5.4s\n\t"
            "eor      v3.16b, v3.16b, v4.16b\n\t"
            "sub      v3.4s, v3.4s, v4.4s\n\t"
            "smax     v3.4s, v3.4s, v6.4s\n\t"
            "movi     v7.4s, #127\n\t"
            "smin     v3.4s, v3.4s, v7.4s\n\t"
            "sqxtn    v3.4h, v3.4s\n\t"
            "sqxtn    v3.8b, v3.8h\n\t"
            "umov     %w[tmp], v3.s[0]\n\t"
            "strb     %w[tmp], [%[dst]], #1\n\t"
            "lsr      %w[tmp], %w[tmp], #8\n\t"
            "strb     %w[tmp], [%[dst]], #1\n\t"
            "lsr      %w[tmp], %w[tmp], #8\n\t"
            "strb     %w[tmp], [%[dst]], #1\n\t"
            "lsr      %w[tmp], %w[tmp], #8\n\t"
            "strb     %w[tmp], [%[dst]], #1\n\t"

            "subs     %w[grp], %w[grp], #1\n\t"
            "b.ne     1b\n\t"
            : [pw] "+r"(pw), [pb] "+r"(pb), [pm] "+r"(pm), [ps] "+r"(ps),
              [dst] "+r"(dst), [grp] "+r"(grp), [tmp] "=&r"(tmp)
            : [p0] "r"(p0), [p1] "r"(p1), [p2] "r"(p2)
            : "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "cc", "memory"
        );
    }
}

/* Layer S1 DWConv3x3 s=2 pad=1 (16 -> 16) on [32, 48, 16] -> [16, 24, 16] clamped [0..127].
 * Transposes s1_w[16][9] -> w1_t[9][16] (144 B) once, then processes 8 channels x 2 halves
 * per pixel using v0..v6 ONLY. */
static void __attribute__((noinline)) fnp_neon_run_s1(
    const int8_t           *s0_out,
    const Z8FaceNpStemBlob *stem,
    int8_t                 *s1_out
) {
    int8_t w1_t[9][16];
#if defined(__clang__)
#pragma clang loop vectorize(disable) unroll(disable)
#endif
    for (uint32_t c = 0u; c < 16u; ++c) {
#if defined(__clang__)
#pragma clang loop vectorize(disable) unroll(disable)
#endif
        for (uint32_t k = 0u; k < 9u; ++k) {
            w1_t[k][c] = stem->s1_w[c][k];
            __asm__ volatile("" ::: "memory");
        }
    }

    const int8_t *ptrs[9];
    for (int32_t oy = 0; oy < 16; ++oy) {
        int32_t iyb = (oy << 1) - 1;
        for (int32_t ox = 0; ox < 24; ++ox) {
            int32_t ixb = (ox << 1) - 1;
            for (int32_t ky = 0; ky < 3; ++ky) {
                int32_t iy = iyb + ky;
                for (int32_t kx = 0; kx < 3; ++kx) {
                    int32_t ix = ixb + kx;
                    ptrs[ky * 3 + kx] = (iy >= 0 && iy < 32 && ix >= 0 && ix < 48)
                        ? (s0_out + ((size_t)iy * 48u + (size_t)ix) * 16u)
                        : k_fnp_zero16;
                }
            }

            int8_t        *dst  = s1_out + ((size_t)oy * 24u + (size_t)ox) * 16u;
            const int32_t *pb   = &stem->s1_bias[0];
            const int32_t *pm   = &stem->s1_mul[0];
            const int8_t  *ps   = &stem->s1_shift[0];
            const int8_t  *wt0  = &w1_t[0][0];
            uint64_t       coff = 0u;
            uint32_t       half = 2u;
            const int8_t  *pin_cur = (const int8_t *)0;
            const int8_t  *pw_cur  = (const int8_t *)0;
            const int8_t **pp_cur  = (const int8_t **)0;
            uint32_t       kcnt    = 0u;

            __asm__ volatile(
                "1:\n\t"
                "movi     v0.4s, #0\n\t"
                "movi     v1.4s, #0\n\t"
                "mov      %[pp], %[ptrs]\n\t"
                "add      %[pw], %[wt0], %[coff]\n\t"
                "mov      %w[k], #9\n\t"
                "2:\n\t"
                "ldr      %[pin], [%[pp]], #8\n\t"
                "add      %[pin], %[pin], %[coff]\n\t"
                "ld1      {v2.8b}, [%[pin]]\n\t"
                "ld1      {v3.8b}, [%[pw]]\n\t"
                "add      %[pw], %[pw], #16\n\t"
                "smull    v4.8h, v2.8b, v3.8b\n\t"
                "saddw    v0.4s, v0.4s, v4.4h\n\t"
                "saddw2   v1.4s, v1.4s, v4.8h\n\t"
                "subs     %w[k], %w[k], #1\n\t"
                "b.ne     2b\n\t"

                /* Load 8 signed shifts -> v5.4s (lo 4), v6.4s (hi 4) */
                "ld1      {v5.8b}, [%[ps]], #8\n\t"
                "sshll    v5.8h, v5.8b, #0\n\t"
                "sshll2   v6.4s, v5.8h, #0\n\t"
                "sshll    v5.4s, v5.4h, #0\n\t"

                /* Requantize v0.4s (lo 4 channels) into [0..127] without touching v1 or v6 */
                "ld1      {v2.16b}, [%[pb]], #16\n\t"
                "add      v0.4s, v0.4s, v2.4s\n\t"
                "movi     v3.4s, #0\n\t"
                "smax     v4.4s, v5.4s, v3.4s\n\t"
                "smin     v5.4s, v5.4s, v3.4s\n\t"
                "sshl     v0.4s, v0.4s, v4.4s\n\t"
                "ld1      {v2.16b}, [%[pm]], #16\n\t"
                "sqrdmulh v0.4s, v0.4s, v2.4s\n\t"
                "cmlt     v2.4s, v0.4s, #0\n\t"
                "eor      v0.16b, v0.16b, v2.16b\n\t"
                "sub      v0.4s, v0.4s, v2.4s\n\t"
                "urshl    v0.4s, v0.4s, v5.4s\n\t"
                "eor      v0.16b, v0.16b, v2.16b\n\t"
                "sub      v0.4s, v0.4s, v2.4s\n\t"
                "smax     v0.4s, v0.4s, v3.4s\n\t"
                "movi     v4.4s, #127\n\t"
                "smin     v0.4s, v0.4s, v4.4s\n\t"
                "sqxtn    v0.4h, v0.4s\n\t"

                /* Requantize v1.4s (hi 4 channels) into [0..127] without touching v0.4h */
                "ld1      {v2.16b}, [%[pb]], #16\n\t"
                "add      v1.4s, v1.4s, v2.4s\n\t"
                "smax     v5.4s, v6.4s, v3.4s\n\t"
                "smin     v6.4s, v6.4s, v3.4s\n\t"
                "sshl     v1.4s, v1.4s, v5.4s\n\t"
                "ld1      {v2.16b}, [%[pm]], #16\n\t"
                "sqrdmulh v1.4s, v1.4s, v2.4s\n\t"
                "cmlt     v2.4s, v1.4s, #0\n\t"
                "eor      v1.16b, v1.16b, v2.16b\n\t"
                "sub      v1.4s, v1.4s, v2.4s\n\t"
                "urshl    v1.4s, v1.4s, v6.4s\n\t"
                "eor      v1.16b, v1.16b, v2.16b\n\t"
                "sub      v1.4s, v1.4s, v2.4s\n\t"
                "smax     v1.4s, v1.4s, v3.4s\n\t"
                "smin     v1.4s, v1.4s, v4.4s\n\t"
                "sqxtn2   v0.8h, v1.4s\n\t"

                "sqxtn    v0.8b, v0.8h\n\t"
                "st1      {v0.8b}, [%[dst]], #8\n\t"

                "add      %[coff], %[coff], #8\n\t"
                "subs     %w[half], %w[half], #1\n\t"
                "b.ne     1b\n\t"
                : [pb] "+r"(pb), [pm] "+r"(pm), [ps] "+r"(ps), [dst] "+r"(dst),
                  [coff] "+r"(coff), [half] "+r"(half),
                  [pin] "=&r"(pin_cur), [pw] "=&r"(pw_cur), [pp] "=&r"(pp_cur), [k] "=&r"(kcnt)
                : [ptrs] "r"(ptrs), [wt0] "r"(wt0)
                : "v0", "v1", "v2", "v3", "v4", "v5", "v6", "cc", "memory"
            );
        }
    }
}

/* Layer S2 PWConv1x1 s=1 (16 -> 64) on [16, 24, 16] HWC -> planar CHW int16 [64, 16, sx].
 * Computes 4 horizontal pixels (ox..ox+3) at a time directly into planar int16 output
 * using v0..v7 ONLY, then zeroes padding columns 24..sx-1. */
static void __attribute__((noinline)) fnp_neon_run_s2(
    const int8_t           *s1_out,
    const Z8FaceNpStemBlob *stem,
    uint32_t                sx,
    int32_t                 qmin,
    int32_t                 qmax,
    int16_t                *out_reg1_in
) {
    for (uint32_t oc = 0u; oc < Z8_FACENP_STEM_C2; ++oc) {
        const int8_t *w_row = stem->s2_w[oc];
        int32_t       bias  = stem->s2_bias[oc];
        int32_t       mul   = stem->s2_mul[oc];
        int32_t       sh    = (int32_t)stem->s2_shift[oc];
        int32_t       lsh   = (sh > 0) ? sh : 0;
        int32_t       rsh   = (sh < 0) ? sh : 0;
        int16_t      *ch_dst = out_reg1_in + (size_t)oc * 16u * (size_t)sx;

        for (uint32_t oy = 0u; oy < Z8_FACENP_REG1_H; ++oy) {
            int16_t      *row_base = ch_dst + (size_t)oy * (size_t)sx;
            int16_t      *row_dst  = row_base;
            const int8_t *px       = s1_out + (size_t)oy * 24u * 16u;
            uint32_t      cnt      = 6u; /* 6 * 4 = 24 columns */

            __asm__ volatile(
                "ld1      {v0.16b}, [%[wrow]]\n\t"
                "dup      v1.4s, %w[bias]\n\t"
                "dup      v2.4s, %w[mul]\n\t"
                "1:\n\t"
                /* Pixels ox+0 and ox+1 */
                "ld1      {v5.16b, v6.16b}, [%[px]], #32\n\t"
                "smull    v7.8h, v5.8b, v0.8b\n\t"
                "saddlp   v3.4s, v7.8h\n\t"
                "smull2   v7.8h, v5.16b, v0.16b\n\t"
                "sadalp   v3.4s, v7.8h\n\t"
                "smull    v7.8h, v6.8b, v0.8b\n\t"
                "saddlp   v4.4s, v7.8h\n\t"
                "smull2   v7.8h, v6.16b, v0.16b\n\t"
                "sadalp   v4.4s, v7.8h\n\t"
                "addp     v3.4s, v3.4s, v4.4s\n\t"

                /* Pixels ox+2 and ox+3 */
                "ld1      {v5.16b, v6.16b}, [%[px]], #32\n\t"
                "smull    v7.8h, v5.8b, v0.8b\n\t"
                "saddlp   v4.4s, v7.8h\n\t"
                "smull2   v7.8h, v5.16b, v0.16b\n\t"
                "sadalp   v4.4s, v7.8h\n\t"
                "smull    v7.8h, v6.8b, v0.8b\n\t"
                "saddlp   v5.4s, v7.8h\n\t"
                "smull2   v7.8h, v6.16b, v0.16b\n\t"
                "sadalp   v5.4s, v7.8h\n\t"
                "addp     v4.4s, v4.4s, v5.4s\n\t"
                "addp     v3.4s, v3.4s, v4.4s\n\t"

                /* Exact 4-pixel fnp_stem_requant(..., qmin, qmax) -> planar int16[4] */
                "add      v3.4s, v3.4s, v1.4s\n\t"
                "dup      v6.4s, %w[lsh]\n\t"
                "sshl     v3.4s, v3.4s, v6.4s\n\t"
                "sqrdmulh v3.4s, v3.4s, v2.4s\n\t"
                "cmlt     v4.4s, v3.4s, #0\n\t"
                "eor      v3.16b, v3.16b, v4.16b\n\t"
                "sub      v3.4s, v3.4s, v4.4s\n\t"
                "dup      v6.4s, %w[rsh]\n\t"
                "urshl    v3.4s, v3.4s, v6.4s\n\t"
                "eor      v3.16b, v3.16b, v4.16b\n\t"
                "sub      v3.4s, v3.4s, v4.4s\n\t"
                "dup      v6.4s, %w[qmin]\n\t"
                "smax     v3.4s, v3.4s, v6.4s\n\t"
                "dup      v7.4s, %w[qmax]\n\t"
                "smin     v3.4s, v3.4s, v7.4s\n\t"
                "sqxtn    v3.4h, v3.4s\n\t"
                "st1      {v3.8b}, [%[dst]], #8\n\t"

                "subs     %w[cnt], %w[cnt], #1\n\t"
                "b.ne     1b\n\t"
                : [px] "+r"(px), [dst] "+r"(row_dst), [cnt] "+r"(cnt)
                : [wrow] "r"(w_row), [bias] "r"(bias), [mul] "r"(mul),
                  [lsh] "r"(lsh), [rsh] "r"(rsh), [qmin] "r"(qmin), [qmax] "r"(qmax)
                : "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "cc", "memory"
            );

#if defined(__clang__)
#pragma clang loop vectorize(disable) unroll(disable)
#endif
            for (uint32_t ox = Z8_FACENP_REG1_W; ox < sx; ++ox) {
                row_base[ox] = 0;
                __asm__ volatile("" ::: "memory");
            }
        }
    }
}

#endif /* defined(__aarch64__) */

int z8_facenp_run_stem_neon(
    const Z8FaceNpHeader   *hdr,
    const Z8FaceNpStemBlob *stem,
    const int8_t           *in_96x64x3,
    int8_t                 *scratch,
    uint32_t                scratch_bytes,
    int16_t                *out_reg1_in
) {
#if defined(__aarch64__)
    if (!hdr || !stem || !in_96x64x3 || !scratch || !out_reg1_in) {
        return Z8_FACENP_ERR_BAD_ARG;
    }
    if (scratch_bytes < Z8_FACENP_STEM_SCRATCH_BYTES) {
        return Z8_FACENP_ERR_SCRATCH_SMALL;
    }
    uint32_t sx = (uint32_t)hdr->reg1_in_stride_x;
    if (sx < Z8_FACENP_REG1_W || sx > 32u) {
        return Z8_FACENP_ERR_BAD_LAYOUT;
    }

    int8_t *s0_out = scratch;
    int8_t *s1_out = scratch + 24576u;

    /* During Layer S0, s1_out (6,144 B) is unused: borrow 3 * 416 = 1,248 B for rolling
     * 1-px-padded RGB0 input rows so EL1 kernel stack frame stays minimal (< 256 B). */
    int8_t *r0 = s1_out;
    int8_t *r1 = s1_out + 416u;
    int8_t *r2 = s1_out + 832u;
    fnp_neon_zero16_blocks(r0, 26u); /* iy = -1 top zero-pad (416 B) */

    for (uint32_t oy = 0u; oy < 32u; ++oy) {
        const int8_t *in_r1 = in_96x64x3 + (size_t)(oy * 2u) * (96u * 3u);
        const int8_t *in_r2 = in_r1 + (96u * 3u);
        fnp_neon_expand_rgb96_row(in_r1, r1);
        fnp_neon_expand_rgb96_row(in_r2, r2);
        fnp_neon_s0_row(r0, r1, r2, stem, s0_out + (size_t)oy * (48u * 16u));

        /* Row 2*oy + 1 becomes row 2*(oy + 1) - 1 of next output row */
        int8_t *tmp = r0;
        r0 = r2;
        r2 = tmp;
    }

    /* Layer S1: DWConv3x3 s=2 pad=1 (16 -> 16) -> s1_out [16, 24, 16] */
    fnp_neon_run_s1(s0_out, stem, s1_out);

    /* Layer S2: PWConv1x1 s=1 (16 -> 64) -> out_reg1_in CHW int16 [64, 16, sx] */
    fnp_neon_run_s2(
        s1_out, stem, sx,
        (int32_t)hdr->stem_out_min, (int32_t)hdr->stem_out_max,
        out_reg1_in
    );

    return Z8_FACENP_OK;
#else
    return z8_facenp_run_stem_scalar(hdr, stem, in_96x64x3, scratch, scratch_bytes, out_reg1_in);
#endif
}
