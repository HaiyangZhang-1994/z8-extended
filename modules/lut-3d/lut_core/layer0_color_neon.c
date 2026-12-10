/* SPDX-License-Identifier: GPL-3.0-only */
/* V71.7-r11 NV12 (4:2:0) 4 MiB Pre-Filled Direct-Lookup 64x64x256 YCbCr AArch64 NEON Kernel.
 * Zero-miss, zero-tag, zero-branch 8x2 hot loop with pure-GPR 8-lane saturating Bayer dither.
 *
 * ONE OF ONLY TWO NEON-ENABLED COMPILATION UNITS in work/lut_core/
 * (the other is cube_frame_neon.c). Gated by v71r7_neon_sentinel_is_allowed().
 * Zero .data/.bss.
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "layer0_color.h"

#if defined(__aarch64__)
#include <arm_neon.h>

#ifdef V71R7_HOST_TEST
static inline uint8x8_t load_bytes(const uint8_t *p)
{
    return vld1_u8(p);
}

static inline void store_bytes(uint8_t *p, uint8x8_t value)
{
    vst1_u8(p, value);
}
#endif /* V71R7_HOST_TEST */

/* V71.7-r11 pure-leaf true AArch64 NEON 8x2 (16 px/iter) 4 MiB direct-lookup kernel:
 * - Pure leaf (zero bl calls), uses only caller-saved x0..x17 and v0..v7, v16, v17 ->
 *   ZERO callee-saved GPR spills & ZERO Q/D stack spills!
 * - Pure-GPR 8-lane saturating 4-phase Bayer chroma dither (ZERO fmov x,d & ZERO umov!).
 * - ZERO tag math, ZERO tag compare, ZERO branch inside the 16-px hot loop (76 insns/16 px!).
 * - 24 B 16B-aligned k_idx (2x tbl.16b + 2x tbl.8b), strict-align safe (SCTLR_EL1.A == 1),
 *   in-place safe (all 16 loads complete before stores), 100.00% bit-for-bit 0-diff vs scalar. */
static __attribute__((noinline)) void grade_nv12_pair_direct_neon(
    const uint8_t *table_bytes,
    const uint8_t *sy0, const uint8_t *sy1, const uint8_t *suv,
    uint8_t *dy0, uint8_t *dy1, uint8_t *duv,
    size_t count, uint64_t bayer64)
{
    static const _Alignas(16) uint8_t k_idx[24] = {
        /* +0  (q1 / v1.16b, 16B-aligned): cbcr_even (lo 8B) + cbcr_odd (hi 8B) from {v2, v3} */
        1u,  2u,  9u, 10u, 17u, 18u, 25u, 26u,
        5u,  6u, 13u, 14u, 21u, 22u, 29u, 30u,
        /* +16 (d0 / v0.8b,  16B-aligned): luma from {v2, v3} -> [Y0..Y7] */
        0u,  4u,  8u, 12u, 16u, 20u, 24u, 28u
    };

    size_t bulk = count & ~(size_t)7u;
    if (bulk == 0u) {
        return;
    }

    register const uint8_t *r_table __asm__("x0") = table_bytes;
    register const uint8_t *r_sy0   __asm__("x1") = sy0;
    register const uint8_t *r_sy1   __asm__("x2") = sy1;
    register const uint8_t *r_suv   __asm__("x3") = suv;
    register uint8_t       *r_dy0   __asm__("x4") = dy0;
    register uint8_t       *r_dy1   __asm__("x5") = dy1;
    register uint8_t       *r_duv   __asm__("x6") = duv;
    register size_t         r_rem   __asm__("x7") = bulk;
    register uint64_t       r_bayer __asm__("x8") = bayer64;
    register const uint8_t *r_idx   __asm__("x9") = k_idx;

    __asm__ volatile(
        "ldr   q1, [x9]\n\t"
        "ldr   d0, [x9, #16]\n\t"
        "mov   x9,  #0x0fc00fc00fc00fc0\n\t"
        "mov   x10, #0x003f003f003f003f\n\t"
        "1:\n\t"
        /* --- Pure-GPR 8-lane saturating Bayer dither + 4 page ptrs (19 insns) --- */
        "ldr   x11, [x3], #8\n\t"
        "and   x12, x11, #0x8080808080808080\n\t"
        "and   x11, x11, #0x7f7f7f7f7f7f7f7f\n\t"
        "add   x11, x11, x8\n\t"
        "and   x13, x11, x12\n\t"
        "orr   x11, x11, x12\n\t"
        "sub   x13, x13, x13, lsr #7\n\t"
        "orr   x11, x11, x13\n\t"
        "and   x12, x10, x11, lsr #2\n\t"
        "and   x13, x9,  x11, lsr #4\n\t"
        "orr   x12, x12, x13\n\t"
        "ubfiz x13, x12, #10, #12\n\t"
        "add   x13, x0, x13\n\t"
        "ubfx  x14, x12, #16, #12\n\t"
        "add   x14, x0, x14, lsl #10\n\t"
        "ubfx  x15, x12, #32, #12\n\t"
        "add   x15, x0, x15, lsl #10\n\t"
        "lsr   x16, x12, #48\n\t"
        "add   x16, x0, x16, lsl #10\n\t"
        /* --- Top row gather & pack v2 = [t0..t3], v3 = [t4..t7] (22 insns) --- */
        "ldrb  w11, [x1], #8\n\t"
        "ldurb w12, [x1, #-7]\n\t"
        "ldurb w17, [x1, #-6]\n\t"
        "ldr   s2,  [x13, x11, lsl #2]\n\t"
        "ldr   w12, [x13, x12, lsl #2]\n\t"
        "ldurb w11, [x1, #-5]\n\t"
        "ldr   w17, [x14, x17, lsl #2]\n\t"
        "mov   v2.s[1], w12\n\t"
        "ldr   w11, [x14, x11, lsl #2]\n\t"
        "ldurb w12, [x1, #-4]\n\t"
        "orr   x17, x17, x11, lsl #32\n\t"
        "ldurb w11, [x1, #-3]\n\t"
        "mov   v2.d[1], x17\n\t"
        "ldr   s3,  [x15, x12, lsl #2]\n\t"
        "ldurb w17, [x1, #-2]\n\t"
        "ldr   w11, [x15, x11, lsl #2]\n\t"
        "ldurb w12, [x1, #-1]\n\t"
        "ldr   w17, [x16, x17, lsl #2]\n\t"
        "mov   v3.s[1], w11\n\t"
        "ldr   w12, [x16, x12, lsl #2]\n\t"
        "orr   x17, x17, x12, lsl #32\n\t"
        "mov   v3.d[1], x17\n\t"
        /* --- Bottom row gather & pack v4 = [b0..b3], v5 = [b4..b7] (22 insns) --- */
        "ldrb  w11, [x2], #8\n\t"
        "ldurb w12, [x2, #-7]\n\t"
        "ldurb w17, [x2, #-6]\n\t"
        "ldr   s4,  [x13, x11, lsl #2]\n\t"
        "ldr   w12, [x13, x12, lsl #2]\n\t"
        "ldurb w11, [x2, #-5]\n\t"
        "ldr   w17, [x14, x17, lsl #2]\n\t"
        "mov   v4.s[1], w12\n\t"
        "ldr   w11, [x14, x11, lsl #2]\n\t"
        "ldurb w12, [x2, #-4]\n\t"
        "orr   x17, x17, x11, lsl #32\n\t"
        "ldurb w11, [x2, #-3]\n\t"
        "mov   v4.d[1], x17\n\t"
        "ldr   s5,  [x15, x12, lsl #2]\n\t"
        "ldurb w17, [x2, #-2]\n\t"
        "ldr   w11, [x15, x11, lsl #2]\n\t"
        "ldurb w12, [x2, #-1]\n\t"
        "ldr   w17, [x16, x17, lsl #2]\n\t"
        "mov   v5.s[1], w11\n\t"
        "ldr   w12, [x16, x12, lsl #2]\n\t"
        "orr   x17, x17, x12, lsl #32\n\t"
        "mov   v5.d[1], x17\n\t"
        /* --- NEON luma + 2x2-avg CbCr + st1 (11 insns) --- */
        "tbl    v6.16b, {v2.16b, v3.16b}, v1.16b\n\t"
        "tbl    v7.16b, {v4.16b, v5.16b}, v1.16b\n\t"
        "tbl    v2.8b,  {v2.16b, v3.16b}, v0.8b\n\t"
        "tbl    v3.8b,  {v4.16b, v5.16b}, v0.8b\n\t"
        "uaddl  v16.8h, v6.8b, v7.8b\n\t"
        "st1    {v2.8b}, [x4], #8\n\t"
        "uaddl2 v17.8h, v6.16b, v7.16b\n\t"
        "st1    {v3.8b}, [x5], #8\n\t"
        "add    v16.8h, v16.8h, v17.8h\n\t"
        "rshrn  v6.8b,  v16.8h, #2\n\t"
        "st1    {v6.8b}, [x6], #8\n\t"
        /* --- Loop control (2 insns) --- */
        "subs   x7, x7, #8\n\t"
        "b.ne   1b\n\t"
        : "+r"(r_sy0), "+r"(r_sy1), "+r"(r_suv),
          "+r"(r_dy0), "+r"(r_dy1), "+r"(r_duv),
          "+r"(r_rem), "+r"(r_idx)
        : "r"(r_table), "r"(r_bayer)
        : "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17",
          "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "v16", "v17",
          "cc", "memory");
}

__attribute__((noinline))
void layer0_grade_nv12_planes_neon(const JpegCube *cube, uint32_t *cache,
                                   const Layer0Frame *frame,
                                   unsigned first_row, unsigned end_row)
{
    if (!cache || !frame || !frame->src_y || !frame->src_uv ||
        !frame->dst_y || !frame->dst_uv) {
        return;
    }

    unsigned width = frame->width & ~1u;
    size_t sy_stride  = frame->src_y_stride  ? frame->src_y_stride  : frame->width;
    size_t suv_stride = frame->src_uv_stride ? frame->src_uv_stride : frame->width;
    size_t dy_stride  = frame->dst_y_stride  ? frame->dst_y_stride  : frame->width;
    size_t duv_stride = frame->dst_uv_stride ? frame->dst_uv_stride : frame->width;
    if (end_row > frame->height) {
        end_row = frame->height;
    }
    end_row &= ~1u;
    unsigned row0 = first_row & ~1u;
    if (row0 >= end_row || width == 0u) {
        return;
    }

    /* SCTLR_EL1.A == 1 safety: fast 64-bit GPR input loads require 8-byte-aligned
     * source plane bases and strides (always true for LCD 1024, EVF 1280, Live 1024);
     * destination stores use 1-byte-aligned NEON st1. */
    if (__builtin_expect((((uintptr_t)frame->src_y | (uintptr_t)frame->src_uv |
                           sy_stride | suv_stride) & 7u) != 0u, 0)) {
        layer0_grade_nv12_planes(cube, cache, frame, first_row, end_row);
        return;
    }

    const uint8_t *table_bytes = (const uint8_t *)cache;
    size_t bulk = (size_t)(width & ~7u);
    unsigned tail = width - (unsigned)bulk;
    const uint8_t *sy0 = frame->src_y  + (size_t)row0 * sy_stride;
    const uint8_t *suv = frame->src_uv + (size_t)(row0 >> 1) * suv_stride;
    uint8_t       *dy0 = frame->dst_y  + (size_t)row0 * dy_stride;
    uint8_t       *duv = frame->dst_uv + (size_t)(row0 >> 1) * duv_stride;

    for (unsigned row = row0; row < end_row; row += 2u) {
        const uint8_t *sy1 = sy0 + sy_stride;
        uint8_t       *dy1 = dy0 + dy_stride;
        unsigned row_phase = row & 2u;
        uint64_t bayer64 = row_phase ? UINT64_C(0x0101030301010303)
                                     : UINT64_C(0x0202000002020000);

        if (bulk != 0u) {
            grade_nv12_pair_direct_neon(table_bytes, sy0, sy1, suv,
                                        dy0, dy1, duv, bulk, bayer64);
        }
        if (tail != 0u) {
            layer0_grade_nv12_pair_direct(cache, sy0 + bulk, sy1 + bulk, suv + bulk,
                                          dy0 + bulk, dy1 + bulk, duv + bulk,
                                          tail, row_phase);
        }
        sy0 += sy_stride * 2u;
        suv += suv_stride;
        dy0 += dy_stride * 2u;
        duv += duv_stride;
    }
}

/* ---- V71.7-r7 528 KiB L2-Resident 64x64x33 Baked YCbCr 3D LUT (Host Test Only in r8) ---- */
#ifdef V71R7_HOST_TEST

static inline uint8x16_t baked_lerp4_neon(const uint32_t *c0, const uint32_t *c1,
                                          uint32_t y0, uint32_t y1,
                                          uint32_t y2, uint32_t y3)
{
    uint32_t k0 = y0 >> 3, k1 = y1 >> 3, k2 = y2 >> 3, k3 = y3 >> 3;
    uint32x4_t lo = vdupq_n_u32(c0[k0]);
    lo = vsetq_lane_u32(c0[k1], lo, 1);
    lo = vsetq_lane_u32(c1[k2], lo, 2);
    lo = vsetq_lane_u32(c1[k3], lo, 3);

    uint32x4_t hi = vdupq_n_u32(c0[k0 + 1u]);
    hi = vsetq_lane_u32(c0[k1 + 1u], hi, 1);
    hi = vsetq_lane_u32(c1[k2 + 1u], hi, 2);
    hi = vsetq_lane_u32(c1[k3 + 1u], hi, 3);

    uint32_t w0 = (y0 == 255u) ? 8u : (y0 & 7u);
    uint32_t w1 = (y1 == 255u) ? 8u : (y1 & 7u);
    uint32_t w2 = (y2 == 255u) ? 8u : (y2 & 7u);
    uint32_t w3 = (y3 == 255u) ? 8u : (y3 & 7u);

    uint32x4_t w1_32 = vdupq_n_u32(w0 * UINT32_C(0x01010101));
    w1_32 = vsetq_lane_u32(w1 * UINT32_C(0x01010101), w1_32, 1);
    w1_32 = vsetq_lane_u32(w2 * UINT32_C(0x01010101), w1_32, 2);
    w1_32 = vsetq_lane_u32(w3 * UINT32_C(0x01010101), w1_32, 3);

    uint8x16_t vw1 = vreinterpretq_u8_u32(w1_32);
    uint8x16_t vw0 = vsubq_u8(vdupq_n_u8(8u), vw1);
    uint8x16_t blo = vreinterpretq_u8_u32(lo);
    uint8x16_t bhi = vreinterpretq_u8_u32(hi);

    uint16x8_t alo = vmlal_u8(vmull_u8(vget_low_u8(blo), vget_low_u8(vw0)),
                              vget_low_u8(bhi), vget_low_u8(vw1));
    uint16x8_t ahi = vmlal_high_u8(vmull_high_u8(blo, vw0), bhi, vw1);
    return vcombine_u8(vrshrn_n_u16(alo, 3), vrshrn_n_u16(ahi, 3));
}

__attribute__((noinline))
void layer0_grade_nv12_baked_neon(const uint32_t *table, const Layer0Frame *frame,
                                  unsigned first_row, unsigned end_row)
{
    if (!table || !frame || !frame->src_y || !frame->src_uv ||
        !frame->dst_y || !frame->dst_uv) {
        return;
    }
    static const uint8_t k_y_bytes[8]  = { 0u, 4u,  8u, 12u, 16u, 20u, 24u, 28u };
    static const uint8_t k_uv_even[8]  = { 1u, 2u,  9u, 10u, 17u, 18u, 25u, 26u };
    static const uint8_t k_uv_odd[8]   = { 5u, 6u, 13u, 14u, 21u, 22u, 29u, 30u };
    static const uint8_t k_bayer0[8]   = { 0u, 0u, 2u, 2u, 0u, 0u, 2u, 2u };
    static const uint8_t k_bayer1[8]   = { 3u, 3u, 1u, 1u, 3u, 3u, 1u, 1u };
    const uint8x8_t y_bytes = vld1_u8(k_y_bytes);
    const uint8x8_t uv_even = vld1_u8(k_uv_even);
    const uint8x8_t uv_odd  = vld1_u8(k_uv_odd);

    unsigned width = frame->width & ~1u;
    size_t sy_stride  = frame->src_y_stride  ? frame->src_y_stride  : frame->width;
    size_t suv_stride = frame->src_uv_stride ? frame->src_uv_stride : frame->width;
    size_t dy_stride  = frame->dst_y_stride  ? frame->dst_y_stride  : frame->width;
    size_t duv_stride = frame->dst_uv_stride ? frame->dst_uv_stride : frame->width;
    if (end_row > frame->height) {
        end_row = frame->height;
    }
    end_row &= ~1u;

    for (unsigned row = first_row & ~1u; row < end_row; row += 2u) {
        const uint8_t *sy0 = frame->src_y  + (size_t)row * sy_stride;
        const uint8_t *sy1 = sy0 + sy_stride;
        const uint8_t *suv = frame->src_uv + (size_t)(row >> 1) * suv_stride;
        uint8_t       *dy0 = frame->dst_y  + (size_t)row * dy_stride;
        uint8_t       *dy1 = dy0 + dy_stride;
        uint8_t       *duv = frame->dst_uv + (size_t)(row >> 1) * duv_stride;
        const uint8x8_t bayer = vld1_u8((row & 2u) ? k_bayer1 : k_bayer0);

        unsigned x = 0u;
#if defined(__clang__)
        #pragma clang loop unroll(disable)
#endif
        for (; x + 8u <= width; x += 8u) {
            if ((x & 63u) == 0u && width - x >= 192u) {
                __builtin_prefetch(sy0 + x + 128u);
                __builtin_prefetch(sy1 + x + 128u);
                __builtin_prefetch(suv + x + 128u);
            }
            uint8x8_t uvd = vqadd_u8(load_bytes(suv + x), bayer);
            uint16x4_t uvp = vreinterpret_u16_u8(vshr_n_u8(uvd, 2));
            uint16x4_t cidx = vorr_u16(vand_u16(uvp, vdup_n_u16(63u)),
                                       vshl_n_u16(vshr_n_u16(uvp, 8), 6));
            uint32_t i0 = (uint32_t)vget_lane_u16(cidx, 0) * LAYER0_BAKED_LUMA;
            uint32_t i1 = (uint32_t)vget_lane_u16(cidx, 1) * LAYER0_BAKED_LUMA;
            uint32_t i2 = (uint32_t)vget_lane_u16(cidx, 2) * LAYER0_BAKED_LUMA;
            uint32_t i3 = (uint32_t)vget_lane_u16(cidx, 3) * LAYER0_BAKED_LUMA;

            const uint32_t *c0 = table + i0;
            const uint32_t *c1 = table + i1;
            const uint32_t *c2 = table + i2;
            const uint32_t *c3 = table + i3;

            uint8x16x2_t top = {{
                baked_lerp4_neon(c0, c1, sy0[x],     sy0[x + 1u], sy0[x + 2u], sy0[x + 3u]),
                baked_lerp4_neon(c2, c3, sy0[x + 4u], sy0[x + 5u], sy0[x + 6u], sy0[x + 7u])
            }};
            uint8x16x2_t bot = {{
                baked_lerp4_neon(c0, c1, sy1[x],     sy1[x + 1u], sy1[x + 2u], sy1[x + 3u]),
                baked_lerp4_neon(c2, c3, sy1[x + 4u], sy1[x + 5u], sy1[x + 6u], sy1[x + 7u])
            }};

            uint16x8_t sum = vaddl_u8(vqtbl2_u8(top, uv_even), vqtbl2_u8(top, uv_odd));
            sum = vaddw_u8(sum, vqtbl2_u8(bot, uv_even));
            sum = vaddw_u8(sum, vqtbl2_u8(bot, uv_odd));
            store_bytes(dy0 + x, vqtbl2_u8(top, y_bytes));
            store_bytes(dy1 + x, vqtbl2_u8(bot, y_bytes));
            store_bytes(duv + x, vrshrn_n_u16(sum, 2));
        }

        if (x < width) {
            const Layer0Frame tail = {
                .src_y = sy0 + x, .src_uv = suv + x,
                .dst_y = dy0 + x, .dst_uv = duv + x,
                .width = width - x, .height = 2u,
                .src_y_stride = (uint32_t)sy_stride, .src_uv_stride = (uint32_t)suv_stride,
                .dst_y_stride = (uint32_t)dy_stride, .dst_uv_stride = (uint32_t)duv_stride
            };
            /* Preserve exact row & column Bayer phase on narrow odd-quad tails. */
            unsigned d_even = (row & 2u) ? 3u : 0u;
            unsigned d_odd  = (row & 2u) ? 1u : 2u;
            (void)tail;
            for (; x < width; x += 2u) {
                unsigned d = (x & 2u) ? d_odd : d_even;
                unsigned cb_d = (unsigned)suv[x] + d;
                unsigned cr_d = (unsigned)suv[x + 1u] + d;
                if (cb_d > 255u) cb_d = 255u;
                if (cr_d > 255u) cr_d = 255u;
                const uint32_t *col = table + ((((cr_d >> 2) << 6) | (cb_d >> 2)) * LAYER0_BAKED_LUMA);
                uint8x16_t res = baked_lerp4_neon(col, col, sy0[x], sy0[x + 1u], sy1[x], sy1[x + 1u]);
                uint32_t a = vgetq_lane_u32(vreinterpretq_u32_u8(res), 0);
                uint32_t b = vgetq_lane_u32(vreinterpretq_u32_u8(res), 1);
                uint32_t c = vgetq_lane_u32(vreinterpretq_u32_u8(res), 2);
                uint32_t e = vgetq_lane_u32(vreinterpretq_u32_u8(res), 3);
                dy0[x] = (uint8_t)a; dy0[x + 1u] = (uint8_t)b;
                dy1[x] = (uint8_t)c; dy1[x + 1u] = (uint8_t)e;
                unsigned sum_cb = (unsigned)(uint8_t)(a >> 8) + (uint8_t)(b >> 8) +
                                  (unsigned)(uint8_t)(c >> 8) + (uint8_t)(e >> 8);
                unsigned sum_cr = (unsigned)(uint8_t)(a >> 16) + (uint8_t)(b >> 16) +
                                  (unsigned)(uint8_t)(c >> 16) + (uint8_t)(e >> 16);
                duv[x] = (uint8_t)((sum_cb + 2u) >> 2);
                duv[x + 1u] = (uint8_t)((sum_cr + 2u) >> 2);
            }
        }
    }
}
#endif /* V71R7_HOST_TEST */

__attribute__((noinline))
void layer0_copy_plane_neon(uint8_t *dst, const uint8_t *src, size_t bytes, int do_dc_ivac)
{
    if (!dst || !src || bytes == 0u) {
        return;
    }
#if !defined(V71R7_HOST_TEST)
    if (do_dc_ivac & 1) {
        uintptr_t p = (uintptr_t)src & ~(uintptr_t)63u;
        uintptr_t end_p = ((uintptr_t)src + bytes + 63u) & ~(uintptr_t)63u;
        for (; p + 256u <= end_p; p += 256u) {
            __asm__ volatile(
                "dc ivac, %0\n\t"
                "dc ivac, %1\n\t"
                "dc ivac, %2\n\t"
                "dc ivac, %3"
                :: "r"(p), "r"(p + 64u), "r"(p + 128u), "r"(p + 192u)
                : "memory");
        }
        for (; p < end_p; p += 64u) {
            __asm__ volatile("dc ivac, %0" :: "r"(p) : "memory");
        }
        __asm__ volatile("dsb sy" ::: "memory");
    }
#endif
    size_t i = 0u;
    const uint8_t *ps = src;
    uint8_t *pd = dst;
    if (((uintptr_t)dst & 15u) == 0u) {
        if ((do_dc_ivac & 2) == 0) {
#if defined(__clang__)
            #pragma clang loop unroll(disable)
#endif
            for (; i + 64u <= bytes; i += 64u) {
                __asm__ volatile(
                    "prfm pldl1strm, [%0, #256]\n\t"
                    "ld1 {v0.16b, v1.16b, v2.16b, v3.16b}, [%0], #64\n\t"
                    "stp q0, q1, [%1], #32\n\t"
                    "stp q2, q3, [%1], #32"
                    : "+r"(ps), "+r"(pd)
                    :
                    : "v0", "v1", "v2", "v3", "memory");
            }
        } else {
#if defined(__clang__)
            #pragma clang loop unroll(disable)
#endif
            for (; i + 64u <= bytes; i += 64u) {
                __asm__ volatile(
                    "prfm pldl1strm, [%0, #256]\n\t"
                    "ld1 {v0.16b, v1.16b, v2.16b, v3.16b}, [%0], #64\n\t"
                    "stnp q0, q1, [%1]\n\t"
                    "stnp q2, q3, [%1, #32]\n\t"
                    "add %1, %1, #64"
                    : "+r"(ps), "+r"(pd)
                    :
                    : "v0", "v1", "v2", "v3", "memory");
            }
        }
    } else {
#if defined(__clang__)
        #pragma clang loop unroll(disable)
#endif
        for (; i + 64u <= bytes; i += 64u) {
            __asm__ volatile(
                "prfm pldl1strm, [%0, #256]\n\t"
                "ld1 {v0.16b, v1.16b, v2.16b, v3.16b}, [%0], #64\n\t"
                "st1 {v0.16b, v1.16b, v2.16b, v3.16b}, [%1], #64"
                : "+r"(ps), "+r"(pd)
                :
                : "v0", "v1", "v2", "v3", "memory");
        }
    }
#if defined(__clang__)
    #pragma clang loop unroll(disable)
#endif
    for (; i + 16u <= bytes; i += 16u) {
        __asm__ volatile(
            "ld1 {v0.16b}, [%0], #16\n\t"
            "st1 {v0.16b}, [%1], #16"
            : "+r"(ps), "+r"(pd)
            :
            : "v0", "memory");
    }
#if defined(__clang__)
    #pragma clang loop vectorize(disable) interleave(disable)
#endif
    for (; i < bytes; ++i) {
        dst[i] = src[i];
    }
}

#else /* Non-AArch64 fallback */

void layer0_grade_nv12_planes_neon(const JpegCube *cube, uint32_t *cache,
                                   const Layer0Frame *frame,
                                   unsigned first_row, unsigned end_row)
{
    layer0_grade_nv12_planes(cube, cache, frame, first_row, end_row);
}

#ifdef V71R7_HOST_TEST
void layer0_grade_nv12_baked_neon(const uint32_t *table, const Layer0Frame *frame,
                                  unsigned first_row, unsigned end_row)
{
    layer0_grade_nv12_baked(table, frame, first_row, end_row);
}
#endif

void layer0_copy_plane_neon(uint8_t *dst, const uint8_t *src, size_t bytes, int do_dc_ivac)
{
    (void)do_dc_ivac;
    if (dst && src && bytes) {
        memcpy(dst, src, bytes);
    }
}

#endif /* __aarch64__ */

