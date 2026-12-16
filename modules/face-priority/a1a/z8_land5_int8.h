/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Nikon Z8 Z8Land5-INT8: Pure-Integer ARMv8.0-A 5-Point Facial Landmark Aligner
 *
 * Compact pure-integer INT8 CNN + Q12 Umeyama 5-Point Similarity Aligner:
 *   - Input:   48x48x4 INT8 RGB0 (4th ch = 0, centered RGB - 128)
 *   - Output:  10 normalized coordinates in Q12 fixed-point ([0..4096] = [0.0..1.0]
 *              inside the 48x48 ROI): [Lx, Ly, Rx, Ry, Nx, Ny, MLx, MLy, MRx, MRy]
 *   - Compute: 0.320 MMACs (319,872 true 3-ch MACs; <= 0.35 MMACs -> < 1 ms on A53!)
 *   - Size:    29,984 B (29.28 KiB <= 32 KiB) contiguous LAND5MDL.BIN ('Z8L5')
 *   - Scratch: 12,288 B caller/heap-backed (never overflows static SRAM!)
 *
 * EL1 Static Audit Guarantees:
 *   - ZERO floating-point instructions across ALL units (even NEON!)
 *   - ZERO SIMD/vector instructions in z8_land5_int8.c & z8_sim_align.c (-mgeneral-regs-only)
 *   - ZERO Q-register stack spills, ZERO ARMv8.2+ insns, ZERO writable .data/.bss
 */
#ifndef Z8_LAND5_INT8_H
#define Z8_LAND5_INT8_H

#include <stddef.h>
#include <stdint.h>

#include "z8_reid_types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define Z8_LAND5_MAGIC          0x354C385Au /* 'Z8L5' */
#define Z8_LAND5_VERSION        1u

#define Z8_LAND5_INPUT_W        48u
#define Z8_LAND5_INPUT_H        48u
#define Z8_LAND5_INPUT_C4       4u
#define Z8_LAND5_INPUT_BYTES    (Z8_LAND5_INPUT_W * Z8_LAND5_INPUT_H * Z8_LAND5_INPUT_C4) /* 9,216 B */
#define Z8_LAND5_SCRATCH_BYTES  12288u /* buf_a (4608->5120) + buf_b (4608->5120) + res (2048) */

#define Z8_LAND5_NUM_COORDS     10u    /* 5 landmarks x (x, y) */
#define Z8_LAND5_TOTAL_CHANNELS 458u   /* 8+8+16+16+32+32+32+32+64+64+64+32+48+10 */
#define Z8_LAND5_TRUE_MACS      319872u

/*
 * Packed contiguous model weight blob for Z8Land5-INT8 (LAND5MDL.BIN).
 * Every weight & qparam array is 16-byte aligned; per-channel signed `shift`
 * (negative = arithmetic rounding right-shift, positive = left-shift) uses
 * ARMv8.0-A `vrshlq_s32` natively for near-lossless per-channel quantization.
 */
typedef struct z8_land5_model {
    uint32_t magic;             /* +0x00: 'Z8L5'                                    */
    uint32_t version;           /* +0x04: 1                                         */
    uint32_t model_fingerprint; /* +0x08: IEEE CRC32 over payload (+0x20 .. end)    */
    uint32_t total_bytes;       /* +0x0C: sizeof(z8_land5_model_t) = 29,984 B       */
    uint32_t reserved[4];       /* +0x10..+0x1F: 0                                  */

    /* Layer weights (NHWC-friendly layout, starts at +0x20, 16-byte aligned) */
    int8_t   w_stem[8 * 9 * 4];    /* 288 B   : Conv3x3 s=2 (4->8)  -> 24x24x8   */
    int8_t   w_s1_dw[9 * 8];       /* 72 B    : DW3x3 s=2 (8)       -> 12x12x8   */
    uint8_t  _pad_s1[8];           /* Pad 72 -> 80 B so all subsequent weights 16B aligned */
    int8_t   w_s1_pw[16 * 8];      /* 128 B   : PW1x1 (8->16)       -> 12x12x16  */
    int8_t   w_s2_dw1[9 * 16];     /* 144 B   : DW3x3 s=2 (16)      -> 6x6x16    */
    int8_t   w_s2_pw1[32 * 16];    /* 512 B   : PW1x1 (16->32)      -> 6x6x32    */
    int8_t   w_s2_dw2[9 * 32];     /* 288 B   : DW3x3 s=1 (32)      -> 6x6x32    */
    int8_t   w_s2_pw2[32 * 32];    /* 1,024 B : PW1x1 (32->32)+res  -> 6x6x32    */
    int8_t   w_s3_dw1[9 * 32];     /* 288 B   : DW3x3 s=2 (32)      -> 3x3x32    */
    int8_t   w_s3_pw1[64 * 32];    /* 2,048 B : PW1x1 (32->64)      -> 3x3x64    */
    int8_t   w_s3_dw2[9 * 64];     /* 576 B   : DW3x3 s=1 (64)      -> 3x3x64    */
    int8_t   w_s3_pw2[64 * 64];    /* 4,096 B : PW1x1 (64->64)+res  -> 3x3x64    */
    int8_t   w_s3_red[32 * 64];    /* 2,048 B : PW1x1 (64->32)      -> 3x3x32    */
    int8_t   w_fc1[48 * 288];      /* 13,824 B: FC (3x3x32=288->48) -> 48        */
    int8_t   w_fc2[10 * 48];       /* 480 B   : FC (48->10)         -> 10 Q12    */

    /* Per-channel (bias_i32, mult_q31) parameters (458 * 8 = 3,664 B) */
    z8_qparam_ch_t q_stem[8];
    z8_qparam_ch_t q_s1_dw[8];
    z8_qparam_ch_t q_s1_pw[16];
    z8_qparam_ch_t q_s2_dw1[16];
    z8_qparam_ch_t q_s2_pw1[32];
    z8_qparam_ch_t q_s2_dw2[32];
    z8_qparam_ch_t q_s2_pw2[32];
    z8_qparam_ch_t q_s3_dw1[32];
    z8_qparam_ch_t q_s3_pw1[64];
    z8_qparam_ch_t q_s3_dw2[64];
    z8_qparam_ch_t q_s3_pw2[64];
    z8_qparam_ch_t q_s3_red[32];
    z8_qparam_ch_t q_fc1[48];
    z8_qparam_ch_t q_fc2[10];

    /* Per-channel signed shifts (-31..+15; negative = rounding right-shift) */
    int8_t   sh_stem[8];
    int8_t   sh_s1_dw[8];
    int8_t   sh_s1_pw[16];
    int8_t   sh_s2_dw1[16];
    int8_t   sh_s2_pw1[32];
    int8_t   sh_s2_dw2[32];
    int8_t   sh_s2_pw2[32];
    int8_t   sh_s3_dw1[32];
    int8_t   sh_s3_pw1[64];
    int8_t   sh_s3_dw2[64];
    int8_t   sh_s3_pw2[64];
    int8_t   sh_s3_red[32];
    int8_t   sh_fc1[48];
    int8_t   sh_fc2[10];
    uint8_t  _pad_sh[6];           /* Pad 458 -> 464 B (16B aligned)             */
} z8_land5_model_t;

_Static_assert((offsetof(z8_land5_model_t, w_stem) & 15u) == 0u, "w_stem 16B aligned");
_Static_assert((offsetof(z8_land5_model_t, w_fc1) & 15u) == 0u, "w_fc1 16B aligned");
_Static_assert((offsetof(z8_land5_model_t, q_stem) & 15u) == 0u, "q_stem 16B aligned");
_Static_assert((offsetof(z8_land5_model_t, sh_stem) & 15u) == 0u, "sh_stem 16B aligned");
_Static_assert(sizeof(z8_land5_model_t) == 29984u, "z8_land5_model_t exact size 29,984 B");

/* Square ROI geometry used to feed 48x48 Z8Land5-INT8 and map landmarks back to frame coords */
typedef struct z8_land5_roi {
    int32_t x0_q8;     /* Top-left X of square ROI in frame coords (Q8) */
    int32_t y0_q8;     /* Top-left Y of square ROI in frame coords (Q8) */
    int32_t side_q8;   /* Square side length in frame pixels (Q8)       */
} z8_land5_roi_t;

/* Pure-integer Q12 inverse similarity matrix (dst -> src) */
typedef struct z8_sim_xform_q12 {
    int32_t a_q12;     /* scale * cos(theta) in Q12                     */
    int32_t b_q12;     /* scale * sin(theta) in Q12                     */
    int32_t tx_q12;    /* X translation in Q12                          */
    int32_t ty_q12;    /* Y translation in Q12                          */
    int32_t valid;     /* 1 if geometric sanity passed, 0 if fallback   */
} z8_sim_xform_q12_t;

/* ============================================================================
 * Public API: Model Validation, Inference (Scalar & NEON), and Similarity Warp
 * ============================================================================ */

int z8_land5_validate_model(const z8_land5_model_t *model, size_t blob_bytes);

int z8_land5_infer_scalar(
    const z8_land5_model_t *model,
    const int8_t           *in_48x48x4,     /* 9,216 B */
    int8_t                 *scratch,        /* >= Z8_LAND5_SCRATCH_BYTES (12,288 B) */
    size_t                  scratch_bytes,
    int32_t                 out_xy_q12[10]  /* [Lx,Ly, Rx,Ry, Nx,Ny, MLx,MLy, MRx,MRy] */
);

int z8_land5_infer_neon(
    const z8_land5_model_t *model,
    const int8_t           *in_48x48x4,     /* 9,216 B */
    int8_t                 *scratch,        /* >= Z8_LAND5_SCRATCH_BYTES (12,288 B) */
    size_t                  scratch_bytes,
    int32_t                 out_xy_q12[10]
);

/* Low-level NEON kernels (implemented in z8_land5_neon.c) */
void z8_land5_k_stem_neon(
    const int8_t *in, int32_t in_h, int32_t in_w,
    const int8_t *w, const z8_qparam_ch_t *qp, const int8_t *sh,
    int8_t *out
);

void z8_land5_k_dwconv3x3_neon(
    const int8_t *in, int32_t in_h, int32_t in_w, int32_t ch, int32_t stride,
    const int8_t *w, const z8_qparam_ch_t *qp, const int8_t *sh,
    int8_t *out
);

void z8_land5_k_pwconv1x1_neon(
    const int8_t *in, int32_t pixels, int32_t cin, int32_t cout,
    const int8_t *w, const z8_qparam_ch_t *qp, const int8_t *sh,
    int32_t relu_act, const int8_t *residual_in,
    int8_t *out
);

void z8_land5_k_fc_relu_neon(
    const int8_t *in, int32_t cin, int32_t cout,
    const int8_t *w, const z8_qparam_ch_t *qp, const int8_t *sh,
    int8_t *out
);

void z8_land5_k_fc_q12_neon(
    const int8_t *in, int32_t cin, int32_t cout,
    const int8_t *w, const z8_qparam_ch_t *qp, const int8_t *sh,
    int32_t *out_q12
);

/* Pure-integer NV12 -> 48x48x4 RGB0 coarse ROI cropper (in z8_sim_align.c) */
int z8_nv12_crop_land5_roi_48x48_rgb0(
    const z8_nv12_frame_t *frame,
    int32_t                box_x0,
    int32_t                box_y0,
    int32_t                box_x1,
    int32_t                box_y1,
    int32_t                expand_q8,      /* e.g. 384 = 1.50x (default if <= 0) */
    z8_land5_roi_t        *out_roi,
    int8_t                *out_48x48x4     /* 9,216 B */
);

/* Map ROI-normalized Q12 landmarks -> frame pixel Q8 landmarks */
void z8_land5_roi_q12_to_frame_q8(
    const z8_land5_roi_t *roi,
    const int32_t         lm_roi_q12[10],
    int32_t               out_frame_q8[10]
);

/* Pure-integer Q12 5-pt Umeyama similarity solver (dst -> src inverse map) */
int z8_sim_solve_umeyama_q12(
    const int32_t       src_lm_q8[10],
    const int32_t       dst_lm_q8[10],
    z8_sim_xform_q12_t *out_xform
);

/* Pure-integer Q12 5-pt Umeyama warp: NV12 -> 64x64x4 INT8 RGB0 (ArcFace canonical) */
int z8_nv12_sim_align_64x64_rgb0(
    const z8_nv12_frame_t *frame,
    const int32_t          src_lm_q8[10],
    int8_t                *out_64x64x4,    /* 16,384 B */
    z8_sim_xform_q12_t    *out_xform_opt
);

/* Pure-integer Q12 5-pt Umeyama warp: NV12 -> 96x64x3 INT8 RGB (NeuPro-XL conformal) */
int z8_nv12_sim_align_96x64_rgb(
    const z8_nv12_frame_t *frame,
    const int32_t          src_lm_q8[10],
    int8_t                *out_96x64x3,    /* 18,432 B */
    z8_sim_xform_q12_t    *out_xform_opt
);

/* End-to-end helper: NV12 + FaceInd/HeadInd box -> Z8Land5 -> 64x64x4 aligned RGB0 */
int z8_land5_align_face_64x64_rgb0(
    const z8_land5_model_t *land5_model,
    const z8_nv12_frame_t  *frame,
    int32_t                 box_x0,
    int32_t                 box_y0,
    int32_t                 box_x1,
    int32_t                 box_y1,
    int32_t                 expand_q8,
    int32_t                 use_neon,
    int8_t                 *roi_buf_9216,   /* 9,216 B caller-backed */
    int8_t                 *scratch_12288,  /* 12,288 B caller-backed */
    size_t                  scratch_bytes,
    int8_t                 *out_64x64x4,    /* 16,384 B */
    int32_t                 out_lm_q8_opt[10]
);

#ifdef __cplusplus
}
#endif

#endif /* Z8_LAND5_INT8_H */
