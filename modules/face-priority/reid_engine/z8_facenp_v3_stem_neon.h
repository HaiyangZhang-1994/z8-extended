/* SPDX-License-Identifier: GPL-3.0-only
 * Nikon Z8 (C 4.71r6c15) Track H — FACENP V3 3-Layer 96x96 -> 24x24 ARMv8.0-A NEON Stem
 *
 * Replaces scalar (-mgeneral-regs-only, ~50 ms) fp_v3_conv3x3_s2 x2 + fp_v3_stem_s2
 * in z8_faceprio_worker.c:4593-4595 with a dedicated freestanding ARMv8.0-A integer NEON unit.
 *
 * STRICT EL1 HARDWARE GUARANTEES:
 *   1. ZERO floating-point instructions (incl. ZERO fmov!)
 *   2. ZERO ARMv8.2+ instructions (NO sdot/udot/smmla — strictly Cortex-A53 ARMv8.0-A!)
 *   3. ZERO Q/D-register stack spills (0 [sp SIMD loads/stores; caller-saved regs only)
 *   4. ZERO LL/SC & LSE atomic instructions
 *   5. ZERO writable .data / .bss globals, ZERO external libc/malloc calls
 *   6. SCTLR_EL1.A == 1 strict-alignment safe (element-size-1 ld1/st1)
 *   7. 0-LSB bit-exact parity vs z8_faceprio_worker.c scalar stem & export_facenp_v3_pcs16.py
 */
#ifndef Z8_FACENP_V3_STEM_NEON_H
#define Z8_FACENP_V3_STEM_NEON_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef Z8_FACENP_V3_STEM_BYTES
#define Z8_FACENP_V3_STEM_BYTES         14656u
#endif

#ifndef Z8_FACENP_V3_SCRATCH_BYTES
#define Z8_FACENP_V3_SCRATCH_BYTES      36864u /* 24 * 24 * 32 * 2 B int16 S1 buffer */
#endif

#define Z8_FACENP_V3_S0_OUT_BYTES       73728u /* 48 * 48 * 16 * 2 B int16 S0 buffer (r1_out) */
#define Z8_FACENP_V3_S2_OUT_BYTES       73728u /* 64 * 24 * 24 * 2 B int16 S2 CHW (r1_in)     */

#ifndef Z8_FACENP_V3_STEM_BLOB_DEFINED
#define Z8_FACENP_V3_STEM_BLOB_DEFINED
typedef struct z8_facenp_v3_stem_blob {
    int16_t s0_w[16][9][3];     /*   864 B */
    int32_t s0_bias[16];        /*    64 B */
    int16_t s1_w[32][9][16];    /* 9,216 B */
    int32_t s1_bias[32];        /*   128 B */
    int16_t s2_w[64][32];       /* 4,096 B */
    int32_t s2_bias[64];        /*   256 B */
    uint8_t rshift[4];          /*     4 B: [s0_rs, s1_rs, s2_rs, 0] */
    uint8_t pad[28];            /*    28 B -> exact 14,656 B */
} Z8FaceNpV3StemBlob;

_Static_assert(sizeof(Z8FaceNpV3StemBlob) == Z8_FACENP_V3_STEM_BYTES,
               "Z8FaceNpV3StemBlob must be exact 14,656 B");
#endif

/* ============================================================================
 * Production EL1 External Symbol (called from -mgeneral-regs-only worker!)
 *   Replaces:
 *     fp_v3_conv3x3_s2(0, stem, in_96x96x3, r1_out);
 *     fp_v3_conv3x3_s2(1, stem, r1_out, (int16_t *)scratch_36864b);
 *     fp_v3_stem_s2(hdr, stem, (const int16_t *)scratch_36864b, r1_in);
 * ============================================================================ */
void z8_facenp_v3_stem_neon(
    const Z8FaceNpV3StemBlob *stem,
    const int8_t             *in_96x96x3,
    int16_t                  *r1_out_s0_buf,
    int16_t                  *scratch_s1_buf,
    int16_t                  *r1_in_s2_chw,
    int16_t                   stem_out_min,
    int16_t                   stem_out_max
);

/* Per-layer NEON entrypoints (exposed for granular testing & benchmarking) */
void z8_facenp_v3_stem_s0_neon(
    const Z8FaceNpV3StemBlob *stem,
    const int8_t             *in_96x96x3,
    int16_t                  *out_48x48x16
);

void z8_facenp_v3_stem_s1_neon(
    const Z8FaceNpV3StemBlob *stem,
    const int16_t            *in_48x48x16,
    int16_t                  *out_24x24x32
);

void z8_facenp_v3_stem_s2_neon(
    const Z8FaceNpV3StemBlob *stem,
    const int16_t            *in_24x24x32,
    int16_t                  *out_64x24x24_chw,
    int16_t                   stem_out_min,
    int16_t                   stem_out_max
);

/* Pure-integer ARMv8.0-A NEON (v0..v7 only, 0 FP, 0 spills, 0-LSB bit-exact BT.601)
 * NV12 strip (y_strip: w*h, uv_strip: w*(h/2) interleaved U,V) -> BGR planar strip
 * (dst_b/dst_g/dst_r: each w*h). Requires w > 0, (w & 15) == 0, (h & 1) == 0. */
void z8_nv12_strip_to_bgr_planar_neon(
    const uint8_t *y_strip,
    const uint8_t *uv_strip,
    uint32_t       w,
    uint32_t       h,
    uint8_t       *dst_b,
    uint8_t       *dst_g,
    uint8_t       *dst_r
);

#if defined(Z8_FACENP_V3_STEM_HOST_TEST) || !defined(__aarch64__)
/* Exact scalar reference mirroring z8_faceprio_worker.c:4310-4373 & Python oracle */
void z8_facenp_v3_stem_scalar(
    const Z8FaceNpV3StemBlob *stem,
    const int8_t             *in_96x96x3,
    int16_t                  *r1_out_s0_buf,
    int16_t                  *scratch_s1_buf,
    int16_t                  *r1_in_s2_chw,
    int16_t                   stem_out_min,
    int16_t                   stem_out_max
);
#endif

#ifdef __cplusplus
}
#endif

#endif /* Z8_FACENP_V3_STEM_NEON_H */
