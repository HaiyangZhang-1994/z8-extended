/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Nikon Z8 Z8FaceNet-A1a-INT8: Upgraded CPU1 Auto/Video-Mode Face Re-ID Engine
 *
 * Pure-integer ARMv8.0-A Cortex-A53 MobileFaceNet-MBConv-128 Backbone:
 *   - Input  : 64x64x4 INT8 RGB0 (5-pt ArcFace similarity aligned by Z8Land5-INT8!)
 *   - Compute: 2.979 MMACs (2,979,072 true 3-ch MACs; <= 3.0 MMACs -> ~10-12 ms/face on A53!)
 *   - Size   : 106,592 B (104.1 KiB; 92,736 B weights + 13,824 B per-ch Q31/shift + 32 B hdr)
 *   - Output : 64-D L2-normalized Q7 INT8 embedding [-127..127] (100% Z8FaceGallery ABI!)
 *   - Memory : Explicit caller/heap-backed 40 KiB scratchpad (`Z8_A1A_SCRATCH_BYTES = 40960u`)
 *              with runtime bounds check — NEVER overflows static 32 KiB SRAM (Red-Team P1-1)!
 *
 * EL1 Static Audit Guarantees:
 *   - ZERO floating-point instructions across ALL units
 *   - ZERO SIMD/vector instructions in z8_a1a_reid.c (-mgeneral-regs-only)
 *   - ZERO Q-register stack spills, ZERO ARMv8.2+ insns, ZERO writable .data/.bss
 */
#ifndef Z8_A1A_REID_H
#define Z8_A1A_REID_H

#include <stddef.h>
#include <stdint.h>

#include "z8_faceprio_abi.h"
#include "z8_reid_types.h"
#include "z8_land5_int8.h"

#ifdef __cplusplus
extern "C" {
#endif

#define Z8_A1A_MODEL_MAGIC      0x4146385Au /* 'Z8FA' */
#define Z8_A1A_MODEL_VERSION    2u
#define Z8_A1A_TOTAL_CHANNELS   1536u
#define Z8_A1A_TRUE_MACS        2979072u

/* Heap/DRAM-backed scratchpad (40 KiB; never uses static 32 KiB SRAM slot!) */
#define Z8_A1A_SCRATCH_BYTES    40960u /* buf_a (16 KiB) + buf_b (16 KiB) + res (8 KiB) */

/* Full combined heap workspace for Land5 ROI + A1a crop + A1a scratch */
#define Z8_A1A_PIPELINE_WS_BYTES (Z8_LAND5_INPUT_BYTES + 16384u + Z8_A1A_SCRATCH_BYTES) /* 66,560 B */

typedef struct z8_a1a_model {
    uint32_t magic;             /* +0x00: 'Z8FA'                                     */
    uint32_t version;           /* +0x04: 2                                          */
    uint32_t model_fingerprint; /* +0x08: IEEE CRC32 over payload (+0x20 .. end)     */
    uint32_t total_bytes;       /* +0x0C: sizeof(z8_a1a_model_t) = 106,592 B         */
    uint32_t reserved[4];       /* +0x10..+0x1F: 0                                   */

    /* 19 layers of INT8 weights (all 16-byte aligned; total = 92,736 B) */
    int8_t w_stem[16 * 9 * 4];    /*    576 B : Conv3x3 s=2 (4->16)    -> 32x32x16   */
    int8_t w_s1_dw1[9 * 16];      /*    144 B : DW3x3 s=2 (16)         -> 16x16x16   */
    int8_t w_s1_pw1[32 * 16];     /*    512 B : PW1x1 (16->32)         -> 16x16x32   */
    int8_t w_s1_dw2[9 * 32];      /*    288 B : DW3x3 s=1 (32)         -> 16x16x32   */
    int8_t w_s1_pw2[32 * 32];     /*  1,024 B : PW1x1 (32->32)+res1    -> 16x16x32   */
    int8_t w_s2_dw1[9 * 32];      /*    288 B : DW3x3 s=2 (32)         -> 8x8x32     */
    int8_t w_s2_pw1[64 * 32];     /*  2,048 B : PW1x1 (32->64)         -> 8x8x64     */
    int8_t w_s2a_exp[96 * 64];    /*  6,144 B : PW1x1 (64->96)         -> 8x8x96     */
    int8_t w_s2a_dw[9 * 96];      /*    864 B : DW3x3 s=1 (96)         -> 8x8x96     */
    int8_t w_s2a_prj[64 * 96];    /*  6,144 B : PW1x1 (96->64)+res2    -> 8x8x64     */
    int8_t w_s3_dw1[9 * 64];      /*    576 B : DW3x3 s=2 (64)         -> 4x4x64     */
    int8_t w_s3_pw1[128 * 64];    /*  8,192 B : PW1x1 (64->128)        -> 4x4x128    */
    int8_t w_s3a_exp[144 * 128];  /* 18,432 B : PW1x1 (128->144)       -> 4x4x144    */
    int8_t w_s3a_dw[9 * 144];     /*  1,296 B : DW3x3 s=1 (144)        -> 4x4x144    */
    int8_t w_s3a_prj[128 * 144];  /* 18,432 B : PW1x1 (144->128)+res3a -> 4x4x128    */
    int8_t w_s3b_dw[9 * 128];     /*  1,152 B : DW3x3 s=1 (128)        -> 4x4x128    */
    int8_t w_s3b_pw[128 * 128];   /* 16,384 B : PW1x1 (128->128)+res3b -> 4x4x128    */
    int8_t w_gdc[16 * 128];       /*  2,048 B : GDC4x4 (128, linear)   -> 1x1x128    */
    int8_t w_fc[64 * 128];        /*  8,192 B : Linear FC (128->64)+L2 -> 64 Q7      */

    /* Per-channel (bias_i32, mult_q31) parameters (1,536 * 8 = 12,288 B) */
    z8_qparam_ch_t q_stem[16];
    z8_qparam_ch_t q_s1_dw1[16];
    z8_qparam_ch_t q_s1_pw1[32];
    z8_qparam_ch_t q_s1_dw2[32];
    z8_qparam_ch_t q_s1_pw2[32];
    z8_qparam_ch_t q_s2_dw1[32];
    z8_qparam_ch_t q_s2_pw1[64];
    z8_qparam_ch_t q_s2a_exp[96];
    z8_qparam_ch_t q_s2a_dw[96];
    z8_qparam_ch_t q_s2a_prj[64];
    z8_qparam_ch_t q_s3_dw1[64];
    z8_qparam_ch_t q_s3_pw1[128];
    z8_qparam_ch_t q_s3a_exp[144];
    z8_qparam_ch_t q_s3a_dw[144];
    z8_qparam_ch_t q_s3a_prj[128];
    z8_qparam_ch_t q_s3b_dw[128];
    z8_qparam_ch_t q_s3b_pw[128];
    z8_qparam_ch_t q_gdc[128];
    z8_qparam_ch_t q_fc[64];

    /* Per-channel signed shifts (-31..+15, total = 1,536 B, 16B aligned) */
    int8_t sh_stem[16];
    int8_t sh_s1_dw1[16];
    int8_t sh_s1_pw1[32];
    int8_t sh_s1_dw2[32];
    int8_t sh_s1_pw2[32];
    int8_t sh_s2_dw1[32];
    int8_t sh_s2_pw1[64];
    int8_t sh_s2a_exp[96];
    int8_t sh_s2a_dw[96];
    int8_t sh_s2a_prj[64];
    int8_t sh_s3_dw1[64];
    int8_t sh_s3_pw1[128];
    int8_t sh_s3a_exp[144];
    int8_t sh_s3a_dw[144];
    int8_t sh_s3a_prj[128];
    int8_t sh_s3b_dw[128];
    int8_t sh_s3b_pw[128];
    int8_t sh_gdc[128];
    int8_t sh_fc[64];
} z8_a1a_model_t;

_Static_assert((offsetof(z8_a1a_model_t, w_stem) & 15u) == 0u, "w_stem 16B aligned");
_Static_assert((offsetof(z8_a1a_model_t, w_fc) & 15u) == 0u, "w_fc 16B aligned");
_Static_assert((offsetof(z8_a1a_model_t, q_stem) & 15u) == 0u, "q_stem 16B aligned");
_Static_assert((offsetof(z8_a1a_model_t, sh_stem) & 15u) == 0u, "sh_stem 16B aligned");
_Static_assert(sizeof(z8_a1a_model_t) == 106592u, "z8_a1a_model_t exact size 106,592 B");

/* ============================================================================
 * Public API
 * ============================================================================ */

int z8_a1a_validate_model(const z8_a1a_model_t *model, size_t blob_bytes);

int z8_a1a_infer_scalar(
    const z8_a1a_model_t *model,
    const int8_t         *in_64x64x4,     /* 16,384 B */
    int8_t               *scratch,        /* Heap-backed >= Z8_A1A_SCRATCH_BYTES (40,960 B) */
    size_t                scratch_bytes,
    int8_t                out_embed[64]
);

int z8_a1a_infer_neon(
    const z8_a1a_model_t *model,
    const int8_t         *in_64x64x4,     /* 16,384 B */
    int8_t               *scratch,        /* Heap-backed >= Z8_A1A_SCRATCH_BYTES (40,960 B) */
    size_t                scratch_bytes,
    int8_t                out_embed[64]
);

/* End-to-end Auto/Video CPU1 pipeline: NV12 + Box -> Z8Land5 -> Q12 Umeyama -> Z8FaceNet-A1a */
int z8_a1a_align_and_infer_nv12(
    const z8_land5_model_t *land5_model,
    const z8_a1a_model_t   *a1a_model,
    const z8_nv12_frame_t  *frame,
    int32_t                 box_x0,
    int32_t                 box_y0,
    int32_t                 box_x1,
    int32_t                 box_y1,
    int32_t                 use_neon,
    int8_t                 *workspace,       /* Heap-backed >= Z8_A1A_PIPELINE_WS_BYTES */
    size_t                  workspace_bytes,
    int8_t                  out_embed[64],
    int32_t                 out_lm_q8_opt[10]
);

/* Low-level ARMv8.0-A NEON kernels (implemented in z8_a1a_neon.c) */
void z8_a1a_k_stem_neon(
    const int8_t *in, int32_t in_h, int32_t in_w,
    const int8_t *w, const z8_qparam_ch_t *qp, const int8_t *sh,
    int8_t *out
);

void z8_a1a_k_dwconv3x3_neon(
    const int8_t *in, int32_t in_h, int32_t in_w, int32_t ch, int32_t stride,
    const int8_t *w, const z8_qparam_ch_t *qp, const int8_t *sh,
    int8_t *out
);

void z8_a1a_k_pwconv1x1_neon(
    const int8_t *in, int32_t pixels, int32_t cin, int32_t cout,
    const int8_t *w, const z8_qparam_ch_t *qp, const int8_t *sh,
    int32_t relu_act, const int8_t *residual_in,
    int8_t *out
);

void z8_a1a_k_gdc4x4_neon(
    const int8_t *in, int32_t ch,
    const int8_t *w, const z8_qparam_ch_t *qp, const int8_t *sh,
    int8_t *out
);

void z8_a1a_k_fc128_to_64_l2norm_neon(
    const int8_t *in128,
    const int8_t *w_64x128, const z8_qparam_ch_t *qp64, const int8_t *sh64,
    int32_t *tmp_raw64,
    int8_t out_q7[64]
);

int32_t z8_a1a_cosine_q7_to_q15_scalar(const int8_t a[64], const int8_t b[64]);
int32_t z8_a1a_cosine_q7_to_q15_neon(const int8_t a[64], const int8_t b[64]);

#ifdef __cplusplus
}
#endif

#endif /* Z8_A1A_REID_H */
