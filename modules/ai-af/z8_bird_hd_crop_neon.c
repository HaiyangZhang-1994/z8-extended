/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 (C 4.71 / Series 41 Rehab Track 2: Bird-HD-Crop-30Hz)
 * Dedicated Pure-Integer ARMv8.0-A NEON Kernels for Bird HD Crop.
 *
 * Bare-metal Cortex-A53 EL1 build contract (matching j8_nfp_hil z8_facenp_v3_stem_neon.c):
 *   clang --target=aarch64-none-elf -mcpu=cortex-a53 -Oz -std=c11 \
 *     -fno-vectorize -fno-slp-vectorize -ffreestanding -fno-builtin -fno-pic \
 *     -fno-stack-protector -fno-unwind-tables -fno-asynchronous-unwind-tables \
 *     -ffunction-sections -fdata-sections -mstrict-align -mno-outline \
 *     -mno-outline-atomics -Wall -Wextra -Werror
 *
 * Hard EL1 invariants:
 *   1. STRICTLY caller-saved v0..v7 ONLY (0 v8..v31 / d8..d31 / q8..q31 / h8..h31).
 *   2. ZERO vector/SIMD stack spills (0 [sp, ...] SIMD loads/stores).
 *   3. ZERO floating-point instructions (0 fadd/fmul/fdiv/scvtf/fcvtzs/etc.).
 *   4. ZERO ARMv8.2+ instructions (0 sdot/udot/LSE) and ZERO LL/SC instructions.
 *   5. ZERO writable .data / .bss sections and ZERO libc dependencies.
 */

#include "z8_bird_hd_crop.h"

#if defined(__aarch64__) && defined(__ELF__) && !defined(Z8_BHC_HOST_TEST)
#define Z8_BHC_NEON_SEC __attribute__((section(".nv12_bgr_neon"), noinline))
#else
#define Z8_BHC_NEON_SEC __attribute__((noinline))
#endif

/* Pure-integer ARMv8.0-A NEON NV12 -> BGR planar + exact uint64_t Y luma_sum converter.
 * Algebraic decomposition keeps every int16 intermediate strictly in [-20736, +20736] while
 * remaining 100.0% bit-exact (0-LSB) with j8_nfp_hil z8_nv12_strip_to_bgr_planar_neon:
 *   r = clamp_u8(y + ((359*v + 128) >> 8))         == y + v + ((103*v + 128) >> 8)
 *   g = clamp_u8(y - ((88*u + 183*v + 128) >> 8))  == y - (v + ((88*u - 73*v + 128) >> 8))
 *   b = clamp_u8(y + ((454*u + 128) >> 8))         == y + 2*u + ((-58*u + 128) >> 8)
 * and <= 1 LSB vs scalar truncation bh_nv12_strip_to_bgr_planar_hd (0 LSB error on luma_sum). */
Z8_BHC_NEON_SEC
uint64_t z8_nv12_strip_to_bgr_planar_luma_neon(
    const uint8_t *y_strip,
    const uint8_t *uv_strip,
    uint32_t       w,
    uint32_t       h,
    uint8_t       *dst_b,
    uint8_t       *dst_g,
    uint8_t       *dst_r
) {
    if (!y_strip || !uv_strip || !dst_b || !dst_g || !dst_r || w == 0u || h == 0u) {
        return 0u;
    }
    uint64_t y_sum = 0u;
#if defined(__aarch64__)
    if ((w & 15u) == 0u && (h & 1u) == 0u) {
        /* Fused 2-row NEON BT.601 kernel + in-register uaddlv luma reduction:
         * - Loads & converts UV ONCE per 2 Y rows (2x fewer UV loads & chroma multiplies)
         * - Reuses already-loaded v0.16b Y bytes via uaddlv h0, v0.16b (ZERO extra RAM reads)
         * - Strictly v0..v7 ONLY, 0 spills, 0 FP, 16-byte coalesced ld1/st1 */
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

                /* Row 2k: 16B load + exact in-register luma sum + 3x 16B stores */
                "ld1     {v0.16b}, [%[py0]], #16\n\t"
                "uxtl    v1.8h, v0.8b\n\t"
                "uxtl2   v2.8h, v0.16b\n\t"
                "uaddlv  h0, v0.16b\n\t"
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
                "umov    %w[tmp], v0.h[0]\n\t"
                "add     %[ysum], %[ysum], %w[tmp], uxtw\n\t"

                /* Row 2k+1: reuse v3/v4/v5 chroma offsets + exact in-register luma sum */
                "ld1     {v0.16b}, [%[py1]], #16\n\t"
                "uxtl    v1.8h, v0.8b\n\t"
                "uxtl2   v2.8h, v0.16b\n\t"
                "uaddlv  h0, v0.16b\n\t"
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
                "umov    %w[tmp], v0.h[0]\n\t"
                "add     %[ysum], %[ysum], %w[tmp], uxtw\n\t"

                "subs    %w[cnt], %w[cnt], #1\n\t"
                "b.ne    1b\n\t"
                : [py0] "+r"(py0), [py1] "+r"(py1), [puv] "+r"(puv),
                  [pb0] "+r"(pb0), [pg0] "+r"(pg0), [pr0] "+r"(pr0),
                  [pb1] "+r"(pb1), [pg1] "+r"(pg1), [pr1] "+r"(pr1),
                  [cnt] "+r"(cnt), [ysum] "+r"(y_sum), [tmp] "=&r"(tmp)
                :
                : "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "cc", "memory"
            );
        }
        return y_sum;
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
            y_sum += (uint64_t)(uint32_t)yv;
            dst_b[row_off + x] = (b8 < 0) ? 0u : ((b8 > 255) ? 255u : (uint8_t)b8);
            dst_g[row_off + x] = (g8 < 0) ? 0u : ((g8 > 255) ? 255u : (uint8_t)g8);
            dst_r[row_off + x] = (r8 < 0) ? 0u : ((r8 > 255) ? 255u : (uint8_t)r8);
        }
    }
    return y_sum;
}

#ifdef Z8_BHC_STANDALONE_NEON
/* Drop-in ABI-compatible wrapper matching j8_nfp_hil z8_nv12_strip_to_bgr_planar_neon
 * (Provided by z8_facenp_v3_stem_neon.c in full firmware builds; enabled for standalone Track 2 tests) */
Z8_BHC_NEON_SEC
void z8_nv12_strip_to_bgr_planar_neon(
    const uint8_t *y_strip,
    const uint8_t *uv_strip,
    uint32_t       w,
    uint32_t       h,
    uint8_t       *dst_b,
    uint8_t       *dst_g,
    uint8_t       *dst_r
) {
    (void)z8_nv12_strip_to_bgr_planar_luma_neon(y_strip, uv_strip, w, h, dst_b, dst_g, dst_r);
}

/* Single-stream 64-byte NEON burst copy (v0..v3 ONLY, 0 callee-saved spills, 0 FP) for
 * streaming L1-cached BGR planar strips linearly into Normal-NC DSP arena img_arm
 * without thrashing Cortex-A53 write-combining buffers across disjoint planes. */
Z8_BHC_NEON_SEC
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
#endif /* Z8_BHC_STANDALONE_NEON */
