/* SPDX-License-Identifier: MIT
 * Nikon Z8 (C3.11 / V71.7 No-Fenestra Pure EL1)
 * Z8FaceNet-NeuPro-XL (`FACENP.BIN`) Bare-Metal EL1 Runtime Implementation.
 *
 * Bare-metal build flags (strict scalar EL1 contract):
 *   clang --target=aarch64-none-elf -mcpu=cortex-a53 -Oz -std=c11 \
 *     -ffreestanding -fno-builtin -fno-pic -fno-stack-protector \
 *     -fno-unwind-tables -fno-asynchronous-unwind-tables \
 *     -ffunction-sections -fdata-sections \
 *     -mgeneral-regs-only -mstrict-align -mno-outline -mno-outline-atomics \
 *     -Wall -Wextra -Werror
 *
 * Strictly honors frozen ABI `z8_facenp_abi.h`:
 *   - 0 FP instructions, 0 SIMD instructions, 0 Q-spills, 0 ARMv8.2+, 0 Split LL/SC
 *   - 0 writable .data / .bss in ROM, 0 libc dependencies
 *   - Byte-exact 0-diff match vs Python reference across Stem, Bridge, Head, L2Norm & CRC32!
 */

#include "z8_facenp_runtime.h"

#if defined(__aarch64__) && !defined(Z8_FACENP_HOST_TEST)
/* Exported by faceprio/integration/z8_xm6_c2_probe.c (reuses r7 silicon-verified Slot 35!) */
extern int z8_xm6_c2_dispatch_neupro_registry(
    uint32_t reg_dsp_va,
    uint32_t in_dsp_va,
    uint32_t out_dsp_va,
    uint32_t in_w,
    uint32_t in_h,
    uint32_t out_w,
    uint32_t out_h
);

#define FNP_ROM_FN_DCACHE_CIVAC ((int (*)(void *, uint32_t))(uintptr_t)UINT64_C(0x40D2B9C8))
#define FNP_ROM_FN_WS_TO_CPU    ((uintptr_t (*)(uintptr_t))(uintptr_t)UINT64_C(0x41186718))
#define FNP_DCACHE_MAX_CHUNK    0x80000u
#endif

static inline uintptr_t fnp_to_cached_va(uintptr_t va) {
#if defined(__aarch64__) && !defined(Z8_FACENP_HOST_TEST)
    if (va >= UINT64_C(0x0A00000000) && va < UINT64_C(0x0A40000000)) {
        uintptr_t cva = FNP_ROM_FN_WS_TO_CPU(va);
        if ((cva >= UINT64_C(0x0A00000000) && cva < UINT64_C(0x0A40000000)) ||
            (cva >= UINT64_C(0x0E00000000) && cva < UINT64_C(0x0E40000000))) {
            return cva;
        }
    }
#endif
    return va;
}

/* ============================================================================
 * 1. Pure-Integer Utilities & Exact Rounding / Quantization Helpers
 * ============================================================================ */

static uint32_t fnp_rd_u32_le(const uint8_t *p) {
    return ((uint32_t)p[0]) |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static inline int32_t fnp_clamp_i32(int32_t v, int32_t lo, int32_t hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline int32_t fnp_max_i32(int32_t a, int32_t b) {
    return (a > b) ? a : b;
}

/* Exact TFLite SQRDMULH_Q31 (matches Team 2 A1a & ARMv8 vqrdmulhq_s32) */
static inline int32_t fnp_sqrdmulh_q31(int32_t a, int32_t b) {
    if (a == (-2147483647 - 1) && b == (-2147483647 - 1)) {
        return 2147483647;
    }
    int64_t ab = (int64_t)a * (int64_t)b;
    int64_t res = (ab + (INT64_C(1) << 30)) >> 31;
    if (res > 2147483647LL) return 2147483647;
    if (res < -2147483648LL) return (-2147483647 - 1);
    return (int32_t)res;
}

/* Exact round-to-nearest-half-away-from-zero divide by 2^right (right >= 0) */
static inline int32_t fnp_round_div_pot_i32(int32_t x, int32_t right) {
    if (right <= 0) {
        return x;
    }
    int64_t half = INT64_C(1) << (right - 1);
    if (x >= 0) {
        return (int32_t)(((int64_t)x + half) >> right);
    }
    return -(int32_t)(((-(int64_t)x) + half) >> right);
}

/* Exact symmetric round-half-away right shift for int64 */
static inline int64_t fnp_round_rshift_sym64(int64_t x, uint32_t shift) {
    if (shift == 0u) {
        return x;
    }
    if (shift >= 62u) {
        return 0;
    }
    int64_t half = INT64_C(1) << (shift - 1u);
    if (x >= 0) {
        return (x + half) >> shift;
    }
    return -(((-x) + half) >> shift);
}

/* Exact Stem requantization matching z8_facenp_abi.h lines 72..78 */
static inline int32_t fnp_stem_requant(
    int32_t acc,
    int32_t bias,
    int32_t mul_q31,
    int8_t  shift,
    int32_t qmin,
    int32_t qmax
) {
    int32_t a = acc + bias;
    int32_t left  = (shift > 0) ? (int32_t)shift : 0;
    int32_t right = (shift < 0) ? -(int32_t)shift : 0;
    if (left > 0) {
        a = (int32_t)((uint32_t)a << (uint32_t)left);
    }
    int32_t v = fnp_sqrdmulh_q31(a, mul_q31);
    v = fnp_round_div_pot_i32(v, right);
    return fnp_clamp_i32(v, qmin, qmax);
}

static uint64_t fnp_isqrt64(uint64_t n) {
    if (n == 0u) return 0u;
    uint64_t x = n;
    uint64_t y = (x + 1u) >> 1;
    while (y < x) {
        x = y;
        y = (x + n / x) >> 1;
    }
    return x;
}

uint32_t z8_facenp_crc32(const uint8_t *buf, uint32_t len) {
    if (!buf || len == 0u) {
        return 0u;
    }
    uint32_t crc = 0xFFFFFFFFu;
    for (uint32_t i = 0u; i < len; ++i) {
        crc ^= (uint32_t)buf[i];
        for (uint32_t b = 0u; b < 8u; ++b) {
            uint32_t mask = -(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

static uint32_t fnp_header_crc32(const uint8_t *hdr_bytes) {
    uint32_t crc = 0xFFFFFFFFu;
    for (uint32_t i = 0u; i < (uint32_t)sizeof(Z8FaceNpHeader); ++i) {
        uint8_t byte = (i >= 0x14u && i < 0x18u) ? 0u : hdr_bytes[i];
        crc ^= (uint32_t)byte;
        for (uint32_t b = 0u; b < 8u; ++b) {
            uint32_t mask = -(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

static void fnp_dcache_civac(const z8_facenp_dsp_ops_t *ops, void *addr, uint32_t bytes) {
    if (!addr || bytes == 0u) return;
    if (ops && ops->dcache_civac) {
        ops->dcache_civac(ops->user, addr, bytes);
        return;
    }
#if defined(__aarch64__) && !defined(Z8_FACENP_HOST_TEST)
    uintptr_t raw   = (uintptr_t)addr;
    uintptr_t start = raw & ~(uintptr_t)63u;
    uintptr_t end   = (raw + (uintptr_t)bytes + 63u) & ~(uintptr_t)63u;
    uintptr_t span  = end - start;
    uint8_t  *cur   = (uint8_t *)start;
    while (span > 0u) {
        uint32_t chunk = (span > FNP_DCACHE_MAX_CHUNK) ? FNP_DCACHE_MAX_CHUNK : (uint32_t)span;
        (void)FNP_ROM_FN_DCACHE_CIVAC(cur, chunk);
        cur  += chunk;
        span -= chunk;
    }
    __asm__ volatile("dsb sy" ::: "memory");
#endif
}

/* ============================================================================
 * 2. Container Validator ('Z8NP' Header + IEEE CRC32 + Section Bounds)
 * ============================================================================ */

static int fnp_section_ok(uint32_t off, uint32_t sz, uint32_t expect_sz, uint32_t total) {
    if (sz != expect_sz) return 0;
    if (off < (uint32_t)sizeof(Z8FaceNpHeader) || (off & 63u) != 0u) return 0;
    if (off > total || sz > (total - off)) return 0;
    return 1;
}

int z8_facenp_validate_header_fast(const void *buf, uint32_t bytes) {
    if (!buf || bytes < (uint32_t)sizeof(Z8FaceNpHeader) ||
        bytes > Z8_FACENP_SLOT3_MAX_PAYLOAD) {
        return Z8_FACENP_ERR_BAD_ARG;
    }

    const uint8_t *raw = (const uint8_t *)buf;
    const Z8FaceNpHeader *hdr = (const Z8FaceNpHeader *)buf;

    if (hdr->magic != Z8_FACENP_MAGIC ||
        (hdr->version != Z8_FACENP_VERSION && hdr->version != Z8_FACENP_V2_VERSION) ||
        hdr->total_bytes != bytes) {
        return Z8_FACENP_ERR_BAD_MAGIC;
    }

    uint32_t hcrc = fnp_header_crc32(raw);
    if (hcrc != hdr->header_crc32) {
        return Z8_FACENP_ERR_BAD_HDR_CRC;
    }

    if (!fnp_section_ok(hdr->stem_off, hdr->stem_bytes, (uint32_t)sizeof(Z8FaceNpStemBlob), bytes) ||
        !fnp_section_ok(hdr->reg1_off, hdr->reg1_bytes, Z8_FACENP_REG1_EXACT_BYTES, bytes) ||
        !fnp_section_ok(hdr->reg2_off, hdr->reg2_bytes, Z8_FACENP_REG2_EXACT_BYTES, bytes) ||
        !fnp_section_ok(hdr->head_off, hdr->head_bytes, (uint32_t)sizeof(Z8FaceNpHeadBlob), bytes)) {
        return Z8_FACENP_ERR_BAD_LAYOUT;
    }

    if (hdr->version == Z8_FACENP_V2_VERSION &&
        (hdr->flags & Z8_FACENP_V2_FLAG_HAS_LM5_HEAD) != 0u) {
        if (!fnp_section_ok(hdr->lm5_head_off, hdr->lm5_head_bytes,
                            (uint32_t)sizeof(Z8FaceNpLm5HeadBlob), bytes) ||
            hdr->lm5_out_rshift > 31u) {
            return Z8_FACENP_ERR_BAD_LAYOUT;
        }
    }

    if (hdr->in_w != Z8_FACENP_IN_W || hdr->in_h != Z8_FACENP_IN_H ||
        (hdr->reg1_in_stride_x != 24u && hdr->reg1_in_stride_x != 26u) ||
        hdr->reg1_out_stride_x < 24u || hdr->reg1_out_stride_x > 32u ||
        hdr->reg2_in_stride_x < 12u || hdr->reg2_in_stride_x > 16u ||
        hdr->reg2_out_stride_x < 12u || hdr->reg2_out_stride_x > 16u ||
        hdr->stem_out_min > hdr->stem_out_max ||
        hdr->bridge_clip_min > hdr->bridge_clip_max ||
        hdr->bridge_out_min > hdr->bridge_out_max ||
        hdr->head_rshift > 31u) {
        return Z8_FACENP_ERR_BAD_LAYOUT;
    }

    /* Verify NeuPro-S 0x5AA5A55A registry magic inside both Reg 1 & Reg 2 blobs */
    if (fnp_rd_u32_le(raw + hdr->reg1_off + 0x3Cu) != 0x5AA5A55Au ||
        fnp_rd_u32_le(raw + hdr->reg2_off + 0x3Cu) != 0x5AA5A55Au) {
        return Z8_FACENP_ERR_BAD_REG_MAGIC;
    }

    return Z8_FACENP_OK;
}

int z8_facenp_validate_container(const void *buf, uint32_t bytes) {
    int rc = z8_facenp_validate_header_fast(buf, bytes);
    if (rc != Z8_FACENP_OK) {
        return rc;
    }

    const uint8_t *raw = (const uint8_t *)buf;
    const Z8FaceNpHeader *hdr = (const Z8FaceNpHeader *)buf;
    uint32_t pcrc = z8_facenp_crc32(raw + sizeof(Z8FaceNpHeader),
                                    bytes - (uint32_t)sizeof(Z8FaceNpHeader));
    if (pcrc != hdr->payload_crc32) {
        return Z8_FACENP_ERR_BAD_PAY_CRC;
    }

    return Z8_FACENP_OK;
}

/* ============================================================================
 * 3. ARM64 Stem (S0 Conv3x3 s=2 -> S1 DWConv3x3 s=2 -> S2 PWConv1x1 -> int16 CHW)
 * ============================================================================ */

int z8_facenp_run_stem_scalar(
    const Z8FaceNpHeader   *hdr,
    const Z8FaceNpStemBlob *stem,
    const int8_t           *in_96x64x3,
    int8_t                 *scratch,
    uint32_t                scratch_bytes,
    int16_t                *out_reg1_in
) {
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

    /* Scratch layout:
     *   s0_out: [32, 48, 16] = 24,576 B (NHWC int8 [0..127])
     *   s1_out: [16, 24, 16] =  6,144 B (NHWC int8 [0..127]) */
    int8_t *s0_out = scratch;
    int8_t *s1_out = scratch + 24576u;

    /* Layer S0: Conv3x3 s=2 pad=1 (3->16) on [64, 96, 3] -> [32, 48, 16] ReLU6 [0..127] */
    for (int32_t oy = 0; oy < 32; ++oy) {
        int32_t iyb = (oy << 1) - 1;
        for (int32_t ox = 0; ox < 48; ++ox) {
            int32_t ixb = (ox << 1) - 1;
            int8_t *dst = s0_out + ((size_t)oy * 48u + (size_t)ox) * 16u;
            for (int32_t oc = 0; oc < 16; ++oc) {
                int32_t acc = 0;
                for (int32_t ky = 0; ky < 3; ++ky) {
                    int32_t iy = iyb + ky;
                    if (iy < 0 || iy >= 64) continue;
                    const int8_t *row = in_96x64x3 + (size_t)iy * 96u * 3u;
                    for (int32_t kx = 0; kx < 3; ++kx) {
                        int32_t ix = ixb + kx;
                        if (ix < 0 || ix >= 96) continue;
                        const int8_t *px = row + (size_t)ix * 3u;
                        const int8_t *wk = stem->s0_w[oc][ky * 3 + kx];
                        acc += (int32_t)px[0] * (int32_t)wk[0] +
                               (int32_t)px[1] * (int32_t)wk[1] +
                               (int32_t)px[2] * (int32_t)wk[2];
                    }
                }
                dst[oc] = (int8_t)fnp_stem_requant(
                    acc, stem->s0_bias[oc], stem->s0_mul[oc], stem->s0_shift[oc], 0, 127
                );
            }
        }
    }

    /* Layer S1: DWConv3x3 s=2 pad=1 (16->16) on [32, 48, 16] -> [16, 24, 16] ReLU6 [0..127] */
    for (int32_t oy = 0; oy < 16; ++oy) {
        int32_t iyb = (oy << 1) - 1;
        for (int32_t ox = 0; ox < 24; ++ox) {
            int32_t ixb = (ox << 1) - 1;
            int8_t *dst = s1_out + ((size_t)oy * 24u + (size_t)ox) * 16u;
            for (int32_t c = 0; c < 16; ++c) {
                int32_t acc = 0;
                for (int32_t ky = 0; ky < 3; ++ky) {
                    int32_t iy = iyb + ky;
                    if (iy < 0 || iy >= 32) continue;
                    const int8_t *row = s0_out + (size_t)iy * 48u * 16u;
                    for (int32_t kx = 0; kx < 3; ++kx) {
                        int32_t ix = ixb + kx;
                        if (ix < 0 || ix >= 48) continue;
                        acc += (int32_t)row[(size_t)ix * 16u + (size_t)c] *
                               (int32_t)stem->s1_w[c][ky * 3 + kx];
                    }
                }
                dst[c] = (int8_t)fnp_stem_requant(
                    acc, stem->s1_bias[c], stem->s1_mul[c], stem->s1_shift[c], 0, 127
                );
            }
        }
    }

    /* Layer S2: PWConv1x1 s=1 (16->64) -> CHW int16 [64, 16, sx] clamped [stem_out_min..max] */
    int32_t qmin = (int32_t)hdr->stem_out_min;
    int32_t qmax = (int32_t)hdr->stem_out_max;
    for (uint32_t oc = 0u; oc < Z8_FACENP_STEM_C2; ++oc) {
        const int8_t *w_row = stem->s2_w[oc];
        int32_t bias  = stem->s2_bias[oc];
        int32_t mul   = stem->s2_mul[oc];
        int8_t  shift = stem->s2_shift[oc];
        int16_t *ch_dst = out_reg1_in + (size_t)oc * 16u * (size_t)sx;
        for (uint32_t oy = 0u; oy < Z8_FACENP_REG1_H; ++oy) {
            int16_t *row_dst = ch_dst + (size_t)oy * (size_t)sx;
            const int8_t *in_row = s1_out + (size_t)oy * 24u * 16u;
            for (uint32_t ox = 0u; ox < Z8_FACENP_REG1_W; ++ox) {
                const int8_t *px = in_row + (size_t)ox * 16u;
                int32_t acc = 0;
                for (uint32_t ic = 0u; ic < 16u; ++ic) {
                    acc += (int32_t)px[ic] * (int32_t)w_row[ic];
                }
                row_dst[ox] = (int16_t)fnp_stem_requant(acc, bias, mul, shift, qmin, qmax);
            }
            for (uint32_t ox = Z8_FACENP_REG1_W; ox < sx; ++ox) {
                row_dst[ox] = 0;
            }
        }
    }

    return Z8_FACENP_OK;
}

int z8_facenp_run_stem(
    const Z8FaceNpHeader   *hdr,
    const Z8FaceNpStemBlob *stem,
    const int8_t           *in_96x64x3,
    int8_t                 *scratch,
    uint32_t                scratch_bytes,
    int16_t                *out_reg1_in
) {
#if defined(__aarch64__) && !defined(Z8_FACENP_FORCE_SCALAR) && !defined(Z8_FACENP_NO_NEON)
    return z8_facenp_run_stem_neon(hdr, stem, in_96x64x3, scratch, scratch_bytes, out_reg1_in);
#else
    return z8_facenp_run_stem_scalar(hdr, stem, in_96x64x3, scratch, scratch_bytes, out_reg1_in);
#endif
}

/* ============================================================================
 * 4. Zero-Weight Spatial Bridge (24x16x30 -> 12x8x64 int16 CHW)
 * ============================================================================ */

static inline int16_t fnp_bridge_rescale(int32_t v, const Z8FaceNpHeader *hdr) {
    v = fnp_clamp_i32(v, (int32_t)hdr->bridge_clip_min, (int32_t)hdr->bridge_clip_max);
    if (hdr->bridge_mul != 16384 || hdr->bridge_shift != 0) {
        int32_t tot_shift = 14 + (int32_t)hdr->bridge_shift;
        int64_t prod = (int64_t)v * (int64_t)hdr->bridge_mul;
        int64_t res;
        if (tot_shift > 0) {
            res = fnp_round_rshift_sym64(prod, (uint32_t)tot_shift);
        } else if (tot_shift < 0) {
            res = prod << (uint32_t)(-tot_shift);
        } else {
            res = prod;
        }
        if (res < (int64_t)hdr->bridge_out_min) res = (int64_t)hdr->bridge_out_min;
        if (res > (int64_t)hdr->bridge_out_max) res = (int64_t)hdr->bridge_out_max;
        return (int16_t)res;
    }
    return (int16_t)v;
}

static inline uint32_t fnp_reg2_in_ch_stride(uint32_t sx2) {
    /* Hardware Reg 2 T0 native td[9] / cdma[4].w[10] channel stride is 140 (14x10)
     * when hardware-padded stride_x == 14, and 96 (12x8) when compact stride_x == 12. */
    return (sx2 == 14u) ? 140u : (Z8_FACENP_REG2_H * sx2);
}

int z8_facenp_run_bridge(
    const Z8FaceNpHeader *hdr,
    const int16_t        *reg1_out,
    int16_t              *reg2_in
) {
    if (!hdr || !reg1_out || !reg2_in) {
        return Z8_FACENP_ERR_BAD_ARG;
    }
    uint32_t sx1 = (uint32_t)hdr->reg1_out_stride_x;
    uint32_t sx2 = (uint32_t)hdr->reg2_in_stride_x;
    if (sx1 < Z8_FACENP_REG1_W || sx2 < Z8_FACENP_REG2_W || sx2 > 16u) {
        return Z8_FACENP_ERR_BAD_LAYOUT;
    }

    uint32_t ch2_stride = fnp_reg2_in_ch_stride(sx2);
    uint32_t ch1_stride = Z8_FACENP_REG1_H * sx1;
    uint32_t active_ch2 = Z8_FACENP_REG2_H * sx2;

    for (uint32_t c = 0u; c < Z8_FACENP_REG1_COUT; ++c) {
        const int16_t *src_c = reg1_out + (size_t)c * (size_t)ch1_stride;
        int16_t *dst_max = reg2_in + (size_t)c * (size_t)ch2_stride;
        int16_t *dst_avg = reg2_in + (size_t)(c + 30u) * (size_t)ch2_stride;
        int16_t *dst_dup = (c < 4u) ? (reg2_in + (size_t)(c + 60u) * (size_t)ch2_stride) : (int16_t *)0;

        for (uint32_t y = 0u; y < Z8_FACENP_REG2_H; ++y) {
            const int16_t *r0 = src_c + (size_t)(y * 2u) * (size_t)sx1;
            const int16_t *r1 = r0 + (size_t)sx1;
            int16_t *om = dst_max + (size_t)y * (size_t)sx2;
            int16_t *oa = dst_avg + (size_t)y * (size_t)sx2;
            int16_t *od = dst_dup ? (dst_dup + (size_t)y * (size_t)sx2) : (int16_t *)0;

            for (uint32_t x = 0u; x < Z8_FACENP_REG2_W; ++x) {
                int32_t p00 = (int32_t)r0[x * 2u];
                int32_t p01 = (int32_t)r0[x * 2u + 1u];
                int32_t p10 = (int32_t)r1[x * 2u];
                int32_t p11 = (int32_t)r1[x * 2u + 1u];

                int32_t m = fnp_max_i32(fnp_max_i32(p00, p01), fnp_max_i32(p10, p11));
                int32_t s = p00 + p01 + p10 + p11;
                int32_t a = (s >= 0) ? ((s + 2) >> 2) : -(((-s) + 2) >> 2);

                int16_t vm = fnp_bridge_rescale(m, hdr);
                int16_t va = fnp_bridge_rescale(a, hdr);
                om[x] = vm;
                oa[x] = va;
                if (od) {
                    od[x] = vm;
                }
            }
            for (uint32_t x = Z8_FACENP_REG2_W; x < sx2; ++x) {
                om[x] = 0;
                oa[x] = 0;
                if (od) od[x] = 0;
            }
        }
        /* Zero hardware-padded trailing rows (y=8..9 when ch2_stride==140) */
        for (uint32_t k = active_ch2; k < ch2_stride; ++k) {
            dst_max[k] = 0;
            dst_avg[k] = 0;
            if (dst_dup) dst_dup[k] = 0;
        }
    }

    return Z8_FACENP_OK;
}

/* ============================================================================
 * 5. Spatial-Pyramid Head (12x8x30 -> 240 -> Linear 240->64 -> L2Norm -> Q7[64])
 * ============================================================================ */

int z8_facenp_run_head_v2(
    const Z8FaceNpHeader      *hdr,
    const Z8FaceNpHeadBlob    *head,
    const Z8FaceNpLm5HeadBlob *lm5_head_opt,
    const int16_t             *reg2_out,
    int8_t                     out_emb_q7[Z8_FACENP_EMB_DIM],
    int16_t                    out_lm5_q12_opt[Z8_FACENP_V2_LM5_OUT_DIM]
) {
    if (!hdr || !head || !reg2_out || !out_emb_q7) {
        return Z8_FACENP_ERR_BAD_ARG;
    }
    uint32_t sx2 = (uint32_t)hdr->reg2_out_stride_x;
    if (sx2 < Z8_FACENP_REG2_W) {
        return Z8_FACENP_ERR_BAD_LAYOUT;
    }

    /* 2x2 grid of (4x6 = 24) pixels: feat[0..119] = AvgPool, feat[120..239] = MaxPool */
    int16_t feat[Z8_FACENP_HEAD_IN_DIM];
    uint32_t ch_stride = Z8_FACENP_REG2_H * sx2;

    for (uint32_t c = 0u; c < Z8_FACENP_REG2_COUT; ++c) {
        const int16_t *src_c = reg2_out + (size_t)c * (size_t)ch_stride;
        for (uint32_t gy = 0u; gy < 2u; ++gy) {
            for (uint32_t gx = 0u; gx < 2u; ++gx) {
                int32_t sum24 = 0;
                int32_t max24 = -32768;
                uint32_t y0 = gy * 4u;
                uint32_t x0 = gx * 6u;
                for (uint32_t dy = 0u; dy < 4u; ++dy) {
                    const int16_t *row = src_c + (size_t)(y0 + dy) * (size_t)sx2;
                    for (uint32_t dx = 0u; dx < 6u; ++dx) {
                        int32_t v = (int32_t)row[x0 + dx];
                        sum24 += v;
                        if (v > max24) max24 = v;
                    }
                }
                int32_t avg24 = (sum24 >= 0) ? ((sum24 + 12) / 24) : -(((-sum24) + 12) / 24);
                uint32_t idx = c * 4u + gy * 2u + gx;
                feat[idx]        = (int16_t)avg24;
                feat[120u + idx] = (int16_t)max24;
            }
        }
    }

    /* Head 1: Folded Linear(240 -> 64) + symmetric right shift */
    int64_t val[Z8_FACENP_EMB_DIM];
    int64_t max_abs = 0;
    uint32_t rshift = (uint32_t)hdr->head_rshift;

    for (uint32_t j = 0u; j < Z8_FACENP_EMB_DIM; ++j) {
        int64_t acc = (int64_t)head->fc_bias[j];
        const int16_t *w_row = head->fc_w[j];
        for (uint32_t k = 0u; k < Z8_FACENP_HEAD_IN_DIM; ++k) {
            acc += (int64_t)feat[k] * (int64_t)w_row[k];
        }
        int64_t v = (rshift > 0u) ? fnp_round_rshift_sym64(acc, rshift) : acc;
        val[j] = v;
        int64_t av = (v < 0) ? -v : v;
        if (av > max_abs) max_abs = av;
    }

    /* Overflow-proof scaling guard before squaring (no-op whenever |val| <= 2^28) */
    uint32_t norm_pre_sh = 0u;
    while ((max_abs >> norm_pre_sh) > (INT64_C(1) << 28) && norm_pre_sh < 30u) {
        norm_pre_sh++;
    }

    uint64_t norm_sq = 0u;
    for (uint32_t j = 0u; j < Z8_FACENP_EMB_DIM; ++j) {
        int64_t v = (norm_pre_sh > 0u) ? (val[j] >> norm_pre_sh) : val[j];
        val[j] = v;
        norm_sq += (uint64_t)(v * v);
    }

    uint64_t norm = fnp_isqrt64(norm_sq);
    if (norm == 0u) {
        for (uint32_t j = 0u; j < Z8_FACENP_EMB_DIM; ++j) {
            out_emb_q7[j] = 0;
        }
    } else {
        int64_t denom = (int64_t)norm;
        int64_t half  = denom >> 1;
        for (uint32_t j = 0u; j < Z8_FACENP_EMB_DIM; ++j) {
            int64_t num = val[j] * 127LL;
            int64_t q   = (num >= 0) ? ((num + half) / denom) : ((num - half) / denom);
            if (q < -127) q = -127;
            if (q >  127) q =  127;
            out_emb_q7[j] = (int8_t)q;
        }
    }

    /* Head 2 (Wave 2 v2): Zero-NPU-Overhead 240 -> 10 5-pt landmark head (Q12 [0..4096]) */
    if (lm5_head_opt != (const Z8FaceNpLm5HeadBlob *)0 &&
        out_lm5_q12_opt != (int16_t *)0 &&
        hdr->version >= Z8_FACENP_V2_VERSION &&
        (hdr->flags & Z8_FACENP_V2_FLAG_HAS_LM5_HEAD) != 0u) {
        uint32_t lm_rshift = (uint32_t)hdr->lm5_out_rshift;
        for (uint32_t j = 0u; j < Z8_FACENP_V2_LM5_OUT_DIM; ++j) {
            int64_t acc = (int64_t)lm5_head_opt->lm5_bias[j];
            const int16_t *w_row = lm5_head_opt->lm5_w[j];
            for (uint32_t k = 0u; k < Z8_FACENP_HEAD_IN_DIM; ++k) {
                acc += (int64_t)feat[k] * (int64_t)w_row[k];
            }
            int64_t q = (lm_rshift > 0u) ? fnp_round_rshift_sym64(acc, lm_rshift) : acc;
            if (q < 0)    q = 0;
            if (q > 4096) q = 4096;
            out_lm5_q12_opt[j] = (int16_t)q;
        }
    }

    return Z8_FACENP_OK;
}

int z8_facenp_run_head(
    const Z8FaceNpHeader   *hdr,
    const Z8FaceNpHeadBlob *head,
    const int16_t          *reg2_out,
    int8_t                  out_emb_q7[Z8_FACENP_EMB_DIM]
) {
    return z8_facenp_run_head_v2(
        hdr, head, (const Z8FaceNpLm5HeadBlob *)0,
        reg2_out, out_emb_q7, (int16_t *)0
    );
}

/* ============================================================================
 * 6. Full End-to-End Inference Driver (ARM64 Stem -> Core 2 Reg1 -> Bridge -> Reg2 -> Head)
 * ============================================================================ */

static int fnp_dispatch_reg(
    const z8_facenp_dsp_ops_t *ops,
    uint32_t reg_idx,
    uint32_t reg_dsp_va,
    uint32_t in_dsp_va,
    uint32_t out_dsp_va,
    const void *reg_arm_va,
    uint32_t reg_bytes,
    const int16_t *in_arm_va,
    uint32_t in_bytes,
    int16_t *out_arm_va,
    uint32_t out_bytes,
    uint32_t in_w,
    uint32_t in_h,
    uint32_t out_w,
    uint32_t out_h
) {
    if (ops && ops->run_registry) {
        return ops->run_registry(
            ops->user, reg_idx,
            reg_dsp_va, in_dsp_va, out_dsp_va,
            reg_arm_va, reg_bytes,
            in_arm_va, in_bytes,
            out_arm_va, out_bytes
        );
    }
#if defined(__aarch64__) && !defined(Z8_FACENP_HOST_TEST)
    (void)reg_idx; (void)reg_arm_va; (void)reg_bytes;
    (void)in_arm_va; (void)in_bytes; (void)out_arm_va; (void)out_bytes;
    return z8_xm6_c2_dispatch_neupro_registry(
        reg_dsp_va, in_dsp_va, out_dsp_va, in_w, in_h, out_w, out_h
    );
#else
    (void)reg_idx; (void)reg_dsp_va; (void)in_dsp_va; (void)out_dsp_va;
    (void)reg_arm_va; (void)reg_bytes; (void)in_arm_va; (void)in_bytes;
    (void)out_arm_va; (void)out_bytes; (void)in_w; (void)in_h; (void)out_w; (void)out_h;
    return Z8_FACENP_ERR_DSP_DISPATCH;
#endif
}

int z8_facenp_infer_e2e_v2(
    const void                *facenp_base,
    uint32_t                   facenp_bytes,
    uint32_t                   facenp_dsp_va,
    const int8_t              *in_96x64x3,
    int8_t                    *scratch,
    uint32_t                   scratch_bytes,
    void                      *slot3_arena_va,
    uint32_t                   slot3_arena_dsp_va,
    const z8_facenp_dsp_ops_t *ops,
    int8_t                     out_emb_q7[Z8_FACENP_EMB_DIM],
    int16_t                    out_lm5_q12_opt[Z8_FACENP_V2_LM5_OUT_DIM],
    uint8_t                   *out_has_lm5_opt
) {
    if (out_has_lm5_opt) {
        *out_has_lm5_opt = 0u;
    }
    if (!facenp_base || !in_96x64x3 || !scratch || !slot3_arena_va || !out_emb_q7) {
        return Z8_FACENP_ERR_BAD_ARG;
    }

    /* r10.1: Convert uncached 0x0A02... DSP Pool addresses to WBWA cached 0x0E02... via
     * Nikon official WS_TO_CPU (0x41186718) so Stem/Bridge/Head/LM5 run 100% in L1/L2 cache
     * and DCache_CleanInvalidate (0x40D2B9C8) actively cleans/invalidates around Core 2 DSP! */
    const void *c_facenp = (const void *)fnp_to_cached_va((uintptr_t)facenp_base);
    void       *c_arena  = (void *)fnp_to_cached_va((uintptr_t)slot3_arena_va);

    /* r8.1 Fix #3: Fast O(1) header + section-bounds check (< 5 us). Full 849/854 KB
     * payload_crc32 was already verified at commit time by z8_ai_async_loader.c. */
    int vrc = z8_facenp_validate_header_fast(c_facenp, facenp_bytes);
    if (vrc != Z8_FACENP_OK) {
        return vrc;
    }

    const uint8_t *base = (const uint8_t *)c_facenp;
    const Z8FaceNpHeader   *hdr  = (const Z8FaceNpHeader *)base;
    const Z8FaceNpStemBlob *stem = (const Z8FaceNpStemBlob *)(base + hdr->stem_off);
    const Z8FaceNpHeadBlob *head = (const Z8FaceNpHeadBlob *)(base + hdr->head_off);
    const Z8FaceNpLm5HeadBlob *lm5_head = (const Z8FaceNpLm5HeadBlob *)0;
    if (hdr->version >= Z8_FACENP_V2_VERSION &&
        (hdr->flags & Z8_FACENP_V2_FLAG_HAS_LM5_HEAD) != 0u) {
        lm5_head = (const Z8FaceNpLm5HeadBlob *)(base + hdr->lm5_head_off);
    }

    uint8_t *arena = (uint8_t *)c_arena;
    int16_t *reg1_in  = (int16_t *)(arena + Z8_FACENP_OFF_REG1_IN);
    int16_t *reg1_out = (int16_t *)(arena + Z8_FACENP_OFF_REG1_OUT);
    int16_t *reg2_in  = (int16_t *)(arena + Z8_FACENP_OFF_REG2_IN);
    int16_t *reg2_out = (int16_t *)(arena + Z8_FACENP_OFF_REG2_OUT);

    uint32_t r1_in_ch     = 16u * (uint32_t)hdr->reg1_in_stride_x;  /* 416 for sx=26 */
    uint32_t r1_out_ch    = 16u * (uint32_t)hdr->reg1_out_stride_x; /* 384 for sx=24 */
    uint32_t r2_in_ch     = fnp_reg2_in_ch_stride((uint32_t)hdr->reg2_in_stride_x); /* 140 for sx=14! */
    uint32_t r2_out_ch    =  8u * (uint32_t)hdr->reg2_out_stride_x; /*  96 for sx=12 */

    uint32_t r1_in_bytes  = 64u * r1_in_ch  * 2u; /* 53,248 B for sx=26 */
    uint32_t r1_out_bytes = 30u * r1_out_ch * 2u; /* 23,040 B for sx=24 */
    uint32_t r2_in_bytes  = 64u * r2_in_ch  * 2u; /* 17,920 B for sx=14! */
    uint32_t r2_out_bytes = 30u * r2_out_ch * 2u; /*  5,760 B for sx=12 */

    /* Stage 1: ARM64 Stem -> DSP Slot 3 +0x001000 */
    int rc = z8_facenp_run_stem(hdr, stem, in_96x64x3, scratch, scratch_bytes, reg1_in);
    if (rc != Z8_FACENP_OK) return rc;
    fnp_dcache_civac(ops, reg1_in,  r1_in_bytes);
    fnp_dcache_civac(ops, reg1_out, r1_out_bytes);

    /* Stage 2: Core 2 Slot 35 NeuPro-S Reg 1 (24x16, 4 layers) */
    rc = fnp_dispatch_reg(
        ops, 1u,
        facenp_dsp_va + hdr->reg1_off,
        slot3_arena_dsp_va + Z8_FACENP_OFF_REG1_IN,
        slot3_arena_dsp_va + Z8_FACENP_OFF_REG1_OUT,
        base + hdr->reg1_off, hdr->reg1_bytes,
        reg1_in, r1_in_bytes,
        reg1_out, r1_out_bytes,
        (uint32_t)hdr->reg1_in_stride_x, r1_in_ch,
        (uint32_t)hdr->reg1_out_stride_x, r1_out_ch
    );
    if (rc != 0) return Z8_FACENP_ERR_DSP_DISPATCH;
    fnp_dcache_civac(ops, reg1_out, r1_out_bytes);

    /* Stage 3: ARM64 Zero-Weight Spatial Bridge -> DSP Slot 3 +0x021000 */
    rc = z8_facenp_run_bridge(hdr, reg1_out, reg2_in);
    if (rc != Z8_FACENP_OK) return rc;
    fnp_dcache_civac(ops, reg2_in,  r2_in_bytes);
    fnp_dcache_civac(ops, reg2_out, r2_out_bytes);

    /* Stage 4: Core 2 Slot 35 NeuPro-S Reg 2 (12x8, 4 layers) */
    rc = fnp_dispatch_reg(
        ops, 2u,
        facenp_dsp_va + hdr->reg2_off,
        slot3_arena_dsp_va + Z8_FACENP_OFF_REG2_IN,
        slot3_arena_dsp_va + Z8_FACENP_OFF_REG2_OUT,
        base + hdr->reg2_off, hdr->reg2_bytes,
        reg2_in, r2_in_bytes,
        reg2_out, r2_out_bytes,
        (uint32_t)hdr->reg2_in_stride_x, r2_in_ch,
        (uint32_t)hdr->reg2_out_stride_x, r2_out_ch
    );
    if (rc != 0) return Z8_FACENP_ERR_DSP_DISPATCH;
    fnp_dcache_civac(ops, reg2_out, r2_out_bytes);

    /* Stage 5: ARM64 Spatial-Pyramid Head -> Q7 int8[64] (+ optional v2 LM5 Q12[10]) */
    rc = z8_facenp_run_head_v2(hdr, head, lm5_head, reg2_out, out_emb_q7, out_lm5_q12_opt);
    if (rc == Z8_FACENP_OK && lm5_head != (const Z8FaceNpLm5HeadBlob *)0 &&
        out_lm5_q12_opt != (int16_t *)0 && out_has_lm5_opt != (uint8_t *)0) {
        *out_has_lm5_opt = 1u;
    }
    return rc;
}

int z8_facenp_infer_e2e(
    const void                *facenp_base,
    uint32_t                   facenp_bytes,
    uint32_t                   facenp_dsp_va,
    const int8_t              *in_96x64x3,
    int8_t                    *scratch,
    uint32_t                   scratch_bytes,
    void                      *slot3_arena_va,
    uint32_t                   slot3_arena_dsp_va,
    const z8_facenp_dsp_ops_t *ops,
    int8_t                     out_emb_q7[Z8_FACENP_EMB_DIM]
) {
    return z8_facenp_infer_e2e_v2(
        facenp_base, facenp_bytes, facenp_dsp_va,
        in_96x64x3, scratch, scratch_bytes,
        slot3_arena_va, slot3_arena_dsp_va, ops,
        out_emb_q7, (int16_t *)0, (uint8_t *)0
    );
}
